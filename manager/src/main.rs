//! Entry point: argv to command dispatch.
use std::process::ExitCode;

use gflux_manager::{cli, launch};

#[tokio::main(flavor = "current_thread")]
async fn main() -> ExitCode {
    let mut args = std::env::args().skip(1);
    match args.next().as_deref() {
        Some("doctor") => cli::doctor(),
        Some("run-bundle") => match launch::supervise(args.collect(), None).await {
            Ok(code) => ExitCode::from(code),
            Err(error) => {
                eprintln!("gflux-manager: {error}");
                ExitCode::FAILURE
            }
        },
        Some("inspect-linux") => cli::inspect_linux(args.collect()),
        Some("help") | Some("--help") | Some("-h") | None => {
            cli::usage();
            ExitCode::SUCCESS
        }
        Some(command) => {
            eprintln!("gflux-manager: unknown command {command:?}\n");
            cli::usage();
            ExitCode::from(2)
        }
    }
}
