//! Validate R3 exception registration and place task-owned exception snapshots.
use gflux_r0::context::{ExceptionRegistration, GuestContext};

pub fn validate_registration(address: u64) -> Result<ExceptionRegistration, i64> {
    let mut config = ExceptionRegistration::empty();
    let bytes = unsafe {
        core::slice::from_raw_parts_mut(
            core::ptr::addr_of_mut!(config).cast(),
            size_of::<ExceptionRegistration>(),
        )
    };
    if !crate::image::copy_from_kernel_buffer(address, bytes)
        || !config.valid_layout()
        || !crate::image::user_range(config.handler, 1, false, true)
        || !crate::image::user_range(
            config.stack_top_pointer,
            size_of::<u64>() as u64,
            false,
            false,
        )
        || !crate::image::user_range(config.in_kernel_pointer, 1, false, false)
    {
        return Err(-22);
    }
    Ok(config)
}

pub fn read_stack_state(config: &ExceptionRegistration) -> Option<(u64, bool)> {
    let mut top = [0_u8; size_of::<u64>()];
    let mut mode = [0_u8; 1];
    if !crate::image::copy_from_kernel_buffer(config.stack_top_pointer, &mut top)
        || !crate::image::copy_from_kernel_buffer(config.in_kernel_pointer, &mut mode)
        || mode[0] > 1
    {
        return None;
    }
    Some((u64::from_le_bytes(top), mode[0] != 0))
}

pub fn write_context(address: u64, context: &GuestContext) -> bool {
    let bytes = unsafe {
        core::slice::from_raw_parts(
            core::ptr::from_ref(context).cast(),
            size_of::<GuestContext>(),
        )
    };
    crate::image::copy_to_kernel_buffer(address, bytes)
}
