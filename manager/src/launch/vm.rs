//! Generic QEMU VM launch used when no OCI platform support is available.
use std::process::ExitCode;

use platform::display_command;
use vm::boot::boot;
use vm::qemu::VmConfig;

pub async fn run(args: Vec<String>) -> ExitCode {
    match VmConfig::parse(platform::current(), args) {
        Ok(config) => match boot(&config, platform::current()).await {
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

pub async fn run_bundle(_: Vec<String>) -> ExitCode {
    eprintln!(
        "gflux-manager: {:?} OCI storage/terminal support is not connected yet",
        platform::current().os()
    );
    ExitCode::from(2)
}
