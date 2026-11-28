//! Native protection domains. Keys are acquired before publication; per-CPU
//! resources created later are protected before their native registration.
use crate::kernel::Kernel;
use crate::memory::{Mapping, PAGE_SIZE, PageSize};
use gflux_abi::native;
use std::ffi::c_void;
use std::io;

pub struct Protection {
    enabled: bool,
    kernel: i32,
    shared: i32,
    keys: Vec<i32>,
}

pub struct CpuRights {
    #[cfg(target_arch = "x86_64")]
    original: Option<u32>,
    thread: std::marker::PhantomData<*mut ()>,
}

impl Drop for CpuRights {
    fn drop(&mut self) {
        #[cfg(target_arch = "x86_64")]
        if let Some(original) = self.original {
            unsafe { crate::host::linux::arch::x86::write_rights(original) };
        }
    }
}

impl Protection {
    pub fn acquire(description: &native::Description) -> io::Result<Self> {
        let mut owner = Self {
            enabled: description.features & native::MPK != 0,
            kernel: description.kernel_key as i32,
            shared: description.shared_key as i32,
            keys: Vec::new(),
        };
        if owner.enabled {
            for expected in 1..=description.shared_key {
                let key = unsafe { libc::syscall(libc::SYS_pkey_alloc, 0, 0) } as i32;
                if key != expected as i32 {
                    if key >= 0 {
                        unsafe {
                            libc::syscall(libc::SYS_pkey_free, key);
                        }
                    }
                    return Err(io::Error::new(
                        io::ErrorKind::ResourceBusy,
                        "native protection keys must be allocated in their fixed ABI slots",
                    ));
                }
                owner.keys.push(key);
            }
        }
        Ok(owner)
    }

    /// Enter the fixed kernel domain before admitting native interrupts.
    /// The caller keeps this thread-bound guard until registration retires.
    pub fn enter_current_cpu(&self) -> CpuRights {
        #[cfg(target_arch = "x86_64")]
        let original = self.enabled.then(|| {
            // acquire() and preflight() have established PKU capability.
            let original = unsafe { crate::host::linux::arch::x86::read_rights() };
            unsafe { crate::host::linux::arch::x86::write_rights(0) };
            original
        });
        CpuRights {
            #[cfg(target_arch = "x86_64")]
            original,
            thread: std::marker::PhantomData,
        }
    }

    /// # Safety
    /// The complete range is runtime-owned and no concurrent protection change
    /// or mapping retirement may occur while this call aligns its pages.
    pub unsafe fn kernel(&self, address: usize, bytes: usize, permissions: i32) -> io::Result<()> {
        unsafe { self.protect(address, bytes, permissions, self.kernel) }
    }

    /// # Safety
    /// The range belongs to the published gate/return ABI and is page aligned.
    pub unsafe fn shared(&self, address: usize, bytes: usize, permissions: i32) -> io::Result<()> {
        unsafe { self.protect(address, bytes, permissions, self.shared) }
    }

    unsafe fn protect(
        &self,
        address: usize,
        bytes: usize,
        permissions: i32,
        key: i32,
    ) -> io::Result<()> {
        if bytes == 0 || !self.enabled {
            return Ok(());
        }
        let end = address
            .checked_add(bytes)
            .and_then(|end| end.checked_add(PAGE_SIZE - 1))
            .ok_or_else(|| {
                io::Error::new(io::ErrorKind::InvalidInput, "protection range overflow")
            })?
            & !(PAGE_SIZE - 1);
        let start = address & !(PAGE_SIZE - 1);
        if unsafe {
            libc::syscall(
                libc::SYS_pkey_mprotect,
                start,
                end - start,
                permissions,
                key,
            )
        } < 0
        {
            return Err(io::Error::last_os_error());
        }
        Ok(())
    }
}

impl Drop for Protection {
    fn drop(&mut self) {
        for key in self.keys.iter().rev() {
            unsafe {
                libc::syscall(libc::SYS_pkey_free, *key);
            }
        }
    }
}

pub struct Gates {
    pub table: Mapping,
    pub returns: Option<Mapping>,
}

impl Gates {
    pub fn publish(kernel: &Kernel, protection: &Protection) -> io::Result<Self> {
        let description = kernel.description();

        let table = Mapping::shared_at(
            description.rodata_address as usize,
            PAGE_SIZE,
            PageSize::Base,
        )?;
        let entries = [
            kernel.syscall_fast,
            kernel.syscall_entry,
            kernel.syscall_dispatch,
            kernel.sigreturn_entry,
        ];
        unsafe {
            std::ptr::copy_nonoverlapping(
                entries.as_ptr(),
                table.address() as *mut *const c_void,
                4,
            );
        }
        unsafe {
            if libc::mprotect(table.address() as *mut c_void, PAGE_SIZE, libc::PROT_READ) != 0 {
                return Err(io::Error::last_os_error());
            }
            protection.shared(table.address(), PAGE_SIZE, libc::PROT_READ)?;
        }
        let returns = if description.return_bytes != 0 {
            let region = Mapping::shared_at(
                description.return_address as usize,
                description.return_bytes as usize,
                PageSize::Base,
            )?;
            unsafe {
                protection.shared(
                    region.address(),
                    region.len(),
                    libc::PROT_READ | libc::PROT_WRITE,
                )?;
            }
            if protection.enabled {
                for cpu in 0..description.max_cpus as usize {
                    let landing = region.address() + 2 * PAGE_SIZE + cpu * 2 * PAGE_SIZE;
                    if landing
                        .checked_add(PAGE_SIZE)
                        .is_none_or(|end| end > region.address() + region.len())
                    {
                        return Err(io::Error::other(
                            "return landing area exceeds native ABI bounds",
                        ));
                    }
                    unsafe {
                        protection.protect(
                            landing,
                            PAGE_SIZE,
                            libc::PROT_READ | libc::PROT_WRITE,
                            description.application_key as i32,
                        )?;
                    }
                }
            }
            Some(region)
        } else {
            None
        };
        Ok(Self { table, returns })
    }
}

#[cfg(all(test, target_arch = "x86_64"))]
mod tests {
    use super::*;

    #[test]
    fn cpu_rights_enter_kernel_domain_and_restore_the_host_value() {
        if unsafe { core::arch::x86_64::__cpuid_count(7, 0) }.ecx & (1 << 4) == 0 {
            return;
        }
        let protection = Protection {
            enabled: true,
            kernel: 0,
            shared: 2,
            keys: Vec::new(),
        };
        let original = unsafe { crate::host::linux::arch::x86::read_rights() };
        {
            let _rights = protection.enter_current_cpu();
            assert_eq!(unsafe { crate::host::linux::arch::x86::read_rights() }, 0);
        }
        assert_eq!(
            unsafe { crate::host::linux::arch::x86::read_rights() },
            original
        );
    }
}
