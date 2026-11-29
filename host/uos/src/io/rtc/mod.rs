//! Read the Q35 MC146818 RTC once during host boot. No App I/O permission is added.
//! See Linux drivers/rtc/rtc-mc146818-lib.c for the seconds/UIP read protocol.
use self::calendar::Calendar;
use core::arch::asm;

const INDEX: u16 = 0x70;
const DATA: u16 = 0x71;

fn read(register: u8) -> u8 {
    let value: u8;
    // The boot owner is the only CMOS user; neither an AP nor an NMI handler
    // accesses it. Keep the platform's NMI-enabled policy (index bit 7 clear).
    // Port 0x70 is write-only on QEMU: do not "restore" a bogus 0xff readback.
    unsafe {
        asm!("out dx, al", in("dx") INDEX, in("al") register, options(nostack, nomem));
        asm!("in al, dx", in("dx") DATA, out("al") value, options(nostack, nomem));
    }
    value
}

pub fn boot_sample(tsc_hz: u64) -> Option<(u64, u64)> {
    if tsc_hz == 0 {
        return None;
    }
    let _irq = crate::cpu::irq::IrqSave::new();
    let started = crate::cpu::tsc();
    // Bound both real time and I/O count if the RTC is absent or stuck at UIP.
    for _ in 0..10_000 {
        if crate::cpu::tsc().wrapping_sub(started) > tsc_hz / 10 {
            break;
        }
        let second = read(0);
        let sample_tsc = crate::cpu::tsc();
        let status = read(0x0a);
        if status & 0x80 != 0 || status & 0x70 != 0x20 || read(0) != second {
            continue;
        }
        if read(0x0d) & 0x80 == 0 {
            return None;
        }
        let calendar = Calendar {
            second,
            minute: read(2),
            hour: read(4),
            day: read(7),
            month: read(8),
            year: read(9),
            century: read(0x32),
            control: read(0x0b),
        };
        if read(0x0a) & 0x80 != 0
            || read(0) != second
            || crate::cpu::tsc().wrapping_sub(sample_tsc) >= tsc_hz / 10
        {
            continue;
        }
        return calendar.unix_seconds().map(|seconds| (seconds, sample_tsc));
    }
    None
}

mod calendar;
