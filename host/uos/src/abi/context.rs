//! guest task exception snapshots and the architectural CPL3 resume contract.
//! Neither a guest selector nor a guest CR3 value is part of this interface.

use crate::cpu::mpk::GFLUX_KERNEL_PKRU;

pub const CONTEXT_VERSION: u64 = 1;
pub const GENERAL_REGISTERS: usize = 15;
pub const SOFT_IRQ_ENABLED: u64 = 1;
pub const IN_KERNEL: u64 = 1 << 1;
pub const LOCAL_PF_RF_SAFE: u64 = 1 << 2;
pub const USER_LIMIT: u64 = 1 << 47;
pub const fn canonical(address: u64) -> bool {
    address < USER_LIMIT || address >= !(USER_LIMIT - 1)
}

pub const RFLAGS_FIXED: u64 = 1 << 1;
pub const RFLAGS_IF: u64 = 1 << 9;
// CF, fixed bit, PF, AF, ZF, SF, TF, IF, DF, OF, RF, AC, ID. IOPL, NT,
// VM, VIF/VIP and reserved upper bits can never cross the return boundary.
pub const USER_RFLAGS_MASK: u64 = 0x0025_0fd7;
pub const RED_ZONE: u64 = 128;
pub const STACK_ALIGNMENT: u64 = 16;
pub const CALL_RETURN_BYTES: u64 = size_of::<u64>() as u64;
pub const ENTRY_HEADROOM: u64 = 16 * 1024;
pub const MIN_STACK_BYTES: u64 = 32 * 1024;
pub const MAX_STACK_BYTES: u64 = 512 * 1024;
pub const XSTATE_STACK_GAP: u64 = 4096;
pub const LINUX_REGS_BYTES: u64 = 160;

#[repr(C, align(16))]
#[derive(Clone, Copy, Debug)]
pub struct GuestContext {
    pub version: u64,
    pub size: u64,
    /// r15,r14,r13,r12,r11,r10,r9,r8,rdi,rsi,rbp,rbx,rdx,rcx,rax.
    pub gprs: [u64; GENERAL_REGISTERS],
    pub rip: u64,
    pub rflags: u64,
    pub rsp: u64,
    pub fsbase: u64,
    pub pkru: u64,
    pub vector: u64,
    pub address: u64,
    pub error: u64,
    pub software_flags: u64,
}

