//! Host system-call allowlist installed before the guest starts.
//!
//! The guest kernel issues host system calls in this process through
//! `asm/host_call.h`; after installation the runtime itself also makes libc
//! and pthread calls. The classic BPF program admits exactly those calls and
//! kills the process for every other number.
//!
//! Argument-filtered syscalls (`ioctl`, `io_uring_enter`, `close`, `fcntl`,
//! etc.) are placed first in hotness order because Linux's seccomp bitmap
//! cache cannot cache argument-dependent decisions. The unconditional allowlist
//! (`HOST_CALLS` + `RUNTIME_CALLS`) follows so Linux caches it once at install
//! time for O(1) runtime dispatch without running the filter.

use std::io;

/// `AUDIT_ARCH_X86_64` from `linux/audit.h`: EM_X86_64, 64-bit, little endian.
const AUDIT_ARCH_X86_64: u32 = 0xc000_003e;

/// Offsets in `struct seccomp_data`.
const NR_OFFSET: u32 = 0;
const ARCH_OFFSET: u32 = 4;

/// Calls the guest kernel makes through `asm/host_call.h`. Keep this list in
/// sync with that header. Argument-filtered calls are handled below.
const HOST_CALLS: &[libc::c_long] = &[
    libc::SYS_read,
    libc::SYS_write,
    libc::SYS_preadv2,
    libc::SYS_pwritev2,
    libc::SYS_lseek,
    libc::SYS_fdatasync,
    libc::SYS_fsync,
    libc::SYS_ftruncate,
    libc::SYS_fallocate,
    libc::SYS_poll,
    libc::SYS_getdents64,
    libc::SYS_fstatfs,
    libc::SYS_fchown,
    libc::SYS_fgetxattr,
    libc::SYS_flistxattr,
    libc::SYS_fsetxattr,
    libc::SYS_fremovexattr,
    libc::SYS_openat,
    libc::SYS_openat2,
    libc::SYS_statx,
    libc::SYS_mkdirat,
    libc::SYS_symlinkat,
    libc::SYS_linkat,
    libc::SYS_unlinkat,
    libc::SYS_renameat2,
    libc::SYS_readlinkat,
    libc::SYS_fchmodat2,
    libc::SYS_fchownat,
    libc::SYS_utimensat,
    libc::SYS_accept4,
    libc::SYS_sendto,
    libc::SYS_recvfrom,
    libc::SYS_munmap,
    libc::SYS_madvise, // release free guest RAM and unused libc heap pages
    libc::SYS_geteuid,
    libc::SYS_getegid,
    libc::SYS_clock_gettime,
];

/// Calls the host runtime makes after the filter is installed.
const RUNTIME_CALLS: &[libc::c_long] = &[
    libc::SYS_futex,           // pthread_join and the glibc allocator
    libc::SYS_restart_syscall, // restart a host call interrupted by a signal
    libc::SYS_rt_sigaction,    // host signal action install and restore
    libc::SYS_rt_sigprocmask,  // pthread_sigmask on host threads
    libc::SYS_rt_sigreturn,    // return from a host signal frame
    libc::SYS_sched_yield,     // yield in the host thread barriers
    libc::SYS_getpid,          // raise() when a fatal signal ends the process
    libc::SYS_gettid,
    libc::SYS_tgkill,
    libc::SYS_exit,       // host thread exit
    libc::SYS_exit_group, // process exit
    libc::SYS_brk,        // glibc allocator
    libc::SYS_mmap,
    libc::SYS_mprotect, // commit a new glibc arena heap
    libc::SYS_mremap,   // grow an mmap-backed allocation on realloc
];

/// Order `GUEST_REQUESTS` from hottest runtime ioctl to one-shot boot ioctl,
/// keeping `gflux_abi::abi::GUEST_REQUESTS` as the single source of truth.
fn ordered_guest_requests() -> Vec<u32> {
    const HOT_ORDER: &[u8] = &[
        0x47, // PTE_BATCH
        0x53, // POST
        0x54, // TIMER
        0x52, // HALT
        0x4f, // EVENT_TAKE
        0x51, // EVENT_ARM
        0x49, // ASPACE_CREATE
        0x4a, // ASPACE_DESTROY
        0x4d, // EVENT_BIND
        0x4e, // EVENT_UNBIND
        0x4c, // MAP_VMALLOC
        0x50, // THREAD_STATE
    ];
    let mut requests = gflux_abi::abi::GUEST_REQUESTS.to_vec();
    requests.sort_by_key(|&cmd| {
        let nr = (cmd & 0xff) as u8;
        HOT_ORDER
            .iter()
            .position(|&hot| hot == nr)
            .unwrap_or(HOT_ORDER.len())
    });
    requests
}

