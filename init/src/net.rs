//! IPv4 configuration for the guest network device.
//!
//! The manager copies the container's OCI network namespace into
//! `/gflux-control/net.json` when the OCI start gate opens; init applies that
//! configuration to `gflux0` before releasing the workload. A launch without
//! the file keeps the stage-1 command line path (`gflux_net.addr=` and
//! `gflux_net.gateway=`), which is a no-op when those tokens are absent.

use crate::{control, syscall};
use gflux_abi::boot::LinuxNet;
use rustix::net::{AddressFamily, SocketFlags, SocketType, socket_with};
use std::ffi::CStr;
use std::io;
use std::net::Ipv4Addr;
use std::os::fd::{AsFd, AsRawFd, BorrowedFd, OwnedFd};
use std::time::{Duration, Instant};

/// Device allocated by the guest `gflux%d` netdev driver.
const DEVICE: &CStr = c"gflux0";
const DEVICE_NAME: &str = "gflux0";
/// A loadable build can register the netdev after the first userspace task.
const DEVICE_WAIT: Duration = Duration::from_secs(5);
const DEVICE_POLL: Duration = Duration::from_millis(10);

// Linux UAPI ioctls from <linux/sockios.h>; libc does not expose them for
// every target.
const SIOCSARP: libc::c_ulong = 0x8955;
const SIOCADDRT: libc::c_ulong = 0x890b;
const SIOCGIFFLAGS: libc::c_ulong = 0x8913;
const SIOCSIFFLAGS: libc::c_ulong = 0x8914;
const SIOCSIFADDR: libc::c_ulong = 0x8916;
const SIOCSIFNETMASK: libc::c_ulong = 0x891c;
const SIOCSIFMTU: libc::c_ulong = 0x8922;
const SIOCGIFHWADDR: libc::c_ulong = 0x8927;

// Linux UAPI route flags from <linux/route.h>.
const RTF_UP: libc::c_ushort = 0x1;
const RTF_GATEWAY: libc::c_ushort = 0x2;

// Linux UAPI ARP flags from <net/if_arp.h>.
const ATF_COM: libc::c_int = 0x02;
const ATF_PERM: libc::c_int = 0x04;

const ARPHRD_ETHER: libc::sa_family_t = 1;

/// `struct ifreq` from <linux/if.h>. The union is 24 bytes so the structure
/// keeps the kernel's 40-byte size; the kernel copies that many bytes.
#[repr(C)]
struct IfReq {
    name: [libc::c_char; libc::IFNAMSIZ],
    data: IfReqData,
}

#[repr(C)]
union IfReqData {
    address: libc::sockaddr_in,
    flags: libc::c_short,
    mtu: libc::c_int,
    raw: [u8; 24],
}

/// `struct rtentry` from <linux/route.h> (the kernel UAPI layout, which the
/// glibc header mirrors through its padding fields).
#[repr(C)]
struct RtEntry {
    pad1: libc::c_ulong,
    dst: libc::sockaddr,
    gateway: libc::sockaddr,
    genmask: libc::sockaddr,
    flags: libc::c_ushort,
    pad2: libc::c_short,
    pad3: libc::c_ulong,
    pad4: *mut libc::c_void,
    metric: libc::c_short,
    dev: *mut libc::c_char,
    mtu: libc::c_ulong,
    window: libc::c_ulong,
    irtt: libc::c_ushort,
}

/// `struct arpreq` from <net/if_arp.h>.
#[repr(C)]
struct ArpReq {
    arp_pa: libc::sockaddr,
    arp_ha: libc::sockaddr,
    arp_flags: libc::c_int,
    arp_netmask: libc::sockaddr,
    arp_dev: [libc::c_char; 16],
}

/// The contract after parsing every address carried by the JSON document.
struct Contract {
    addresses: Vec<(Ipv4Addr, u8)>,
    gateway: Option<Ipv4Addr>,
    mac: Option<[u8; 6]>,
    mtu: u32,
    arp: Vec<(Ipv4Addr, [u8; 6])>,
}

#[derive(Default)]
struct CommandLine {
    address: Option<String>,
    gateway: Option<String>,
}

