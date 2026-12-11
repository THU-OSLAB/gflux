//! Command implementations shared by every host platform.
use std::process::{Command, ExitCode};

use crate::launch::engine;

pub async fn run(args: Vec<String>) -> ExitCode {
    engine::run(args).await
}

pub fn print_command(args: Vec<String>) -> ExitCode {
    engine::print_command(args)
}

pub async fn run_bundle(args: Vec<String>) -> ExitCode {
    engine::run_bundle(args).await
}

pub fn inspect_linux(args: Vec<String>) -> ExitCode {
    use gflux_abi::elf::{ElfImage, LINUX_IMAGE_END, LINUX_IMAGE_START};
    if args.len() != 1 {
        eprintln!("usage: gflux-manager inspect-linux ELF_PATH");
        return ExitCode::from(2);
    }
    let bytes = match std::fs::read(&args[0]) {
        Ok(bytes) => bytes,
        Err(error) => {
            eprintln!("gflux-manager: {}: {error}", args[0]);
            return ExitCode::FAILURE;
        }
    };
    let image = match ElfImage::parse(&bytes, LINUX_IMAGE_START, LINUX_IMAGE_END) {
        Ok(image) => image,
        Err(error) => {
            eprintln!("gflux-manager: rejected Linux ELF: {error:?}");
            return ExitCode::FAILURE;
        }
    };
    println!("Linux ELF entry={:#x}", image.entry());
    for segment in image.segments() {
        println!(
            "  load pa={:#x} va={:#x} filesz={} memsz={} flags={:#x}",
            segment.physical_address,
            segment.virtual_address,
            segment.file_size,
            segment.memory_size,
            segment.flags
        );
    }
    ExitCode::SUCCESS
}

/// Report host virtualization readiness for the QEMU VM and Linux host.
pub fn doctor() -> ExitCode {
    let host = platform::current();
    let caps = host.capabilities();
    let runtime_ready = match host.check_vm_support(caps.default_accelerator) {
        Ok(()) => true,
        Err(error) => {
            eprintln!("gflux-manager: {error}");
            false
        }
    };
    println!("gflux host doctor: {:?}", host.os());
    println!("  default accelerator: {}", caps.default_accelerator.name());
    println!("  host accelerators: {:?}", caps.accelerators);
    println!("  exact CPU binding: {}", caps.exact_cpu_affinity);
    println!(
        "  OCI / virtio-fs / bridged terminal: {} / {} / {}",
        caps.oci, caps.virtiofs, caps.bridged_terminal
    );
    #[cfg(target_os = "linux")]
    let tools_ready = linux_tools();
    #[cfg(not(target_os = "linux"))]
    let tools_ready = true;
    let qemu_ready = match Command::new(host.qemu_binary()).arg("--version").output() {
        Ok(output) if output.status.success() => {
            print!("{}", String::from_utf8_lossy(&output.stdout));
            match Command::new(host.qemu_binary())
                .args(["-accel", "help"])
                .output()
            {
                Ok(output) if output.status.success() => {
                    print!("{}", String::from_utf8_lossy(&output.stdout));
                    true
                }
                _ => false,
            }
        }
        Ok(_) | Err(_) => {
            eprintln!("gflux-manager: {} is unavailable", host.qemu_binary());
            false
        }
    };
    if runtime_ready && qemu_ready && tools_ready {
        ExitCode::SUCCESS
    } else {
        ExitCode::FAILURE
    }
}

