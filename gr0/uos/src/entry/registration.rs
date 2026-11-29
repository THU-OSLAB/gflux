//! One atomic per-CPU registration for Linux's notification/exception/return state.
use crate::abi::context::{CPU_REGISTRATION_VERSION, CpuRegistration};

pub fn register(address: u64) -> i64 {
    let mut config = CpuRegistration::empty();
    let bytes = unsafe {
        core::slice::from_raw_parts_mut(
            core::ptr::from_mut(&mut config).cast(),
            size_of::<CpuRegistration>(),
        )
    };
    if !unsafe { crate::mm::image::copy_from_kernel_buffer(address, bytes) }
        || config.version != CPU_REGISTRATION_VERSION
        || config.size != size_of::<CpuRegistration>() as u64
        || !crate::cpu::smp::validate_linux_handlers(
            config.notify_handler,
            config.notify_stack,
            config.notify_state,
        )
        || crate::entry::exception::validate_registration(&config.exception).is_err()
        || crate::entry::return_path::validate_registration(&config.return_path) != 0
    {
        return -22;
    }
    // This is the last fallible step. No handlers or mode are changed by a
    // rejected descriptor; all subsequent installs are local and infallible.
    let result = crate::instance::configure_linux_mpk(config.mpk);
    if result != 0 {
        return result;
    }
    crate::entry::notify::install_exceptions(config.exception);
    crate::entry::return_path::install_registration(config.return_path);
    crate::cpu::smp::install_linux_handlers(
        config.notify_handler,
        config.notify_stack,
        config.notify_state,
    );
    (u64::from(crate::cpu::local_pf_rf_safe()) * crate::abi::return_path::POLICY_RF_SAFE) as i64
}
