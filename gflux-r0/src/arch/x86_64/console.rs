//! VM console service and input wakeup policy. The caller checks the Flux
//! execution domain before dispatching here; hardware UART I/O is in serial.
use core::sync::atomic::{AtomicU8, Ordering};
use gflux_r0::abi::{
    CONSOLE_SOFT_VECTOR, GATE_INVALID_ARGUMENT, SERVICE_CONSOLE_NOTIFY, SERVICE_CONSOLE_READ,
    SERVICE_CONSOLE_WRITE,
};
use gflux_r0::core_alloc::UNASSIGNED_VCPU;

// One console for the single Linux instance. Enable only while a TTY is open.
static TARGET: AtomicU8 = AtomicU8::new(UNASSIGNED_VCPU);

pub fn service(operation: u64, address: u64, length: u64, cpu: u8) -> i64 {
    match operation {
        SERVICE_CONSOLE_NOTIFY => match address {
            0 => {
                TARGET.store(UNASSIGNED_VCPU, Ordering::Release);
                0
            }
            1 => {
                TARGET.store(cpu, Ordering::Release);
                0
            }
            _ => GATE_INVALID_ARGUMENT,
        },
        SERVICE_CONSOLE_READ => read(address, length),
        SERVICE_CONSOLE_WRITE => write(address, length),
        _ => GATE_INVALID_ARGUMENT,
    }
}

fn read(address: u64, length: u64) -> i64 {
    let mut buffer = [0_u8; 256];
    if length == 0 {
        return 0;
    }
    if length > buffer.len() as u64 || !super::image::user_range(address, length, true, false) {
        return -14;
    }
    let count = crate::serial::read_bytes(&mut buffer[..length as usize]);
    if count == 0 || super::image::copy_to_kernel_buffer(address, &buffer[..count]) {
        count as i64
    } else {
        -14
    }
}

fn write(address: u64, length: u64) -> i64 {
    let mut buffer = [0_u8; 256];
    if length == 0 {
        return 0;
    }
    if length > buffer.len() as u64
        || !super::image::copy_from_kernel_buffer(address, &mut buffer[..length as usize])
    {
        return -14;
    }
    crate::serial::write_raw(&buffer[..length as usize]);
    length as i64
}

pub fn poll() {
    let target = TARGET.load(Ordering::Acquire);
    if target != UNASSIGNED_VCPU && crate::serial::input_ready() {
        let _ = super::smp::post_linux_notification(target, CONSOLE_SOFT_VECTOR);
    }
}
