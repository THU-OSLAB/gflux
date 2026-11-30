//! Guest event vector numbers carried in the switcher's pending bitmap.
include!(concat!(env!("OUT_DIR"), "/event.rs"));

const _: () = assert!(EVENT_DEVICE_BASE as usize + EVENT_DEVICE_COUNT <= EVENT_BITS);
const _: () = assert!(EVENT_BITS == u64::BITS as usize);
const _: () = assert!(EVENT_TIMER < EVENT_IPI_BASE);
const _: () = assert!(EVENT_IPI_BASE < EVENT_CONSOLE && EVENT_CONSOLE < EVENT_DEVICE_BASE);
