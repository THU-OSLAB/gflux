//! Registration and saved IRQ/fault returns owned by one pinned instance CPU.
use crate::abi::context;
use crate::entry::frame::{InterruptFrame, PageFaultFrame};
#[derive(Clone, Copy)]
pub(crate) struct SavedReturn {
    pub(crate) rip: u64,
    pub(crate) cs: u64,
    pub(crate) rflags: u64,
    pub(crate) rsp: u64,
    pub(crate) ss: u64,
}

/// IRQ-scoped owner-only state: publishing a partly written frame is impossible.
pub(crate) enum UserReturn {
    Empty,
    Saved(SavedReturn),
}

#[derive(Clone, Copy)]
pub(crate) struct RegisteredHandlers {
    pub(crate) notify_handler: u64,
    pub(crate) fault_handler: u64,
    pub(crate) handler_stack: u64,
}

pub(crate) struct FaultReturn {
    pub(crate) frame: UserReturn,
    pub(crate) address: u64,
    pub(crate) error: u64,
}

impl FaultReturn {
    pub(crate) const fn new() -> Self {
        Self {
            frame: UserReturn::Empty,
            address: 0,
            error: 0,
        }
    }

    pub(crate) fn save(&mut self, address: u64, source: &PageFaultFrame) -> bool {
        if !matches!(self.frame, UserReturn::Empty) {
            return false;
        }
        self.frame = UserReturn::Saved(SavedReturn {
            rip: source.rip,
            cs: source.cs,
            rflags: source.rflags,
            rsp: source.rsp,
            ss: source.ss,
        });
        self.address = address;
        self.error = source.error;
        true
    }

    pub(crate) fn restore(&mut self, target: &mut InterruptFrame) -> Option<(u64, u64)> {
        self.frame.restore(target)?;
        Some((self.address, self.error))
    }
}

impl UserReturn {
    pub(crate) fn save(&mut self, frame: &InterruptFrame) -> bool {
        if !matches!(self, Self::Empty) {
            return false;
        }
        *self = Self::Saved(SavedReturn {
            rip: frame.rip,
            cs: frame.cs,
            rflags: frame.rflags,
            rsp: frame.rsp,
            ss: frame.ss,
        });
        true
    }

    pub(crate) fn restore(&mut self, frame: &mut InterruptFrame) -> Option<()> {
        let Self::Saved(saved) = core::mem::replace(self, Self::Empty) else {
            return None;
        };
        frame.rip = saved.rip;
        frame.cs = saved.cs;
        frame.rflags = saved.rflags;
        frame.rsp = saved.rsp;
        frame.ss = saved.ss;
        Some(())
    }
}

/// State owned by exactly one CPU.  The single object below is only the
/// initialized linker template; execution uses its GS-selected copies.
/// Registration, GS repair and once-only diagnostics have no remote readers.
pub(crate) struct LocalState {
    pub(crate) gs_base: u64,
    pub(crate) exceptions: Option<context::ExceptionRegistration>,
    pub(crate) handlers: Option<RegisteredHandlers>,
    pub(crate) user_return: UserReturn,
    pub(crate) fault_return: FaultReturn,
}

impl LocalState {
    pub(crate) const fn new() -> Self {
        Self {
            gs_base: 0,
            exceptions: None,
            handlers: None,
            user_return: UserReturn::Empty,
            fault_return: FaultReturn::new(),
        }
    }
}
