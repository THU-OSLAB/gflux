//! IPv4 configuration for the guest network device.
//!
//! The manager writes `/gflux-control/net.json` before opening the OCI start
//! gate; init applies it to `gflux0` before releasing the workload. Launches
//! without `net.json` fall back to `gflux_net.addr=` / `gflux_net.gateway=` on
//! `/proc/cmdline` (a no-op when absent).

use crate::{control, syscall};
use gflux_abi::boot::LinuxNet;
use gflux_abi::boot::control::{CONTROL_MOUNT, NET_DEVICE, NET_FILE};
use rustix::net::{AddressFamily, SocketFlags, SocketType, socket_with};
use std::io;
use std::net::Ipv4Addr;
use std::os::fd::{AsFd, AsRawFd, BorrowedFd};
use std::time::{Duration, Instant};

const DEVICE_WAIT: Duration = Duration::from_secs(5);
const DEVICE_POLL: Duration = Duration::from_millis(10);

// Linux UAPI ARP flags from <net/if_arp.h> (not exposed by glibc `libc`).
const ATF_COM: libc::c_int = 0x02;
const ATF_PERM: libc::c_int = 0x04;

/// `struct rtentry` from `<linux/route.h>` (not exposed by glibc `libc` on x86-64).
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

/// Parsed network configuration applied to [`NET_DEVICE`].
struct Contract {
    host_ifname: Option<String>,
    addresses: Vec<(Ipv4Addr, u8)>,
    gateway: Option<Ipv4Addr>,
    mac: Option<[u8; 6]>,
    mtu: u32,
    arp: Vec<(Ipv4Addr, [u8; 6])>,
}

/// Configure loopback and the guest network device, then bring both up.
///
/// A start-time contract (`net.json`) takes precedence over `/proc/cmdline` and
/// fails container start on any missing device or refused ioctl.
pub fn configure() -> io::Result<()> {
    let socket = socket_with(
        AddressFamily::INET,
        SocketType::DGRAM,
        SocketFlags::CLOEXEC,
        None,
    )
    .map_err(|error| io::Error::other(format!("network socket: {error}")))?;
    let fd = socket.as_fd();
    set_up(fd, "lo")?;
    let contract = match control::net_contract()? {
        Some(bytes) => {
            let net: LinuxNet = serde_json::from_slice(&bytes).map_err(|error| {
                io::Error::new(
                    io::ErrorKind::InvalidData,
                    format!("parse {CONTROL_MOUNT}/{NET_FILE}: {error}"),
                )
            })?;
            Some(parse_contract(&net)?)
        }
        None => parse_command_line()?,
    };
    if let Some(contract) = contract {
        apply(fd, &contract)?;
    }
    Ok(())
}

fn apply(fd: BorrowedFd<'_>, contract: &Contract) -> io::Result<()> {
    if let Some(ifname) = &contract.host_ifname {
        wait_for_device(fd)?;
        std::fs::write(format!("/sys/class/net/{NET_DEVICE}/host_ifname"), ifname)?;
    }
    set_mtu(fd, contract.mtu)?;
    // Opening the device makes the driver adopt the host interface's MAC, so
    // check the contract's hardware address only after bringing it up.
    set_up(fd, NET_DEVICE)?;
    if let Some(mac) = contract.mac
        && hardware_address(fd)? != mac
    {
        return Err(invalid(format!(
            "{NET_DEVICE} hardware address differs from the OCI interface"
        )));
    }
    for (index, &(address, prefix)) in contract.addresses.iter().enumerate() {
        set_address(fd, &address_ifname(index)?, address, prefix)?;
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
            .map(|(ip, prefix)| format!("{ip}/{prefix}"))
            .collect::<Vec<_>>()
            .join(",");
        match contract.gateway {
            Some(gw) => eprintln!("[gflux-oci] {NET_DEVICE} {addresses} via {gw}"),
            None => eprintln!("[gflux-oci] {NET_DEVICE} {addresses}"),
        }
    }
    Ok(())
}

fn parse_command_line() -> io::Result<Option<Contract>> {
    let line = std::fs::read_to_string("/proc/cmdline")?;
    let (mut address, mut gateway) = (None, None);
    for word in line.split_ascii_whitespace() {
        if let Some(v) = word.strip_prefix("gflux_net.addr=") {
            address = Some(v);
        } else if let Some(v) = word.strip_prefix("gflux_net.gateway=") {
            gateway = Some(v);
        }
    }
    let Some(value) = address else {
        return Ok(None);
    };
    Ok(Some(Contract {
        host_ifname: None,
        addresses: vec![parse_address(value)?],
        gateway: gateway.map(parse_ipv4).transpose()?,
        mac: None,
        mtu: 0,
        arp: Vec::new(),
    }))
}

