//! Fixed-capacity sidecar control mailbox with serialized multi-producer access.

use core::sync::atomic::{AtomicBool, AtomicU32, AtomicUsize, Ordering};

pub const CONTROL_WORKER_READY: u32 = 1;

#[repr(C)]
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct ControlRequest {
    pub opcode: u32,
    pub instance: u32,
    pub vcpu: u32,
    pub reserved: u32,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum MailboxError {
    Full,
    Empty,
}

struct MailboxSlot {
    opcode: AtomicU32,
    instance: AtomicU32,
    vcpu: AtomicU32,
    reserved: AtomicU32,
}

impl MailboxSlot {
    const fn new() -> Self {
        Self {
            opcode: AtomicU32::new(0),
            instance: AtomicU32::new(0),
            vcpu: AtomicU32::new(0),
            reserved: AtomicU32::new(0),
        }
    }

    fn write(&self, request: ControlRequest) {
        self.opcode.store(request.opcode, Ordering::Relaxed);
        self.instance.store(request.instance, Ordering::Relaxed);
        self.vcpu.store(request.vcpu, Ordering::Relaxed);
        self.reserved.store(request.reserved, Ordering::Relaxed);
    }

    fn read(&self) -> ControlRequest {
        ControlRequest {
            opcode: self.opcode.load(Ordering::Relaxed),
            instance: self.instance.load(Ordering::Relaxed),
            vcpu: self.vcpu.load(Ordering::Relaxed),
            reserved: self.reserved.load(Ordering::Relaxed),
        }
    }
}

pub struct ControlMailbox<const SLOTS: usize> {
    locked: AtomicBool,
    head: AtomicUsize,
    tail: AtomicUsize,
    count: AtomicUsize,
    slots: [MailboxSlot; SLOTS],
}

impl<const SLOTS: usize> ControlMailbox<SLOTS> {
    pub const fn new() -> Self {
        assert!(SLOTS > 0);
        Self {
            locked: AtomicBool::new(false),
            head: AtomicUsize::new(0),
            tail: AtomicUsize::new(0),
            count: AtomicUsize::new(0),
            slots: [const { MailboxSlot::new() }; SLOTS],
        }
    }

    pub fn push(&self, request: ControlRequest) -> Result<(), MailboxError> {
        let _guard = self.lock();
        let count = self.count.load(Ordering::Relaxed);
        if count == SLOTS {
            return Err(MailboxError::Full);
        }
        let tail = self.tail.load(Ordering::Relaxed);
        self.slots[tail].write(request);
        self.tail.store((tail + 1) % SLOTS, Ordering::Relaxed);
        self.count.store(count + 1, Ordering::Relaxed);
        Ok(())
    }

    pub fn pop(&self) -> Result<ControlRequest, MailboxError> {
        let _guard = self.lock();
        let count = self.count.load(Ordering::Relaxed);
        if count == 0 {
            return Err(MailboxError::Empty);
        }
        let head = self.head.load(Ordering::Relaxed);
        let request = self.slots[head].read();
        self.head.store((head + 1) % SLOTS, Ordering::Relaxed);
        self.count.store(count - 1, Ordering::Relaxed);
        Ok(request)
    }

    pub fn len(&self) -> usize {
        self.count.load(Ordering::Acquire)
    }

    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    fn lock(&self) -> MailboxGuard<'_> {
        while self
            .locked
            .compare_exchange_weak(false, true, Ordering::Acquire, Ordering::Relaxed)
            .is_err()
        {
            core::hint::spin_loop();
        }
        MailboxGuard(&self.locked)
    }
}

impl<const SLOTS: usize> Default for ControlMailbox<SLOTS> {
    fn default() -> Self {
        Self::new()
    }
}

struct MailboxGuard<'a>(&'a AtomicBool);

impl Drop for MailboxGuard<'_> {
    fn drop(&mut self) {
        self.0.store(false, Ordering::Release);
    }
}

#[cfg(test)]
mod tests {
    extern crate std;

    use super::*;
    use std::sync::Arc;
    use std::thread;

    fn request(vcpu: u32) -> ControlRequest {
        ControlRequest {
            opcode: CONTROL_WORKER_READY,
            instance: 1,
            vcpu,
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
        for vcpu in 0..PRODUCERS {
            let mailbox = Arc::clone(&mailbox);
            threads.push(thread::spawn(move || {
                mailbox.push(request(vcpu as u32)).unwrap();
            }));
        }
        for thread in threads {
            thread.join().unwrap();
        }
        let mut seen = 0_u64;
        while let Ok(request) = mailbox.pop() {
            seen |= 1_u64 << request.vcpu;
        }
        assert_eq!(seen, (1_u64 << PRODUCERS) - 1);
    }
}
