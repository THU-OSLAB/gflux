use crate::cpu::irq::IrqSave;
use crate::sync::lock::{CacheAligned, SpinLock};
use core::arch::asm;
use core::fmt::{self, Write};
use core::sync::atomic::{AtomicBool, Ordering};

const COM1: u16 = 0x3f8;
const DATA: u16 = 0;
const INTERRUPT_ENABLE: u16 = 1;
const FIFO_CONTROL: u16 = 2;
const LINE_CONTROL: u16 = 3;
const MODEM_CONTROL: u16 = 4;
const LINE_STATUS: u16 = 5;
const LINE_CONTROL_DLAB: u8 = 1 << 7;
const LINE_CONTROL_8N1: u8 = 0x03;
const FIFO_ENABLE_CLEAR_14B: u8 = 0xc7;
const MODEM_DTR_RTS_AUX2: u8 = 0x0b;
const TRANSMIT_EMPTY: u8 = 1 << 5;
const DATA_READY: u8 = 1;
const BAUD_DIVISOR_115200: u8 = 1;
static TX: CacheAligned<SpinLock<Serial>> = CacheAligned::new(SpinLock::new(Serial));
static BUFFERED: AtomicBool = AtomicBool::new(false);
static RX: CacheAligned<SpinLock<()>> = CacheAligned::new(SpinLock::new(()));

#[inline]
unsafe fn outb(port: u16, value: u8) {
    unsafe { asm!("out dx, al", in("dx") port, in("al") value, options(nomem, nostack)) };
}

#[inline]
unsafe fn inb(port: u16) -> u8 {
    let value: u8;
    unsafe { asm!("in al, dx", in("dx") port, out("al") value, options(nomem, nostack)) };
    value
}

pub fn init() {
    unsafe {
        outb(COM1 + INTERRUPT_ENABLE, 0);
        outb(COM1 + LINE_CONTROL, LINE_CONTROL_DLAB);
        outb(COM1 + DATA, BAUD_DIVISOR_115200);
        outb(COM1 + INTERRUPT_ENABLE, 0);
        outb(COM1 + LINE_CONTROL, LINE_CONTROL_8N1);
        outb(COM1 + FIFO_CONTROL, FIFO_ENABLE_CLEAR_14B);
        outb(COM1 + MODEM_CONTROL, MODEM_DTR_RTS_AUX2);
    }
}

struct Serial;

impl Serial {
    fn write_byte(&mut self, byte: u8) {
        while unsafe { inb(COM1 + LINE_STATUS) } & TRANSMIT_EMPTY == 0 {
            core::hint::spin_loop();
        }
        unsafe { outb(COM1 + DATA, byte) };
    }
}

impl Write for Serial {
    fn write_str(&mut self, text: &str) -> fmt::Result {
        for byte in text.bytes() {
            if byte == b'\n' {
                self.write_byte(b'\r');
            }
            self.write_byte(byte);
        }
        Ok(())
    }
}

pub fn buffer_runtime_output() {
    BUFFERED.store(true, Ordering::Release);
}

struct Diagnostic {
    bytes: [u8; 1024],
    len: usize,
}

impl Write for Diagnostic {
    fn write_str(&mut self, text: &str) -> fmt::Result {
        let end = self.len + text.len();
        if end > self.bytes.len() {
            return Err(fmt::Error);
        }
        self.bytes[self.len..end].copy_from_slice(text.as_bytes());
        self.len = end;
        Ok(())
    }
}

pub fn write(args: fmt::Arguments<'_>) {
    if BUFFERED.load(Ordering::Acquire) {
        let mut line = Diagnostic {
            bytes: [0; 1024],
            len: 0,
        };
        if line.write_fmt(args).is_ok() {
            crate::io::console::write_diagnostic(
                core::str::from_utf8(&line.bytes[..line.len]).unwrap(),
            );
            return;
        }
        // Exceptional oversized diagnostics still reach the UART intact.
    }
    let _irq = IrqSave::new();
    let _ = TX.lock().write_fmt(args);
}

/// Single sidecar consumer; never poll-wait for UART readiness.
pub fn try_write_byte(byte: u8) -> bool {
    let _irq = IrqSave::new();
    let Some(_serial) = TX.try_lock() else {
        return false;
    };
    if unsafe { inb(COM1 + LINE_STATUS) } & TRANSMIT_EMPTY == 0 {
        return false;
    }
    unsafe { outb(COM1 + DATA, byte) };
    true
}

pub fn input_ready() -> bool {
    unsafe { inb(COM1 + LINE_STATUS) & DATA_READY != 0 }
}

pub fn read_bytes(output: &mut [u8]) -> usize {
    let _irq = IrqSave::new();
    let Some(_guard) = RX.try_lock() else {
        return 0;
    };
    let mut count = 0;
    while count < output.len() && input_ready() {
        output[count] = unsafe { inb(COM1 + DATA) };
        count += 1;
    }
    count
}

#[macro_export]
macro_rules! print {
    ($($arg:tt)*) => ($crate::io::serial::write(format_args!($($arg)*)));
}

#[macro_export]
macro_rules! println {
    () => ($crate::print!("\n"));
    ($fmt:expr) => ($crate::print!(concat!($fmt, "\n")));
    ($fmt:expr, $($arg:tt)*) => ($crate::print!(concat!($fmt, "\n"), $($arg)*));
}
