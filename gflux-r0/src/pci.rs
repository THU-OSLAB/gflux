//! PCI configuration mechanism #1 stays in R0. R3 sees only admitted endpoints.
use core::arch::asm;
use core::cell::UnsafeCell;
use core::sync::atomic::{AtomicBool, Ordering};
use gflux_r0::pci::{Device, EINVAL, MAX_DEVICES, access_mask, transport_id};

struct Inventory {
    devices: [Device; MAX_DEVICES],
    count: usize,
}
struct LockedInventory(UnsafeCell<Inventory>);
// Every access is serialized by LOCK; hardware CF8/CFC is in the same region.
unsafe impl Sync for LockedInventory {}
static INVENTORY: LockedInventory = LockedInventory(UnsafeCell::new(Inventory {
    devices: [Device::EMPTY; MAX_DEVICES],
    count: 0,
}));
static LOCK: AtomicBool = AtomicBool::new(false);

struct Guard;
impl Guard {
    fn lock() -> Self {
        while LOCK
            .compare_exchange_weak(false, true, Ordering::Acquire, Ordering::Relaxed)
            .is_err()
        {
            crate::smp::poll_tlb_request();
            core::hint::spin_loop();
        }
        Self
    }
}
impl Drop for Guard {
    fn drop(&mut self) {
        LOCK.store(false, Ordering::Release);
    }
}

fn select(devfn: u8, offset: usize) {
    let address = 0x8000_0000u32 | u32::from(devfn) << 8 | (offset as u32 & 0xfc);
    unsafe {
        asm!("out dx, eax", in("dx") 0xcf8u16, in("eax") address, options(nostack, preserves_flags));
    }
}
fn read32(devfn: u8, offset: usize) -> u32 {
    select(devfn, offset);
    let value;
    unsafe {
        asm!("in eax, dx", in("dx") 0xcfcu16, out("eax") value, options(nostack, preserves_flags));
    }
    value
}
fn write32(devfn: u8, offset: usize, value: u32) {
    select(devfn, offset);
    unsafe {
        asm!("out dx, eax", in("dx") 0xcfcu16, in("eax") value, options(nostack, preserves_flags));
    }
}
fn command(devfn: u8, value: u16) {
    write16(devfn, 4, value);
}
fn write16(devfn: u8, offset: usize, value: u16) {
    select(devfn, offset);
    unsafe {
        asm!("out dx, ax", in("dx") 0xcfcu16 + (offset & 2) as u16, in("ax") value, options(nostack, preserves_flags));
    }
}

pub fn initialize() {
    let _guard = Guard::lock();
    let inventory = unsafe { &mut *INVENTORY.0.get() };
    assert_eq!(inventory.count, 0);
    for devfn in 0..=255u8 {
        if !transport_id(read32(devfn, 0)) {
            continue;
        }
        let mut config = [0; 64];
        // At boot no driver has programmed PCI_CFG's indirect BAR window.
        for (index, value) in config.iter_mut().enumerate() {
            *value = read32(devfn, index * 4);
        }
        if (config[3] >> 16) & 0x7f != 0 {
            continue;
        }
        // Firmware resources are frozen before any Linux DMA can start.
        command(devfn, 0x400);
        config[1] = (config[1] & 0xffff_0000) | 0x400;
        let mut masks = [0; 6];
        for (bar, mask) in masks.iter_mut().enumerate() {
            let offset = 0x10 + bar * 4;
            write32(devfn, offset, u32::MAX);
            *mask = read32(devfn, offset);
            write32(devfn, offset, config[4 + bar]);
        }
        let device = match Device::new(devfn, config, masks) {
            Ok(device) => device,
            Err(error) => {
                crate::println!(
                    "[gflux-r0] PCI hostfs rejected: devfn={:#x} error={}",
                    devfn,
                    error
                );
                continue;
            }
        };
        if inventory.count == MAX_DEVICES {
            crate::println!("[gflux-r0] PCI hostfs rejected: inventory full");
            continue;
        }
        inventory.devices[inventory.count] = device;
        inventory.count += 1;
        crate::println!(
            "[gflux-r0] PCI hostfs admitted: 00:{:02x}.{} BARs={:x?}",
            devfn >> 3,
            devfn & 7,
            &config[4..10]
        );
    }
    crate::println!("[gflux-r0] PCI inventory ready: hostfs={}", inventory.count);
}

/// BDF is bus<<8|devfn, access is offset<<8|width. Arguments are scalar only.
pub fn service(write: bool, bdf: u64, access: u64, value: u64) -> i64 {
    let offset = (access >> 8) as usize;
    let width = (access & 255) as usize;
    if bdf > 255
        || access > 0xffff
        || value > u32::MAX as u64
        || access_mask(offset, width).is_err()
    {
        return EINVAL;
    }
    let _guard = Guard::lock();
    let inventory = unsafe { &mut *INVENTORY.0.get() };
    let count = inventory.count;
    let Some(device) = inventory.devices[..count]
        .iter_mut()
        .find(|d| u64::from(d.devfn) == bdf)
    else {
        return -19;
    };
    if !write {
        return device
            .read(offset, width)
            .map_or_else(|error| error, i64::from);
    }
    match device.write(offset, width, value as u32) {
        Ok(true) => {
            write16(device.devfn, offset, value as u16);
            0
        }
        Ok(false) => 0,
        Err(error) => error,
    }
}

pub fn msix_layout(bdf: u64) -> Option<gflux_r0::pci::MsixLayout> {
    let _guard = Guard::lock();
    let inventory = unsafe { &*INVENTORY.0.get() };
    inventory.devices[..inventory.count]
        .iter()
        .find(|device| u64::from(device.devfn) == bdf)?
        .msix_layout()
        .ok()
        .flatten()
}

pub fn msix_address(address: u64, size: u64) -> Option<(u8, gflux_r0::pci::MsixLayout)> {
    let _guard = Guard::lock();
    let inventory = unsafe { &*INVENTORY.0.get() };
    inventory.devices[..inventory.count]
        .iter()
        .find_map(|device| {
            let layout = device.msix_layout().ok().flatten()?;
            layout
                .contains(address, size)
                .then_some((device.devfn, layout))
        })
}

pub fn check_mmio(address: u64, size: u64) -> i64 {
    let _guard = Guard::lock();
    let inventory = unsafe { &*INVENTORY.0.get() };
    if inventory.devices[..inventory.count]
        .iter()
        .any(|device| device.direct_mmio_allowed(address, size))
    {
        0
    } else {
        gflux_r0::pci::EPERM
    }
}