fn parse_contract(net: &LinuxNet) -> io::Result<Contract> {
    Ok(Contract {
        host_ifname: Some(net.ifname.clone()),
        addresses: net
            .addresses
            .iter()
            .map(|v| parse_address(v))
            .collect::<io::Result<_>>()?,
        gateway: net.gateway.as_deref().map(parse_ipv4).transpose()?,
        mac: net.mac.as_deref().map(parse_mac).transpose()?,
        mtu: net.mtu,
        arp: net
            .arp
            .iter()
            .map(|e| Ok((parse_ipv4(&e.ip)?, parse_mac(&e.mac)?)))
            .collect::<io::Result<_>>()?,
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
    let prefix = prefix
        .parse::<u8>()
        .map_err(|_| invalid(format!("invalid guest prefix {prefix}")))?;
    if prefix > 32 {
        return Err(invalid("guest prefix exceeds 32"));
    }
    Ok((parse_ipv4(address)?, prefix))
}

fn parse_mac(value: &str) -> io::Result<[u8; 6]> {
    let mut mac = [0u8; 6];
    let mut parts = value.split([':', '-']);
    for slot in &mut mac {
        let part = parts
            .next()
            .filter(|p| p.len() == 2)
            .ok_or_else(|| invalid(format!("invalid MAC address {value}")))?;
        *slot = u8::from_str_radix(part, 16)
            .map_err(|_| invalid(format!("invalid MAC address {value}")))?;
    }
    if parts.next().is_some() {
        return Err(invalid(format!("invalid MAC address {value}")));
    }
    Ok(mac)
}

fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message.into())
}

fn ioctl<T>(
    fd: BorrowedFd<'_>,
    request: libc::c_ulong,
    value: &mut T,
    operation: &str,
) -> io::Result<()> {
    // SAFETY: `fd` is an open INET DGRAM socket and `value` is a live kernel
    // UAPI request struct (`ifreq`, `rtentry`, or `arpreq`) matching `request`.
    syscall::check(
        unsafe { libc::ioctl(fd.as_raw_fd(), request as _, value as *mut T) } as libc::c_long,
        operation,
    )?;
    Ok(())
}

fn copy_ifname(dst: &mut [libc::c_char], name: &str) -> io::Result<()> {
    let bytes = name.as_bytes();
    if bytes.is_empty() || bytes.len() >= dst.len() {
        return Err(invalid(format!("invalid interface name {name:?}")));
    }
    for (slot, &byte) in dst.iter_mut().zip(bytes) {
        *slot = byte as libc::c_char;
    }
    Ok(())
}

fn empty_ifreq(name: &str) -> io::Result<libc::ifreq> {
    // SAFETY: `libc::ifreq` is a C POD struct for which all-zero is valid.
    let mut req: libc::ifreq = unsafe { std::mem::zeroed() };
    copy_ifname(&mut req.ifr_name, name)?;
    Ok(req)
}

fn address_ifname(index: usize) -> io::Result<String> {
    let name = if index == 0 {
        NET_DEVICE.to_owned()
    } else {
        format!("{NET_DEVICE}:{index}")
    };
    if name.len() >= libc::IFNAMSIZ {
        return Err(invalid(format!(
            "network contract has too many addresses for interface labels: {}",
            index + 1
        )));
    }
    Ok(name)
}

/// Wait until [`NET_DEVICE`] is registered in the calling network namespace.
fn wait_for_device(fd: BorrowedFd<'_>) -> io::Result<()> {
    let deadline = Instant::now() + DEVICE_WAIT;
    let mut req = empty_ifreq(NET_DEVICE)?;
    loop {
        // SAFETY: `fd` is an open INET socket and `&mut req` is a valid `ifreq`.
        if unsafe { libc::ioctl(fd.as_raw_fd(), libc::SIOCGIFFLAGS as _, &mut req) } == 0 {
            return Ok(());
        }
        let error = io::Error::last_os_error();
        if error.kind() == io::ErrorKind::Interrupted {
            continue;
        }
        if error.raw_os_error() != Some(libc::ENODEV) {
            return Err(io::Error::other(format!("probe {NET_DEVICE}: {error}")));
        }
        if Instant::now() >= deadline {
            return Err(io::Error::new(
                io::ErrorKind::NotFound,
                format!(
                    "{NET_DEVICE} did not appear; the guest network driver is missing or the workload is in a different network namespace"
                ),
            ));
        }
        std::thread::sleep(DEVICE_POLL);
    }
}

fn set_mtu(fd: BorrowedFd<'_>, mtu: u32) -> io::Result<()> {
    if mtu == 0 {
        return Ok(());
    }
    let mut req = empty_ifreq(NET_DEVICE)?;
    req.ifr_ifru.ifru_mtu = libc::c_int::try_from(mtu)
        .map_err(|_| invalid(format!("interface MTU {mtu} does not fit an ifreq")))?;
    ioctl(
        fd,
        libc::SIOCSIFMTU,
        &mut req,
        &format!("set {NET_DEVICE} MTU to {mtu}"),
    )
}

