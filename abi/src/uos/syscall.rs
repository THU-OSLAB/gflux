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
        for raw in 1..=SYSCALL_MAX_OPCODE {
            assert!(Syscall::try_from(raw).is_ok());
        }
        for raw in [0, SYSCALL_MAX_OPCODE + 1, u64::MAX] {
            assert_eq!(Syscall::try_from(raw), Err(()));
        }
        assert_eq!(SYSCALL_MAX_OPCODE, Syscall::Post as u64);
    }
}
