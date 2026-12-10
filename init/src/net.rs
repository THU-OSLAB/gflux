//! Static IPv4 configuration for the guest network device.
//!
//! A deployment that wants the guest reachable passes `gflux_net.addr=` and
//! `gflux_net.gateway=` on the guest command line (stage 1 has no DHCP). The
//! device lives in the initial network namespace, which `--network host`
//! shares with the workload, so it is configured before init unshares.

use crate::syscall;
use std::io;
use std::net::Ipv4Addr;
use std::os::fd::AsRawFd;

/// Device allocated by the guest `gflux%d` netdev driver.
const DEVICE: &std::ffi::CStr = c"gflux0";

// Linux UAPI ioctls from <linux/sockios.h>; libc does not expose them for
// every target.
const SIOCADDRT: libc::c_ulong = 0x890b;
const SIOCGIFFLAGS: libc::c_ulong = 0x8913;
const SIOCSIFFLAGS: libc::c_ulong = 0x8914;
const SIOCSIFADDR: libc::c_ulong = 0x8916;
const SIOCSIFNETMASK: libc::c_ulong = 0x891c;

// Linux UAPI route flags from <linux/route.h>.
const RTF_UP: libc::c_ushort = 0x1;
const RTF_GATEWAY: libc::c_ushort = 0x2;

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

struct Config {
    address: Ipv4Addr,
    prefix: u8,
    gateway: Option<Ipv4Addr>,
}

/// Assign the address from the guest command line and bring the device up.
/// The guest kernel creates the device before init starts; without a
/// `gflux_net.addr=` token this is a no-op.
pub fn configure() -> io::Result<()> {
    let Some(config) = command_line()? else {
        return Ok(());
    };
    let socket = syscall::fd(
        unsafe { libc::socket(libc::AF_INET, libc::SOCK_DGRAM | libc::SOCK_CLOEXEC, 0) },
        "network socket",
    )?;
    let fd = socket.as_raw_fd();
    set_up(fd)?;
    set_address(fd, config.address, config.prefix)?;
    let mut line = format!("[gflux-oci] gflux0 {}/{}", config.address, config.prefix);
    if let Some(gateway) = config.gateway {
        set_default_route(fd, gateway)?;
        line.push_str(&format!(" via {gateway}"));
    }
    eprintln!("{line}");
    Ok(())
}

fn command_line() -> io::Result<Option<Config>> {
    let line = std::fs::read_to_string("/proc/cmdline")?;
    let mut address = None;
    let mut gateway = None;
    for word in line.split_ascii_whitespace() {
        if let Some(value) = word.strip_prefix("gflux_net.addr=") {
            address = Some(parse_address(value)?);
        } else if let Some(value) = word.strip_prefix("gflux_net.gateway=") {
            gateway = Some(value.parse::<Ipv4Addr>().map_err(|_| {
                io::Error::new(
                    io::ErrorKind::InvalidInput,
                    format!("invalid guest gateway {value}"),
                )
            })?);
        }
    }
    Ok(address.map(|(address, prefix)| Config {
        address,
        prefix,
        gateway,
    }))
}

fn parse_address(value: &str) -> io::Result<(Ipv4Addr, u8)> {
    let (address, prefix) = value.split_once('/').ok_or_else(|| {
        io::Error::new(
            io::ErrorKind::InvalidInput,
            format!("guest address needs ADDRESS/PREFIX: {value}"),
        )
    })?;
    let address = address.parse::<Ipv4Addr>().map_err(|_| {
        io::Error::new(
            io::ErrorKind::InvalidInput,
            format!("invalid guest address {address}"),
        )
    })?;
    let prefix = prefix.parse::<u8>().map_err(|_| {
        io::Error::new(
            io::ErrorKind::InvalidInput,
            format!("invalid guest prefix {prefix}"),
        )
    })?;
    if prefix > 32 {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "guest prefix exceeds 32",
        ));
    }
    Ok((address, prefix))
}

fn ioctl(
    fd: libc::c_int,
    request: libc::c_ulong,
    argument: *mut libc::c_void,
    operation: &str,
) -> io::Result<()> {
    // SAFETY: the caller passes a live ifreq or rtentry for this call.
    syscall::check(
        unsafe { libc::ioctl(fd, request, argument) } as libc::c_long,
        operation,
    )?;
    Ok(())
}

fn ifreq(data: IfReqData) -> IfReq {
    let mut name = [0; libc::IFNAMSIZ];
    for (slot, byte) in name.iter_mut().zip(DEVICE.to_bytes()) {
        *slot = *byte as libc::c_char;
    }
    IfReq { name, data }
}

fn set_up(fd: libc::c_int) -> io::Result<()> {
    let mut request = ifreq(IfReqData { raw: [0; 24] });
    ioctl(
        fd,
        SIOCGIFFLAGS,
        &mut request as *mut IfReq as *mut libc::c_void,
        "SIOCGIFFLAGS",
    )?;
    // SAFETY: SIOCGIFFLAGS stored the interface flags in the union.
    let flags = unsafe { request.data.flags } | libc::IFF_UP as libc::c_short;
    let mut request = ifreq(IfReqData { flags });
    ioctl(
        fd,
        SIOCSIFFLAGS,
        &mut request as *mut IfReq as *mut libc::c_void,
        "SIOCSIFFLAGS",
    )
}

fn set_address(fd: libc::c_int, address: Ipv4Addr, prefix: u8) -> io::Result<()> {
    let mut request = ifreq(IfReqData {
        address: inet_address(address),
    });
    ioctl(
        fd,
        SIOCSIFADDR,
        &mut request as *mut IfReq as *mut libc::c_void,
        "SIOCSIFADDR",
    )?;
    let mut request = ifreq(IfReqData {
        address: inet_address(netmask(prefix)),
    });
    ioctl(
        fd,
        SIOCSIFNETMASK,
        &mut request as *mut IfReq as *mut libc::c_void,
        "SIOCSIFNETMASK",
    )
}

fn set_default_route(fd: libc::c_int, gateway: Ipv4Addr) -> io::Result<()> {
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
        "SIOCADDRT",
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
    // SAFETY: sockaddr_in has the UNIX socket address size, and this route
    // only uses AF_INET addresses, whose layout starts at sockaddr.
    unsafe { std::mem::transmute(inet_address(address)) }
}

fn netmask(prefix: u8) -> Ipv4Addr {
    let mask = if prefix == 0 {
        0
    } else {
        u32::MAX << (32 - u32::from(prefix))
    };
    Ipv4Addr::from(mask)
}
