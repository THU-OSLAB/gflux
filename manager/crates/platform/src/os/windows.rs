//! Windows host platform.
use std::io;
use std::mem::size_of;
use std::os::windows::io::AsRawHandle;
use std::os::windows::process::CommandExt;
use std::process::{Child, Command, ExitStatus};
use std::sync::atomic::{AtomicI32, Ordering};
use std::time::Duration;

use async_trait::async_trait;
use tokio::time::sleep;
use windows_sys::Win32::Foundation::{CloseHandle, HANDLE, INVALID_HANDLE_VALUE};
use windows_sys::Win32::System::Console::{
    CTRL_BREAK_EVENT, CTRL_C_EVENT, CTRL_CLOSE_EVENT, CTRL_LOGOFF_EVENT, CTRL_SHUTDOWN_EVENT,
    SetConsoleCtrlHandler,
};
use windows_sys::Win32::System::Diagnostics::ToolHelp::{
    CreateToolhelp32Snapshot, TH32CS_SNAPTHREAD, THREADENTRY32, Thread32First, Thread32Next,
};
use windows_sys::Win32::System::JobObjects::{
    AssignProcessToJobObject, CreateJobObjectW, JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE,
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION, JobObjectExtendedLimitInformation,
    SetInformationJobObject, TerminateJobObject,
};
use windows_sys::Win32::System::SystemInformation::GROUP_AFFINITY;
use windows_sys::Win32::System::Threading::{
    CREATE_NEW_PROCESS_GROUP, CREATE_NO_WINDOW, CREATE_SUSPENDED, GetActiveProcessorCount,
    GetActiveProcessorGroupCount, OpenThread, ResumeThread, SetThreadGroupAffinity,
    THREAD_SET_INFORMATION, THREAD_SUSPEND_RESUME,
};

use crate::console::ConsoleProvider;
use crate::exports::StorageProvider;
use crate::os::{Accelerator, Capabilities, Os, Platform};
use crate::process::ManagedProcess;

pub(super) struct Windows;
pub(super) static PLATFORM: Windows = Windows;
impl Platform for Windows {
    fn os(&self) -> Os {
        Os::Windows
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
    fn storage_provider(&self) -> Option<&dyn StorageProvider> {
        None
    }
    fn console_provider(&self) -> Option<&dyn ConsoleProvider> {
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
        Ok(Box::new(OwnedChild::spawn(command, private_group)?))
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
            PLATFORM.capabilities().default_accelerator,
            Accelerator::Whpx
        );
        assert!(
            !PLATFORM
                .capabilities()
                .accelerators
                .contains(&Accelerator::Tcg)
        );
        assert!(PLATFORM.check_vm_support(Accelerator::Tcg).is_err());
    }
}

#[repr(i32)]
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Signal {
    Interrupt = 1,
    Terminate = 2,
    Resize = 3,
}

static STOP_SIGNAL: AtomicI32 = AtomicI32::new(0);
unsafe extern "system" fn control(event: u32) -> i32 {
    let signal = match event {
        CTRL_C_EVENT | CTRL_BREAK_EVENT => Signal::Interrupt,
        CTRL_CLOSE_EVENT | CTRL_LOGOFF_EVENT | CTRL_SHUTDOWN_EVENT => Signal::Terminate,
        _ => return 0,
    };
    STOP_SIGNAL.store(signal as i32, Ordering::Relaxed);
    1
}
fn install_signals() -> io::Result<()> {
    if unsafe { SetConsoleCtrlHandler(Some(control), 1) } == 0 {
        Err(io::Error::last_os_error())
    } else {
        Ok(())
    }
}
fn take_signal() -> Option<Signal> {
    match STOP_SIGNAL.swap(0, Ordering::Relaxed) {
        signal if signal == Signal::Interrupt as i32 => Some(Signal::Interrupt),
        signal if signal == Signal::Terminate as i32 => Some(Signal::Terminate),
        _ => None,
    }
}
fn take_resize() -> bool {
    false
}

/// Async console control notifications for Windows hosts.
pub struct Signals;

impl Signals {
    pub fn new() -> io::Result<Self> {
        install_signals()?;
        Ok(Self)
    }

    /// Wait for the next queued console signal or resize event.
    pub async fn next(&mut self) -> io::Result<Signal> {
        loop {
            if let Some(signal) = take_signal() {
                return Ok(signal);
            }
            if take_resize() {
                return Ok(Signal::Resize);
            }
            sleep(Duration::from_millis(50)).await;
        }
    }
}

struct Handle(HANDLE);
// SAFETY: Windows handles may be closed or used from another thread.
unsafe impl Send for Handle {}
impl Drop for Handle {
    fn drop(&mut self) {
        unsafe { CloseHandle(self.0) };
    }
}