fn set_up(fd: BorrowedFd<'_>, name: &str) -> io::Result<()> {
    let mut req = empty_ifreq(name)?;
    ioctl(fd, libc::SIOCGIFFLAGS, &mut req, "read interface flags")?;
    // SAFETY: `SIOCGIFFLAGS` populated `ifru_flags`.
    req.ifr_ifru.ifru_flags = unsafe { req.ifr_ifru.ifru_flags } | libc::IFF_UP as libc::c_short;
    ioctl(fd, libc::SIOCSIFFLAGS, &mut req, "bring interface up")
}

fn hardware_address(fd: BorrowedFd<'_>) -> io::Result<[u8; 6]> {
    let mut req = empty_ifreq(NET_DEVICE)?;
    ioctl(
        fd,
        libc::SIOCGIFHWADDR,
        &mut req,
        &format!("read {NET_DEVICE} hardware address"),
    )?;
    // SAFETY: `SIOCGIFHWADDR` populated `ifru_hwaddr`.
    let addr = unsafe { req.ifr_ifru.ifru_hwaddr };
    if addr.sa_family != libc::ARPHRD_ETHER {
        return Err(io::Error::other(format!(
            "{NET_DEVICE} is not an Ethernet device (type {})",
            addr.sa_family
        )));
    }
    Ok(std::array::from_fn(|i| addr.sa_data[i] as u8))
}

fn set_address(fd: BorrowedFd<'_>, name: &str, address: Ipv4Addr, prefix: u8) -> io::Result<()> {
    let mut req = empty_ifreq(name)?;
    req.ifr_ifru.ifru_addr = inet_sockaddr(address);
    ioctl(
        fd,
        libc::SIOCSIFADDR,
        &mut req,
        &format!("set {name} address {address}/{prefix}"),
    )?;
    let mask = if prefix == 0 {
        0
    } else {
        u32::MAX << (32 - u32::from(prefix))
    };
    req.ifr_ifru.ifru_netmask = inet_sockaddr(Ipv4Addr::from(mask));
    ioctl(
        fd,
        libc::SIOCSIFNETMASK,
        &mut req,
        &format!("set {name} netmask /{prefix}"),
    )
}

fn set_default_route(fd: BorrowedFd<'_>, gateway: Ipv4Addr) -> io::Result<()> {
    let mut dev = [0 as libc::c_char; libc::IFNAMSIZ];
    copy_ifname(&mut dev, NET_DEVICE)?;
    // SAFETY: `RtEntry` is a C POD struct for which all-zero is valid.
    let mut route: RtEntry = unsafe { std::mem::zeroed() };
    route.dst = inet_sockaddr(Ipv4Addr::UNSPECIFIED);
    route.gateway = inet_sockaddr(gateway);
    route.genmask = route.dst;
    route.flags = libc::RTF_UP | libc::RTF_GATEWAY;
    route.dev = dev.as_mut_ptr();
    ioctl(
        fd,
        libc::SIOCADDRT,
        &mut route,
        &format!("add default route via {gateway} on {NET_DEVICE}"),
    )
}

fn set_arp(fd: BorrowedFd<'_>, ip: Ipv4Addr, mac: [u8; 6]) -> io::Result<()> {
    // SAFETY: `libc::arpreq` is a C POD struct for which all-zero is valid.
    let mut req: libc::arpreq = unsafe { std::mem::zeroed() };
    req.arp_pa = inet_sockaddr(ip);
    req.arp_ha = sockaddr(libc::ARPHRD_ETHER, 0, &mac);
    req.arp_flags = ATF_PERM | ATF_COM;
    copy_ifname(&mut req.arp_dev, NET_DEVICE)?;
    ioctl(
        fd,
        libc::SIOCSARP,
        &mut req,
        &format!(
            "add static neighbor {ip} at {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x} on {NET_DEVICE}",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]
        ),
    )
}

fn inet_sockaddr(address: Ipv4Addr) -> libc::sockaddr {
    sockaddr(libc::AF_INET as libc::sa_family_t, 2, &address.octets())
}

fn sockaddr(family: libc::sa_family_t, offset: usize, bytes: &[u8]) -> libc::sockaddr {
    let mut value = libc::sockaddr {
        sa_family: family,
        sa_data: [0; 14],
    };
    for (slot, &byte) in value.sa_data[offset..].iter_mut().zip(bytes) {
        *slot = byte as libc::c_char;
    }
    value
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
        assert_eq!(std::mem::size_of::<libc::ifreq>(), 40);
        assert_eq!(std::mem::size_of::<libc::arpreq>(), 68);
        assert_eq!(std::mem::size_of::<RtEntry>(), 120);
    }
}
