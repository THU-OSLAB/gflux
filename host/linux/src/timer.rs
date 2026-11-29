//! One-shot delivery with explicit acknowledgement. Pending retries cannot
//! consume a newer deadline installed after a previous IRQ was claimed.
use std::io;
use std::sync::atomic::{AtomicI32, AtomicU64, Ordering};
pub(crate) const SIGNAL: i32 = 63;

const PENDING: u64 = 1 << 63;
const RETRY_NS: u64 = 1_000_000;

pub struct Timer {
    deadline: AtomicU64,
    index: usize,
    id: AtomicI32,
}

impl Timer {
    pub fn new(index: usize) -> Self {
        Self {
            deadline: AtomicU64::new(0),
            index,
            id: AtomicI32::new(-1),
        }
    }

    pub fn arm(&self, now: u64, delta: u64) -> io::Result<i32> {
        if delta == u64::MAX {
            let mut current = self.deadline.load(Ordering::Acquire);
            while current & PENDING != 0 {
                match self.deadline.compare_exchange_weak(
                    current,
                    0,
                    Ordering::AcqRel,
                    Ordering::Acquire,
                ) {
                    Ok(_) => return Ok(1),
                    Err(observed) => current = observed,
                }
            }
            return Ok(0);
        }
        let next = if delta == 0 {
            0
        } else {
            now.checked_add(delta)
                .filter(|deadline| *deadline & PENDING == 0)
                .ok_or_else(|| {
                    io::Error::new(io::ErrorKind::InvalidInput, "timer deadline overflow")
                })?
        };
        self.deadline.store(next, Ordering::Release);
        Ok(0)
    }

    pub fn deliver(&self, now: u64, mut notify: impl FnMut(usize)) -> bool {
        let deadline = self.deadline.load(Ordering::Acquire);
        if deadline == 0 || deadline & !PENDING > now {
            return false;
        }
        let Some(retry) = now
            .checked_add(RETRY_NS)
            .filter(|retry| retry & PENDING == 0)
        else {
            return false;
        };
        if self
            .deadline
            .compare_exchange(
                deadline,
                retry | PENDING,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .is_err()
        {
            return false;
        }
        notify(self.index);
        true
    }
}

pub fn now_ns() -> u64 {
    let mut value: libc::timespec = unsafe { std::mem::zeroed() };
    if unsafe { libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut value) } != 0 {
        unsafe {
            libc::_exit(1);
        }
    }
    value.tv_sec as u64 * 1_000_000_000 + value.tv_nsec as u64
}

/// A CLOCK_MONOTONIC timer owned by the worker identified at creation.
/// Dropping the binding blocks further timer signals before retiring the IRQ receiver.
pub(crate) struct Binding<'a>(&'a Timer);

impl Timer {
    pub(crate) fn bind(&self, logical: usize) -> io::Result<Binding<'_>> {
        let mut event: libc::sigevent = unsafe { std::mem::zeroed() };
        event.sigev_notify = libc::SIGEV_THREAD_ID;
        event.sigev_notify_thread_id = unsafe { libc::syscall(libc::SYS_gettid) } as i32;
        event.sigev_signo = SIGNAL;
        event.sigev_value.sival_ptr = logical as *mut libc::c_void;
        let mut id: i32 = -1;
        if unsafe {
            libc::syscall(
                libc::SYS_timer_create,
                libc::CLOCK_MONOTONIC,
                &event,
                &mut id,
            )
        } < 0
        {
            return Err(io::Error::last_os_error());
        }
        self.id.store(id, Ordering::Release);
        Ok(Binding(self))
    }

    pub(crate) fn program(&self, delta: u64) -> io::Result<i32> {
        let now = now_ns();
        let claimed = self.arm(now, delta)?;
        if delta == u64::MAX && claimed == 0 {
            return Ok(0);
        }
        let mut spec: libc::itimerspec = unsafe { std::mem::zeroed() };
        if delta != 0 && delta != u64::MAX {
            let deadline = now + delta;
            spec.it_value.tv_sec = (deadline / 1_000_000_000) as _;
            spec.it_value.tv_nsec = (deadline % 1_000_000_000) as _;
            // Keep a masked IRQ pending until guest acknowledges its delivery.
            spec.it_interval.tv_nsec = RETRY_NS as _;
        }
        if unsafe {
            libc::syscall(
                libc::SYS_timer_settime,
                self.id.load(Ordering::Acquire),
                libc::TIMER_ABSTIME,
                &spec,
                std::ptr::null_mut::<libc::itimerspec>(),
            )
        } < 0
        {
            self.deadline.store(0, Ordering::Release);
            return Err(io::Error::last_os_error());
        }
        Ok(claimed)
    }
}

impl Drop for Binding<'_> {
    fn drop(&mut self) {
        let mut mask = unsafe { std::mem::zeroed() };
        unsafe {
            libc::sigemptyset(&mut mask);
            libc::sigaddset(&mut mask, SIGNAL);
            if libc::pthread_sigmask(libc::SIG_BLOCK, &mask, std::ptr::null_mut()) != 0
                || libc::syscall(libc::SYS_timer_delete, self.0.id.swap(-1, Ordering::AcqRel)) < 0
            {
                libc::_exit(1);
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn stale_delivery_never_consumes_a_rearmed_timer() {
        let timer = Timer::new(7);
        timer.arm(100, 10).unwrap();
        assert!(!timer.deliver(109, |_| panic!("early notification")));
        assert!(timer.deliver(110, |index| assert_eq!(index, 7)));
        assert_eq!(timer.arm(111, u64::MAX).unwrap(), 1);
        timer.arm(200, 20).unwrap();
        assert_eq!(timer.arm(201, u64::MAX).unwrap(), 0);
        assert!(!timer.deliver(219, |_| panic!("stale notification")));
        assert!(timer.deliver(220, |_| {}));
        timer.arm(220, 0).unwrap();
        assert_eq!(timer.arm(221, u64::MAX).unwrap(), 0);
    }

    #[test]
    fn expired_deliveries_retry_until_acknowledged() {
        let timer = Timer::new(1);
        timer.arm(1, 1).unwrap();
        assert!(timer.deliver(2, |_| {}));
        assert!(!timer.deliver(RETRY_NS + 1, |_| panic!("early retry")));
        assert!(timer.deliver(RETRY_NS + 2, |_| {}));
        assert_eq!(timer.arm(RETRY_NS + 3, u64::MAX).unwrap(), 1);
        assert!(!timer.deliver(RETRY_NS * 3, |_| panic!("already consumed")));
    }
}
