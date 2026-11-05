//! Rewrite metadata belongs to the current host mm, not the shared runtime
//! heap. The fixed header is inherited privately by fork and reset by exec.
use super::x86::{Kind, Patch};
use crate::{
    kernel::Kernel,
    memory::{Mapping, PAGE_SIZE},
    protection::Protection,
};
use std::io;
use std::ptr;

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct Header {
    sites: usize,
    count: usize,
    capacity: usize,
    bytes: usize,
}
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Site {
    pub address: usize,
    pub length: usize,
    pub kind: u8,
    pub original: [u8; 15],
    pub trampoline: usize,
}

pub struct Records {
    header: Mapping,
}
unsafe impl Send for Records {}
unsafe impl Sync for Records {}

impl Records {
    pub fn new(protection: &Protection) -> io::Result<Self> {
        let header = Mapping::private(PAGE_SIZE)?;
        unsafe {
            protection.shared(
                header.address(),
                header.len(),
                libc::PROT_READ | libc::PROT_WRITE,
            )?;
        }
        Ok(Self { header })
    }

    fn state(&self) -> Header {
        unsafe { ptr::with_exposed_provenance::<Header>(self.header.address()).read_volatile() }
    }
    unsafe fn publish(&self, header: Header) {
        unsafe {
            ptr::with_exposed_provenance_mut::<Header>(self.header.address())
                .write_volatile(header);
        }
    }
    fn site(header: Header, index: usize) -> Site {
        unsafe {
            ptr::with_exposed_provenance::<Site>(header.sites)
                .add(index)
                .read_volatile()
        }
    }

    /// The caller holds its owning LibOS mm transaction. Only small metadata
    /// updates take the kernel record lock; application bytes are touched after
    /// that lock is released so userfault resolution can make progress.
    pub unsafe fn invalidate(
        &self,
        kernel: &Kernel,
        start: usize,
        length: usize,
        restore: bool,
    ) -> io::Result<()> {
        let end = start
            .checked_add(length)
            .ok_or_else(|| io::Error::other("rewrite range overflow"))?;
        let original = self.state();
        if original.count > original.capacity {
            return Err(io::Error::other("corrupt rewrite header"));
        }
        let contained = |site: &Site| {
            site.address >= start && site.address < end && site.length <= end - site.address
        };
        if restore {
            for index in 0..original.count {
                let site = Self::site(original, index);
                if contained(&site) {
                    unsafe {
                        ptr::copy_nonoverlapping(
                            site.original.as_ptr(),
                            site.address as *mut u8,
                            site.length,
                        );
                    }
                }
            }
        }
        let _guard = unsafe { kernel.rewrite_guard() };
        let mut current = original;
        current.count = 0;
        for index in 0..original.count {
            let site = Self::site(original, index);
            if contained(&site) {
                if site.trampoline != 0 {
                    unsafe {
                        libc::munmap(site.trampoline as *mut _, PAGE_SIZE);
                    }
                }
            } else {
                unsafe {
                    ptr::with_exposed_provenance_mut::<Site>(current.sites)
                        .add(current.count)
                        .write_volatile(site);
                }
                current.count += 1;
            }
        }
        unsafe {
            self.publish(current);
        }
        Ok(())
    }

    pub unsafe fn reserve(&self, kernel: &Kernel, additional: usize) -> io::Result<()> {
        let _guard = unsafe { kernel.rewrite_guard() };
        let mut state = self.state();
        let needed = state
            .count
            .checked_add(additional)
            .ok_or_else(|| io::Error::other("rewrite count overflow"))?;
        if needed <= state.capacity {
            return Ok(());
        }
        let bytes = needed
            .checked_mul(std::mem::size_of::<Site>())
            .and_then(|bytes| bytes.checked_add(PAGE_SIZE - 1))
            .map(|bytes| bytes & !(PAGE_SIZE - 1))
            .ok_or_else(|| io::Error::other("rewrite storage overflow"))?;
        let address = if state.sites == 0 {
            let mapping = Mapping::private(bytes)?;
            let (address, _) = mapping.into_raw();
            address.as_ptr() as usize
        } else {
            let moved = unsafe {
                libc::mremap(
                    state.sites as *mut _,
                    state.bytes,
                    bytes,
                    libc::MREMAP_MAYMOVE,
                )
            };
            if moved == libc::MAP_FAILED {
                return Err(io::Error::last_os_error());
            }
            moved as usize
        };
        state.sites = address;
        state.capacity = bytes / std::mem::size_of::<Site>();
        state.bytes = bytes;
        unsafe {
            self.publish(state);
        }
        Ok(())
    }

