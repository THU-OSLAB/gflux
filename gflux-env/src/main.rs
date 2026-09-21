use std::env;
use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::path::Path;
use std::process::{Command, ExitCode};

fn main() -> ExitCode {
    let mut args = env::args().skip(1);
    match args.next().as_deref() {
        Some("doctor") => doctor(),
        Some("qemu-command") => qemu_command(args.collect()),
        Some("help") | Some("--help") | Some("-h") | None => {
            usage();
            ExitCode::SUCCESS
        }
        Some(command) => {
            eprintln!("gflux-env: unknown command {command:?}\n");
            usage();
            ExitCode::from(2)
        }
    }
}

fn usage() {
    println!(
        "gflux-env - gFlux guest lifecycle CLI\n\n\
         Usage:\n  gflux-env doctor\n  \
         gflux-env qemu-command [--image PATH] [--cpus N] [--memory SIZE] [--accel kvm|tcg]"
    );
}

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

fn module_parameter(module: &str, parameter: &str) -> String {
    fs::read_to_string(format!("/sys/module/{module}/parameters/{parameter}"))
        .map(|text| text.trim().to_owned())
        .unwrap_or_else(|_| "n/a".to_owned())
}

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

    println!("gFlux host doctor");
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

fn qemu_command(args: Vec<String>) -> ExitCode {
    let mut image = "build/gflux-r0.iso".to_owned();
    let mut cpus = "1".to_owned();
    let mut memory = "256M".to_owned();
    let mut accel = "kvm".to_owned();
    let mut iter = args.into_iter();
    while let Some(arg) = iter.next() {
        let Some(value) = iter.next() else {
            eprintln!("missing value for {arg}");
            return ExitCode::from(2);
        };
        match arg.as_str() {
            "--image" => image = value,
            "--cpus" => cpus = value,
            "--memory" => memory = value,
            "--accel" => accel = value,
            _ => {
                eprintln!("unknown option {arg:?}");
                return ExitCode::from(2);
            }
        }
    }
    let cpu = if accel == "kvm" { "host" } else { "max" };
    let argv = [
        "qemu-system-x86_64",
        "-machine",
        &format!("q35,accel={accel}"),
        "-cpu",
        cpu,
        "-smp",
        &cpus,
        "-m",
        &memory,
        "-display",
        "none",
        "-serial",
        "stdio",
        "-monitor",
        "none",
        "-no-reboot",
        "-no-shutdown",
        "-cdrom",
        &image,
    ];
    println!("{}", shell_join(&argv));
    ExitCode::SUCCESS
}

fn shell_join(args: &[&str]) -> String {
    args.iter()
        .map(|arg| {
            if arg
                .bytes()
                .all(|byte| byte.is_ascii_alphanumeric() || b"-_./,=".contains(&byte))
            {
                (*arg).to_owned()
            } else {
                format!("'{}'", arg.replace('\'', "'\\''"))
            }
        })
        .collect::<Vec<_>>()
        .join(" ")
}

#[allow(dead_code)]
fn command_output(program: &str, args: &[&str]) -> Option<String> {
    Command::new(program)
        .args(args)
        .output()
        .ok()
        .filter(|output| output.status.success())
        .map(|output| String::from_utf8_lossy(&output.stdout).trim().to_owned())
}