/// One filter program that every host thread inherits.
pub struct Filter {
    program: Vec<libc::sock_filter>,
}

impl Filter {
    pub fn new(device: libc::c_int, ring: Option<libc::c_int>, packet_network: bool) -> Self {
        let count = HOST_CALLS.len() + RUNTIME_CALLS.len();
        let guest_requests = ordered_guest_requests();
        let mut program = Vec::with_capacity(64 + count * 2);
        // Reject any syscall made under another ABI (for example x32) before
        // looking at its number.
        program.push(statement(
            libc::BPF_LD | libc::BPF_W | libc::BPF_ABS,
            ARCH_OFFSET,
        ));
        program.push(equal(AUDIT_ARCH_X86_64, 1, 0));
        program.push(ret(libc::SECCOMP_RET_KILL_PROCESS));
        program.push(statement(
            libc::BPF_LD | libc::BPF_W | libc::BPF_ABS,
            NR_OFFSET,
        ));
        // Numeric fd checks rely on stable ownership. Neither close_range
        // nor descriptor replacement is admitted. Keep both control fds out
        // of close and fcntl, including duplication and flag changes.
        let ordinary_fd = |p: &mut Vec<libc::sock_filter>| {
            p.push(argument(0));
            for fd in [Some(device), ring].into_iter().flatten() {
                p.push(equal(fd as u32, 0, 1));
                p.push(ret(DENY));
            }
        };
        // Argument-filtered syscalls come first in hotness order because they
        // run the BPF program on every call (not cached by seccomp's bitmap).
        conditional(&mut program, libc::SYS_ioctl, |p| {
            // Select the file first. Device requests cannot target a different
            // fd, and REGISTER_RAM is never available after bootstrap.
            p.push(argument(0));
            conditional(p, device.into(), |p| {
                p.push(argument(1));
                allow_values(p, &guest_requests);
            });

            p.push(argument(1));
            allow_values(
                p,
                &[
                    libc::FIONREAD as u32,
                    libc::TCGETS as u32,
                    libc::TCSETS as u32,
                    libc::TCSETSW as u32,
                    libc::TCSETSF as u32,
                    libc::TIOCGWINSZ as u32,
                    libc::TIOCSWINSZ as u32,
                ],
            );
            if packet_network {
                allow_values(p, &[libc::SIOCGIFINDEX as u32, libc::SIOCGIFHWADDR as u32]);
            }
        });
        // host_ring_enter submits one request. Completion is delivered
        // by the host event binding, never by waiting in io_uring_enter.
        if let Some(fd) = ring {
            conditional(&mut program, libc::SYS_io_uring_enter, |p| {
                p.push(argument(0));
                p.push(equal(fd as u32, 1, 0));
                p.push(ret(libc::SECCOMP_RET_KILL_PROCESS));
                require(p, 1, 1);
                require(p, 2, 0);
                require(p, 3, 0);
                p.push(ret(libc::SECCOMP_RET_ALLOW));
            });
        }
        conditional(&mut program, libc::SYS_close, |p| {
            ordinary_fd(p);
            p.push(ret(libc::SECCOMP_RET_ALLOW));
        });
        conditional(&mut program, libc::SYS_fcntl, |p| {
            ordinary_fd(p);
            p.push(argument(1));
            allow_values(
                p,
                &[
                    libc::F_GETFL as u32,
                    libc::F_SETFL as u32,
                    libc::F_DUPFD_CLOEXEC as u32,
                ],
            );
        });
        // hostfs uses mknodat for regular files, FIFOs and socket inodes.
        conditional(&mut program, libc::SYS_mknodat, |p| {
            p.push(argument(2));
            p.push(statement(
                libc::BPF_ALU | libc::BPF_AND | libc::BPF_K,
                libc::S_IFMT,
            ));
            allow_values(p, &[libc::S_IFREG, libc::S_IFIFO, libc::S_IFSOCK]);
        });
        conditional(&mut program, libc::SYS_prctl, |p| {
            p.push(argument(0));
            allow_values(p, &[libc::PR_SET_TSC as u32]);
        });
        // Packet networking is an explicit grant over the launch netns.
        // cBPF cannot examine the interface named by a sockaddr_ll.
        conditional(&mut program, libc::SYS_socket, |p| {
            if packet_network {
                require(p, 0, libc::AF_PACKET as u32);
                require(p, 1, libc::SOCK_RAW as u32);
                require(p, 2, 0);
                p.push(ret(libc::SECCOMP_RET_ALLOW));
            }
        });
        if packet_network {
            conditional(&mut program, libc::SYS_bind, |p| {
                require(p, 2, size_of::<libc::sockaddr_ll>() as u32);
                p.push(ret(libc::SECCOMP_RET_ALLOW));
            });
            conditional(&mut program, libc::SYS_setsockopt, |p| {
                require(p, 1, libc::SOL_PACKET as u32);
                p.push(argument(2));
                allow_values(
                    p,
                    &[
                        libc::PACKET_VNET_HDR as u32,
                        libc::PACKET_ADD_MEMBERSHIP as u32,
                    ],
                );
            });
        }
        // Unconditional allowlist: non-matching conditionals above never read
        // `args`, so Linux caches all of these in its constant-allow bitmap.
        for &call in HOST_CALLS.iter().chain(RUNTIME_CALLS) {
            program.push(equal(call as u32, 0, 1));
            program.push(ret(libc::SECCOMP_RET_ALLOW));
        }
        program.push(ret(libc::SECCOMP_RET_KILL_PROCESS));
        Self { program }
    }

