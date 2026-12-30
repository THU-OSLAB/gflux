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
use crate::platform::fs::{atomic_write, inode_id, same_inode};
use crate::platform::ns::{Namespace, with_thread_ns};
use crate::platform::process::ProcessIdentity;
use gflux_abi::boot::{LinuxNet, NetArp, control};
use serde::{Deserialize, Serialize};
use std::fmt::Write as _;
use std::fs;
use std::io;
use std::mem::size_of;
use std::net::Ipv4Addr;
use std::os::fd::{AsFd, AsRawFd, OwnedFd};
use std::os::unix::fs::OpenOptionsExt;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

use rustix::io::Errno;
use rustix::net::netlink::SocketAddrNetlink;
use rustix::net::{
    AddressFamily, RecvFlags, SendFlags, SocketFlags, SocketType, bind, recv, send, socket_with,
};
use rustix::thread::{LinkNameSpaceType, UnshareFlags, move_into_link_name_space, unshare_unsafe};

/// `_IO(0xb7, 0x3)`: ioctl returning the namespace type (`CLONE_NEW*`) of an nsfs fd.
const NS_GET_NSTYPE: libc::c_ulong = 0xb703;

/// Private record of the namespace selected by the supervisor.
pub(crate) const SANDBOX_NETNS: &str = "sandbox-netns";

const ROLLBACK: &str = "network-rollback.json";
const RECV_BUF_BYTES: usize = 128 << 10;
const NLMSG_HDRLEN: usize = size_of::<libc::nlmsghdr>();

/// Time the start command waits for the caller to finish configuring the
/// interface, and the poll interval while it waits.
const COLLECT_TIMEOUT: Duration = Duration::from_secs(10);
const COLLECT_POLL: Duration = Duration::from_millis(10);

/// How the OCI document realizes the container network namespace.
#[derive(Serialize, Deserialize)]
pub(crate) enum Plan {
    /// The document has a network namespace entry without a path: the
    /// runtime creates the namespace.
    Create,
    /// The document names an existing namespace, such as a CRI pod namespace.
    Join(PathBuf),
}

