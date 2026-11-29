use super::*;
pub(super) struct Linux;
pub(super) static BACKEND: Linux = Linux;
impl HostPlatform for Linux {
    fn os(&self) -> HostOs {
        HostOs::Linux
    }
    fn capabilities(&self) -> Capabilities {
        Capabilities {
            accelerators: &[Accelerator::Kvm, Accelerator::Tcg],
            default_accelerator: Accelerator::Kvm,
            exact_cpu_affinity: true,
            oci: true,
            virtiofs: true,
            bridged_terminal: true,
        }
    }
    fn storage_backend(&self) -> Option<&dyn crate::storage::StorageBackend> {
        Some(&crate::hostfs::LinuxVirtioFs)
    }
    fn console_backend(&self) -> Option<&dyn crate::console::ConsoleBackend> {
        Some(&crate::console::LinuxConsole)
    }
    fn check_vm_support(&self, _: Accelerator) -> io::Result<()> {
        Ok(())
    }
    fn qemu_binary(&self) -> &'static str {
        "qemu-system-x86_64"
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
        if cpu >= libc::CPU_SETSIZE as usize || tid > i32::MAX as u32 {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "CPU or thread ID exceeds Linux affinity capacity",
            ));
        }
        let mut set: libc::cpu_set_t = unsafe { std::mem::zeroed() };
        unsafe { libc::CPU_SET(cpu, &mut set) };
        if unsafe { libc::sched_setaffinity(tid as i32, size_of::<libc::cpu_set_t>(), &set) } != 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(())
    }
}