    pub unsafe fn apply(
        &self,
        kernel: &Kernel,
        protection: &Protection,
        address: usize,
        source: &[u8],
        patches: &[Patch],
    ) -> io::Result<()> {
        unsafe {
            self.reserve(kernel, patches.len())?;
        }
        for patch in patches {
            let mut site = Site {
                address: address + patch.offset,
                length: patch.length,
                kind: patch.kind as u8,
                ..Default::default()
            };
            site.original[..patch.length]
                .copy_from_slice(&source[patch.offset..patch.offset + patch.length]);
            if patch.kind == Kind::Xrstor {
                let mapping = Mapping::private(PAGE_SIZE)?;
                unsafe {
                    ptr::copy_nonoverlapping(
                        site.original.as_ptr(),
                        mapping.address() as *mut u8,
                        site.length,
                    );
                    let jump = [0xffu8, 0x25, 0, 0, 0, 0];
                    ptr::copy_nonoverlapping(
                        jump.as_ptr(),
                        (mapping.address() + site.length) as *mut u8,
                        jump.len(),
                    );
                    ((mapping.address() + site.length + jump.len()) as *mut usize)
                        .write_unaligned(site.address + site.length);
                    protection.kernel(
                        mapping.address(),
                        PAGE_SIZE,
                        libc::PROT_READ | libc::PROT_EXEC,
                    )?;
                }
                site.trampoline = mapping.into_raw().0.as_ptr() as usize;
            }
            {
                let _guard = unsafe { kernel.rewrite_guard() };
                let mut state = self.state();
                if state.count >= state.capacity {
                    return Err(io::Error::other("rewrite capacity changed"));
                }
                unsafe {
                    ptr::with_exposed_provenance_mut::<Site>(state.sites)
                        .add(state.count)
                        .write_volatile(site);
                }
                state.count += 1;
                unsafe {
                    self.publish(state);
                }
            }
            unsafe {
                ptr::copy_nonoverlapping(
                    patch.bytes.as_ptr(),
                    site.address as *mut u8,
                    site.length,
                );
            }
        }
        Ok(())
    }

    pub unsafe fn fault(
        &self,
        signal: i32,
        context: *mut std::ffi::c_void,
        comparison: *mut gflux_abi::native::Compare64,
    ) -> i32 {
        if signal != libc::SIGILL || context.is_null() {
            return 0;
        }
        let context = context.cast::<libc::ucontext_t>();
        let ip = unsafe { (*context).uc_mcontext.gregs[libc::REG_RIP as usize] as usize };
        let state = self.state();
        if state.count > state.capacity {
            return -1;
        }
        for index in 0..state.count {
            let site = Self::site(state, index);
            if site.address != ip {
                continue;
            }
            if site.length > 15 {
                return -1;
            }
            let registers = [
                libc::REG_RAX,
                libc::REG_RCX,
                libc::REG_RDX,
                libc::REG_RBX,
                libc::REG_RSP,
                libc::REG_RBP,
                libc::REG_RSI,
                libc::REG_RDI,
                libc::REG_R8,
                libc::REG_R9,
                libc::REG_R10,
                libc::REG_R11,
                libc::REG_R12,
                libc::REG_R13,
                libc::REG_R14,
                libc::REG_R15,
            ];
            match site.kind {
                kind if kind == Kind::Compare64 as u8 => {
                    if comparison.is_null() || site.length != 7 {
                        return -1;
                    }
                    let reg = ((site.original[2] >> 3) & 7) | ((site.original[0] & 4) << 1);
                    let displacement = i32::from_le_bytes(site.original[3..7].try_into().unwrap());
                    unsafe {
                        comparison.write(gflux_abi::native::Compare64 {
                            address: (ip + site.length).wrapping_add_signed(displacement as isize)
                                as u64,
                            lhs: (*context).uc_mcontext.gregs[registers[reg as usize] as usize]
                                as u64,
                            length: site.length as u32,
                        });
                    }
                    return 2;
                }
                kind if kind == Kind::Move32 as u8 => {
                    if site.length != 5 || !(0xb8..=0xbf).contains(&site.original[0]) {
                        return -1;
                    }
                    let value = u32::from_le_bytes(site.original[1..5].try_into().unwrap());
                    unsafe {
                        (*context).uc_mcontext.gregs
                            [registers[(site.original[0] - 0xb8) as usize] as usize] = value as _;
                        (*context).uc_mcontext.gregs[libc::REG_RIP as usize] =
                            (ip + site.length) as _;
                    }
                    return 1;
                }
                kind if kind == Kind::Xrstor as u8 => {
                    if site.trampoline == 0
                        || unsafe { (*context).uc_mcontext.gregs[libc::REG_RAX as usize] }
                            & (1 << 9)
                            != 0
                    {
                        return -1;
                    }
                    unsafe {
                        (*context).uc_mcontext.gregs[libc::REG_RIP as usize] = site.trampoline as _;
                    }
                    return 1;
                }
                kind if kind == Kind::Wrpkru as u8 => return -1,
                _ => {}
            }
        }
        0
    }
}
