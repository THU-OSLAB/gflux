//! Install the manager-compiled classic BPF program on the application child.
use crate::syscall::check;
use std::io;

pub fn install(program: &[u64]) -> io::Result<()> {
    if program.is_empty() {
        return Ok(());
    }
    let filter = libc::sock_fprog {
        len: program.len().try_into().map_err(io::Error::other)?,
        filter: program.as_ptr().cast::<libc::sock_filter>().cast_mut(),
    };
    // SAFETY: the aligned program slice and filter descriptor remain live until
    // the guest kernel copies and verifies the entire classic BPF program.
    check(
        unsafe {
            libc::syscall(
                libc::SYS_seccomp,
                libc::SECCOMP_SET_MODE_FILTER,
                0u32,
                &filter,
            )
        },
        "install seccomp filter",
    )?;
    Ok(())
}
