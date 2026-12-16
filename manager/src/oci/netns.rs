//! The container's network namespace.
//!
//! Docker and containerd leave the OCI network namespace entry without a
//! path: the runtime creates the namespace, and the caller adopts it through
//! `/proc/<pid>/ns/net` to build the veth, addresses and routes before OCI
//! start. The manager therefore only creates or joins the namespace at create
//! time; at start it copies the IPv4 configuration into the guest control
//! directory and removes the addresses, as gVisor does, so the guest stack is
//! the only owner.

use super::invalid;
use gflux_abi::boot::{LinuxNet, NetArp};
use platform::process::ProcessIdentity;
use serde::{Deserialize, Serialize};
use std::fmt::Write as _;
use std::fs;
use std::io::{self, Write};
use std::net::Ipv4Addr;
use std::os::fd::{AsFd, AsRawFd, OwnedFd};
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

use rustix::io::Errno;
use rustix::net::netlink::SocketAddrNetlink;
use rustix::net::{
    AddressFamily, RecvFlags, SendFlags, SocketFlags, SocketType, bind, recv, send, socket_with,
};
use rustix::thread::{LinkNameSpaceType, UnshareFlags, move_into_link_name_space, unshare_unsafe};

/// `_IO(0xb7, 0x3)`: the namespace type of an nsfs descriptor.
const NS_GET_NSTYPE: libc::c_ulong = 0xb703;

/// Private record of the namespace selected by the supervisor.
pub(crate) const SANDBOX_NETNS: &str = "sandbox-netns";

/// Time the start command waits for the caller to finish configuring the
/// interface, and the poll interval while it waits.
const COLLECT_TIMEOUT: Duration = Duration::from_secs(10);
const COLLECT_POLL: Duration = Duration::from_millis(10);

const NLMSG_NOOP: u16 = 1;
const NLMSG_ERROR: u16 = 2;
const NLMSG_DONE: u16 = 3;
const NLMSG_OVERRUN: u16 = 4;
const NLM_F_REQUEST: u16 = 1;
const NLM_F_ACK: u16 = 4;
const NLM_F_EXCL: u16 = 0x200;
const NLM_F_CREATE: u16 = 0x400;
const NLM_F_DUMP: u16 = 0x300;

const RTM_NEWLINK: u16 = 16;
const RTM_GETLINK: u16 = 18;
const RTM_NEWADDR: u16 = 20;
const RTM_DELADDR: u16 = 21;
const RTM_GETADDR: u16 = 22;
const RTM_NEWROUTE: u16 = 24;
const RTM_GETROUTE: u16 = 26;
const RTM_NEWNEIGH: u16 = 28;
const RTM_GETNEIGH: u16 = 30;

const IFLA_ADDRESS: u16 = 1;
const IFLA_IFNAME: u16 = 3;
const IFLA_MTU: u16 = 4;
const IFA_ADDRESS: u16 = 1;
const IFA_LOCAL: u16 = 2;
const IFA_FLAGS: u16 = 8;
const RTA_OIF: u16 = 4;
const RTA_GATEWAY: u16 = 5;
const NDA_DST: u16 = 1;
const NDA_LLADDR: u16 = 2;

const AF_INET: u8 = 2;
const ARPHRD_ETHER: u16 = 1;
const ARPHRD_LOOPBACK: u16 = 772;
const IFF_UP: u32 = 1;
const IFF_LOOPBACK: u32 = 8;
const RT_TABLE_MAIN: u8 = 254;
const RTN_UNICAST: u8 = 1;
const NUD_PERMANENT: u16 = 0x80;
const NLMSG_HDRLEN: usize = 16;
const NLA_TYPE_MASK: u16 = 0x3fff;

/// How the OCI document realizes the container network namespace.
#[derive(Serialize, Deserialize)]
pub(crate) enum Plan {
    /// The document has a network namespace entry without a path: the
    /// runtime creates the namespace.
    Create,
    /// The document names an existing namespace, such as a CRI pod
    /// namespace.
    Join(PathBuf),
}

impl Plan {
    /// Enter the namespace in the supervisor, which then spawns the host
    /// process. Both stay in it for their whole lifetime, so the pid in the
    /// pid file belongs to the container's network namespace. Returns true
    /// for a private namespace whose addresses may be transferred at start.
    pub(crate) fn enter(&self) -> io::Result<bool> {
        match self {
            Self::Create => {
                if let Err(error) = unsafe { unshare_unsafe(UnshareFlags::NEWNET) } {
                    let error = io::Error::from(error);
                    return Err(io::Error::new(
                        error.kind(),
                        format!("create sandbox network namespace: {error}"),
                    ));
                }
                Ok(true)
            }
            Self::Join(path) => {
                let handle = open_namespace(path)?;
                if same_namespace(&handle, Path::new("/proc/thread-self/ns/net"))? {
                    return Ok(false);
                }
                if let Err(error) =
                    move_into_link_name_space(handle.as_fd(), Some(LinkNameSpaceType::Network))
                {
                    let error = io::Error::from(error);
                    return Err(io::Error::new(
                        error.kind(),
                        format!("join network namespace {}: {error}", path.display()),
                    ));
                }
                Ok(!Path::new("/proc/sys/net/core/dev_weight").try_exists()?)
            }
        }
    }
}

