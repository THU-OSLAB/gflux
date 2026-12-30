//! Set up one restricted file I/O ring before installing the system call filter.
use linux_raw_sys::io_uring::{
    IORING_FEAT_SINGLE_MMAP, IORING_SETUP_R_DISABLED, io_uring_op::*, io_uring_params,
    io_uring_register_op::*, io_uring_register_restriction_op::*, io_uring_restriction,
    io_uring_sqe_flags_bit::IOSQE_ASYNC_BIT,
};
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};

pub(crate) struct Ring {
    pub fd: OwnedFd,
    pub params: io_uring_params,
}

impl Ring {
    pub fn new() -> io::Result<Self> {
        // SAFETY: The kernel UAPI structures contain only integers and unions of integers.
        let mut params: io_uring_params = unsafe { std::mem::zeroed() };
        params.flags = IORING_SETUP_R_DISABLED;
        // SAFETY: `params` is a valid writable `io_uring_params` UAPI struct.
        let raw = unsafe { libc::syscall(libc::SYS_io_uring_setup, 32, &mut params) };
        if raw < 0 {
            return Err(io::Error::last_os_error());
        }
        // SAFETY: setup returned a fresh descriptor owned by this process.
        let fd = unsafe { OwnedFd::from_raw_fd(raw as i32) };
        if params.features & IORING_FEAT_SINGLE_MMAP == 0 {
            return Err(io::Error::from_raw_os_error(libc::EOPNOTSUPP));
        }

        // Only permit the file operations already available to the guest.
        // In particular, no fixed files, linked requests or skipped completions.
        const OPS: [linux_raw_sys::io_uring::io_uring_op; 5] = [
            IORING_OP_OPENAT,
            IORING_OP_READV,
            IORING_OP_WRITEV,
            IORING_OP_FSYNC,
            IORING_OP_FALLOCATE,
        ];
        // SAFETY: `io_uring_restriction` is a POD UAPI struct of integer fields/unions.
        let mut rules: [io_uring_restriction; OPS.len() + 1] = unsafe { std::mem::zeroed() };
        rules[0].opcode = IORING_RESTRICTION_SQE_FLAGS_ALLOWED as u16;
        rules[0].__bindgen_anon_1.sqe_flags = 1 << IOSQE_ASYNC_BIT as u8;
        for (rule, op) in rules[1..].iter_mut().zip(OPS) {
            rule.opcode = IORING_RESTRICTION_SQE_OP as u16;
            rule.__bindgen_anon_1.sqe_op = op as u8;
        }
        for (op, arg, count) in [
            (IORING_REGISTER_RESTRICTIONS, rules.as_ptr(), rules.len()),
            (IORING_REGISTER_ENABLE_RINGS, std::ptr::null(), 0),
        ] {
            // SAFETY: `fd` is a live io_uring fd and `(arg, count)` match `op`.
            if unsafe {
                libc::syscall(
                    libc::SYS_io_uring_register,
                    fd.as_raw_fd(),
                    op as u32,
                    arg,
                    count,
                )
            } < 0
            {
                return Err(io::Error::last_os_error());
            }
        }
        Ok(Self { fd, params })
    }
}
