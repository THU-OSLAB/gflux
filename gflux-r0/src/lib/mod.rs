#![no_std]

pub mod abi;
pub mod address_space;
pub mod context;
pub mod cpu_alloc;
pub mod device_irq;
pub mod elf;
pub mod layout;
pub mod mailbox;
pub mod mm;
pub mod mpk;
pub mod notify;
pub mod paging;
pub mod pci;
pub mod pcid;
pub mod return_path;
pub mod rtc;
pub mod sync;
pub mod timer;

// Pure diagnostic math is tested on the host without linking the R0 binary.
#[cfg(test)]
#[path = "../perf/stats.rs"]
mod perf_stats;

pub mod boot_manifest;
pub mod console_ring;