const ROLLBACK: &str = "network-rollback.json";

/// Write the complete undo record before the first deletion. The kernel
/// may remove additional addresses, routes and neighbours in one operation.
#[derive(Serialize, Deserialize)]
struct Rollback {
    namespace: (u64, u64),
    config: Option<LinuxNet>,
    addresses: Vec<LinkAddress>,
    entries: Vec<(u16, Vec<u8>)>,
}

/// A socket pinned to the namespace, including across supervisor exit.
pub(crate) struct StartNet {
    /// rtnetlink socket bound to the sandbox namespace; later requests reach
    /// that namespace while the calling thread is back in its own.
    socket: OwnedFd,
    handle: fs::File,
    rollback: Rollback,
}

impl StartNet {
    fn namespace(owner: &ProcessIdentity) -> io::Result<fs::File> {
        let path = PathBuf::from(format!("/proc/{}/ns/net", owner.pid));
        let handle = open_namespace(&path)?;
        // Verify the process generation after pinning its namespace.
        if !owner.alive()? {
            return Err(invalid("sandbox supervisor exited before start"));
        }
        // A container that did not get its own namespace is host networking:
        // copying the runtime namespace would move the host addresses.
        if same_namespace(&handle, Path::new("/proc/self/ns/net"))? {
            return Err(invalid(
                "container network namespace is the runtime's namespace",
            ));
        }
        Ok(handle)
    }

    pub(crate) fn open(owner: &ProcessIdentity) -> io::Result<Self> {
        let handle = Self::namespace(owner)?;
        let meta = handle.metadata()?;
        let (socket, config, addresses) = with_namespace(&handle, collect)?;
        Ok(Self {
            socket,
            handle,
            rollback: Rollback {
                namespace: (meta.dev(), meta.ino()),
                config,
                addresses,
                entries: Vec::new(),
            },
        })
    }

    pub(crate) fn namespace_fd(&self) -> std::os::fd::BorrowedFd<'_> {
        self.handle.as_fd()
    }

    /// Reopen a fresh socket in the pinned namespace, never consuming
    /// replies to a previous command. Without a pin, use a live supervisor
    /// or the caller's original join path and verify namespace identity.
    pub(crate) fn pending(
        dir: &Path,
        owner: &ProcessIdentity,
        pinned: Option<fs::File>,
    ) -> io::Result<Option<Self>> {
        let path = dir.join(ROLLBACK);
        if !path.try_exists()? || dir.join("control/started").try_exists()? {
            return Ok(None);
        }
        let rollback: Rollback = serde_json::from_reader(fs::File::open(path)?)?;
        let handle = if let Some(handle) = pinned {
            handle
        } else if owner.alive()? {
            Self::namespace(owner)?
        } else {
            let plan: Plan = serde_json::from_reader(fs::File::open(dir.join(SANDBOX_NETNS))?)?;
            match plan {
                Plan::Create => return Ok(None),
                Plan::Join(path) => open_namespace(&path)?,
            }
        };
        let meta = handle.metadata()?;
        if (meta.dev(), meta.ino()) != rollback.namespace {
            return Err(invalid("network namespace changed during start recovery"));
        }
        let socket = with_namespace(&handle, netlink_socket)?;
        Ok(Some(Self {
            socket,
            handle,
            rollback,
        }))
    }

    /// Publish the collected section to the guest control directory. A
    /// namespace with no usable interface (Docker `none`) publishes nothing,
    /// which keeps init on its zero-impact path.
    pub(crate) fn publish(&self, control: &Path) -> io::Result<()> {
        let path = control.join("net.json");
        let Some(config) = &self.rollback.config else {
            return match fs::remove_file(&path) {
                Ok(()) => Ok(()),
                Err(error) if error.kind() == io::ErrorKind::NotFound => Ok(()),
                Err(error) => Err(error),
            };
        };
        let bytes = serde_json::to_vec(config).map_err(io::Error::other)?;
        let temporary = control.join("net.json.tmp");
        let mut file = fs::OpenOptions::new()
            .write(true)
            .create(true)
            .truncate(true)
            .mode(0o400)
            .custom_flags(libc::O_NOFOLLOW)
            .open(&temporary)?;
        file.write_all(&bytes)?;
        file.sync_all()?;
        drop(file);
        fs::rename(&temporary, &path)
    }

    /// Remove the copied addresses from the host interface. On failure the
    /// addresses removed so far are put back and the container must not
    /// start.
    pub(crate) fn remove_addresses(&mut self, dir: &Path) -> io::Result<()> {
        let Some(first) = self.rollback.addresses.first() else {
            return Ok(());
        };
        // Linux flushes routes and ARP entries when the last IPv4 address
        // leaves a link. Connected routes return with their addresses.
        let mut filter = [0u8; 12];
        filter[0] = AF_INET;
        for dump in [RTM_GETROUTE, RTM_GETNEIGH] {
            request(&self.socket, dump, NLM_F_DUMP, &filter, |kind, body| {
                let save = match kind {
                    RTM_NEWROUTE => parse_route(body)?.is_some_and(|route| {
                        route.output == Some(first.index) && body[5] != libc::RTPROT_KERNEL
                    }),
                    RTM_NEWNEIGH => parse_neighbor(body)?.is_some_and(|neighbor| {
                        neighbor.index == first.index && neighbor.state == NUD_PERMANENT
                    }),
                    _ => false,
                };
                if save {
                    self.rollback.entries.push((kind, body.to_vec()));
                }
                Ok(())
            })?;
        }
        // Deleting a primary address can implicitly remove its secondaries.
        // Remove secondaries first and restore primaries first on rollback.
        self.rollback
            .addresses
            .sort_by_key(|addr| addr.flags & libc::IFA_F_SECONDARY);
        let tmp = dir.join("network-rollback.tmp");
        fs::write(&tmp, serde_json::to_vec(&self.rollback)?)?;
        fs::rename(tmp, dir.join(ROLLBACK))?;
        for address in self.rollback.addresses.iter().rev() {
            delete_address(&self.socket, address).map_err(|error| {
                io::Error::other(format!("remove {}: {error}", address_text(address)))
            })?;
        }
        Ok(())
    }

    /// Exclusive adds tolerate a partial removal or an interrupted restore.
    /// A published started marker commits the transfer to the workload.
    pub(crate) fn restore_addresses(&self, dir: &Path) -> io::Result<()> {
        let path = dir.join(ROLLBACK);
        if !path.try_exists()? || dir.join("control/started").try_exists()? {
            return Ok(());
        }
        let undo = &self.rollback;
        let config = undo
            .config
            .as_ref()
            .ok_or_else(|| invalid("missing network configuration"))?;
        if !dump_links(&self.socket)?.iter().any(|link| {
            link.name == config.ifname
                && config.mac.as_deref() == Some(&mac_text(&link.mac))
                && undo
                    .addresses
                    .first()
                    .is_some_and(|a| a.index == link.index)
        }) {
            return Err(invalid("network interface changed during start recovery"));
        }
        add_all(&self.socket, &undo.addresses)?;
        for (kind, body) in &undo.entries {
            match request(
                &self.socket,
                *kind,
                NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL,
                body,
                |_, _| Ok(()),
            ) {
                Err(error) if error.raw_os_error() == Some(libc::EEXIST) => {}
                result => result?,
            }
        }
        fs::remove_file(path)
    }
}

