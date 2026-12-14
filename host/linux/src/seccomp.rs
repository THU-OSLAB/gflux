//! Host system-call allowlist installed before the guest starts.
//!
//! The guest kernel issues host system calls in this process through
//! `asm/host_call.h`; after installation the runtime itself also makes libc
//! and pthread calls. The classic BPF program admits exactly those calls and
//! kills the process for every other number.

use std::io;

/// `AUDIT_ARCH_X86_64` from `linux/audit.h`: EM_X86_64, 64-bit, little endian.
const AUDIT_ARCH_X86_64: u32 = 0xc000_003e;

/// Offsets in `struct seccomp_data`.
const NR_OFFSET: u32 = 0;
const ARCH_OFFSET: u32 = 4;

/// Calls the guest kernel makes through `asm/host_call.h`. Keep this list in
/// sync with that header; it is the complete host call ABI.
const HOST_CALLS: &[libc::c_long] = &[
    libc::SYS_close,
    libc::SYS_read,
    libc::SYS_write,
    libc::SYS_preadv2,
    libc::SYS_pwritev2,
    libc::SYS_lseek,
    libc::SYS_fdatasync,
    libc::SYS_fsync,
    libc::SYS_ftruncate,
    libc::SYS_fallocate,
    libc::SYS_ioctl,
    libc::SYS_fcntl,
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
    libc::SYS_mknodat,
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
    libc::SYS_socket,
    libc::SYS_bind,
    libc::SYS_setsockopt,
    libc::SYS_recvfrom,
    libc::SYS_munmap,
    libc::SYS_madvise, // release free guest RAM and unused libc heap pages
    libc::SYS_geteuid,
    libc::SYS_getegid,
    libc::SYS_prctl,
    libc::SYS_iopl,
    libc::SYS_ioperm,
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
    libc::SYS_mprotect,     // commit a new glibc arena heap
    libc::SYS_memfd_create, // back guest RAM with one memory file
    libc::SYS_mremap,       // grow an mmap-backed allocation on realloc
];

/// One filter program that every host thread inherits.
pub struct Filter {
    program: Vec<libc::sock_filter>,
}

impl Filter {
    pub fn new(ring: Option<libc::c_int>) -> Self {
        let count = HOST_CALLS.len() + RUNTIME_CALLS.len();
        let mut program = Vec::with_capacity(4 + count * 2 + 1);
        // Reject any syscall made under another ABI (for example x32) before
        // looking at its number.
        program.push(statement(
            libc::BPF_LD | libc::BPF_W | libc::BPF_ABS,
            ARCH_OFFSET,
        ));
        program.push(jump(
            libc::BPF_JMP | libc::BPF_JEQ | libc::BPF_K,
            AUDIT_ARCH_X86_64,
            1,
            0,
        ));
        program.push(statement(
            libc::BPF_RET | libc::BPF_K,
            libc::SECCOMP_RET_KILL_PROCESS,
        ));
        program.push(statement(
            libc::BPF_LD | libc::BPF_W | libc::BPF_ABS,
            NR_OFFSET,
        ));
        for &call in HOST_CALLS.iter().chain(RUNTIME_CALLS) {
            program.push(jump(
                libc::BPF_JMP | libc::BPF_JEQ | libc::BPF_K,
                call as u32,
                0,
                1,
            ));
            program.push(statement(
                libc::BPF_RET | libc::BPF_K,
                libc::SECCOMP_RET_ALLOW,
            ));
        }
        // Admit enter only for the descriptor restricted before guest startup.
        if let Some(fd) = ring {
            let arg0 = std::mem::offset_of!(libc::seccomp_data, args) as u32;
            program.push(jump(
                libc::BPF_JMP | libc::BPF_JEQ | libc::BPF_K,
                libc::SYS_io_uring_enter as u32,
                0,
                3,
            ));
            program.push(statement(libc::BPF_LD | libc::BPF_W | libc::BPF_ABS, arg0));
            program.push(jump(
                libc::BPF_JMP | libc::BPF_JEQ | libc::BPF_K,
                fd as u32,
                0,
                1,
            ));
            program.push(statement(
                libc::BPF_RET | libc::BPF_K,
                libc::SECCOMP_RET_ALLOW,
            ));
        }
        program.push(statement(
            libc::BPF_RET | libc::BPF_K,
            libc::SECCOMP_RET_KILL_PROCESS,
        ));
        Self { program }
    }

    /// Install the program on every host thread with `TSYNC`. All threads must
    /// already exist; the caller must not enter the guest if this fails.
    pub fn install(&self) -> io::Result<()> {
        let filter = libc::sock_fprog {
            len: self.program.len() as libc::c_ushort,
            filter: self.program.as_ptr() as *mut libc::sock_filter,
        };
        if unsafe { libc::syscall(libc::SYS_prctl, libc::PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) } != 0 {
            let error = io::Error::last_os_error();
            return Err(io::Error::new(
                error.kind(),
                format!("prctl(PR_SET_NO_NEW_PRIVS): {error}"),
            ));
        }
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
    fn program_covers_exactly_the_allowlist() {
        let filter = Filter::new(None);
        let calls = HOST_CALLS.len() + RUNTIME_CALLS.len();
        let program = &filter.program;
        assert_eq!(program.len(), 4 + calls * 2 + 1);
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
        for (index, &call) in HOST_CALLS.iter().chain(RUNTIME_CALLS).enumerate() {
            let compare = &program[4 + index * 2];
            let allow = &program[5 + index * 2];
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
    fn installs_and_kills_an_unlisted_call() {
        // Use a closed descriptor so the allowed enter reaches the kernel
        // without invoking any real ring operation.
        let ring_fd = i32::MAX;
        let filter = Filter::new(Some(ring_fd));
        for (call, fd, killed) in [
            (libc::SYS_getpid, 0, false),
            (libc::SYS_getppid, 0, true),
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
                    let result = unsafe { libc::syscall(call, fd, 0, 0, 0, 0, 0) };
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