/// Configure the guest network device and bring it up.
///
/// A start-time contract takes precedence over the stage-1 command line path.
/// A contract must take effect: a missing device, a malformed document or a
/// refused request fails the container start.
pub fn configure() -> io::Result<()> {
    set_up(open_socket()?.as_fd(), "lo")?;
    match control::net_contract()? {
        Some(bytes) => {
            let net: LinuxNet = serde_json::from_slice(&bytes).map_err(|error| {
                io::Error::new(
                    io::ErrorKind::InvalidData,
                    format!("parse /gflux-control/net.json: {error}"),
                )
            })?;
            configure_contract(&net)
        }
        None => configure_command_line(),
    }
}

fn configure_command_line() -> io::Result<()> {
    let line = command_line()?;
    let Some(value) = line.address.as_deref() else {
        return Ok(());
    };
    let (address, prefix) = parse_address(value)?;
    let gateway = line.gateway.as_deref().map(parse_ipv4).transpose()?;
    let socket = open_socket()?;
    let fd = socket.as_fd();
    set_up(fd, DEVICE_NAME)?;
    set_address(fd, DEVICE_NAME, address, prefix)?;
    let mut message = format!("[gflux-oci] gflux0 {address}/{prefix}");
    if let Some(gateway) = gateway {
        set_default_route(fd, gateway)?;
        message.push_str(&format!(" via {gateway}"));
    }
    eprintln!("{message}");
    Ok(())
}

fn configure_contract(net: &LinuxNet) -> io::Result<()> {
    let contract = parse_contract(net)?;
    let socket = open_socket()?;
    let fd = socket.as_fd();
    wait_for_device(fd)?;
    std::fs::write("/sys/class/net/gflux0/host_ifname", &net.ifname)?;
    set_mtu(fd, contract.mtu)?;
    // Opening the device makes the driver take the host interface's hardware
    // address, so compare the contract after this point.
    set_up(fd, DEVICE_NAME)?;
    if let Some(mac) = contract.mac
        && hardware_address(fd)? != mac
    {
        return Err(invalid(
            "gflux0 hardware address differs from the OCI interface",
        ));
    }
    for (index, &(address, prefix)) in contract.addresses.iter().enumerate() {
        let name = address_ifname(index)?;
        set_address(fd, &name, address, prefix)?;
    }
    if let Some(gateway) = contract.gateway {
        set_default_route(fd, gateway)?;
    }
    for &(ip, mac) in &contract.arp {
        set_arp(fd, ip, mac)?;
    }
    if !contract.addresses.is_empty() {
        let addresses = contract
            .addresses
            .iter()
            .map(|(address, prefix)| format!("{address}/{prefix}"))
            .collect::<Vec<_>>()
            .join(",");
        let mut message = format!("[gflux-oci] gflux0 {addresses}");
        if let Some(gateway) = contract.gateway {
            message.push_str(&format!(" via {gateway}"));
        }
        eprintln!("{message}");
    }
    Ok(())
}

fn command_line() -> io::Result<CommandLine> {
    let line = std::fs::read_to_string("/proc/cmdline")?;
    let mut config = CommandLine::default();
    for word in line.split_ascii_whitespace() {
        if let Some(value) = word.strip_prefix("gflux_net.addr=") {
            config.address = Some(value.into());
        } else if let Some(value) = word.strip_prefix("gflux_net.gateway=") {
            config.gateway = Some(value.into());
        }
    }
    Ok(config)
}

fn parse_contract(net: &LinuxNet) -> io::Result<Contract> {
    let mut addresses = Vec::with_capacity(net.addresses.len());
    for value in &net.addresses {
        addresses.push(parse_address(value)?);
    }
    let gateway = net.gateway.as_deref().map(parse_ipv4).transpose()?;
    let mac = net.mac.as_deref().map(parse_mac).transpose()?;
    let mut arp = Vec::with_capacity(net.arp.len());
    for entry in &net.arp {
        arp.push((parse_ipv4(&entry.ip)?, parse_mac(&entry.mac)?));
    }
    Ok(Contract {
        addresses,
        gateway,
        mac,
        mtu: net.mtu,
        arp,
    })
}

fn parse_ipv4(value: &str) -> io::Result<Ipv4Addr> {
    value
        .parse()
        .map_err(|_| invalid(format!("invalid IPv4 address {value}")))
}

fn parse_address(value: &str) -> io::Result<(Ipv4Addr, u8)> {
    let (address, prefix) = value
        .split_once('/')
        .ok_or_else(|| invalid(format!("guest address needs ADDRESS/PREFIX: {value}")))?;
    let address = address
        .parse::<Ipv4Addr>()
        .map_err(|_| invalid(format!("invalid guest address {address}")))?;
    let prefix = prefix
        .parse::<u8>()
        .map_err(|_| invalid(format!("invalid guest prefix {prefix}")))?;
    if prefix > 32 {
        return Err(invalid("guest prefix exceeds 32"));
    }
    Ok((address, prefix))
}

