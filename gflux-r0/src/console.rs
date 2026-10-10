//! VM console syscall and input wakeup policy. The caller checks the Flux
//! execution domain before dispatching here; hardware UART I/O is in serial.
use gflux_r0::abi::{GATE_INVALID_ARGUMENT, Syscall};

// Each R3 uses the generic HVC polling worker, driven by its Linux timers.
// Console input requires no sidecar poll loop or global wakeup destination.
pub fn syscall(operation: Syscall, address: u64, length: u64, _cpu: u8) -> i64 {
    match operation {
        Syscall::ConsoleRead => read(address, length),
        // Reserved wire opcode; this transport no longer subscribes to a
        // sidecar-generated console IRQ.
        Syscall::ConsoleSubscribe => -95,
        _ => GATE_INVALID_ARGUMENT,
    }
}

fn read(address: u64, length: u64) -> i64 {
    // The shared boot UART's input belongs to the first instance. Additional
    // R3s keep diagnostic output but cannot consume its input stream.
    if crate::instance::active() && crate::instance::current_owner() != 1 {
        return 0;
    }
    let mut buffer = [0_u8; 256];
    if length == 0 {
        return 0;
    }
    if length > buffer.len() as u64 {
        return -14;
    }
    let count = crate::serial::read_bytes(&mut buffer[..length as usize]);
    if count == 0 || unsafe { crate::image::copy_to_kernel_buffer(address, &buffer[..count]) } {
        count as i64
    } else {
        -14
    }
}

// Keep the largest buffer off the common syscall/IPI stack path.
#[inline(never)]
pub fn write(address: u64, length: u64, mode: u64) -> i64 {
    use gflux_r0::abi::{CONSOLE_WRITE_RAW, CONSOLE_WRITE_TEXT};
    let limit = match mode {
        CONSOLE_WRITE_RAW => 256,
        CONSOLE_WRITE_TEXT => 4096,
        _ => return GATE_INVALID_ARGUMENT,
    };
    let mut buffer = [0_u8; 4096];
    if length == 0 {
        return 0;
    }
    if length > limit
        || !unsafe {
            crate::image::copy_from_kernel_buffer(address, &mut buffer[..length as usize])
        }
    {
        return -14;
    }
    let output = crate::instance::console(crate::instance::current_owner()).unwrap_or(&SINGLE);
    while !output.push(&buffer[..length as usize], mode == CONSOLE_WRITE_TEXT) {
        // Only the sidecar consumes. Keeping that single consumer preserves
        // stream ordering while a full queue applies bounded backpressure.
        core::hint::spin_loop();
    }
    length as i64
}

pub(crate) struct Output(gflux_r0::sync::SpinLock<gflux_r0::console_ring::ConsoleRing<16384>>);
impl Output {
    pub(crate) const fn new() -> Self {
        Self(gflux_r0::sync::SpinLock::new(
            gflux_r0::console_ring::ConsoleRing::new(),
        ))
    }
    fn push(&self, bytes: &[u8], text: bool) -> bool {
        let _irq = crate::irq::IrqSave::new();
        self.0.lock().push(bytes, text)
    }
    fn pop(&self, bytes: &mut [u8]) -> (usize, bool) {
        let _irq = crate::irq::IrqSave::new();
        self.0.lock().pop(bytes)
    }
}
static SINGLE: Output = Output::new();

/// Sidecar-owned state; only one byte may be in flight outside a ring.
/// UART backpressure never stalls the clock service or drops output.
pub struct Drain {
    cursor: usize,
    pending: Option<u8>,
}
impl Drain {
    pub const fn new() -> Self {
        Self {
            cursor: 0,
            pending: None,
        }
    }
    pub fn poll(&mut self) {
        if self.pending.is_none() {
            let count = crate::instance::all().len() + 1;
            for _ in 0..count {
                self.cursor %= count;
                let output = if self.cursor == 0 {
                    &SINGLE
                } else {
                    crate::instance::console(self.cursor as u64).unwrap()
                };
                let mut byte = [0];
                let (len, boundary) = output.pop(&mut byte);
                if boundary {
                    self.cursor = (self.cursor + 1) % count;
                }
                if len != 0 {
                    self.pending = Some(byte[0]);
                    break;
                }
            }
        }
        if let Some(byte) = self.pending
            && crate::serial::try_write_byte(byte)
        {
            self.pending = None;
        }
    }
}

pub fn write_diagnostic(text: &str) {
    while !SINGLE.push(text.as_bytes(), true) {
        core::hint::spin_loop();
    }
}