impl Plan {
    /// Enter the namespace in the supervisor, which then spawns the host
    /// process. Both stay in it for their whole lifetime, so the pid in the
    /// pid file belongs to the container's network namespace. Returns `true`
    /// for a private namespace whose addresses may be transferred at start.
    pub(crate) fn enter(&self) -> io::Result<bool> {
        match self {
            Self::Create => {
                // SAFETY: the supervisor is single-threaded at launch.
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

/// Write the complete undo record before the first deletion. The kernel
/// may remove additional addresses, routes and neighbours in one operation.
#[derive(Serialize, Deserialize)]
struct Rollback {
    namespace: (u64, u64),
    config: Option<LinuxNet>,
    addresses: Vec<LinkAddress>,
    entries: Vec<(u16, Vec<u8>)>,
}

/// One rtnetlink socket paired with a reusable receive buffer so repeated
/// dumps during start polling avoid reallocating 128 KiB per request.
struct Netlink {
    socket: OwnedFd,
    recv_buf: Vec<u8>,
}

impl Netlink {
    fn open() -> io::Result<Self> {
        let socket = socket_with(
            AddressFamily::NETLINK,
            SocketType::RAW,
            SocketFlags::CLOEXEC,
            None,
        )?;
        bind(&socket, &SocketAddrNetlink::new(0, 0))?;
        Ok(Self {
            socket,
            recv_buf: vec![0u8; RECV_BUF_BYTES],
        })
    }

    /// Send one rtnetlink request and dispatch every reply message until the
    /// kernel reports completion, draining any remainder after an error so
    /// unread datagrams never desync the next request's sequence.
    fn request(
        &mut self,
        kind: u16,
        flags: u16,
        payload: &[u8],
        mut receive: impl FnMut(u16, &[u8]) -> io::Result<()>,
    ) -> io::Result<()> {
        static SEQUENCE: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(1);
        let sequence = SEQUENCE.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        let mut message = Vec::with_capacity(NLMSG_HDRLEN + payload.len());
        message.extend_from_slice(&((NLMSG_HDRLEN + payload.len()) as u32).to_ne_bytes());
        message.extend_from_slice(&kind.to_ne_bytes());
        message.extend_from_slice(&(flags | libc::NLM_F_REQUEST as u16).to_ne_bytes());
        message.extend_from_slice(&sequence.to_ne_bytes());
        message.extend_from_slice(&0u32.to_ne_bytes());
        message.extend_from_slice(payload);
        loop {
            match send(&self.socket, &message, SendFlags::empty()) {
                Ok(sent) if sent == message.len() => break,
                Ok(_) => return Err(io::Error::other("short netlink request")),
                Err(Errno::INTR) => continue,
                Err(error) => return Err(error.into()),
            }
        }
        let mut failure: Option<io::Error> = None;
        loop {
            let received = loop {
                match recv(&self.socket, &mut self.recv_buf[..], RecvFlags::empty()) {
                    Ok((_, received)) => break received,
                    Err(Errno::INTR) => continue,
                    Err(error) => return Err(error.into()),
                }
            };
            if received == 0 {
                return Err(io::Error::other("netlink socket closed"));
            }
            let buf = &self.recv_buf[..received];
            let mut offset = 0;
            while offset + NLMSG_HDRLEN <= received {
                let length = u32_at(buf, offset)? as usize;
                if length < NLMSG_HDRLEN || offset + length > received {
                    return Err(io::Error::other("truncated netlink message"));
                }
                let message_kind = u16_at(buf, offset + 4)?;
                let message_flags = u16_at(buf, offset + 6)?;
                let message_sequence = u32_at(buf, offset + 8)?;
                if message_sequence != sequence {
                    return Err(io::Error::other("unexpected netlink sequence"));
                }
                if message_flags & libc::NLM_F_DUMP_INTR as u16 != 0 {
                    failure.get_or_insert_with(|| {
                        io::Error::new(
                            io::ErrorKind::Interrupted,
                            "interrupted network namespace dump",
                        )
                    });
                }
                let body = &buf[offset + NLMSG_HDRLEN..offset + length];
                match libc::c_int::from(message_kind) {
                    libc::NLMSG_DONE | libc::NLMSG_ERROR => {
                        if libc::c_int::from(message_kind) == libc::NLMSG_ERROR && body.len() < 4 {
                            return Err(io::Error::other("short netlink error"));
                        }
                        if let Some(bytes) = body.get(..4) {
                            let code = i32::from_ne_bytes(bytes.try_into().unwrap());
                            if code != 0 {
                                failure.get_or_insert_with(|| io::Error::from_raw_os_error(-code));
                            }
                        }
                        return failure.map_or(Ok(()), Err);
                    }
                    libc::NLMSG_NOOP => {}
                    libc::NLMSG_OVERRUN => return Err(io::Error::other("netlink overrun")),
                    _ if failure.is_none() => {
                        if let Err(error) = receive(message_kind, body) {
                            failure = Some(error);
                        }
                    }
                    _ => {}
                }
                offset += align(length);
            }
        }
    }

    /// Issue one rtnetlink `NLM_F_DUMP` request and parse every matching reply.
    fn dump<T>(
        &mut self,
        req_kind: u16,
        reply_kind: u16,
        payload: &[u8],
        parse: impl Fn(&[u8]) -> io::Result<Option<T>>,
    ) -> io::Result<Vec<T>> {
        let mut items = Vec::new();
        self.request(req_kind, libc::NLM_F_DUMP as u16, payload, |kind, body| {
            if kind == reply_kind
                && let Some(item) = parse(body)?
            {
                items.push(item);
            }
            Ok(())
        })?;
        Ok(items)
    }

    fn delete_address(&mut self, address: &LinkAddress) -> io::Result<()> {
        self.request(
            libc::RTM_DELADDR,
            libc::NLM_F_ACK as u16,
            &address.message,
            |_, _| Ok(()),
        )
    }

    fn add_address(&mut self, address: &LinkAddress) -> io::Result<()> {
        let flags = (libc::NLM_F_ACK | libc::NLM_F_CREATE | libc::NLM_F_EXCL) as u16;
        match self.request(libc::RTM_NEWADDR, flags, &address.message, |_, _| Ok(())) {
            Err(error) if error.raw_os_error() == Some(libc::EEXIST) => Ok(()),
            result => result,
        }
    }

    fn add_all(&mut self, addresses: &[LinkAddress]) -> io::Result<()> {
        let mut first = None;
        for address in addresses {
            if let Err(error) = self.add_address(address)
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
}

/// A netlink session pinned to the container network namespace, surviving
/// supervisor exit for start rollback and recovery.
pub(crate) struct StartNet {
    /// rtnetlink socket bound to the sandbox namespace plus its reusable buffer;
    /// later requests reach that namespace while the calling thread is back in its own.
    nl: Netlink,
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

    /// Pin the sandbox's network namespace and collect its configured IPv4 state.
    pub(crate) fn open(owner: &ProcessIdentity) -> io::Result<Self> {
        let handle = Self::namespace(owner)?;
        let namespace = inode_id(&handle.metadata()?);
        let (nl, config, addresses) = with_thread_ns(handle.as_fd(), Namespace::Network, collect)?;
        Ok(Self {
            nl,
            handle,
            rollback: Rollback {
                namespace,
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
        if !path.try_exists()?
            || dir
                .join("control")
                .join(control::MARKER_STARTED)
                .try_exists()?
        {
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
        if inode_id(&handle.metadata()?) != rollback.namespace {
            return Err(invalid("network namespace changed during start recovery"));
        }
        let nl = with_thread_ns(handle.as_fd(), Namespace::Network, Netlink::open)?;
        Ok(Some(Self {
            nl,
            handle,
            rollback,
        }))
    }

    /// Publish the collected section to the guest control directory. A
    /// namespace with no usable interface (Docker `none`) publishes nothing,
    /// which keeps init on its zero-impact path.
    pub(crate) fn publish(&self, control_dir: &Path) -> io::Result<()> {
        let path = control_dir.join(control::NET_FILE);
        let Some(config) = &self.rollback.config else {
            return match fs::remove_file(&path) {
                Ok(()) => Ok(()),
                Err(error) if error.kind() == io::ErrorKind::NotFound => Ok(()),
                Err(error) => Err(error),
            };
        };
        let bytes = serde_json::to_vec(config).map_err(io::Error::other)?;
        atomic_write(&path, 0o400, &bytes, true)
    }

    /// Remove the copied addresses from the host interface after persisting
    /// the complete rollback journal. On failure the caller restores addresses
    /// and aborts container start.
    pub(crate) fn remove_addresses(&mut self, dir: &Path) -> io::Result<()> {
        let Some(first) = self.rollback.addresses.first() else {
            return Ok(());
        };
        let index = first.index;
        // Linux flushes routes and ARP entries when the last IPv4 address
        // leaves a link. Connected routes return with their addresses.
        let mut filter = [0u8; 12];
        filter[0] = libc::AF_INET as u8;
        for dump_kind in [libc::RTM_GETROUTE, libc::RTM_GETNEIGH] {
            let batch = retry_interrupted(|| {
                let mut batch = Vec::new();
                self.nl
                    .request(dump_kind, libc::NLM_F_DUMP as u16, &filter, |kind, body| {
                        let save = match kind {
                            libc::RTM_NEWROUTE => parse_route(body)?.is_some_and(|route| {
                                route.output == Some(index) && body[5] != libc::RTPROT_KERNEL
                            }),
                            libc::RTM_NEWNEIGH => parse_neighbor(body)?.is_some_and(|neighbor| {
                                neighbor.index == index && neighbor.state == libc::NUD_PERMANENT
                            }),
                            _ => false,
                        };
                        if save {
                            batch.push((kind, body.to_vec()));
                        }
                        Ok(())
                    })?;
                Ok(batch)
            })?;
            self.rollback.entries.extend(batch);
        }
        order_for_removal(&mut self.rollback.addresses);
        let bytes = serde_json::to_vec(&self.rollback)?;
        atomic_write(&dir.join(ROLLBACK), 0o600, &bytes, true)?;
        for address in self.rollback.addresses.iter().rev() {
            self.nl.delete_address(address).map_err(|error| {
                io::Error::other(format!("remove {}: {error}", address_text(address)))
            })?;
        }
        Ok(())
    }

    /// Restore previously removed addresses, routes, and permanent neighbors.
    /// Exclusive adds tolerate a partial removal or interrupted restore; a
    /// published `started` marker commits the transfer to the workload.
    pub(crate) fn restore_addresses(&mut self, dir: &Path) -> io::Result<()> {
        let path = dir.join(ROLLBACK);
        if !path.try_exists()?
            || dir
                .join("control")
                .join(control::MARKER_STARTED)
                .try_exists()?
        {
            return Ok(());
        }
        let links = retry_interrupted(|| {
            self.nl
                .dump(libc::RTM_GETLINK, libc::RTM_NEWLINK, &[0u8; 16], |body| {
                    parse_link(body).map(Some)
                })
        })?;
        let config = self
            .rollback
            .config
            .as_ref()
            .ok_or_else(|| invalid("missing network configuration"))?;
        if !links.iter().any(|link| {
            link.name == config.ifname
                && config.mac.as_deref() == Some(&mac_text(&link.mac))
                && self
                    .rollback
                    .addresses
                    .first()
                    .is_some_and(|a| a.index == link.index)
        }) {
            return Err(invalid("network interface changed during start recovery"));
        }
        self.nl.add_all(&self.rollback.addresses)?;
        let flags = (libc::NLM_F_ACK | libc::NLM_F_CREATE | libc::NLM_F_EXCL) as u16;
        for (kind, body) in &self.rollback.entries {
            match self.nl.request(*kind, flags, body, |_, _| Ok(())) {
                Err(error) if error.raw_os_error() == Some(libc::EEXIST) => {}
                result => result?,
            }
        }
        fs::remove_file(path)
    }
}

/// Retry a netlink dump up to 8 times when `NLM_F_DUMP_INTR` signals a concurrent change.
fn retry_interrupted<T>(mut op: impl FnMut() -> io::Result<T>) -> io::Result<T> {
    let mut attempts = 0;
    loop {
        match op() {
            Err(error) if error.kind() == io::ErrorKind::Interrupted && attempts < 8 => {
                attempts += 1;
                std::thread::sleep(COLLECT_POLL);
            }
            result => return result,
        }
    }
}

/// Deleting a primary address can implicitly remove its secondaries.
/// Sort primaries before secondaries so `.iter().rev()` removes secondaries
/// first and forward iteration restores primaries first on rollback.
fn order_for_removal(addresses: &mut [LinkAddress]) {
    addresses.sort_by_key(|addr| addr.flags & libc::IFA_F_SECONDARY);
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
    // SAFETY: `NS_GET_NSTYPE` takes no pointer argument and inspects the open fd.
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
    Ok(same_inode(&handle.metadata()?, &fs::metadata(path)?))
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
        self.destination_length == 0
            && self.table == libc::RT_TABLE_MAIN
            && self.kind == libc::RTN_UNICAST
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

fn collect() -> io::Result<(Netlink, Option<LinuxNet>, Vec<LinkAddress>)> {
    // `dev_weight` is registered only in the initial network namespace.
    // Copying the runtime's own addresses would remove them from the host.
    match fs::metadata("/proc/sys/net/core/dev_weight") {
        Ok(_) => return Err(invalid("refusing to copy the root network namespace")),
        Err(error) if error.kind() == io::ErrorKind::NotFound => {}
        Err(error) => return Err(error),
    }
    let mut nl = Netlink::open()?;
    let (config, addresses) = collect_retrying(&mut nl)?;
    Ok((nl, config, addresses))
}

/// Collect until the interface carries its IPv4 configuration. The caller
/// configures the namespace before OCI start, but a veth may still be waiting
/// for its address when start arrives.
fn collect_retrying(nl: &mut Netlink) -> io::Result<(Option<LinuxNet>, Vec<LinkAddress>)> {
    let deadline = Instant::now() + COLLECT_TIMEOUT;
    loop {
        match collect_once(nl) {
            Ok(Selection::Ready(config, addresses)) => return Ok((Some(config), addresses)),
            Ok(Selection::Empty) => return Ok((None, Vec::new())),
            Ok(Selection::Pending) if Instant::now() >= deadline => {
                return Err(io::Error::new(
                    io::ErrorKind::TimedOut,
                    "container network interface has no IPv4 address",
                ));
            }
            Ok(Selection::Pending) => std::thread::sleep(COLLECT_POLL),
            Err(error) if error.kind() == io::ErrorKind::Interrupted => {
                if Instant::now() >= deadline {
                    return Err(error);
                }
                std::thread::sleep(COLLECT_POLL);
            }
            Err(error) => return Err(error),
        }
    }
}

fn collect_once(nl: &mut Netlink) -> io::Result<Selection> {
    let links = nl.dump(libc::RTM_GETLINK, libc::RTM_NEWLINK, &[0u8; 16], |body| {
        parse_link(body).map(Some)
    })?;
    if !links.iter().any(transport) {
        return Ok(Selection::Empty);
    }
    let addresses = nl.dump(
        libc::RTM_GETADDR,
        libc::RTM_NEWADDR,
        &[0u8; 8],
        parse_address,
    )?;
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
    let routes = nl.dump(
        libc::RTM_GETROUTE,
        libc::RTM_NEWROUTE,
        &[0u8; 12],
        parse_route,
    )?;
    let neighbors = nl.dump(
        libc::RTM_GETNEIGH,
        libc::RTM_NEWNEIGH,
        &[0u8; 12],
        parse_neighbor,
    )?;
    select(&candidates, &addresses, &routes, &neighbors)
}

/// An Ethernet link that can carry `gflux0` frames.
fn transport(link: &Link) -> bool {
    !link.loopback && link.kind == libc::ARPHRD_ETHER && link.mac.len() == 6
}

/// Choose the one transport interface `gflux0` can carry. A namespace with no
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
            || neighbor.state != libc::NUD_PERMANENT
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
    attributes(&message[16..], |attr, value| {
        match attr {
            libc::IFLA_ADDRESS => mac = value.to_vec(),
            libc::IFLA_IFNAME => name = Some(text(value)?),
            libc::IFLA_MTU if value.len() == 4 => mtu = u32_at(value, 0)?,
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
        up: flags & libc::IFF_UP as u32 != 0,
        loopback: flags & libc::IFF_LOOPBACK as u32 != 0 || kind == libc::ARPHRD_LOOPBACK,
    })
}

fn parse_address(message: &[u8]) -> io::Result<Option<LinkAddress>> {
    if message.len() < 8 {
        return Err(io::Error::other("short netlink address message"));
    }
    if message[0] != libc::AF_INET as u8 {
        return Ok(None);
    }
    let prefix = message[1];
    let mut flags = u32::from(message[2]);
    let index = u32_at(message, 4)?;
    let mut local = None;
    let mut peer = None;
    attributes(&message[8..], |attr, value| {
        match attr {
            libc::IFA_ADDRESS => peer = Some(value.to_vec()),
            libc::IFA_LOCAL => local = Some(value.to_vec()),
            libc::IFA_FLAGS if value.len() == 4 => flags = u32_at(value, 0)?,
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
    if message[0] != libc::AF_INET as u8 {
        return Ok(None);
    }
    let mut route = Route {
        destination_length: message[1],
        table: message[4],
        kind: message[7],
        output: None,
        gateway: None,
    };
    attributes(&message[12..], |attr, value| {
        match attr {
            libc::RTA_OIF if value.len() == 4 => route.output = Some(u32_at(value, 0)?),
            libc::RTA_GATEWAY => route.gateway = Some(value.to_vec()),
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
    if message[0] != libc::AF_INET as u8 {
        return Ok(None);
    }
    let mut neighbor = Neighbor {
        index: u32_at(message, 4)?,
        state: u16_at(message, 8)?,
        address: Vec::new(),
        mac: None,
    };
    attributes(&message[12..], |attr, value| {
        match attr {
            libc::NDA_DST => neighbor.address = value.to_vec(),
            libc::NDA_LLADDR => neighbor.mac = Some(value.to_vec()),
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
        let kind = u16_at(data, 2)? & libc::NLA_TYPE_MASK as u16;
        receive(kind, &data[4..length])?;
        let step = align(length);
        if step > data.len() {
            break;
        }
        data = &data[step..];
    }
    Ok(())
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
    use crate::platform::ns::in_private_ns;

    fn address_present(nl: &mut Netlink, address: &LinkAddress) -> io::Result<bool> {
        let all = nl.dump(
            libc::RTM_GETADDR,
            libc::RTM_NEWADDR,
            &[0u8; 8],
            parse_address,
        )?;
        Ok(all.iter().any(|other| {
            other.index == address.index
                && other.prefix == address.prefix
                && other.local == address.local
        }))
    }

    fn push_attribute(message: &mut Vec<u8>, kind: u16, value: &[u8]) {
        let length = 4 + value.len();
        message.extend_from_slice(&(length as u16).to_ne_bytes());
        message.extend_from_slice(&kind.to_ne_bytes());
        message.extend_from_slice(value);
        let padding = (4 - length % 4) % 4;
        message.resize(message.len() + padding, 0);
    }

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
        let mut message = vec![libc::AF_INET as u8, 16, 0, 0];
        message.extend_from_slice(&3u32.to_ne_bytes());
        push_attribute(&mut message, libc::IFA_LOCAL, &[172, 17, 0, 2]);
        push_attribute(&mut message, libc::IFA_ADDRESS, &[172, 17, 0, 2]);
        let address = parse_address(&message).unwrap().unwrap();
        assert_eq!(address.index, 3);
        assert_eq!(address.prefix, 16);
        assert_eq!(address.local, [172, 17, 0, 2]);

        let mut message = vec![libc::AF_INET as u8, 32, 0, 0];
        message.extend_from_slice(&4u32.to_ne_bytes());
        push_attribute(&mut message, libc::IFA_LOCAL, &[10, 0, 0, 2]);
        push_attribute(&mut message, libc::IFA_ADDRESS, &[10, 0, 0, 1]);
        let address = parse_address(&message).unwrap().unwrap();
        assert_eq!(address.local, [10, 0, 0, 2]);
        assert_eq!(address.message, message);

        let mut route = vec![
            libc::AF_INET as u8,
            0,
            0,
            0,
            libc::RT_TABLE_MAIN,
            0,
            0,
            libc::RTN_UNICAST,
        ];
        route.extend_from_slice(&0u32.to_ne_bytes());
        push_attribute(&mut route, libc::RTA_OIF, &3u32.to_ne_bytes());
        push_attribute(&mut route, libc::RTA_GATEWAY, &[172, 17, 0, 1]);
        let route = parse_route(&route).unwrap().unwrap();
        assert!(route.is_default());
        assert_eq!(route.output, Some(3));
        assert_eq!(route.gateway.as_deref(), Some(&[172u8, 17, 0, 1][..]));

        let mut neighbor = vec![libc::AF_INET as u8, 0, 0, 0];
        neighbor.extend_from_slice(&3u32.to_ne_bytes());
        neighbor.extend_from_slice(&libc::NUD_PERMANENT.to_ne_bytes());
        neighbor.extend_from_slice(&[0, 0]);
        push_attribute(&mut neighbor, libc::NDA_DST, &[172, 17, 0, 1]);
        push_attribute(
            &mut neighbor,
            libc::NDA_LLADDR,
            &[0x02, 0x42, 0xac, 0x11, 0, 1],
        );
        let neighbor = parse_neighbor(&neighbor).unwrap().unwrap();
        assert_eq!(neighbor.index, 3);
        assert_eq!(neighbor.state, libc::NUD_PERMANENT);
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
                libc::ARPHRD_LOOPBACK
            } else {
                libc::ARPHRD_ETHER
            },
            up,
            loopback,
        }
    }

    fn address_with_flags(index: u32, bytes: [u8; 4], prefix: u8, flags: u32) -> LinkAddress {
        let mut msg = vec![libc::AF_INET as u8, prefix, 0, 0];
        msg.extend_from_slice(&index.to_ne_bytes());
        push_attribute(&mut msg, libc::IFA_LOCAL, &bytes);
        push_attribute(&mut msg, libc::IFA_ADDRESS, &bytes);
        push_attribute(&mut msg, libc::IFA_FLAGS, &flags.to_ne_bytes());
        parse_address(&msg).unwrap().unwrap()
    }

    fn address(index: u32, bytes: [u8; 4], prefix: u8) -> LinkAddress {
        address_with_flags(index, bytes, prefix, 0)
    }

    fn default_route(output: u32, gw: [u8; 4]) -> Route {
        Route {
            destination_length: 0,
            table: libc::RT_TABLE_MAIN,
            kind: libc::RTN_UNICAST,
            output: Some(output),
            gateway: Some(gw.to_vec()),
        }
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
        let routes = [default_route(2, [172, 17, 0, 1])];
        let neighbors = [Neighbor {
            index: 2,
            state: libc::NUD_PERMANENT,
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

    #[test]
    fn select_rejects_multiple_defaults_wrong_oif_and_ambiguous_interfaces() {
        let eth0 = link(2, "eth0", 2, true, false);
        let eth1 = link(3, "eth1", 3, true, false);
        let addrs = [
            address(2, [172, 17, 0, 2], 16),
            address(3, [10, 0, 0, 2], 24),
        ];

        // Multiple default routes.
        let err = select(
            &[&eth0, &eth1],
            &addrs,
            &[
                default_route(2, [172, 17, 0, 1]),
                default_route(3, [10, 0, 0, 1]),
            ],
            &[],
        )
        .err()
        .expect("multiple default routes must fail");
        assert!(err.to_string().contains("more than one IPv4 default route"));

        // Default route on a different interface than the sole candidate.
        let err = select(&[&eth0], &addrs, &[default_route(99, [172, 17, 0, 1])], &[])
            .err()
            .expect("default route on wrong interface must fail");
        assert!(
            err.to_string()
                .contains("IPv4 default route is not on the copied interface eth0")
        );

        // Multiple configured interfaces with no default route.
        let err = select(&[&eth0, &eth1], &addrs, &[], &[])
            .err()
            .expect("ambiguous multi-interface without default route must fail");
        assert!(
            err.to_string()
                .contains("more than one configured interface")
        );

        // Multiple configured interfaces where the default route targets none of them.
        let err = select(
            &[&eth0, &eth1],
            &addrs,
            &[default_route(99, [192, 168, 1, 1])],
            &[],
        )
        .err()
        .expect("default route outside candidates must fail");
        assert!(
            err.to_string()
                .contains("more than one configured interface")
        );
    }

    #[test]
    fn orders_secondary_addresses_for_removal_before_primary() {
        let secondary_a = address_with_flags(2, [172, 17, 0, 3], 16, libc::IFA_F_SECONDARY);
        let primary = address_with_flags(2, [172, 17, 0, 2], 16, 0);
        let secondary_b = address_with_flags(2, [172, 17, 0, 4], 16, libc::IFA_F_SECONDARY);
        let mut list = vec![secondary_a, primary, secondary_b];
        order_for_removal(&mut list);

        // Forward order restores primaries first.
        assert_eq!(list[0].flags & libc::IFA_F_SECONDARY, 0);
        assert_eq!(list[0].local, [172, 17, 0, 2]);
        assert_ne!(list[1].flags & libc::IFA_F_SECONDARY, 0);
        assert_ne!(list[2].flags & libc::IFA_F_SECONDARY, 0);

        // Reverse order (used during removal) deletes all secondaries before primary.
        let removal_order: Vec<[u8; 4]> = list
            .iter()
            .rev()
            .map(|a| a.local.clone().try_into().unwrap())
            .collect();
        assert_eq!(removal_order[2], [172, 17, 0, 2]);
    }

    /// The real kernel verifies the dump requests and the address messages:
    /// a private namespace has only loopback, and a test address must survive
    /// add, delete and restore unchanged.
    #[test]
    fn manages_ipv4_addresses_in_a_private_namespace() {
        in_private_ns(libc::CLONE_NEWNET, || {
            let (mut nl, config, addresses) = collect().unwrap();
            assert!(config.is_none());
            assert!(addresses.is_empty());
            nl.dump(
                libc::RTM_GETROUTE,
                libc::RTM_NEWROUTE,
                &[0u8; 12],
                parse_route,
            )
            .unwrap();
            nl.dump(
                libc::RTM_GETNEIGH,
                libc::RTM_NEWNEIGH,
                &[0u8; 12],
                parse_neighbor,
            )
            .unwrap();
            let links = nl
                .dump(libc::RTM_GETLINK, libc::RTM_NEWLINK, &[0u8; 16], |body| {
                    parse_link(body).map(Some)
                })
                .unwrap();
            let loopback = links
                .iter()
                .find(|link| link.name == "lo")
                .expect("a private namespace has loopback");
            let address = address(loopback.index, [172, 31, 0, 1], 32);
            nl.add_address(&address).unwrap();
            assert!(address_present(&mut nl, &address).unwrap());
            nl.delete_address(&address).unwrap();
            assert!(!address_present(&mut nl, &address).unwrap());
            nl.add_all(std::slice::from_ref(&address)).unwrap();
            assert!(address_present(&mut nl, &address).unwrap());
            nl.delete_address(&address).unwrap();
        });
    }
}
