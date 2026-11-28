//! Stable UINTR routing arrays. Rows are published before the kernel copies
//! them after its CPU-init barrier; they never move during the instance.
use crate::device::Module;
use gflux_abi::native;
#[cfg(target_arch = "riscv64")]
use std::cell::UnsafeCell;
use std::ffi::c_void;
use std::io;

pub struct Routes {
    #[cfg(target_arch = "x86_64")]
    rows: Box<[native::X86Uipi]>,
    #[cfg(target_arch = "x86_64")]
    _tables: Vec<Box<[i32]>>,
    #[cfg(target_arch = "riscv64")]
    rows: Box<[UnsafeCell<native::RiscvUipi>]>,
}
unsafe impl Sync for Routes {}

impl Routes {
    pub fn new(module: &Module, cpus: &[usize]) -> io::Result<Self> {
        #[cfg(target_arch = "x86_64")]
        {
            let mut rows: Vec<_> = (0..cpus.len())
                .map(|_| native::X86Uipi::default())
                .collect();
            let mut tables = Vec::new();
            for row in &mut rows {
                for vector in 0..native::VECTORS {
                    let mut table: Box<[i32]> = cpus
                        .iter()
                        .map(|cpu| (vector * module.possible_cpus() + cpu) as i32)
                        .collect();
                    row.tables[vector] = table.as_mut_ptr();
                    tables.push(table);
                }
            }
            Ok(Self {
                rows: rows.into_boxed_slice(),
                _tables: tables,
            })
        }
        #[cfg(target_arch = "riscv64")]
        {
            let _ = module;
            Ok(Self {
                rows: (0..cpus.len())
                    .map(|_| UnsafeCell::new(native::RiscvUipi::default()))
                    .collect(),
            })
        }
    }

    pub fn address(&self) -> *mut c_void {
        self.rows.as_ptr() as *mut c_void
    }
    pub fn cpus(&self) -> usize {
        self.rows.len()
    }
    pub fn validate_ipi(&self, cpu: i32, vector: i32) -> i32 {
        if cpu < 0
            || cpu as usize >= self.rows.len()
            || vector < 0
            || native::VECTOR_IPI + vector as usize >= native::VECTORS
        {
            -libc::EINVAL
        } else {
            0
        }
    }

    #[cfg(target_arch = "riscv64")]
    /// # Safety
    /// The caller owns this CPU row. All rows must be published before the
    /// kernel's CPU-init barrier, and registrations outlive every table user.
    pub unsafe fn publish(&self, cpu: usize, route: native::RiscvUipi) {
        unsafe {
            self.rows[cpu].get().write(route);
        }
    }
}
