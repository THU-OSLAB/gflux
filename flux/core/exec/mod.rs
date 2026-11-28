//! Executable admission is a whole-range transaction, while residual metadata
//! is private to the owning host mm and survives fork through COW.
#[cfg(target_arch = "x86_64")]
mod records;
#[cfg(any(test, target_arch = "riscv64"))]
mod riscv;
#[cfg(target_arch = "x86_64")]
use crate::arch::rewrite as x86;

use crate::{kernel::Kernel, protection::Protection};
use gflux_abi::native;
use std::io;

// A rejected application mapping must not abort the backend on allocation
// failure. The native shared arena intentionally has a fixed process budget.
fn snapshot_buffer(bytes: usize) -> Result<Vec<u8>, usize> {
    let mut buffer = Vec::new();
    buffer.try_reserve_exact(bytes).map_err(|_| 0usize)?;
    buffer.resize(bytes, 0);
    Ok(buffer)
}

pub struct Engine<'a> {
    kernel: &'a Kernel,
    #[cfg(target_arch = "x86_64")]
    protection: &'a Protection,
    #[cfg(target_arch = "x86_64")]
    records: records::Records,
    #[cfg(target_arch = "x86_64")]
    _zero: Option<ZeroGate>,
}

impl<'a> Engine<'a> {
    pub fn new(kernel: &'a Kernel, protection: &'a Protection) -> io::Result<Self> {
        #[cfg(target_arch = "riscv64")]
        let _ = protection;
        #[cfg(target_arch = "x86_64")]
        let zero = if kernel.description().features & native::DIRECT_LIBC == 0 {
            Some(ZeroGate::publish(protection)?)
        } else {
            None
        };
        Ok(Self {
            kernel,
            #[cfg(target_arch = "x86_64")]
            protection,
            #[cfg(target_arch = "x86_64")]
            records: records::Records::new(protection)?,
            #[cfg(target_arch = "x86_64")]
            _zero: zero,
        })
    }

    /// # Safety
    /// The LibOS owns the complete mapping lifetime and serializes executable
    /// admission for its current mm. The range is writable for publication.
    pub unsafe fn admit(&self, address: usize, bytes: usize) -> Result<(), usize> {
        if bytes == 0 {
            return Ok(());
        }
        if address == 0 || address.checked_add(bytes).is_none() {
            return Err(0);
        }
        let description = self.kernel.description();
        let protected = description.features & native::MPK != 0;
        #[cfg(target_arch = "x86_64")]
        {
            if description.features & native::DIRECT_LIBC != 0 {
                return Ok(());
            }
            unsafe {
                self.records
                    .invalidate(self.kernel, address, bytes, true)
                    .map_err(|_| 0usize)?;
            }
            let mut source = snapshot_buffer(bytes)?;
            unsafe {
                std::ptr::copy_nonoverlapping(address as *const u8, source.as_mut_ptr(), bytes);
            }
            let apx = core::arch::x86_64::__cpuid_count(7, 1).edx & (1 << 21) != 0;
            let plan = x86::analyze(
                &source,
                address,
                protected,
                description.application_rights,
                apx,
            )?;
            if protected {
                let mut published = snapshot_buffer(source.len())?;
                published.copy_from_slice(&source);
                for patch in &plan {
                    published[patch.offset..patch.offset + patch.length]
                        .copy_from_slice(&patch.bytes[..patch.length]);
                }
                x86::scan(&published, description.application_rights)?;
            }
            unsafe {
                self.records
                    .apply(self.kernel, self.protection, address, &source, &plan)
                    .map_err(|_| 0usize)?;
            }
        }
        #[cfg(target_arch = "riscv64")]
        if protected {
            let mut source = snapshot_buffer(bytes)?;
            unsafe {
                std::ptr::copy_nonoverlapping(address as *const u8, source.as_mut_ptr(), bytes);
            }
            riscv::scan(&source, address)?;
        }
        Ok(())
    }

    /// # Safety
    /// Same mapping/MM transaction contract as admission. Restore requires a
    /// writable, pinned application range; discard does not touch its bytes.
    pub unsafe fn invalidate(&self, address: usize, bytes: usize, restore: bool) -> io::Result<()> {
        #[cfg(target_arch = "x86_64")]
        if self.kernel.description().features & native::DIRECT_LIBC == 0 {
            unsafe {
                self.records
                    .invalidate(self.kernel, address, bytes, restore)?;
            }
        }
        #[cfg(target_arch = "riscv64")]
        let _ = (address, bytes, restore);
        Ok(())
    }

    /// # Safety
    /// The owning mm's fault transaction protects metadata and the native
    /// signal frame for this complete operation.
    pub unsafe fn fault(
        &self,
        signal: i32,
        context: *mut std::ffi::c_void,
        comparison: *mut native::Compare64,
    ) -> i32 {
        #[cfg(target_arch = "x86_64")]
        return unsafe { self.records.fault(signal, context, comparison) };
        #[cfg(target_arch = "riscv64")]
        {
            let _ = (signal, context, comparison);
            0
        }
    }
}

#[cfg(target_arch = "x86_64")]
struct ZeroGate;
#[cfg(target_arch = "x86_64")]
impl ZeroGate {
    fn publish(protection: &Protection) -> io::Result<Self> {
        let mapped = unsafe {
            libc::mmap(
                std::ptr::null_mut(),
                4096,
                libc::PROT_READ | libc::PROT_WRITE,
                libc::MAP_PRIVATE | libc::MAP_ANONYMOUS | libc::MAP_FIXED_NOREPLACE,
                -1,
                0,
            )
        };
        if mapped == libc::MAP_FAILED {
            return Err(io::Error::last_os_error());
        }
        if !mapped.is_null() {
            unsafe {
                libc::munmap(mapped, 4096);
            }
            return Err(io::Error::other("zero gate address mismatch"));
        }
        let owner = Self;
        let trampoline = [
            0x48u8, 0x0f, 0xba, 0x2c, 0x24, 0x3f, 0xff, 0x24, 0x25, 0x10, 0, 0x10, 0,
        ];
        let restorer = [0xb8u8, 0x0f, 0, 0, 0, 0xff, 0x24, 0x25, 0x18, 0, 0x10, 0];
        // A mapped VA zero is valid for this ABI, but never a valid Rust
        // reference. Keep these writes in the explicit machine boundary.
        unsafe {
            core::arch::asm!("rep stosb",inout("rdi")0usize=>_,inout("rcx")4096usize=>_,in("al")0x90u8,options(nostack));
            low_copy(512, &trampoline);
            low_copy(0x220, &restorer);
            if libc::mprotect(mapped, 4096, libc::PROT_READ | libc::PROT_EXEC) != 0 {
                return Err(io::Error::last_os_error());
            }
            protection.kernel(0, 4096, libc::PROT_READ | libc::PROT_EXEC)?;
        }
        Ok(owner)
    }
}
#[cfg(target_arch = "x86_64")]
unsafe fn low_copy(address: usize, bytes: &[u8]) {
    unsafe {
        core::arch::asm!("rep movsb",inout("rdi")address=>_,inout("rsi")bytes.as_ptr()=>_,inout("rcx")bytes.len()=>_,options(nostack));
    }
}
#[cfg(target_arch = "x86_64")]
impl Drop for ZeroGate {
    fn drop(&mut self) {
        unsafe {
            libc::munmap(std::ptr::null_mut(), 4096);
        }
    }
}
