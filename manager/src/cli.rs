//! Common command handlers. OCI adds policy through its host backend.
use crate::{platform, qemu::VmConfig};
use std::process::{Command, ExitCode};

pub fn run(args: Vec<String>) -> ExitCode {
    match VmConfig::parse(platform::current(), args) {
        Ok(config) => match crate::lifecycle::run_config(&config, platform::current()) {
            Ok(code) => ExitCode::from(code),
            Err(error) => {
                eprintln!("gflux-manager: {error}");
                ExitCode::FAILURE
            }
        },
        Err(error) => {
            eprintln!("gflux-manager: {error}");
            ExitCode::from(2)
        }
    }
}
pub fn print_command(args: Vec<String>) -> ExitCode {
    match VmConfig::parse(platform::current(), args) {
        Ok(config) => {
            if config.console_log.is_some() {
                eprintln!("gflux-manager: --console-log requires run-bundle with terminal=false");
                return ExitCode::from(2);
            }
            let mut args = vec![config.qemu.display().to_string()];
            args.extend(config.args(None, None));
            println!("{}", display_command(&args));
            ExitCode::SUCCESS
        }
        Err(error) => {
            eprintln!("gflux-manager: {error}");
            ExitCode::from(2)
        }
    }
}
pub fn run_bundle(_: Vec<String>) -> ExitCode {
    eprintln!(
        "gflux-manager: {:?} OCI storage/terminal backend is not connected yet",
        platform::current().os()
    );
    ExitCode::from(2)
}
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
    println!("gFlux host doctor: {:?}", host.os());
    println!("  default accelerator: {}", caps.default_accelerator.name());
    println!("  host accelerators: {:?}", caps.accelerators);
    println!("  exact CPU binding: {}", caps.exact_cpu_affinity);
    println!(
        "  OCI / virtio-fs / bridged terminal: {} / {} / {}",
        caps.oci, caps.virtiofs, caps.bridged_terminal
    );
    match Command::new(host.qemu_binary()).arg("--version").output() {
        Ok(output) if output.status.success() => {
            print!("{}", String::from_utf8_lossy(&output.stdout));
            match Command::new(host.qemu_binary())
                .args(["-accel", "help"])
                .output()
            {
                Ok(output) if output.status.success() => {
                    print!("{}", String::from_utf8_lossy(&output.stdout));
                    if runtime_ready {
                        ExitCode::SUCCESS
                    } else {
                        ExitCode::FAILURE
                    }
                }
                _ => ExitCode::FAILURE,
            }
        }
        Ok(_) | Err(_) => {
            eprintln!("gflux-manager: {} is unavailable", host.qemu_binary());
            ExitCode::FAILURE
        }
    }
}
pub fn display_command(args: &[String]) -> String {
    #[cfg(windows)]
    {
        format!(
            "& {}",
            args.iter()
                .map(|arg| format!("'{}'", arg.replace('\'', "''")))
                .collect::<Vec<_>>()
                .join(" ")
        )
    }
    #[cfg(unix)]
    {
        args.iter()
            .map(|arg| {
                if !arg.is_empty()
                    && arg
                        .bytes()
                        .all(|b| b.is_ascii_alphanumeric() || b"-_./,=".contains(&b))
                {
                    arg.clone()
                } else {
                    format!("'{}'", arg.replace('\'', "'\\''"))
                }
            })
            .collect::<Vec<_>>()
            .join(" ")
    }
}