/// Open a namespace file and check that it is a network namespace.
fn open_namespace(path: &Path) -> io::Result<fs::File> {
    let file = fs::OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_CLOEXEC)
        .open(path)
        .map_err(|error| {
            invalid(format!(
                "open network namespace {}: {error}",
                path.display()
            ))
        })?;
    let kind = unsafe { libc::ioctl(file.as_raw_fd(), NS_GET_NSTYPE) };
    if kind < 0 {
        return Err(invalid(format!(
            "{} is not a namespace file: {}",
            path.display(),
            io::Error::last_os_error()
        )));
    }
    if kind != libc::CLONE_NEWNET {
        return Err(invalid(format!(
            "{} is not a network namespace",
            path.display()
        )));
    }
    Ok(file)
}

fn same_namespace(handle: &fs::File, path: &Path) -> io::Result<bool> {
    let opened = handle.metadata()?;
    let other = fs::metadata(path)?;
    Ok((opened.dev(), opened.ino()) == (other.dev(), other.ino()))
}

/// Run `operation` with the calling thread in `target`, then restore the
/// thread's original namespace even when the operation fails. The rtnetlink
/// socket created inside `operation` stays bound to `target`.
fn with_namespace<T>(
    target: &fs::File,
    operation: impl FnOnce() -> io::Result<T>,
) -> io::Result<T> {
    let current = fs::OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_CLOEXEC)
        .open("/proc/thread-self/ns/net")?;
    move_into_link_name_space(target.as_fd(), Some(LinkNameSpaceType::Network))?;
    match (
        operation(),
        move_into_link_name_space(current.as_fd(), Some(LinkNameSpaceType::Network)),
    ) {
        (Ok(value), Ok(())) => Ok(value),
        (Ok(_), Err(error)) => Err(error.into()),
        (Err(error), _) => Err(error),
    }
}

struct Link {
    index: u32,
    name: String,
    mac: Vec<u8>,
    mtu: u32,
    kind: u16,
    up: bool,
    loopback: bool,
}

#[derive(Clone, Serialize, Deserialize)]
struct LinkAddress {
    index: u32,
    prefix: u8,
    flags: u32,
    local: Vec<u8>,
    // Replay the kernel's full record, including label, peer and lifetimes.
    message: Vec<u8>,
}

impl LinkAddress {
    fn is_unspecified(&self) -> bool {
        self.local.iter().all(|byte| *byte == 0)
    }
}

struct Route {
    destination_length: u8,
    table: u8,
    kind: u8,
    output: Option<u32>,
    gateway: Option<Vec<u8>>,
}

impl Route {
    fn is_default(&self) -> bool {
        self.destination_length == 0 && self.table == RT_TABLE_MAIN && self.kind == RTN_UNICAST
    }
}

struct Neighbor {
    index: u32,
    state: u16,
    address: Vec<u8>,
    mac: Option<Vec<u8>>,
}

