use std::env;
use std::fs;
#[cfg(target_os = "linux")]
use std::os::unix::fs::PermissionsExt;
#[cfg(target_os = "linux")]
use std::path::Path;
use std::process::ExitCode;

#[cfg(target_os = "linux")]
use gflux_manager::hostfs;
#[cfg(target_os = "linux")]
mod runner;
#[cfg(target_os = "linux")]
mod supervisor;

#[cfg(windows)]
use gflux_manager::cli as runner;

fn main() -> ExitCode {
    let mut args = env::args().skip(1);
    match args.next().as_deref() {
        Some("doctor") => doctor(),
        Some("qemu-command") => runner::print_command(args.collect()),
        Some("run-monitor") => runner::run(args.collect()),
        Some("run-bundle") => runner::run_bundle(args.collect()),
        Some("inspect-linux") => inspect_r3(args.collect()),
        Some("help") | Some("--help") | Some("-h") | None => {
            usage();
            ExitCode::SUCCESS
        }
        Some(command) => {
            eprintln!("gflux-manager: unknown command {command:?}\n");
            usage();
            ExitCode::from(2)
        }
    }
}

fn usage() {
    println!(
        "gflux-manager - gFlux instance lifecycle CLI\n\n\
         Usage:\n  gflux-manager doctor\n  \
         gflux-manager inspect-linux ELF_PATH\n  \
         gflux-manager qemu-command [OPTIONS]\n  \
         gflux-manager run-monitor [--name NAME] [--image PATH] [--bios PATH] [--cpus N] [--memory SIZE] \
         [--accel kvm|whpx|tcg] [--qemu PATH] [--cpu-model MODEL] [--host-cpus LIST] [--vfio BDF] [--hostfs MANIFEST] [--virtiofsd PATH]\n  \
         gflux-manager run-bundle [--backend monitor] --bundle DIRECTORY --image OCI_BOOTSTRAP_ISO \
         [--backend-cpu CPU] [--console-log NEW_PATH] [run-monitor options, except --hostfs]\n\n\
         Linux: run-bundle --backend linux --bundle DIRECTORY --kernel LIBOS_SO --init INIT --runtime LIBC_DIRECTORY --host-cpus LIST [--timer-cpu CPU] [--counter-hz HZ] [--memory BYTES] [--linux-backend EXECUTABLE] [--console-log NEW_PATH]"
    );
}

fn inspect_r3(args: Vec<String>) -> ExitCode {
    use gflux_abi::elf::{ElfImage, LINUX_IMAGE_END, LINUX_IMAGE_START};
    if args.len() != 1 {
        eprintln!("usage: gflux-manager inspect-linux ELF_PATH");
        return ExitCode::from(2);
    }
    let bytes = match fs::read(&args[0]) {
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

#[cfg(target_os = "linux")]
fn command_exists(name: &str) -> bool {
    env::var_os("PATH").is_some_and(|paths| {
        env::split_paths(&paths).any(|dir| {
            let candidate = dir.join(name);
            candidate
                .metadata()
                .is_ok_and(|meta| meta.is_file() && meta.permissions().mode() & 0o111 != 0)
        })
    })
}

#[cfg(target_os = "linux")]
fn first_cpu_flags() -> String {
    fs::read_to_string("/proc/cpuinfo")
        .ok()
        .and_then(|text| {
            text.lines()
                .find(|line| line.starts_with("flags") || line.starts_with("Features"))
                .and_then(|line| line.split_once(':'))
                .map(|(_, flags)| flags.trim().to_owned())
        })
        .unwrap_or_default()
}

#[cfg(target_os = "linux")]
fn module_parameter(module: &str, parameter: &str) -> String {
    fs::read_to_string(format!("/sys/module/{module}/parameters/{parameter}"))
        .map(|text| text.trim().to_owned())
        .unwrap_or_else(|_| "n/a".to_owned())
}

#[cfg(target_os = "linux")]
fn doctor() -> ExitCode {
    let flags = first_cpu_flags();
    let kvm = Path::new("/dev/kvm");
    let kvm_access = fs::OpenOptions::new()
        .read(true)
        .write(true)
        .open(kvm)
        .is_ok();
    let vendor = if flags.contains(" vmx ") || flags.starts_with("vmx ") {
        "Intel"
    } else if flags.contains(" svm ") || flags.starts_with("svm ") {
        "AMD"
    } else {
        "unknown"
    };

    println!("gFlux host doctor: Linux");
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
        Path::new("/usr/lib/grub/i386-pc/cdboot.img").exists()
    );
    println!("  rustc:                  {}", command_exists("rustc"));
    println!("  cargo:                  {}", command_exists("cargo"));
    println!(
        "  CPU MPK (pku):          {}",
        flags.split_whitespace().any(|f| f == "pku")
    );
    println!(
        "  CPU x2APIC:             {}",
        flags.split_whitespace().any(|f| f == "x2apic")
    );
    println!(
        "  kvm_intel nested/apicv: {}/{}",
        module_parameter("kvm_intel", "nested"),
        module_parameter("kvm_intel", "enable_apicv")
    );

    if !kvm_access {
        println!("  note: use GFLUX_QEMU_SUDO=1 or grant this user /dev/kvm access");
    }
    if !kvm.exists()
        || !command_exists("qemu-system-x86_64")
        || !command_exists("grub-mkrescue")
        || !command_exists("xorriso")
        || !command_exists("mformat")
        || !Path::new("/usr/lib/grub/i386-pc/cdboot.img").exists()
    {
        ExitCode::FAILURE
    } else {
        ExitCode::SUCCESS
    }
}

#[cfg(windows)]
fn doctor() -> ExitCode {
    gflux_manager::cli::doctor()
}
