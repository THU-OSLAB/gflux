//! Registration and saved notification returns owned by one pinned instance CPU.
use crate::entry::frame::InterruptFrame;
use gflux_abi::uos::context;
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
    pub(crate) handler_stack: u64,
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
}

impl LocalState {
    pub(crate) const fn new() -> Self {
        Self {
            gs_base: 0,
            exceptions: None,
            handlers: None,
            user_return: UserReturn::Empty,
        }
    }
}