enum Selection {
    Ready(LinuxNet, Vec<LinkAddress>),
    /// The namespace has a transport interface but it is not configured yet.
    Pending,
    /// The namespace has no transport interface (Docker `none`).
    Empty,
}

fn collect() -> io::Result<(OwnedFd, Option<LinuxNet>, Vec<LinkAddress>)> {
    // `dev_weight` is registered only in the initial network namespace.
    // Copying the runtime's own addresses would remove them from the host.
    match fs::metadata("/proc/sys/net/core/dev_weight") {
        Ok(_) => return Err(invalid("refusing to copy the root network namespace")),
        Err(error) if error.kind() == io::ErrorKind::NotFound => {}
        Err(error) => return Err(error),
    }
    let socket = netlink_socket()?;
    let (config, addresses) = collect_retrying(&socket)?;
    Ok((socket, config, addresses))
}

/// Collect until the interface carries its IPv4 configuration. The caller
/// configures the namespace before OCI start, but a veth may still be waiting
/// for its address when start arrives.
fn collect_retrying(socket: &OwnedFd) -> io::Result<(Option<LinuxNet>, Vec<LinkAddress>)> {
    let deadline = Instant::now() + COLLECT_TIMEOUT;
    loop {
        match collect_once(socket)? {
            Selection::Ready(config, addresses) => return Ok((Some(config), addresses)),
            Selection::Empty => return Ok((None, Vec::new())),
            Selection::Pending if Instant::now() >= deadline => {
                return Err(io::Error::new(
                    io::ErrorKind::TimedOut,
                    "container network interface has no IPv4 address",
                ));
            }
            Selection::Pending => std::thread::sleep(COLLECT_POLL),
        }
    }
}

fn collect_once(socket: &OwnedFd) -> io::Result<Selection> {
    let links = dump_links(socket)?;
    if !links.iter().any(transport) {
        return Ok(Selection::Empty);
    }
    let addresses = dump_addresses(socket)?;
    let has_v4 = |index: u32| {
        addresses
            .iter()
            .any(|address| address.index == index && !address.is_unspecified())
    };
    let candidates: Vec<&Link> = links
        .iter()
        .filter(|link| transport(link) && link.up && has_v4(link.index))
        .collect();
    if candidates.is_empty() {
        return Ok(Selection::Pending);
    }
    let routes = dump_routes(socket)?;
    let neighbors = dump_neighbors(socket)?;
    select(&candidates, &addresses, &routes, &neighbors)
}

/// An Ethernet link that can carry gflux0 frames.
fn transport(link: &Link) -> bool {
    !link.loopback && link.kind == ARPHRD_ETHER && link.mac.len() == 6
}

/// Choose the one transport interface gflux0 can carry. A namespace with no
/// non-loopback interface (Docker `none`) has no net section; several
/// configured interfaces must be disambiguated by the default route.
fn select(
    candidates: &[&Link],
    addresses: &[LinkAddress],
    routes: &[Route],
    neighbors: &[Neighbor],
) -> io::Result<Selection> {
    let defaults: Vec<&Route> = routes.iter().filter(|route| route.is_default()).collect();
    if defaults.len() > 1 {
        return Err(invalid(
            "OCI network namespace has more than one IPv4 default route",
        ));
    }
    let selected: &Link = if candidates.len() == 1 {
        candidates[0]
    } else {
        let route = defaults.first().ok_or_else(|| {
            invalid("OCI network namespace has more than one configured interface")
        })?;
        let mut matching = candidates
            .iter()
            .filter(|link| route.output == Some(link.index))
            .copied();
        let selected = matching.next().ok_or_else(|| {
            invalid("OCI network namespace has more than one configured interface")
        })?;
        if matching.next().is_some() {
            return Err(invalid(
                "OCI network namespace has more than one configured interface",
            ));
        }
        selected
    };
    if let Some(route) = defaults.first()
        && route.output != Some(selected.index)
    {
        return Err(invalid(format!(
            "IPv4 default route is not on the copied interface {}",
            selected.name
        )));
    }
    let gateway = match defaults.first().and_then(|route| route.gateway.as_deref()) {
        Some(bytes) => Some(ipv4(bytes)?.to_string()),
        None => None,
    };
    let selected_addresses: Vec<LinkAddress> = addresses
        .iter()
        .filter(|address| address.index == selected.index && !address.is_unspecified())
        .cloned()
        .collect();
    let mut cidrs = Vec::with_capacity(selected_addresses.len());
    for address in &selected_addresses {
        cidrs.push(format!("{}/{}", ipv4(&address.local)?, address.prefix));
    }
    let mut arp = Vec::new();
    for neighbor in neighbors {
        if neighbor.index != selected.index
            || neighbor.state != NUD_PERMANENT
            || neighbor.address.len() != 4
        {
            continue;
        }
        let Some(mac) = &neighbor.mac else {
            continue;
        };
        if mac.len() != 6 {
            continue;
        }
        arp.push(NetArp {
            ip: ipv4(&neighbor.address)?.to_string(),
            mac: mac_text(mac),
        });
    }
    Ok(Selection::Ready(
        LinuxNet {
            ifname: selected.name.clone(),
            mac: Some(mac_text(&selected.mac)),
            mtu: selected.mtu,
            addresses: cidrs,
            gateway,
            arp,
        },
        selected_addresses,
    ))
}

