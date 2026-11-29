//! Software notification bitmap allocation.
include!(concat!(env!("OUT_DIR"), "/notify.rs"));

const _: () = assert!(NOTIFY_DEVICE_BASE as usize + NOTIFY_DEVICE_COUNT <= NOTIFY_BITS);
const _: () = assert!(NOTIFY_BITS == u64::BITS as usize);
const _: () = assert!(NOTIFY_TIMER < NOTIFY_IPI_BASE);
const _: () = assert!(NOTIFY_IPI_BASE < NOTIFY_CONSOLE && NOTIFY_CONSOLE < NOTIFY_DEVICE_BASE);
