//! The software return window contract, independent of live hardware.
use super::context::{GENERAL_REGISTERS, USER_RFLAGS_MASK, canonical};

include!(concat!(env!("OUT_DIR"), "/return.rs"));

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
            && self.enabled <= 1
    }

    pub fn can_assist(&self, root: u64, task: u64) -> bool {
        self.valid(root, task)
            && canonical(self.ip)
            && canonical(self.sp)
            && self.flags & ((1 << 8) | (1 << 16)) == 0
    }
}

const _: () = assert!(size_of::<ReturnContext>() == 176);
const _: () = assert!(core::mem::offset_of!(ReturnContext, ip) == 136);

#[cfg(test)]
mod tests {
    use super::*;
    fn context() -> ReturnContext {
        ReturnContext {
            root: 0x1000,
            task: 7,
            ip: 0x401000,
            sp: 0x8000,
            enabled: 1,
            ..Default::default()
        }
    }

    #[test]
    fn stale_owners_and_nonlocal_flags_cannot_use_fast_return() {
        let mut target = context();
        assert!(!target.can_assist(0x2000, 7));
        assert!(!target.can_assist(0x1000, 8));
        for flags in [1 << 8, 1 << 16, 3 << 12] {
            target.flags = flags;
            assert!(!target.can_assist(0x1000, 7));
        }
        target.flags = 0;
        target.ip = 1 << 47;
        assert!(!target.can_assist(0x1000, 7));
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