#[cfg(target_os = "linux")]
fn linux_tools() -> bool {
    use std::os::unix::fs::PermissionsExt;

    fn command_exists(name: &str) -> bool {
        std::env::var_os("PATH").is_some_and(|paths| {
            std::env::split_paths(&paths).any(|dir| {
                let candidate = dir.join(name);
                candidate
                    .metadata()
                    .is_ok_and(|meta| meta.is_file() && meta.permissions().mode() & 0o111 != 0)
            })
        })
    }

    fn first_cpu_flags() -> String {
        std::fs::read_to_string("/proc/cpuinfo")
            .ok()
            .and_then(|text| {
                text.lines()
                    .find(|line| line.starts_with("flags") || line.starts_with("Features"))
                    .and_then(|line| line.split_once(':'))
                    .map(|(_, flags)| flags.trim().to_owned())
            })
            .unwrap_or_default()
    }

    fn module_parameter(module: &str, parameter: &str) -> String {
        std::fs::read_to_string(format!("/sys/module/{module}/parameters/{parameter}"))
            .map(|text| text.trim().to_owned())
            .unwrap_or_else(|_| "n/a".to_owned())
    }

    let flags = first_cpu_flags();
    let vendor = if flags.contains(" vmx ") || flags.starts_with("vmx ") {
        "Intel"
    } else if flags.contains(" svm ") || flags.starts_with("svm ") {
        "AMD"
    } else {
        "unknown"
    };
    let kvm = std::path::Path::new("/dev/kvm");
    let kvm_access = std::fs::OpenOptions::new()
        .read(true)
        .write(true)
        .open(kvm)
        .is_ok();
    println!("  virtualization vendor: {vendor}");
    println!("  /dev/kvm present:       {}", kvm.exists());
    println!("  /dev/kvm accessible:    {kvm_access}");
    println!(
        "  qemu-system-x86_64:     {}",
        command_exists("qemu-system-x86_64")
    );
    println!(
        "  grub-mkrescue:          {}",
        command_exists("grub-mkrescue")
    );
    println!("  xorriso:                {}", command_exists("xorriso"));
    println!("  mformat (mtools):       {}", command_exists("mformat"));
    println!(
        "  GRUB BIOS modules:      {}",
        std::path::Path::new("/usr/lib/grub/i386-pc/cdboot.img").exists()
    );
    println!(
        "  CPU x2APIC:             {}",
        flags.split_whitespace().any(|flag| flag == "x2apic")
    );
    println!(
        "  kvm_intel nested/apicv: {}/{}",
        module_parameter("kvm_intel", "nested"),
        module_parameter("kvm_intel", "enable_apicv")
    );
    if !kvm_access {
        println!("  note: use GFLUX_QEMU_SUDO=1 or grant this user /dev/kvm access");
    }
    kvm.exists()
        && command_exists("qemu-system-x86_64")
        && command_exists("grub-mkrescue")
        && command_exists("xorriso")
        && command_exists("mformat")
        && std::path::Path::new("/usr/lib/grub/i386-pc/cdboot.img").exists()
}

pub fn usage() {
    println!(
        "gflux-manager - gflux instance lifecycle CLI\n\n\
         Usage:\n  gflux-manager doctor\n  \
         gflux-manager inspect-linux ELF_PATH\n  \
         gflux-manager qemu-command [OPTIONS]\n  \
         gflux-manager run-uos [--name NAME] [--image PATH] [--bios PATH] [--cpus N] [--memory SIZE] \
         [--accel kvm|whpx|tcg] [--qemu PATH] [--cpu-model MODEL] [--host-cpus LIST] [--vfio BDF] [--hostfs MANIFEST] [--virtiofsd PATH]\n  \
         gflux-manager run-bundle [--host uos] --bundle DIRECTORY --image OCI_BOOTSTRAP_ISO \
         [--host-cpu CPU] [--console-log NEW_PATH] [run-uos options, except --hostfs]\n\n\
         Linux: run-bundle --host linux --bundle DIRECTORY --kernel GUEST_SO --init INIT --host-cpus LIST [--counter-hz HZ] [--memory BYTES] [--host-executable EXECUTABLE] [--console-log NEW_PATH] [--net-ifname IFNAME] [--net-addr ADDR/PREFIX] [--net-gateway ADDR]"
    );
}