fn resume_owned_process(pid: u32) -> io::Result<()> {
    let raw = unsafe { CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0) };
    if raw == INVALID_HANDLE_VALUE {
        return Err(io::Error::last_os_error());
    }
    let snapshot = Handle(raw);
    let mut entry: THREADENTRY32 = unsafe { std::mem::zeroed() };
    entry.dwSize = size_of::<THREADENTRY32>() as u32;
    let mut present = unsafe { Thread32First(snapshot.0, &mut entry) };
    while present != 0 {
        if entry.th32OwnerProcessID == pid {
            let raw = unsafe { OpenThread(THREAD_SUSPEND_RESUME, 0, entry.th32ThreadID) };
            if raw.is_null() {
                return Err(io::Error::last_os_error());
            }
            let thread = Handle(raw);
            if unsafe { ResumeThread(thread.0) } == u32::MAX {
                return Err(io::Error::last_os_error());
            }
            return Ok(());
        }
        present = unsafe { Thread32Next(snapshot.0, &mut entry) };
    }
    Err(io::Error::new(
        io::ErrorKind::NotFound,
        "suspended process has no primary thread",
    ))
}

pub struct OwnedChild {
    child: Child,
    status: Option<ExitStatus>,
    job: Handle,
}
impl OwnedChild {
    pub fn spawn(command: &mut Command, private_group: bool) -> io::Result<Self> {
        let raw = unsafe { CreateJobObjectW(std::ptr::null(), std::ptr::null()) };
        if raw.is_null() {
            return Err(io::Error::last_os_error());
        }
        let job = Handle(raw);
        let mut limits: JOBOBJECT_EXTENDED_LIMIT_INFORMATION = unsafe { std::mem::zeroed() };
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if unsafe {
            SetInformationJobObject(
                job.0,
                JobObjectExtendedLimitInformation,
                (&limits as *const JOBOBJECT_EXTENDED_LIMIT_INFORMATION).cast(),
                size_of::<JOBOBJECT_EXTENDED_LIMIT_INFORMATION>() as u32,
            )
        } == 0
        {
            return Err(io::Error::last_os_error());
        }
        command.creation_flags(
            CREATE_SUSPENDED
                | CREATE_NO_WINDOW
                | if private_group {
                    CREATE_NEW_PROCESS_GROUP
                } else {
                    0
                },
        );
        let mut child = command.spawn()?;
        if unsafe { AssignProcessToJobObject(job.0, child.as_raw_handle() as HANDLE) } == 0 {
            let error = io::Error::last_os_error();
            let _ = child.kill();
            let _ = child.wait();
            return Err(error);
        }
        let mut owned = Self {
            child,
            status: None,
            job,
        };
        if let Err(error) = resume_owned_process(owned.id()) {
            owned.terminate_blocking();
            return Err(error);
        }
        Ok(owned)
    }
    pub fn id(&self) -> u32 {
        self.child.id()
    }
    pub fn try_wait(&mut self) -> io::Result<Option<ExitStatus>> {
        if self.status.is_none() {
            self.status = self.child.try_wait()?;
        }
        Ok(self.status)
    }
    fn terminate_blocking(&mut self) {
        // Terminate descendants even after the direct child has exited.
        unsafe { TerminateJobObject(self.job.0, 1) };
        if self.status.is_none() {
            self.status = self.child.wait().ok();
        }
    }
}
#[async_trait]
impl ManagedProcess for OwnedChild {
    fn id(&self) -> u32 {
        self.child.id()
    }
    fn try_wait(&mut self) -> io::Result<Option<ExitStatus>> {
        OwnedChild::try_wait(self)
    }
    async fn wait_exit(&mut self) -> io::Result<ExitStatus> {
        if let Some(status) = self.status {
            return Ok(status);
        }
        loop {
            if let Some(status) = self.child.try_wait()? {
                self.status = Some(status);
                return Ok(status);
            }
            sleep(Duration::from_millis(50)).await;
        }
    }
    async fn stop(&mut self) {
        self.terminate_blocking();
    }
}
impl Drop for OwnedChild {
    fn drop(&mut self) {
        self.terminate_blocking()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[tokio::test(flavor = "current_thread")]
    async fn preserves_exit_status() {
        let mut command = Command::new("cmd");
        command.args(["/C", "exit 7"]);
        let mut child = OwnedChild::spawn(&mut command, true).unwrap();
        assert_eq!(child.wait_exit().await.unwrap().code(), Some(7));
    }
    #[tokio::test(flavor = "current_thread")]
    async fn stops_and_reaps_owned_child() {
        let mut command = Command::new("cmd");
        command.args(["/C", "ping -n 30 127.0.0.1 >NUL"]);
        let mut child = OwnedChild::spawn(&mut command, true).unwrap();
        child.stop().await;
        assert!(child.try_wait().unwrap().is_some());
        child.stop().await;
    }
}
