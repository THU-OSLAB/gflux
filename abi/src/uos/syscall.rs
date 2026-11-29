//! Guest request numbers and operation argument constants.
include!(concat!(env!("OUT_DIR"), "/syscall.rs"));
include!(concat!(env!("OUT_DIR"), "/syscall_registry.rs"));

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn operation_registry_roundtrips_and_rejects_holes() {
        for &operation in ALL_SYSCALLS {
            assert_eq!(Syscall::try_from(operation as u64), Ok(operation));
        }
        let last_ordinary = ALL_SYSCALLS[ALL_SYSCALLS.len() - 2] as u64;
        for raw in 1..=last_ordinary {
            assert!(Syscall::try_from(raw).is_ok());
        }
        for raw in (last_ordinary + 1..SYSCALL_MAX_OPCODE).chain([
            0,
            SYSCALL_MAX_OPCODE + 1,
            super::super::abi::HOST_SYSCALL_TAG,
            u64::MAX,
        ]) {
            assert_eq!(Syscall::try_from(raw), Err(()));
        }
        assert_eq!(SYSCALL_MAX_OPCODE, Syscall::NotifySend as u64);
    }
}
