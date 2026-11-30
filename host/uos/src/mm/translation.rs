//! Runtime page translation and authenticated guest buffers.
#[cfg(any(debug_assertions, feature = "trusted-checks"))]
use core::ptr::read_unaligned;
use core::ptr::{read_volatile, write_volatile};

use super::layout::{PAGE_SIZE, VMALLOC_END, VMALLOC_START, kernel_physical, physical_pointer};
use super::paging::{ADDRESS_MASK, HUGE, NO_EXECUTE as NX, PRESENT, USER, WRITABLE};

unsafe extern "C" {
    static pml4_table: u64;
}

pub fn host_root() -> u64 {
    kernel_physical(core::ptr::addr_of!(pml4_table) as u64)
}

pub fn kernel_root() -> u64 {
    crate::instance::kernel_root()
}

pub fn pt_frame(frame: u64) -> bool {
    crate::instance::current().is_some_and(|i| i.memory().pt_frame(frame))
}

pub fn adopt_kernel_root(root: u64) -> bool {
    crate::instance::current().is_some_and(|i| i.memory().adopt(root))
}

/// The image and allocated memory pool use the biased guest direct map. Validate
/// every leaf, not merely the arena bounds, before host touches a CPL3 buffer.
pub fn user_range(address: u64, length: u64, writable: bool, executable: bool) -> bool {
    let Some(end) = address.checked_add(length) else {
        return false;
    };
    if length == 0
        || !(shared_span(address, end) || (address >= VMALLOC_START && end <= VMALLOC_END))
    {
        return false;
    }
    if writable && !crate::instance::image::pages::prepare_range(address, length) {
        return false;
    }
    let mut page = address & !(PAGE_SIZE - 1);
    while page < end {
        let Some(leaf) = user_leaf(page) else {
            return false;
        };
        if leaf & (PRESENT | USER) != PRESENT | USER
            || (writable && leaf & WRITABLE == 0)
            || (executable && leaf & NX != 0)
        {
            return false;
        }
        page += PAGE_SIZE;
    }
    true
}

fn user_leaf(address: u64) -> Option<u64> {
    user_translation(address).map(|(flags, _)| flags)
}

pub(crate) fn user_translation(address: u64) -> Option<(u64, u64)> {
    translate_root(kernel_root(), address)
}

pub(crate) fn translate_root(table: u64, address: u64) -> Option<(u64, u64)> {
    walk(table, address, |_| true)
}

pub(crate) fn switcher_page(memory: &crate::instance::InstanceMemory, address: u64) -> Option<u64> {
    let end = address.checked_add(PAGE_SIZE)?;
    if !memory.shared_span(address, end)
        || !crate::instance::image::pages::prepare_range(address, PAGE_SIZE)
    {
        return None;
    }
    let (flags, physical) = walk(memory.root(), address, |table| memory.pt_frame(table))?;
    (flags & WRITABLE != 0 && memory.owns_ram_page(physical))
        .then(|| crate::mm::layout::direct_address(physical))
}

fn walk(mut table: u64, address: u64, allow: impl Fn(u64) -> bool) -> Option<(u64, u64)> {
    let mut writable = true;
    let mut nx = false;
    for shift in [39, 30, 21, 12] {
        if !allow(table) {
            return None;
        }
        let entry = unsafe {
            read_volatile(physical_pointer::<u64>(table).add(((address >> shift) & 511) as usize))
        };
        if entry & (PRESENT | USER) != PRESENT | USER {
            return None;
        }
        writable &= entry & WRITABLE != 0;
        nx |= entry & NX != 0;
        if shift == 12 || (shift != 39 && entry & HUGE != 0) {
            let offset_mask = (1_u64 << shift) - 1;
            return Some((
                (entry & !(WRITABLE | NX))
                    | if writable { WRITABLE } else { 0 }
                    | if nx { NX } else { 0 },
                (entry & ADDRESS_MASK & !offset_mask) | (address & offset_mask),
            ));
        }
        table = entry & ADDRESS_MASK;
    }
    None
}

#[cfg(any(debug_assertions, feature = "trusted-checks"))]
fn kernel_buffer_range(address: u64, length: usize) -> bool {
    address.checked_add(length as u64).is_some_and(|end| {
        shared_span(address, end) || (address >= VMALLOC_START && end <= VMALLOC_END)
    })
}

fn shared_span(address: u64, end: u64) -> bool {
    crate::instance::current().is_some_and(|i| i.memory().shared_span(address, end))
}

#[cfg(any(debug_assertions, feature = "trusted-checks"))]
fn physical_shared_range(address: u64, end: u64) -> bool {
    crate::instance::current().is_some_and(|i| i.memory().physical_span(address, end))
}

