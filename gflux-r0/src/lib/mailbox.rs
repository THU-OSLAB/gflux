//! Fixed-capacity sidecar control mailbox with serialized multi-producer access.

use crate::sync::SpinLock;

pub const CONTROL_CPU_READY: u32 = 1;

#[repr(C)]
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct ControlRequest {
    pub opcode: u32,
    pub instance: u32,
    pub r0cpu: u32,
    pub reserved: u32,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum MailboxError {
    Full,
    Empty,
}

pub struct ControlMailbox<const SLOTS: usize> {
    state: SpinLock<MailboxState<SLOTS>>,
}

struct MailboxState<const SLOTS: usize> {
    head: usize,
    tail: usize,
    count: usize,
    slots: [ControlRequest; SLOTS],
}

impl<const SLOTS: usize> ControlMailbox<SLOTS> {
    pub const fn new() -> Self {
        assert!(SLOTS > 0);
        Self {
            state: SpinLock::new(MailboxState {
                head: 0,
                tail: 0,
                count: 0,
                slots: [ControlRequest {
                    opcode: 0,
                    instance: 0,
                    r0cpu: 0,
                    reserved: 0,
                }; SLOTS],
            }),
        }
    }

    pub fn push(&self, request: ControlRequest) -> Result<(), MailboxError> {
        let mut state = self.state.lock();
        if state.count == SLOTS {
            return Err(MailboxError::Full);
        }
        let tail = state.tail;
        state.slots[tail] = request;
        state.tail = (tail + 1) % SLOTS;
        state.count += 1;
        Ok(())
    }

    pub fn pop(&self) -> Result<ControlRequest, MailboxError> {
        let mut state = self.state.lock();
        if state.count == 0 {
            return Err(MailboxError::Empty);
        }
        let head = state.head;
        let request = state.slots[head];
        state.head = (head + 1) % SLOTS;
        state.count -= 1;
        Ok(request)
    }

    pub fn len(&self) -> usize {
        self.state.lock().count
    }

    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }
}

impl<const SLOTS: usize> Default for ControlMailbox<SLOTS> {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(test)]
mod tests {
    extern crate std;

    use super::*;
    use std::sync::Arc;
    use std::thread;

    fn request(r0cpu: u32) -> ControlRequest {
        ControlRequest {
            opcode: CONTROL_CPU_READY,
            instance: 1,
            r0cpu,
            reserved: 0,
        }
    }

    #[test]
    fn preserves_fifo_order_and_wraps() {
        let mailbox = ControlMailbox::<2>::new();
        mailbox.push(request(1)).unwrap();
        mailbox.push(request(2)).unwrap();
        assert_eq!(mailbox.push(request(3)), Err(MailboxError::Full));
        assert_eq!(mailbox.pop(), Ok(request(1)));
        mailbox.push(request(3)).unwrap();
        assert_eq!(mailbox.pop(), Ok(request(2)));
        assert_eq!(mailbox.pop(), Ok(request(3)));
        assert_eq!(mailbox.pop(), Err(MailboxError::Empty));
    }

    #[test]
    fn accepts_concurrent_producers_without_loss() {
        const PRODUCERS: usize = 8;
        let mailbox = Arc::new(ControlMailbox::<PRODUCERS>::new());
        let mut threads = std::vec::Vec::new();
        for r0cpu in 0..PRODUCERS {
            let mailbox = Arc::clone(&mailbox);
            threads.push(thread::spawn(move || {
                mailbox.push(request(r0cpu as u32)).unwrap();
            }));
        }
        for thread in threads {
            thread.join().unwrap();
        }
        let mut seen = 0_u64;
        while let Ok(request) = mailbox.pop() {
            seen |= 1_u64 << request.r0cpu;
        }
        assert_eq!(seen, (1_u64 << PRODUCERS) - 1);
    }
}
