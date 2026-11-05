use super::*;
use windows_sys::Win32::Foundation::CloseHandle;
use windows_sys::Win32::System::SystemInformation::GROUP_AFFINITY;
use windows_sys::Win32::System::Threading::{
    GetActiveProcessorCount, GetActiveProcessorGroupCount, OpenThread, SetThreadGroupAffinity,
    THREAD_SET_INFORMATION,
};
pub(super) struct Windows;
pub(super) static BACKEND: Windows = Windows;
impl HostPlatform for Windows {
    fn os(&self) -> HostOs {
        HostOs::Windows
    }
    fn capabilities(&self) -> Capabilities {
        Capabilities {
            accelerators: &[Accelerator::Whpx],
            default_accelerator: Accelerator::Whpx,
            exact_cpu_affinity: true,
            oci: false,
            virtiofs: false,
            bridged_terminal: false,
        }
    }
    fn storage_backend(&self) -> Option<&dyn crate::storage::StorageBackend> {
        None
    }
    fn console_backend(&self) -> Option<&dyn crate::console::ConsoleBackend> {
        None
    }
    fn check_vm_support(&self, accelerator: Accelerator) -> io::Result<()> {
        if accelerator != Accelerator::Whpx {
            return Err(io::Error::new(
                io::ErrorKind::Unsupported,
                "Windows guests require WHPX; TCG fallback is disabled",
            ));
        }
        if !hypervisor_running()? {
            return Err(io::Error::new(
                io::ErrorKind::Unsupported,
                "Windows Hypervisor is not running; enable Hyper-V and Windows Hypervisor Platform, reboot, then retry. VM launch refused",
            ));
        }
        Ok(())
    }
    fn qemu_binary(&self) -> &'static str {
        "qemu-system-x86_64.exe"
    }
    fn spawn(
        &self,
        command: &mut Command,
        private_group: bool,
    ) -> io::Result<Box<dyn ManagedProcess>> {
        Ok(Box::new(process::OwnedChild::spawn(
            command,
            private_group,
        )?))
    }
    fn pin_thread(&self, tid: u32, cpu: usize) -> io::Result<()> {
        let mut remaining = cpu;
        let mut affinity: GROUP_AFFINITY = unsafe { std::mem::zeroed() };
        let mut found = false;
        for group in 0..unsafe { GetActiveProcessorGroupCount() } {
            let count = unsafe { GetActiveProcessorCount(group) } as usize;
            if remaining < count {
                affinity.Group = group;
                affinity.Mask = 1usize.checked_shl(remaining as u32).ok_or_else(|| {
                    io::Error::new(
                        io::ErrorKind::InvalidInput,
                        "CPU exceeds group mask capacity",
                    )
                })?;
                found = true;
                break;
            }
            remaining -= count;
        }
        if !found {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "CPU is outside active Windows processor groups",
            ));
        }
        let handle = unsafe { OpenThread(THREAD_SET_INFORMATION, 0, tid) };
        if handle.is_null() {
            return Err(io::Error::last_os_error());
        }
        let result = unsafe { SetThreadGroupAffinity(handle, &affinity, std::ptr::null_mut()) };
        let error = io::Error::last_os_error();
        unsafe { CloseHandle(handle) };
        if result == 0 { Err(error) } else { Ok(()) }
    }
}

/// Load only the system API DLL; missing/disabled features yield a normal CLI error.
fn hypervisor_running() -> io::Result<bool> {
    use windows_sys::Win32::Foundation::FreeLibrary;
    use windows_sys::Win32::System::Hypervisor::{
        WHV_CAPABILITY, WHvCapabilityCodeHypervisorPresent,
    };
    use windows_sys::Win32::System::LibraryLoader::{
        GetProcAddress, LOAD_LIBRARY_SEARCH_SYSTEM32, LoadLibraryExW,
    };
    struct Module(windows_sys::Win32::Foundation::HMODULE);
    impl Drop for Module {
        fn drop(&mut self) {
            unsafe { FreeLibrary(self.0) };
        }
    }
    let name: Vec<u16> = "WinHvPlatform.dll\0".encode_utf16().collect();
    let raw = unsafe {
        LoadLibraryExW(
            name.as_ptr(),
            std::ptr::null_mut(),
            LOAD_LIBRARY_SEARCH_SYSTEM32,
        )
    };
    if raw.is_null() {
        return Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "Windows Hypervisor Platform API unavailable; enable Hyper-V and Windows Hypervisor Platform, reboot, then retry. VM launch refused",
        ));
    }
    let module = Module(raw);
    let procedure = unsafe { GetProcAddress(module.0, c"WHvGetCapability".as_ptr().cast()) }
        .ok_or_else(|| {
            io::Error::new(
                io::ErrorKind::Unsupported,
                "WHvGetCapability API unavailable; VM launch refused",
            )
        })?;
    type GetCapability =
        unsafe extern "system" fn(i32, *mut core::ffi::c_void, u32, *mut u32) -> i32;
    let query: GetCapability = unsafe { std::mem::transmute(procedure) };
    let mut capability = WHV_CAPABILITY::default();
    let mut written = 0;
    let result = unsafe {
        query(
            WHvCapabilityCodeHypervisorPresent,
            (&mut capability as *mut WHV_CAPABILITY).cast(),
            size_of::<WHV_CAPABILITY>() as u32,
            &mut written,
        )
    };
    if result < 0 {
        return Err(io::Error::new(
            io::ErrorKind::Unsupported,
            format!(
                "Windows Hypervisor capability query failed (HRESULT {:#010x}); enable Hyper-V and Windows Hypervisor Platform, reboot, then retry. VM launch refused",
                result as u32
            ),
        ));
    }
    if written < size_of::<i32>() as u32 {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "Windows Hypervisor API returned an incomplete capability; VM launch refused",
        ));
    }
    Ok(unsafe { capability.HypervisorPresent } != 0)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn requires_whpx_and_rejects_tcg() {
        assert_eq!(
            BACKEND.capabilities().default_accelerator,
            Accelerator::Whpx
        );
        assert!(
            !BACKEND
                .capabilities()
                .accelerators
                .contains(&Accelerator::Tcg)
        );
        assert!(BACKEND.check_vm_support(Accelerator::Tcg).is_err());
    }
}
