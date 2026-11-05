//! Device I/O, console queues and the pinned sidecar loop.
pub(crate) mod console;
pub(crate) mod console_ring;
pub(crate) mod device_irq;
pub(crate) mod irq_routes;
pub(crate) mod pci;
pub(crate) mod pci_config;
pub(crate) mod rtc;
pub(crate) mod rtc_calendar;
pub(crate) mod serial;
