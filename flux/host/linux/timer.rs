//! One-shot delivery with explicit acknowledgement. Pending retries cannot
//! consume a newer deadline installed after a previous IRQ was claimed.
use std::io;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::thread::JoinHandle;

const PENDING: u64 = 1 << 63;
const RETRY_NS: u64 = 1_000_000;

pub struct Timer {
    deadline: AtomicU64,
    index: usize,
}

impl Timer {
    pub fn new(index: usize) -> Self {
        Self {
            deadline: AtomicU64::new(0),
            index,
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

// The timer callbacks can run in separate Linux mm views of the shared arena.
// Use a process-shared futex and keep a notification latched across the scan
// and the transition to sleep.
#[derive(Default)]
struct Wake(AtomicU32);

impl Wake {
    fn notify(&self) {
        if self.0.swap(1, Ordering::Release) == 0 {
            unsafe {
                libc::syscall(libc::SYS_futex, self.0.as_ptr(), libc::FUTEX_WAKE, 1);
            }
        }
    }

    fn wait(&self, deadline: Option<u64>) {
        let timeout = deadline.map(|ns| libc::timespec {
            tv_sec: (ns / 1_000_000_000) as _,
            tv_nsec: (ns % 1_000_000_000) as _,
        });
        let timeout = timeout
            .as_ref()
            .map_or(std::ptr::null(), std::ptr::from_ref);
        let result = unsafe {
            libc::syscall(
                libc::SYS_futex,
                self.0.as_ptr(),
                libc::FUTEX_WAIT_BITSET,
                0,
                timeout,
                std::ptr::null::<u32>(),
                libc::FUTEX_BITSET_MATCH_ANY,
            )
        };
        if result < 0
            && !matches!(
                io::Error::last_os_error().raw_os_error(),
                Some(libc::EAGAIN | libc::EINTR | libc::ETIMEDOUT)
            )
        {
            std::process::abort();
        }
    }

    fn serve(&self, timers: &[Timer], stop: &AtomicBool, mut notify: impl FnMut(usize)) {
        loop {
            self.0.swap(0, Ordering::Acquire);
            if stop.load(Ordering::Acquire) {
                return;
            }
            let now = now_ns();
            let mut earliest = None;
            for timer in timers {
                timer.deliver(now, &mut notify);
                let next = timer.deadline.load(Ordering::Acquire) & !PENDING;
                if next != 0 {
                    earliest = Some(earliest.map_or(next, |ns: u64| ns.min(next)));
                }
            }
            self.wait(earliest);
        }
    }
}

pub struct Service {
    wake: Arc<Wake>,
    stop: Arc<AtomicBool>,
    quiescent: Arc<AtomicBool>,
    worker: Option<JoinHandle<()>>,
}

impl Service {
    #[cfg(target_arch = "x86_64")]
    pub fn start(timers: Arc<[Timer]>, host_cpu: usize) -> io::Result<Self> {
        let stop = Arc::new(AtomicBool::new(false));
        let owned_stop = stop.clone();
        let wake = Arc::new(Wake::default());
        let worker_wake = wake.clone();
        let quiescent = Arc::new(AtomicBool::new(false));
        let owned_quiescent = quiescent.clone();
        let (sender, receiver) = std::sync::mpsc::sync_channel(1);
        let worker = std::thread::Builder::new()
            .name("gflux-timers".into())
            .spawn(move || {
                let setup = crate::cpu::bind_current(host_cpu)
                    .and_then(|_| crate::device::Registration::sender());
                let sender_fd = match setup {
                    Ok(fd) => {
                        if sender.send(Ok(())).is_err() {
                            return;
                        }
                        fd
                    }
                    Err(error) => {
                        let _ = sender.send(Err(error));
                        return;
                    }
                };
                worker_wake.serve(&timers, &owned_stop, |index| unsafe {
                    crate::host::linux::arch::x86::notify(index);
                });
                drop(sender_fd);
                owned_quiescent.store(true, Ordering::Release);
            })?;
        match receiver.recv() {
            Ok(Ok(())) => Ok(Self {
                wake,
                stop,
                quiescent,
                worker: Some(worker),
            }),
            Ok(Err(error)) => {
                let _ = worker.join();
                Err(error)
            }
            Err(error) => {
                let _ = worker.join();
                Err(io::Error::other(error))
            }
        }
    }
}

impl Service {
    pub fn deadline_changed(&self) {
        self.wake.notify();
    }

    /// Finish every send before CPU owners withdraw native UINTR receivers.
    pub fn quiesce(&self) {
        self.stop.store(true, Ordering::Release);
        self.wake.notify();
        let deadline = now_ns().saturating_add(5_000_000_000);
        while !self.quiescent.load(Ordering::Acquire) {
            if now_ns() >= deadline {
                unsafe {
                    libc::_exit(1);
                }
            }
            std::thread::yield_now();
        }
    }
}

impl Drop for Service {
    fn drop(&mut self) {
        self.quiesce();
        if let Some(worker) = self.worker.take()
            && worker.join().is_err()
        {
            unsafe {
                libc::_exit(1);
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn retirement_waits_for_the_last_inflight_send() {
        let stop = Arc::new(AtomicBool::new(false));
        let quiescent = Arc::new(AtomicBool::new(false));
        let entered = Arc::new(std::sync::Barrier::new(2));
        let release = Arc::new(std::sync::Barrier::new(2));
        let owned_entered = entered.clone();
        let owned_release = release.clone();
        let owned_quiescent = quiescent.clone();
        let worker = std::thread::spawn(move || {
            owned_entered.wait();
            owned_release.wait();
            owned_quiescent.store(true, Ordering::Release);
        });
        let service = Service {
            wake: Arc::default(),
            stop: stop.clone(),
            quiescent,
            worker: Some(worker),
        };
        entered.wait();
        std::thread::scope(|scope| {
            let (sender, receiver) = std::sync::mpsc::channel();
            scope.spawn(move || {
                service.quiesce();
                sender.send(()).unwrap();
            });
            while !stop.load(Ordering::Acquire) {
                std::thread::yield_now();
            }
            assert!(matches!(
                receiver.recv_timeout(std::time::Duration::from_millis(30)),
                Err(std::sync::mpsc::RecvTimeoutError::Timeout)
            ));
            release.wait();
            receiver
                .recv_timeout(std::time::Duration::from_secs(1))
                .unwrap();
        });
    }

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