fn netlink_socket() -> io::Result<OwnedFd> {
    let socket = socket_with(
        AddressFamily::NETLINK,
        SocketType::RAW,
        SocketFlags::CLOEXEC,
        None,
    )?;
    bind(&socket, &SocketAddrNetlink::new(0, 0))?;
    Ok(socket)
}

/// Send one rtnetlink request and dispatch every reply message until the
/// kernel reports completion.
fn request(
    socket: &OwnedFd,
    kind: u16,
    flags: u16,
    payload: &[u8],
    mut receive: impl FnMut(u16, &[u8]) -> io::Result<()>,
) -> io::Result<()> {
    // The sequence only has to separate replies inside this process; the
    // socket is private to one request at a time.
    static SEQUENCE: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(1);
    let sequence = SEQUENCE.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
    let mut message = Vec::with_capacity(NLMSG_HDRLEN + payload.len());
    message.extend_from_slice(&((NLMSG_HDRLEN + payload.len()) as u32).to_ne_bytes());
    message.extend_from_slice(&kind.to_ne_bytes());
    message.extend_from_slice(&(flags | NLM_F_REQUEST).to_ne_bytes());
    message.extend_from_slice(&sequence.to_ne_bytes());
    message.extend_from_slice(&0u32.to_ne_bytes());
    message.extend_from_slice(payload);
    loop {
        match send(socket, &message, SendFlags::empty()) {
            Ok(sent) if sent == message.len() => break,
            Ok(_) => return Err(io::Error::other("short netlink request")),
            Err(Errno::INTR) => continue,
            Err(error) => return Err(error.into()),
        }
    }
    let mut buffer = vec![0u8; 128 << 10];
    loop {
        let received = loop {
            match recv(socket, &mut buffer[..], RecvFlags::empty()) {
                Ok((_, received)) => break received,
                Err(Errno::INTR) => continue,
                Err(error) => return Err(error.into()),
            }
        };
        if received == 0 {
            return Err(io::Error::other("netlink socket closed"));
        }
        let mut offset = 0;
        while offset + NLMSG_HDRLEN <= received {
            let length = u32_at(&buffer, offset)? as usize;
            if length < NLMSG_HDRLEN || offset + length > received {
                return Err(io::Error::other("truncated netlink message"));
            }
            let message_kind = u16_at(&buffer, offset + 4)?;
            let message_sequence = u32_at(&buffer, offset + 8)?;
            if message_sequence != sequence {
                return Err(io::Error::other("unexpected netlink sequence"));
            }
            if u16_at(&buffer, offset + 6)? & libc::NLM_F_DUMP_INTR as u16 != 0 {
                return Err(io::Error::other("interrupted network namespace dump"));
            }
            let body = &buffer[offset + NLMSG_HDRLEN..offset + length];
            match message_kind {
                NLMSG_DONE => {
                    // Dumps report a failed dump in the payload, not in a
                    // separate error message.
                    if body.len() >= 4 {
                        let code = i32::from_ne_bytes(
                            body[..4]
                                .try_into()
                                .map_err(|_| io::Error::other("short netlink done"))?,
                        );
                        if code != 0 {
                            return Err(io::Error::from_raw_os_error(-code));
                        }
                    }
                    return Ok(());
                }
                NLMSG_ERROR => {
                    if body.len() < 4 {
                        return Err(io::Error::other("short netlink error"));
                    }
                    let code = i32::from_ne_bytes(
                        body[..4]
                            .try_into()
                            .map_err(|_| io::Error::other("short netlink error"))?,
                    );
                    return if code == 0 {
                        Ok(())
                    } else {
                        Err(io::Error::from_raw_os_error(-code))
                    };
                }
                NLMSG_NOOP => {}
                NLMSG_OVERRUN => return Err(io::Error::other("netlink overrun")),
                _ => receive(message_kind, body)?,
            }
            offset += align(length);
        }
    }
}

fn dump_links(socket: &OwnedFd) -> io::Result<Vec<Link>> {
    let mut links = Vec::new();
    request(socket, RTM_GETLINK, NLM_F_DUMP, &[0u8; 16], |kind, body| {
        if kind == RTM_NEWLINK {
            links.push(parse_link(body)?);
        }
        Ok(())
    })?;
    Ok(links)
}

fn dump_addresses(socket: &OwnedFd) -> io::Result<Vec<LinkAddress>> {
    let mut addresses = Vec::new();
    request(socket, RTM_GETADDR, NLM_F_DUMP, &[0u8; 8], |kind, body| {
        if kind == RTM_NEWADDR
            && let Some(address) = parse_address(body)?
        {
            addresses.push(address);
        }
        Ok(())
    })?;
    Ok(addresses)
}

fn dump_routes(socket: &OwnedFd) -> io::Result<Vec<Route>> {
    let mut routes = Vec::new();
    request(
        socket,
        RTM_GETROUTE,
        NLM_F_DUMP,
        &[0u8; 12],
        |kind, body| {
            if kind == RTM_NEWROUTE
                && let Some(route) = parse_route(body)?
            {
                routes.push(route);
            }
            Ok(())
        },
    )?;
    Ok(routes)
}