fn parse_mac(value: &str) -> io::Result<[u8; 6]> {
    let mut mac = [0u8; 6];
    let mut parts = value.split([':', '-']);
    for slot in &mut mac {
        let part = parts
            .next()
            .filter(|part| part.len() == 2)
            .ok_or_else(|| invalid(format!("invalid MAC address {value}")))?;
        *slot = u8::from_str_radix(part, 16)
            .map_err(|_| invalid(format!("invalid MAC address {value}")))?;
    }
    if parts.next().is_some() {
        return Err(invalid(format!("invalid MAC address {value}")));
    }
    Ok(mac)
}

fn format_mac(mac: [u8; 6]) -> String {
    format!(
        "{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]
    )
}

fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message.into())
}

fn open_socket() -> io::Result<OwnedFd> {
    socket_with(
        AddressFamily::INET,
        SocketType::DGRAM,
        SocketFlags::CLOEXEC,
        None,
    )
    .map_err(|error| io::Error::other(format!("network socket: {error}")))
}

fn ioctl(
    fd: BorrowedFd<'_>,
    request: libc::c_ulong,
    argument: *mut libc::c_void,
    operation: &str,
) -> io::Result<()> {
    // SAFETY: the caller passes a live ifreq, rtentry or arpreq for this call.
    syscall::check(
        unsafe { libc::ioctl(fd.as_raw_fd(), request, argument) } as libc::c_long,
        operation,
    )?;
    Ok(())
}

fn ifreq(name: &str, data: IfReqData) -> io::Result<IfReq> {
    let bytes = name.as_bytes();
    if bytes.is_empty() || bytes.len() >= libc::IFNAMSIZ {
        return Err(invalid(format!("invalid interface name {name:?}")));
    }
    let mut field = [0; libc::IFNAMSIZ];
    for (slot, byte) in field.iter_mut().zip(bytes) {
        *slot = *byte as libc::c_char;
    }
    Ok(IfReq { name: field, data })
}

/// The name used for one address: the device itself or an IPv4 alias label.
fn address_ifname(index: usize) -> io::Result<String> {
    let name = if index == 0 {
        DEVICE_NAME.to_owned()
    } else {
        format!("{DEVICE_NAME}:{index}")
    };
    if name.len() >= libc::IFNAMSIZ {
        return Err(invalid(format!(
            "network contract has too many addresses for interface labels: {}",
            index + 1
        )));
    }
    Ok(name)
}

/// Wait until `gflux0` is registered in the calling network namespace.
///
/// The driver registers the device from its initcall, which can run after the
/// first guest userspace; a device that never appears means the guest network
/// driver failed or the workload was moved to a different namespace.
fn wait_for_device(fd: BorrowedFd<'_>) -> io::Result<()> {
    let deadline = Instant::now() + DEVICE_WAIT;
    loop {
        let mut request = ifreq(DEVICE_NAME, IfReqData { raw: [0; 24] })?;
        // SAFETY: request is a live ifreq for the duration of the ioctl call.
        let result = unsafe {
            libc::ioctl(
                fd.as_raw_fd(),
                SIOCGIFFLAGS,
                &mut request as *mut IfReq as *mut libc::c_void,
            )
        };
        if result == 0 {
            return Ok(());
        }
        let error = io::Error::last_os_error();
        if error.kind() == io::ErrorKind::Interrupted {
            continue;
        }
        if error.raw_os_error() != Some(libc::ENODEV) {
            return Err(io::Error::other(format!("probe gflux0: {error}")));
        }
        if Instant::now() >= deadline {
            return Err(io::Error::new(
                io::ErrorKind::NotFound,
                "gflux0 did not appear; the guest network driver is missing or the workload is in a different network namespace",
            ));
        }
        std::thread::sleep(DEVICE_POLL);
    }
}

fn set_mtu(fd: BorrowedFd<'_>, mtu: u32) -> io::Result<()> {
    if mtu == 0 {
        return Ok(());
    }
    let value = libc::c_int::try_from(mtu)
        .map_err(|_| invalid(format!("interface MTU {mtu} does not fit an ifreq")))?;
    let mut request = ifreq(DEVICE_NAME, IfReqData { mtu: value })?;
    ioctl(
        fd,
        SIOCSIFMTU,
        &mut request as *mut IfReq as *mut libc::c_void,
        &format!("set gflux0 MTU to {mtu}"),
    )
}