impl GuestContext {
    pub const fn empty() -> Self {
        Self {
            version: CONTEXT_VERSION,
            size: size_of::<Self>() as u64,
            gprs: [0; GENERAL_REGISTERS],
            rip: 0,
            rflags: RFLAGS_FIXED,
            rsp: 0,
            fsbase: 0,
            pkru: 0,
            vector: 0,
            address: 0,
            error: 0,
            software_flags: 0,
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct ExceptionRegistration {
    pub version: u64,
    pub size: u64,
    pub handler: u64,
    pub stack_top_pointer: u64,
    pub in_kernel_pointer: u64,
    pub stack_bytes: u64,
    pub top_gap: u64,
    pub user_regs_bytes: u64,
}

impl ExceptionRegistration {
    pub const fn empty() -> Self {
        Self {
            version: 0,
            size: 0,
            handler: 0,
            stack_top_pointer: 0,
            in_kernel_pointer: 0,
            stack_bytes: 0,
            top_gap: 0,
            user_regs_bytes: 0,
        }
    }

    pub fn valid_layout(&self) -> bool {
        self.version == CONTEXT_VERSION
            && self.size == size_of::<Self>() as u64
            && self.stack_bytes.is_power_of_two()
            && (MIN_STACK_BYTES..=MAX_STACK_BYTES).contains(&self.stack_bytes)
            && self.top_gap == XSTATE_STACK_GAP
            && self.user_regs_bytes == LINUX_REGS_BYTES
            && self
                .stack_top_pointer
                .is_multiple_of(size_of::<u64>() as u64)
    }

    /// Layout was validated when host stored the registration. Dynamic stack
    /// bounds remain checked: interrupted_rsp can originate in untrusted App,
    /// and a trusted kernel can exhaust its stack through nested exceptions.
    pub fn stack_placement_registered(
        &self,
        top: u64,
        interrupted_rsp: u64,
        pkru: u32,
    ) -> Option<StackPlacement> {
        debug_assert!(self.valid_layout());
        if top >= USER_LIMIT {
            return None;
        }
        let base = top
            .checked_add(self.top_gap)?
            .checked_sub(self.stack_bytes)?;
        // Only the captured kernel domain can own a live execution stack.
        // App-selected RSP must not choose the destination of this snapshot.
        let ceiling = if pkru == GFLUX_KERNEL_PKRU && (base..top).contains(&interrupted_rsp) {
            interrupted_rsp.min(top.checked_sub(self.user_regs_bytes)?)
        } else {
            top.checked_sub(self.user_regs_bytes)?
        };
        let context = ceiling.checked_sub(RED_ZONE + size_of::<GuestContext>() as u64)?
            & !(STACK_ALIGNMENT - 1);
        let xstate = context.checked_sub(XSTATE_STACK_GAP)? & !63;
        let call_stack = xstate.checked_sub(CALL_RETURN_BYTES)?;
        if call_stack.checked_sub(ENTRY_HEADROOM)? < base {
            return None;
        }
        Some(StackPlacement {
            context,
            xstate,
            call_stack,
        })
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct StackPlacement {
    pub context: u64,
    pub xstate: u64,
    pub call_stack: u64,
}

const _: () = assert!(size_of::<GuestContext>() == 208);
const _: () = assert!(core::mem::offset_of!(GuestContext, gprs) == 16);
const _: () = assert!(core::mem::offset_of!(GuestContext, rip) == 136);
const _: () = assert!(core::mem::offset_of!(GuestContext, software_flags) == 200);
const _: () = assert!(size_of::<ExceptionRegistration>() == 64);

pub const CPU_REGISTRATION_VERSION: u64 = 1;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct CpuRegistration {
    pub version: u64,
    pub size: u64,
    pub notify_handler: u64,
    pub notify_stack: u64,
    pub notify_state: u64,
    pub mpk: u64,
    pub exception: ExceptionRegistration,
    pub return_path: crate::abi::return_path::Registration,
}

impl CpuRegistration {
    pub const fn empty() -> Self {
        Self {
            version: 0,
            size: 0,
            notify_handler: 0,
            notify_stack: 0,
            notify_state: 0,
            mpk: 0,
            exception: ExceptionRegistration::empty(),
            return_path: crate::abi::return_path::Registration {
                record: 0,
                current_task: 0,
                start: 0,
                end: 0,
            },
        }
    }
}
const _: () = assert!(size_of::<CpuRegistration>() == 144);
const _: () = assert!(core::mem::offset_of!(CpuRegistration, exception) == 48);
const _: () = assert!(core::mem::offset_of!(CpuRegistration, return_path) == 112);

#[cfg(test)]
mod tests {
    use crate::cpu::mpk::valid_gflux_pkru;
    const SOFT_FLAGS_MASK: u64 = SOFT_IRQ_ENABLED | IN_KERNEL | LOCAL_PF_RF_SAFE;

    // Helpers for the host model tests, absent from the host runtime API.
    impl ExceptionRegistration {
        /// Place the snapshot below the interrupted kernel stack/red zone, or
        /// below the reserved syscall-register slot when arriving from user RSP.
        /// The caller additionally checks actual destination mappings and rights.
        pub fn stack_placement(
            &self,
            top: u64,
            interrupted_rsp: u64,
            pkru: u32,
        ) -> Option<StackPlacement> {
            if !self.valid_layout() {
                return None;
            }
            self.stack_placement_registered(top, interrupted_rsp, pkru)
        }
    }

    // Helpers for the host model tests, absent from the host runtime API.
    impl GuestContext {
        pub fn valid_resume(&self, pku: bool) -> bool {
            self.version == CONTEXT_VERSION
                && self.size == size_of::<Self>() as u64
                && canonical(self.rip)
                && canonical(self.rsp)
                && canonical(self.fsbase)
                && self.rflags & !USER_RFLAGS_MASK == 0
                && self.software_flags & !SOFT_FLAGS_MASK == 0
                && self.pkru <= u64::from(u32::MAX)
                && valid_gflux_pkru(self.pkru as u32)
                && (pku || self.pkru == u64::from(GFLUX_KERNEL_PKRU))
        }

        pub fn hardware_flags(&self) -> u64 {
            // Software IRQ masking is separate. CPL3 must never disable r0 IPIs.
            self.rflags | RFLAGS_FIXED | RFLAGS_IF
        }
    }

    use super::*;
    use crate::cpu::mpk::GFLUX_APP_PKRU;

    #[test]
    fn local_pf_permission_does_not_change_saved_hardware_flags() {
        let context = GuestContext {
            rflags: RFLAGS_FIXED | (1 << 16),
            software_flags: LOCAL_PF_RF_SAFE,
            pkru: u64::from(GFLUX_APP_PKRU),
            ..GuestContext::empty()
        };
        assert!(context.valid_resume(true));
        assert_ne!(context.hardware_flags() & (1 << 16), 0);
        assert_eq!(context.hardware_flags(), context.rflags | RFLAGS_IF);
    }

    #[test]
    fn resume_cannot_request_privileged_flags_or_addresses() {
        let good = GuestContext {
            rip: 0x4000_1000,
            rsp: 0x3fff_0000_0000,
            software_flags: SOFT_IRQ_ENABLED,
            ..GuestContext::empty()
        };
        assert!(good.valid_resume(false));
        assert_eq!(
            good.hardware_flags() & (RFLAGS_IF | RFLAGS_FIXED),
            RFLAGS_IF | RFLAGS_FIXED
        );
        for flag in [
            1 << 12,
            1 << 13,
            1 << 14,
            1 << 17,
            1 << 19,
            1 << 20,
            1 << 63,
        ] {
            let mut bad = good;
            bad.rflags |= flag;
            assert!(!bad.valid_resume(true));
        }
        for address in [USER_LIMIT, !(USER_LIMIT - 1) - 1] {
            assert!(
                !GuestContext {
                    rip: address,
                    ..good
                }
                .valid_resume(true)
            );
            assert!(
                !GuestContext {
                    rsp: address,
                    ..good
                }
                .valid_resume(true)
            );
            assert!(
                !GuestContext {
                    fsbase: address,
                    ..good
                }
                .valid_resume(true)
            );
        }
        // Canonical but unmapped/supervisor addresses must fault in CPL3,
        // not cause IRET/WRFSBASE to fault in r0. Page permissions still apply.
        assert!(
            GuestContext {
                rip: u64::MAX,
                rsp: u64::MAX,
                fsbase: u64::MAX,
                ..good
            }
            .valid_resume(true)
        );
        assert!(!GuestContext { version: 0, ..good }.valid_resume(true));
        assert!(!GuestContext { size: 0, ..good }.valid_resume(true));
        assert!(
            !GuestContext {
                software_flags: 8,
                ..good
            }
            .valid_resume(true)
        );
    }

    #[test]
    fn resume_domains_are_explicit_and_feature_checked() {
        let mut context = GuestContext::empty();
        context.pkru = u64::from(GFLUX_APP_PKRU);
        assert!(context.valid_resume(true));
        assert!(!context.valid_resume(false));
        context.pkru |= 1 << 32;
        assert!(!context.valid_resume(true));
        context.pkru = 1;
        assert!(!context.valid_resume(true));
    }

    #[test]
    fn shared_32k_stack_snapshots_reject_exhaustion_and_ignore_app_rsp() {
        let config = ExceptionRegistration {
            version: CONTEXT_VERSION,
            size: size_of::<ExceptionRegistration>() as u64,
            stack_bytes: MIN_STACK_BYTES,
            top_gap: XSTATE_STACK_GAP,
            user_regs_bytes: LINUX_REGS_BYTES,
            ..ExceptionRegistration::empty()
        };
        let base = 0x800_0000;
        let top = base + config.stack_bytes - config.top_gap;
        let fresh = config
            .stack_placement(top, 0, crate::cpu::mpk::GFLUX_APP_PKRU)
            .unwrap();
        for rsp in [base, base + 128, top - 4096, top - 8, top, u64::MAX] {
            assert_eq!(
                config.stack_placement(top, rsp, crate::cpu::mpk::GFLUX_APP_PKRU),
                Some(fresh)
            );
        }
        let nested = config
            .stack_placement(top, top - 4096, GFLUX_KERNEL_PKRU)
            .unwrap();
        assert!(nested.context + size_of::<GuestContext>() as u64 + RED_ZONE <= top - 4096);
        assert!(nested.call_stack - ENTRY_HEADROOM >= base);
        assert_eq!(
            config.stack_placement(top, top - 8, GFLUX_KERNEL_PKRU),
            Some(fresh)
        );
        assert!(
            config
                .stack_placement(top, base + 8192, GFLUX_KERNEL_PKRU)
                .is_none()
        );
    }

    #[test]
    fn task_stack_placement_preserves_redzone_and_syscall_frame() {
        let config = ExceptionRegistration {
            version: CONTEXT_VERSION,
            size: size_of::<ExceptionRegistration>() as u64,
            stack_bytes: 64 * 1024,
            top_gap: XSTATE_STACK_GAP,
            user_regs_bytes: LINUX_REGS_BYTES,
            ..ExceptionRegistration::empty()
        };
        let base = 0x800_0000;
        let top = base + config.stack_bytes - config.top_gap;
        for rsp in [0, base + 128, top - 4096, top, 0x4000_0000, u64::MAX] {
            assert_eq!(
                config.stack_placement(top, rsp, GFLUX_KERNEL_PKRU),
                config.stack_placement_registered(top, rsp, GFLUX_KERNEL_PKRU)
            );
        }
        let user = config
            .stack_placement(top, 0x4000_0000, GFLUX_KERNEL_PKRU)
            .unwrap();
        assert!(
            user.context + size_of::<GuestContext>() as u64 + RED_ZONE <= top - LINUX_REGS_BYTES
        );
        assert_eq!(user.context % STACK_ALIGNMENT, 0);
        assert_eq!(user.xstate % 64, 0);
        assert_eq!(
            user.call_stack % STACK_ALIGNMENT,
            STACK_ALIGNMENT - CALL_RETURN_BYTES
        );
        let interrupted = top - 4096;
        let kernel = config
            .stack_placement(top, interrupted, GFLUX_KERNEL_PKRU)
            .unwrap();
        assert!(kernel.context + size_of::<GuestContext>() as u64 + RED_ZONE <= interrupted);
        assert!(
            config
                .stack_placement(top, base + 128, GFLUX_KERNEL_PKRU)
                .is_none()
        );
        assert!(config.stack_placement(0, 0, GFLUX_KERNEL_PKRU).is_none());
        assert!(
            config
                .stack_placement(u64::MAX, 0, GFLUX_KERNEL_PKRU)
                .is_none()
        );
        assert!(
            ExceptionRegistration {
                stack_bytes: 1,
                ..config
            }
            .stack_placement(top, 0, GFLUX_KERNEL_PKRU)
            .is_none()
        );
    }
}
