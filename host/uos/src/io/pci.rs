//! PCI configuration mechanism #1 stays in host. guest sees only admitted endpoints.
use crate::io::pci_config::{Device, EINVAL, MAX_DEVICES, access_mask, transport_id};
use crate::sync::lock::SpinLock;
use core::arch::asm;

struct Inventory {
    devices: [Device; MAX_DEVICES],
    count: usize,
}
// The guard protects both the inventory and the CF8/CFC selector transaction.
static INVENTORY: SpinLock<Inventory> = SpinLock::new(Inventory {
    devices: [Device::EMPTY; MAX_DEVICES],
    count: 0,
});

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
    let mut inventory = INVENTORY.lock_with(crate::mm::shootdown::poll_tlb_request);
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
                    "[gflux-uos] PCI endpoint rejected: devfn={:#x} error={} BARs={:x?} masks={:x?}",
                    devfn,
                    error,
                    &config[4..10],
                    &masks
                );
                continue;
            }
        };
        if inventory.count == MAX_DEVICES {
            crate::println!("[gflux-uos] PCI endpoint rejected: inventory full");
            continue;
        }
        let index = inventory.count;
        inventory.devices[index] = device;
        inventory.count += 1;
        crate::println!(
            "[gflux-uos] PCI endpoint admitted: 00:{:02x}.{} BARs={:x?}",
            devfn >> 3,
            devfn & 7,
            &config[4..10]
        );
    }
    crate::println!(
        "[gflux-uos] PCI inventory ready: endpoints={}",
        inventory.count
    );
}

/// BDF is bus<<8|devfn, access is offset<<8|width. Arguments are scalar only.
pub fn syscall(write: bool, bdf: u64, access: u64, value: u64) -> i64 {
    let offset = (access >> 8) as usize;
    let width = (access & 255) as usize;
    if !crate::instance::pci_allowed(bdf) {
        return -19;
    }
    if bdf > 255
        || access > 0xffff
        || value > u32::MAX as u64
        || access_mask(offset, width).is_err()
    {
        return EINVAL;
    }
    let mut inventory = INVENTORY.lock_with(crate::mm::shootdown::poll_tlb_request);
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

pub fn msix_layout(bdf: u64) -> Option<crate::io::pci_config::MsixLayout> {
    if !crate::instance::pci_allowed(bdf) {
        return None;
    }
    let inventory = INVENTORY.lock_with(crate::mm::shootdown::poll_tlb_request);
    inventory.devices[..inventory.count]
        .iter()
        .find(|device| u64::from(device.devfn) == bdf)?
        .msix_layout()
        .ok()
        .flatten()
}

pub fn msix_address(address: u64, size: u64) -> Option<(u8, crate::io::pci_config::MsixLayout)> {
    let inventory = INVENTORY.lock_with(crate::mm::shootdown::poll_tlb_request);
    inventory.devices[..inventory.count]
        .iter()
        .filter(|device| crate::instance::pci_allowed(u64::from(device.devfn)))
        .find_map(|device| {
            let layout = device.msix_layout().ok().flatten()?;
            layout
                .contains(address, size)
                .then_some((device.devfn, layout))
        })
}

pub fn classify_mmio(address: u64, size: u64) -> i64 {
    let inventory = INVENTORY.lock_with(crate::mm::shootdown::poll_tlb_request);
    inventory.devices[..inventory.count]
        .iter()
        .filter(|device| crate::instance::pci_allowed(u64::from(device.devfn)))
        .find_map(|device| device.classify_mmio(address, size))
        .unwrap_or(crate::io::pci_config::EPERM)
}

/// Scalar mlx5 control registers must still exclude whole table/PBA pages.
pub fn mlx5_control_register(address: u64, width: usize) -> bool {
    let inventory = INVENTORY.lock_with(crate::mm::shootdown::poll_tlb_request);
    inventory.devices[..inventory.count].iter().any(|device| {
        crate::instance::pci_allowed(u64::from(device.devfn))
            && device.mlx5_control_register(address, width)
    })
}