    /// Install the program on every host thread with `TSYNC`. All threads must
    /// already exist; the caller must not enter the guest if this fails.
    pub fn install(&self) -> io::Result<()> {
        let filter = libc::sock_fprog {
            len: self.program.len() as libc::c_ushort,
            filter: self.program.as_ptr() as *mut libc::sock_filter,
        };
        // SAFETY: `PR_SET_NO_NEW_PRIVS` takes only scalar arguments.
        if unsafe { libc::syscall(libc::SYS_prctl, libc::PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) } != 0 {
            let error = io::Error::last_os_error();
            return Err(io::Error::new(
                error.kind(),
                format!("prctl(PR_SET_NO_NEW_PRIVS): {error}"),
            ));
        }
        // SAFETY: `filter` points to `self.program` with its exact instruction count.
        let result = unsafe {
            libc::syscall(
                libc::SYS_seccomp,
                libc::SECCOMP_SET_MODE_FILTER,
                libc::SECCOMP_FILTER_FLAG_TSYNC,
                &filter as *const libc::sock_fprog,
            )
        };
        if result != 0 {
            let error = io::Error::last_os_error();
            return Err(io::Error::new(
                error.kind(),
                format!("seccomp(SECCOMP_SET_MODE_FILTER, TSYNC): {error}"),
            ));
        }
        Ok(())
    }
}

const DENY: u32 = libc::SECCOMP_RET_ERRNO | libc::EPERM as u32;

// Only int, unsigned int and fd arguments are checked here. Linux consumes
// their low 32 bits on x86-64. Do not use this for pointers or 64-bit values.
fn argument(index: u32) -> libc::sock_filter {
    let offset = std::mem::offset_of!(libc::seccomp_data, args) as u32;
    statement(
        libc::BPF_LD | libc::BPF_W | libc::BPF_ABS,
        offset + index * 8,
    )
}

fn equal(value: u32, yes: u8, no: u8) -> libc::sock_filter {
    jump(libc::BPF_JMP | libc::BPF_JEQ | libc::BPF_K, value, yes, no)
}

fn ret(action: u32) -> libc::sock_filter {
    statement(libc::BPF_RET | libc::BPF_K, action)
}

// On a miss the accumulator is unchanged. A match
// always terminates in the body or its final EPERM.
fn conditional(
    p: &mut Vec<libc::sock_filter>,
    value: libc::c_long,
    body: impl FnOnce(&mut Vec<libc::sock_filter>),
) {
    let branch = p.len();
    p.push(equal(value as u32, 0, 0));
    body(p);
    p.push(ret(DENY));
    p[branch].jf = u8::try_from(p.len() - branch - 1).unwrap();
}

fn require(p: &mut Vec<libc::sock_filter>, index: u32, value: u32) {
    p.push(argument(index));
    p.push(equal(value, 1, 0));
    p.push(ret(DENY));
}