fn set_up(fd: BorrowedFd<'_>, name: &str) -> io::Result<()> {
    let mut request = ifreq(name, IfReqData { raw: [0; 24] })?;
    ioctl(
        fd,
        SIOCGIFFLAGS,
        &mut request as *mut IfReq as *mut libc::c_void,
        "read interface flags",
    )?;
    // SAFETY: SIOCGIFFLAGS stored the interface flags in the union.
    let flags = unsafe { request.data.flags } | libc::IFF_UP as libc::c_short;
    let mut request = ifreq(name, IfReqData { flags })?;
    ioctl(
        fd,
        SIOCSIFFLAGS,
        &mut request as *mut IfReq as *mut libc::c_void,
        "bring interface up",
    )
}

fn hardware_address(fd: BorrowedFd<'_>) -> io::Result<[u8; 6]> {
    let mut request = ifreq(DEVICE_NAME, IfReqData { raw: [0; 24] })?;
    ioctl(
        fd,
        SIOCGIFHWADDR,
        &mut request as *mut IfReq as *mut libc::c_void,
        "read gflux0 hardware address",
    )?;
    // SAFETY: SIOCGIFHWADDR stored a sockaddr in the union.
    let raw = unsafe { request.data.raw };
    let family = libc::sa_family_t::from_ne_bytes([raw[0], raw[1]]);
    if family != ARPHRD_ETHER {
        return Err(io::Error::other(format!(
            "gflux0 is not an Ethernet device (type {family})"
        )));
    }
    Ok([raw[2], raw[3], raw[4], raw[5], raw[6], raw[7]])
}

fn hardware_sockaddr(address: [u8; 6]) -> libc::sockaddr {
    let mut value = libc::sockaddr {
        sa_family: ARPHRD_ETHER,
        sa_data: [0; 14],
    };
    for (slot, byte) in value.sa_data.iter_mut().zip(address) {
        *slot = byte as libc::c_char;
    }
    value
}

fn set_address(fd: BorrowedFd<'_>, name: &str, address: Ipv4Addr, prefix: u8) -> io::Result<()> {
    let mut request = ifreq(
        name,
        IfReqData {
            address: inet_address(address),
        },
    )?;
    ioctl(
        fd,
        SIOCSIFADDR,
        &mut request as *mut IfReq as *mut libc::c_void,
        &format!("set {name} address {address}/{prefix}"),
    )?;
    let mut request = ifreq(
        name,
        IfReqData {
            address: inet_address(netmask(prefix)),
        },
    )?;
    ioctl(
        fd,
        SIOCSIFNETMASK,
        &mut request as *mut IfReq as *mut libc::c_void,
        &format!("set {name} netmask /{prefix}"),
    )
}

fn set_default_route(fd: BorrowedFd<'_>, gateway: Ipv4Addr) -> io::Result<()> {
    let mut route = RtEntry {
        pad1: 0,
        dst: sockaddr(Ipv4Addr::UNSPECIFIED),
        gateway: sockaddr(gateway),
        genmask: sockaddr(Ipv4Addr::UNSPECIFIED),
        flags: RTF_UP | RTF_GATEWAY,
        pad2: 0,
        pad3: 0,
        pad4: std::ptr::null_mut(),
        metric: 0,
        dev: DEVICE.as_ptr().cast_mut(),
        mtu: 0,
        window: 0,
        irtt: 0,
    };
    ioctl(
        fd,
        SIOCADDRT,
        &mut route as *mut RtEntry as *mut libc::c_void,
        &format!("add default route via {gateway} on gflux0"),
    )
}

fn set_arp(fd: BorrowedFd<'_>, ip: Ipv4Addr, mac: [u8; 6]) -> io::Result<()> {
    let mut request = ArpReq {
        arp_pa: sockaddr(ip),
        arp_ha: hardware_sockaddr(mac),
        arp_flags: ATF_PERM | ATF_COM,
        // An all-zero sockaddr is the "unspecified netmask" UAPI value.
        arp_netmask: libc::sockaddr {
            sa_family: 0,
            sa_data: [0; 14],
        },
        arp_dev: [0; 16],
    };
    for (slot, byte) in request.arp_dev.iter_mut().zip(DEVICE.to_bytes()) {
        *slot = *byte as libc::c_char;
    }
    ioctl(
        fd,
        SIOCSARP,
        &mut request as *mut ArpReq as *mut libc::c_void,
        &format!("add static neighbor {ip} at {} on gflux0", format_mac(mac)),
    )
}

