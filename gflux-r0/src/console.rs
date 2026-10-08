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
    if mode == CONSOLE_WRITE_RAW {
        crate::serial::write_raw(&buffer[..length as usize]);
    } else {
        crate::serial::write_bytes(&buffer[..length as usize]);
    }
    length as i64
}