/// Copy an authenticated gflux-domain buffer. guest and host are the same TCB.
///
/// # Safety
/// The caller must authenticate the gflux domain (or use a previously registered
/// kernel-owned object). guest must keep the whole buffer mapped, readable and
/// stable until the operation finishes; App pointers require guest uaccess first.
/// The destination must not overlap the source. Diagnostic builds retain the
/// software walk; it is not a substitute for this lifetime contract.
pub unsafe fn copy_from_kernel_buffer(address: u64, output: &mut [u8]) -> bool {
    #[cfg(any(debug_assertions, feature = "trusted-checks"))]
    {
        checked_copy_from_kernel_buffer(address, output)
    }

    #[cfg(not(any(debug_assertions, feature = "trusted-checks")))]
    {
        unsafe { copy_kernel_bytes(address as *const u8, output.as_mut_ptr(), output.len()) };
        true
    }
}

/// Publish to a gflux-domain buffer under the same ownership contract as read.
///
/// # Safety
/// The authenticated/registered destination must be writable, nonoverlapping
/// with input and kept mapped/exclusively owned through this operation.
pub unsafe fn copy_to_kernel_buffer(address: u64, input: &[u8]) -> bool {
    #[cfg(any(debug_assertions, feature = "trusted-checks"))]
    {
        checked_copy_to_kernel_buffer(address, input)
    }

    #[cfg(not(any(debug_assertions, feature = "trusted-checks")))]
    {
        unsafe { copy_kernel_bytes(input.as_ptr(), address as *mut u8, input.len()) };
        true
    }
}

#[cfg(not(any(debug_assertions, feature = "trusted-checks")))]
unsafe fn copy_kernel_bytes(source: *const u8, destination: *mut u8, length: usize) {
    // Preserve explicit loads/stores of cross-domain memory. No software
    // translation is needed: kernel mappings are shared by all guest roots.
    if (source as usize | destination as usize | length).is_multiple_of(8) {
        for index in 0..length / 8 {
            unsafe {
                write_volatile(
                    destination.cast::<u64>().add(index),
                    read_volatile(source.cast::<u64>().add(index)),
                )
            };
        }
    } else {
        for index in 0..length {
            unsafe { write_volatile(destination.add(index), read_volatile(source.add(index))) };
        }
    }
}

#[cfg(any(debug_assertions, feature = "trusted-checks"))]
fn checked_copy_from_kernel_buffer(address: u64, output: &mut [u8]) -> bool {
    if !kernel_buffer_range(address, output.len()) {
        return false;
    }
    let mut done = 0;
    while done < output.len() {
        let current = address + done as u64;
        let Some((_, physical)) = user_translation(current) else {
            return false;
        };
        let count = (output.len() - done).min((PAGE_SIZE - (current & (PAGE_SIZE - 1))) as usize);
        if !physical
            .checked_add(count as u64)
            .is_some_and(|end| physical_shared_range(physical, end))
        {
            return false;
        }
        if physical.is_multiple_of(8) && count.is_multiple_of(8) {
            for index in 0..count / 8 {
                let word = unsafe { read_volatile(physical_pointer::<u64>(physical).add(index)) };
                output[done + index * 8..done + index * 8 + 8].copy_from_slice(&word.to_ne_bytes());
            }
        } else {
            for index in 0..count {
                output[done + index] =
                    unsafe { read_volatile(physical_pointer::<u8>(physical + index as u64)) };
            }
        }
        done += count;
    }
    true
}

#[cfg(any(debug_assertions, feature = "trusted-checks"))]
fn checked_copy_to_kernel_buffer(address: u64, input: &[u8]) -> bool {
    if !kernel_buffer_range(address, input.len()) {
        return false;
    }
    let mut done = 0;
    while done < input.len() {
        let current = address + done as u64;
        let Some((flags, physical)) = user_translation(current) else {
            return false;
        };
        let count = (input.len() - done).min((PAGE_SIZE - (current & (PAGE_SIZE - 1))) as usize);
        if flags & WRITABLE == 0
            || !physical
                .checked_add(count as u64)
                .is_some_and(|end| physical_shared_range(physical, end))
        {
            return false;
        }
        // host's task-owned exception context is a long aligned snapshot.
        // Keep volatile stores to the checked physical backing, but publish
        // aligned runs a word at a time instead of one byte at a time.
        if physical.is_multiple_of(8) && count.is_multiple_of(8) {
            let source = unsafe { input.as_ptr().add(done) };
            let destination = physical_pointer::<u64>(physical);
            for index in 0..count / 8 {
                let word = unsafe { read_unaligned(source.add(index * 8).cast::<u64>()) };
                unsafe { write_volatile(destination.add(index), word) };
            }
        } else {
            for index in 0..count {
                unsafe {
                    write_volatile(
                        physical_pointer::<u8>(physical + index as u64),
                        input[done + index],
                    )
                };
            }
        }
        done += count;
    }
    true
}

// Convert cross-CPU permanent kernel registrations to supervisor aliases.
pub fn permanent_pointer(address: u64) -> Option<u64> {
    if !crate::instance::image::pages::prepare_range(address, 1) {
        return None;
    }
    let (_, physical) = user_translation(address)?;
    Some(crate::mm::layout::direct_address(physical))
}