fn dump_neighbors(socket: &OwnedFd) -> io::Result<Vec<Neighbor>> {
    let mut neighbors = Vec::new();
    request(
        socket,
        RTM_GETNEIGH,
        NLM_F_DUMP,
        &[0u8; 12],
        |kind, body| {
            if kind == RTM_NEWNEIGH
                && let Some(neighbor) = parse_neighbor(body)?
            {
                neighbors.push(neighbor);
            }
            Ok(())
        },
    )?;
    Ok(neighbors)
}

fn parse_link(message: &[u8]) -> io::Result<Link> {
    if message.len() < 16 {
        return Err(io::Error::other("short netlink link message"));
    }
    let kind = u16_at(message, 2)?;
    let index = u32_at(message, 4)?;
    let flags = u32_at(message, 8)?;
    let mut name = None;
    let mut mac = Vec::new();
    let mut mtu = 0;
    attributes(&message[16..], |kind, value| {
        match kind {
            IFLA_ADDRESS => mac = value.to_vec(),
            IFLA_IFNAME => name = Some(text(value)?),
            IFLA_MTU if value.len() == 4 => mtu = u32_at(value, 0)?,
            _ => {}
        }
        Ok(())
    })?;
    Ok(Link {
        index,
        name: name.ok_or_else(|| io::Error::other("link without a name"))?,
        mac,
        mtu,
        kind,
        up: flags & IFF_UP != 0,
        loopback: flags & IFF_LOOPBACK != 0 || kind == ARPHRD_LOOPBACK,
    })
}

fn parse_address(message: &[u8]) -> io::Result<Option<LinkAddress>> {
    if message.len() < 8 {
        return Err(io::Error::other("short netlink address message"));
    }
    if message[0] != AF_INET {
        return Ok(None);
    }
    let prefix = message[1];
    let mut flags = u32::from(message[2]);
    let index = u32_at(message, 4)?;
    let mut local = None;
    let mut peer = None;
    attributes(&message[8..], |kind, value| {
        match kind {
            IFA_ADDRESS => peer = Some(value.to_vec()),
            IFA_LOCAL => local = Some(value.to_vec()),
            IFA_FLAGS if value.len() == 4 => flags = u32_at(value, 0)?,
            _ => {}
        }
        Ok(())
    })?;
    let Some(local) = local.or(peer) else {
        return Err(io::Error::other("address message without an address"));
    };
    if local.len() != 4 {
        return Err(io::Error::other("address is not an IPv4 address"));
    }
    Ok(Some(LinkAddress {
        index,
        prefix,
        flags,
        local,
        message: message.to_vec(),
    }))
}

fn parse_route(message: &[u8]) -> io::Result<Option<Route>> {
    if message.len() < 12 {
        return Err(io::Error::other("short netlink route message"));
    }
    if message[0] != AF_INET {
        return Ok(None);
    }
    let mut route = Route {
        destination_length: message[1],
        table: message[4],
        kind: message[7],
        output: None,
        gateway: None,
    };
    attributes(&message[12..], |kind, value| {
        match kind {
            RTA_OIF if value.len() == 4 => route.output = Some(u32_at(value, 0)?),
            RTA_GATEWAY => route.gateway = Some(value.to_vec()),
            _ => {}
        }
        Ok(())
    })?;
    Ok(Some(route))
}

fn parse_neighbor(message: &[u8]) -> io::Result<Option<Neighbor>> {
    if message.len() < 12 {
        return Err(io::Error::other("short netlink neighbor message"));
    }
    if message[0] != AF_INET {
        return Ok(None);
    }
    let mut neighbor = Neighbor {
        index: u32_at(message, 4)?,
        state: u16_at(message, 8)?,
        address: Vec::new(),
        mac: None,
    };
    attributes(&message[12..], |kind, value| {
        match kind {
            NDA_DST => neighbor.address = value.to_vec(),
            NDA_LLADDR => neighbor.mac = Some(value.to_vec()),
            _ => {}
        }
        Ok(())
    })?;
    Ok(Some(neighbor))
}

fn attributes(
    mut data: &[u8],
    mut receive: impl FnMut(u16, &[u8]) -> io::Result<()>,
) -> io::Result<()> {
    while data.len() >= 4 {
        let length = u16_at(data, 0)? as usize;
        if length < 4 || length > data.len() {
            return Err(io::Error::other("malformed netlink attribute"));
        }
        let kind = u16_at(data, 2)? & NLA_TYPE_MASK;
        receive(kind, &data[4..length])?;
        let step = align(length);
        if step > data.len() {
            break;
        }
        data = &data[step..];
    }
    Ok(())
}

fn delete_address(socket: &OwnedFd, address: &LinkAddress) -> io::Result<()> {
    request(socket, RTM_DELADDR, NLM_F_ACK, &address.message, |_, _| {
        Ok(())
    })
}

fn add_address(socket: &OwnedFd, address: &LinkAddress) -> io::Result<()> {
    match request(
        socket,
        RTM_NEWADDR,
        NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL,
        &address.message,
        |_, _| Ok(()),
    ) {
        Err(error) if error.raw_os_error() == Some(libc::EEXIST) => Ok(()),
        result => result,
    }
}

