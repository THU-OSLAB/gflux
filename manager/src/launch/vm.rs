//! Generic QEMU VM launch used when no OCI platform support is available.
use crate::qemu::VmConfig;
use std::process::ExitCode;

pub fn run(args: Vec<String>) -> ExitCode {
    match VmConfig::parse(crate::platform::current(), args) {
        Ok(config) => match crate::boot::boot(&config, crate::platform::current()) {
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
    match VmConfig::parse(crate::platform::current(), args) {
        Ok(config) => {
            if config.console_log.is_some() {
                eprintln!("gflux-manager: --console-log requires run-bundle with terminal=false");
                return ExitCode::from(2);
            }
            let mut args = vec![config.qemu.display().to_string()];
            args.extend(config.args(None, None));
            println!("{}", crate::platform::display_command(&args));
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
        "gflux-manager: {:?} OCI storage/terminal support is not connected yet",
        crate::platform::current().os()
    );
    ExitCode::from(2)
}