fn allow_values(p: &mut Vec<libc::sock_filter>, values: &[u32]) {
    for &value in values {
        p.push(equal(value, 0, 1));
        p.push(ret(libc::SECCOMP_RET_ALLOW));
    }
}

fn statement(code: u32, k: u32) -> libc::sock_filter {
    libc::sock_filter {
        code: code as u16,
        jt: 0,
        jf: 0,
        k,
    }
}

fn jump(code: u32, k: u32, jt: u8, jf: u8) -> libc::sock_filter {
    libc::sock_filter {
        code: code as u16,
        jt,
        jf,
        k,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn unconditional_calls_do_not_include_privileged_operations() {
        let filter = Filter::new(10, None, false);
        let calls = HOST_CALLS.len() + RUNTIME_CALLS.len();
        for call in [
            libc::SYS_ioctl,
            libc::SYS_mknodat,
            libc::SYS_iopl,
            libc::SYS_ioperm,
            libc::SYS_socket,
            libc::SYS_bind,
            libc::SYS_setsockopt,
            libc::SYS_close,
            libc::SYS_fcntl,
        ] {
            assert!(!HOST_CALLS.contains(&call) && !RUNTIME_CALLS.contains(&call));
        }
        let program = &filter.program;
        assert!(program.len() > 4 + calls * 2 + 1);
        assert_eq!(
            program[0].code as u32,
            libc::BPF_LD | libc::BPF_W | libc::BPF_ABS
        );
        assert_eq!(program[0].k, ARCH_OFFSET);
        assert_eq!(
            program[1].code as u32,
            libc::BPF_JMP | libc::BPF_JEQ | libc::BPF_K
        );
        assert_eq!(program[1].k, AUDIT_ARCH_X86_64);
        assert_eq!((program[1].jt, program[1].jf), (1, 0));
        assert_eq!(program[2].k, libc::SECCOMP_RET_KILL_PROCESS);
        assert_eq!(program[3].k, NR_OFFSET);
        // Hot argument-filtered dispatch begins immediately with SYS_ioctl.
        assert_eq!(program[4].k, libc::SYS_ioctl as u32);
        let unconditional_start = program.len() - 1 - calls * 2;
        assert!(unconditional_start > 4);
        for (index, &call) in HOST_CALLS.iter().chain(RUNTIME_CALLS).enumerate() {
            let compare = &program[unconditional_start + index * 2];
            let allow = &program[unconditional_start + index * 2 + 1];
            assert_eq!(
                compare.code as u32,
                libc::BPF_JMP | libc::BPF_JEQ | libc::BPF_K
            );
            assert_eq!(compare.k, call as u32);
            assert_eq!((compare.jt, compare.jf), (0, 1));
            assert_eq!(allow.k, libc::SECCOMP_RET_ALLOW);
        }
        assert_eq!(program.last().unwrap().k, libc::SECCOMP_RET_KILL_PROCESS);
    }

    #[test]
    fn ioctl_scope_and_packet_opt_in() {
        use gflux_abi::abi::{GUEST_REQUESTS, REGISTER_RAM};

        // Closed fds distinguish a policy rejection from kernel dispatch
        // without opening any real device or requesting network privileges.
        let device = i32::MAX;
        let other = device - 1;
        for network in [false, true] {
            let filter = Filter::new(device, None, network);
            // SAFETY: the child installs the real filter and exits without
            // running the test harness or touching any shared test state.
            let child = unsafe { libc::fork() };
            assert!(child >= 0);
            if child == 0 {
                if filter.install().is_err() {
                    unsafe { libc::_exit(1) };
                }
                let error = |nr: libc::c_long, fd: i32, arg: u32| unsafe {
                    libc::syscall(nr, fd, arg, 0, 0, 0, 0);
                    *libc::__errno_location()
                };
                let ioctl = |fd, cmd| error(libc::SYS_ioctl, fd, cmd);
                let ok = GUEST_REQUESTS.iter().all(|&cmd| {
                    ioctl(device, cmd) == libc::EBADF && ioctl(other, cmd) == libc::EPERM
                }) && ioctl(device, REGISTER_RAM) == libc::EPERM
                    && ioctl(device, libc::TCGETS as u32) == libc::EPERM
                    && ioctl(other, libc::TCGETS as u32) == libc::EBADF
                    && ioctl(other, libc::SIOCGIFINDEX as u32)
                        == if network { libc::EBADF } else { libc::EPERM }
                    && error(libc::SYS_fcntl, device, libc::F_DUPFD_CLOEXEC as u32) == libc::EPERM
                    && error(libc::SYS_close, device, 0) == libc::EPERM
                    && error(libc::SYS_close, other, 0) == libc::EBADF
                    && error(libc::SYS_socket, libc::AF_INET, libc::SOCK_STREAM as u32)
                        == libc::EPERM
                    && error(libc::SYS_socket, libc::AF_PACKET, libc::SOCK_DGRAM as u32)
                        == libc::EPERM;
                unsafe { libc::_exit(i32::from(!ok)) };
            }
            let mut status = 0;
            assert_eq!(unsafe { libc::waitpid(child, &mut status, 0) }, child);
            assert_eq!(status, 0, "packet_network={network}");
        }
    }

    #[test]
    fn ring_and_device_node_policy() {
        let ring = i32::MAX;
        let filter = Filter::new(10, Some(ring), false);
        // SAFETY: the child checks the filter on closed fds and a null
        // pathname. No real device, file or ring is used.
        let pid = unsafe { libc::fork() };
        assert!(pid >= 0);
        if pid == 0 {
            if filter.install().is_err() {
                unsafe { libc::_exit(1) };
            }
            let error = |nr: libc::c_long, a: u32, b: u32, c: u32| unsafe {
                libc::syscall(nr, ring, a, b, c, 0, 0);
                *libc::__errno_location()
            };
            let ok = error(libc::SYS_close, 0, 0, 0) == libc::EPERM
                && error(libc::SYS_fcntl, libc::F_SETFL as u32, 0, 0) == libc::EPERM
                && error(libc::SYS_io_uring_enter, 2, 0, 0) == libc::EPERM
                && error(libc::SYS_io_uring_enter, 1, 1, 0) == libc::EPERM
                && error(libc::SYS_io_uring_enter, 1, 0, 1) == libc::EPERM
                && error(libc::SYS_mknodat, 0, libc::S_IFCHR | 0o600, 0) == libc::EPERM
                && error(libc::SYS_mknodat, 0, libc::S_IFBLK | 0o600, 0) == libc::EPERM;
            unsafe { libc::_exit(i32::from(!ok)) };
        }
        let mut status = 0;
        assert_eq!(unsafe { libc::waitpid(pid, &mut status, 0) }, pid);
        assert_eq!(status, 0);
    }

    #[test]
    fn installs_and_kills_an_unlisted_call() {
        // Use a closed descriptor so the allowed enter reaches the kernel
        // without invoking any real ring operation.
        let ring_fd = i32::MAX;
        let filter = Filter::new(10, Some(ring_fd), false);
        for (call, fd, killed) in [
            (libc::SYS_getpid, 0, false),
            (libc::SYS_getppid, 0, true),
            // Guest cgroup device policy never needs the host BPF syscall.
            (libc::SYS_bpf, 0, true),
            (libc::SYS_io_uring_enter, ring_fd, false),
            (libc::SYS_io_uring_enter, ring_fd - 1, true),
            (libc::SYS_io_uring_setup, 0, true),
            (libc::SYS_io_uring_register, ring_fd, true),
        ] {
            let child = unsafe { libc::fork() };
            assert!(child >= 0);
            if child == 0 {
                // Only raw system calls run after install; every one of them
                // must be in the allowlist.
                if filter.install().is_ok() {
                    let result = unsafe { libc::syscall(call, fd, 1, 0, 0, 0, 0) };
                    let status = if call == libc::SYS_io_uring_enter {
                        i32::from(result != -1)
                    } else {
                        i32::from(result <= 0)
                    };
                    unsafe { libc::syscall(libc::SYS_exit_group, status) };
                }
                unsafe { libc::syscall(libc::SYS_exit_group, 2) };
            }
            let mut status = 0;
            assert_eq!(unsafe { libc::waitpid(child, &mut status, 0) }, child);
            if killed {
                assert!(libc::WIFSIGNALED(status), "{status}");
                assert_eq!(libc::WTERMSIG(status), libc::SIGSYS);
            } else {
                assert_eq!(libc::WEXITSTATUS(status), 0);
            }
        }
    }
}