fn add_all(socket: &OwnedFd, addresses: &[LinkAddress]) -> io::Result<()> {
    let mut first = None;
    for address in addresses {
        if let Err(error) = add_address(socket, address)
            && first.is_none()
        {
            first = Some(io::Error::new(
                error.kind(),
                format!("re-add {}: {error}", address_text(address)),
            ));
        }
    }
    match first {
        Some(error) => Err(error),
        None => Ok(()),
    }
}

#[cfg(test)]
fn address_present(socket: &OwnedFd, address: &LinkAddress) -> io::Result<bool> {
    Ok(dump_addresses(socket)?.iter().any(|other| {
        other.index == address.index
            && other.prefix == address.prefix
            && other.local == address.local
    }))
}

#[cfg(test)]
fn push_attribute(message: &mut Vec<u8>, kind: u16, value: &[u8]) {
    let length = 4 + value.len();
    message.extend_from_slice(&(length as u16).to_ne_bytes());
    message.extend_from_slice(&kind.to_ne_bytes());
    message.extend_from_slice(value);
    let padding = (4 - length % 4) % 4;
    message.resize(message.len() + padding, 0);
}

fn address_text(address: &LinkAddress) -> String {
    match ipv4(&address.local) {
        Ok(ip) => format!("{ip}/{}", address.prefix),
        Err(_) => "address".into(),
    }
}

fn ipv4(bytes: &[u8]) -> io::Result<Ipv4Addr> {
    let octets: [u8; 4] = bytes
        .try_into()
        .map_err(|_| io::Error::other("IPv4 address is not four bytes"))?;
    Ok(Ipv4Addr::from(octets))
}

fn mac_text(mac: &[u8]) -> String {
    let mut text = String::with_capacity(mac.len() * 3);
    for (index, byte) in mac.iter().enumerate() {
        if index != 0 {
            text.push(':');
        }
        let _ = write!(text, "{byte:02x}");
    }
    text
}

fn text(value: &[u8]) -> io::Result<String> {
    let end = value
        .iter()
        .position(|byte| *byte == 0)
        .unwrap_or(value.len());
    String::from_utf8(value[..end].to_vec())
        .map_err(|_| io::Error::other("netlink text is not UTF-8"))
}

fn align(length: usize) -> usize {
    (length + 3) & !3
}

fn u16_at(data: &[u8], offset: usize) -> io::Result<u16> {
    let bytes = data
        .get(offset..offset + 2)
        .ok_or_else(|| io::Error::other("short netlink field"))?;
    Ok(u16::from_ne_bytes([bytes[0], bytes[1]]))
}