fn inet_address(address: Ipv4Addr) -> libc::sockaddr_in {
    libc::sockaddr_in {
        sin_family: libc::AF_INET as libc::sa_family_t,
        sin_port: 0,
        sin_addr: libc::in_addr {
            s_addr: u32::from_ne_bytes(address.octets()),
        },
        sin_zero: [0; 8],
    }
}

fn sockaddr(address: Ipv4Addr) -> libc::sockaddr {
    let mut value = libc::sockaddr {
        sa_family: libc::AF_INET as libc::sa_family_t,
        sa_data: [0; 14],
    };
    for (slot, byte) in value.sa_data[2..6].iter_mut().zip(address.octets()) {
        *slot = byte as libc::c_char;
    }
    value
}

fn netmask(prefix: u8) -> Ipv4Addr {
    let mask = if prefix == 0 {
        0
    } else {
        u32::MAX << (32 - u32::from(prefix))
    };
    Ipv4Addr::from(mask)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_cidr_addresses() {
        assert_eq!(
            parse_address("172.17.0.2/16").unwrap(),
            (Ipv4Addr::new(172, 17, 0, 2), 16)
        );
        assert!(parse_address("172.17.0.2").is_err());
        assert!(parse_address("172.17.0.2/33").is_err());
        assert!(parse_address("172.17.0.2/prefix").is_err());
    }

    #[test]
    fn parses_mac_addresses() {
        assert_eq!(
            parse_mac("02:42:ac:11:00:02").unwrap(),
            [0x02, 0x42, 0xac, 0x11, 0x00, 0x02]
        );
        assert_eq!(
            parse_mac("02-42-ac-11-00-02").unwrap(),
            [0x02, 0x42, 0xac, 0x11, 0x00, 0x02]
        );
        assert!(parse_mac("02:42:ac:11:00").is_err());
        assert!(parse_mac("02:42:ac:11:00:02:03").is_err());
        assert!(parse_mac("gg:42:ac:11:00:02").is_err());
    }

    #[test]
    fn decodes_the_start_time_contract() {
        let document = br#"{"ifname":"eth0","mac":"02:42:ac:11:00:02",
            "mtu":1500,"addresses":["172.17.0.2/16"],"gateway":"172.17.0.1",
            "arp":[{"ip":"172.17.0.1","mac":"02:42:ac:11:00:01"}]}"#;
        let net: LinuxNet = serde_json::from_slice(document).unwrap();
        let contract = parse_contract(&net).unwrap();
        assert_eq!(contract.addresses, [(Ipv4Addr::new(172, 17, 0, 2), 16)]);
        assert_eq!(contract.gateway, Some(Ipv4Addr::new(172, 17, 0, 1)));
        assert_eq!(contract.mac, Some([0x02, 0x42, 0xac, 0x11, 0x00, 0x02]));
        assert_eq!(contract.mtu, 1500);
        assert_eq!(
            contract.arp,
            [(
                Ipv4Addr::new(172, 17, 0, 1),
                [0x02, 0x42, 0xac, 0x11, 0x00, 0x01]
            )]
        );
    }

    #[test]
    fn link_only_contract_defaults_the_remaining_fields() {
        let net: LinuxNet = serde_json::from_slice(br#"{"ifname":"eth0"}"#).unwrap();
        let contract = parse_contract(&net).unwrap();
        assert!(contract.addresses.is_empty());
        assert_eq!(contract.gateway, None);
        assert_eq!(contract.mac, None);
        assert_eq!(contract.mtu, 0);
        assert!(contract.arp.is_empty());
    }

    #[test]
    fn rejects_unknown_contract_fields() {
        assert!(
            serde_json::from_slice::<LinuxNet>(br#"{"ifname":"eth0","endpoints":[]}"#).is_err()
        );
    }

    #[test]
    fn uapi_structures_keep_the_kernel_layout() {
        assert_eq!(std::mem::size_of::<IfReq>(), 40);
        assert_eq!(std::mem::size_of::<ArpReq>(), 68);
        assert_eq!(std::mem::size_of::<RtEntry>(), 120);
    }
}
