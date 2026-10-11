//! The software-UIRET return window contract, independent of live hardware.
use crate::abi::context::{GENERAL_REGISTERS, USER_RFLAGS_MASK, canonical};
use crate::cpu::mpk::{GFLUX_KERNEL_PKRU, valid_gflux_pkru};

pub const POLICY_RF_SAFE: u64 = 1 << 0;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Registration {
    pub record: u64,
    pub current_task: u64,
    pub start: u64,
    pub end: u64,
}

impl Registration {
    pub fn contains(&self, rip: u64) -> bool {
        self.start <= rip && rip < self.end
    }
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct ReturnContext {
    pub gprs: [u64; GENERAL_REGISTERS],
    pub flags: u64,
    pub sp: u64,
    pub ip: u64,
    pub fsbase: u64,
    pub pkru: u64,
    pub enabled: u64,
    pub root: u64,
    pub task: u64,
}

impl ReturnContext {
    pub fn valid(&self, root: u64, task: u64) -> bool {
        self.root != 0
            && self.root == root
            && self.task != 0
            && self.task == task
            && canonical(self.fsbase)
            && self.flags & !USER_RFLAGS_MASK == 0
            && self.pkru <= u64::from(u32::MAX)
            && valid_gflux_pkru(self.pkru as u32)
            && self.enabled <= 1
    }

    pub fn can_assist(&self, root: u64, task: u64, entered_pkru: u32, filter: bool) -> bool {
        self.valid(root, task) && canonical(self.ip) && canonical(self.sp)
            && self.flags & ((1 << 8) | (1 << 16)) == 0
            // A forged App jump into a stale tail must never gain kernel PKRU.
            && (!filter || entered_pkru == GFLUX_KERNEL_PKRU || self.pkru == u64::from(entered_pkru))
    }
}

const _: () = assert!(size_of::<ReturnContext>() == 184);
const _: () = assert!(core::mem::offset_of!(ReturnContext, ip) == 136);

#[cfg(test)]
mod tests {
    use super::*;
    use crate::cpu::mpk::GFLUX_APP_PKRU;

    fn context() -> ReturnContext {
        ReturnContext {
            root: 0x1000,
            task: 7,
            ip: 0x401000,
            sp: 0x8000,
            pkru: u64::from(GFLUX_APP_PKRU),
            enabled: 1,
            ..Default::default()
        }
    }

    #[test]
    fn recovery_never_upgrades_an_application_domain() {
        let mut target = context();
        assert!(target.can_assist(0x1000, 7, GFLUX_APP_PKRU, true));
        assert!(target.can_assist(0x1000, 7, GFLUX_KERNEL_PKRU, true));
        target.pkru = u64::from(GFLUX_KERNEL_PKRU);
        assert!(!target.can_assist(0x1000, 7, GFLUX_APP_PKRU, true));
    }

    #[test]
    fn stale_owners_and_nonlocal_flags_cannot_use_fast_return() {
        let mut target = context();
        assert!(!target.can_assist(0x2000, 7, 0, true));
        assert!(!target.can_assist(0x1000, 8, 0, true));
        for flags in [1 << 8, 1 << 16, 3 << 12] {
            target.flags = flags;
            assert!(!target.can_assist(0x1000, 7, 0, true));
        }
        target.flags = 0;
        target.ip = 1 << 47;
        assert!(!target.can_assist(0x1000, 7, 0, true));
    }

    #[test]
    fn window_is_half_open_and_does_not_include_the_commit_instruction() {
        let window = Registration {
            start: 0x100,
            end: 0x180,
            ..Default::default()
        };
        assert!(!window.contains(0xff));
        assert!(window.contains(0x100));
        assert!(window.contains(0x17f));
        assert!(!window.contains(0x180));
    }
}