fn u32_at(data: &[u8], offset: usize) -> io::Result<u32> {
    let bytes = data
        .get(offset..offset + 4)
        .ok_or_else(|| io::Error::other("short netlink field"))?;
    Ok(u32::from_ne_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_a_regular_file_as_a_network_namespace() {
        let path = std::env::temp_dir().join(format!("gflux-netns-file-{}", std::process::id()));
        fs::write(&path, b"not a namespace").unwrap();
        let error = match open_namespace(&path) {
            Ok(_) => panic!("a regular file is not a network namespace"),
            Err(error) => error,
        };
        fs::remove_file(&path).unwrap();
        assert!(error.to_string().contains("not a namespace file"));
    }

    #[test]
    fn parses_address_route_and_neighbor_messages() {
        let mut message = vec![AF_INET, 16, 0, 0];
        message.extend_from_slice(&3u32.to_ne_bytes());
        push_attribute(&mut message, IFA_LOCAL, &[172, 17, 0, 2]);
        push_attribute(&mut message, IFA_ADDRESS, &[172, 17, 0, 2]);
        let address = parse_address(&message).unwrap().unwrap();
        assert_eq!(address.index, 3);
        assert_eq!(address.prefix, 16);
        assert_eq!(address.local, [172, 17, 0, 2]);

        let mut message = vec![AF_INET, 32, 0, 0];
        message.extend_from_slice(&4u32.to_ne_bytes());
        push_attribute(&mut message, IFA_LOCAL, &[10, 0, 0, 2]);
        push_attribute(&mut message, IFA_ADDRESS, &[10, 0, 0, 1]);
        let address = parse_address(&message).unwrap().unwrap();
        assert_eq!(address.local, [10, 0, 0, 2]);
        assert_eq!(address.message, message);

        let mut route = vec![AF_INET, 0, 0, 0, RT_TABLE_MAIN, 0, 0, RTN_UNICAST];
        route.extend_from_slice(&0u32.to_ne_bytes());
        push_attribute(&mut route, RTA_OIF, &3u32.to_ne_bytes());
        push_attribute(&mut route, RTA_GATEWAY, &[172, 17, 0, 1]);
        let route = parse_route(&route).unwrap().unwrap();
        assert!(route.is_default());
        assert_eq!(route.output, Some(3));
        assert_eq!(route.gateway.as_deref(), Some(&[172u8, 17, 0, 1][..]));

        let mut neighbor = vec![AF_INET, 0, 0, 0];
        neighbor.extend_from_slice(&3u32.to_ne_bytes());
        neighbor.extend_from_slice(&NUD_PERMANENT.to_ne_bytes());
        neighbor.extend_from_slice(&[0, 0]);
        push_attribute(&mut neighbor, NDA_DST, &[172, 17, 0, 1]);
        push_attribute(&mut neighbor, NDA_LLADDR, &[0x02, 0x42, 0xac, 0x11, 0, 1]);
        let neighbor = parse_neighbor(&neighbor).unwrap().unwrap();
        assert_eq!(neighbor.index, 3);
        assert_eq!(neighbor.state, NUD_PERMANENT);
        assert_eq!(neighbor.address, [172, 17, 0, 1]);
        assert_eq!(
            neighbor.mac.as_deref(),
            Some(&[2u8, 0x42, 0xac, 0x11, 0, 1][..])
        );
    }

    fn link(index: u32, name: &str, mac: u8, up: bool, loopback: bool) -> Link {
        Link {
            index,
            name: name.into(),
            mac: vec![0x02, 0, 0, 0, 0, mac],
            mtu: 1500,
            kind: if loopback {
                ARPHRD_LOOPBACK
            } else {
                ARPHRD_ETHER
            },
            up,
            loopback,
        }
    }

    fn address(index: u32, bytes: [u8; 4], prefix: u8) -> LinkAddress {
        let mut msg = vec![AF_INET, prefix, 0, 0];
        msg.extend_from_slice(&index.to_ne_bytes());
        push_attribute(&mut msg, IFA_LOCAL, &bytes);
        push_attribute(&mut msg, IFA_ADDRESS, &bytes);
        parse_address(&msg).unwrap().unwrap()
    }

    #[test]
    fn selects_the_interface_named_by_the_default_route() {
        let links = [
            link(1, "lo", 0, true, true),
            link(2, "eth0", 2, true, false),
            link(3, "eth1", 3, true, false),
        ];
        let addresses = [
            address(2, [172, 17, 0, 2], 16),
            address(3, [10, 0, 0, 2], 24),
        ];
        let routes = [Route {
            destination_length: 0,
            table: RT_TABLE_MAIN,
            kind: RTN_UNICAST,
            output: Some(2),
            gateway: Some(vec![172, 17, 0, 1]),
        }];
        let neighbors = [Neighbor {
            index: 2,
            state: NUD_PERMANENT,
            address: vec![172, 17, 0, 1],
            mac: Some(vec![0x02, 0x42, 0xac, 0x11, 0, 1]),
        }];
        let candidates: Vec<&Link> = links
            .iter()
            .filter(|link| transport(link) && link.up)
            .collect();
        let Selection::Ready(net, selected) =
            select(&candidates, &addresses, &routes, &neighbors).unwrap()
        else {
            panic!("expected a network section");
        };
        assert_eq!(net.ifname, "eth0");
        assert_eq!(net.addresses, ["172.17.0.2/16"]);
        assert_eq!(net.gateway.as_deref(), Some("172.17.0.1"));
        assert_eq!(net.mtu, 1500);
        assert_eq!(net.arp[0].ip, "172.17.0.1");
        assert_eq!(selected.len(), 1);
        assert_eq!(selected[0].index, 2);
    }

    /// Run `test` in a forked child that owns a private user and network
    /// namespace, where netlink administration needs no host privilege.
    fn in_private_netns(test: impl FnOnce()) {
        let (uid, gid) = unsafe { (libc::geteuid(), libc::getegid()) };
        match unsafe { libc::fork() } {
            0 => {
                let passed = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                    assert_eq!(
                        unsafe { libc::unshare(libc::CLONE_NEWUSER | libc::CLONE_NEWNET) },
                        0
                    );
                    fs::write("/proc/self/setgroups", "deny").unwrap();
                    fs::write("/proc/self/uid_map", format!("0 {uid} 1")).unwrap();
                    fs::write("/proc/self/gid_map", format!("0 {gid} 1")).unwrap();
                    test();
                }))
                .is_ok();
                unsafe { libc::_exit(if passed { 0 } else { 1 }) }
            }
            child => {
                let mut status = 0;
                assert_eq!(unsafe { libc::waitpid(child, &mut status, 0) }, child);
                assert!(libc::WIFEXITED(status) && libc::WEXITSTATUS(status) == 0);
            }
        }
    }

    /// The real kernel verifies the dump requests and the address messages:
    /// a private namespace has only loopback, and a test address must survive
    /// add, delete and restore unchanged.
    #[test]
    fn manages_ipv4_addresses_in_a_private_namespace() {
        in_private_netns(|| {
            let (socket, config, addresses) = collect().unwrap();
            assert!(config.is_none());
            assert!(addresses.is_empty());
            dump_routes(&socket).unwrap();
            dump_neighbors(&socket).unwrap();
            let links = dump_links(&socket).unwrap();
            let loopback = links
                .iter()
                .find(|link| link.name == "lo")
                .expect("a private namespace has loopback");
            let address = address(loopback.index, [172, 31, 0, 1], 32);
            add_address(&socket, &address).unwrap();
            assert!(address_present(&socket, &address).unwrap());
            delete_address(&socket, &address).unwrap();
            assert!(!address_present(&socket, &address).unwrap());
            add_all(&socket, std::slice::from_ref(&address)).unwrap();
            assert!(address_present(&socket, &address).unwrap());
            delete_address(&socket, &address).unwrap();
        });
    }
}
