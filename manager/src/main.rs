//! Entry point: argv to command dispatch.
use std::process::ExitCode;

use gflux_manager::{cli, launch::qemu};

#[tokio::main(flavor = "current_thread")]
async fn main() -> ExitCode {
    let mut args = std::env::args().skip(1);
    match args.next().as_deref() {
        Some("doctor") => cli::doctor(),
        Some("qemu-command") => qemu::print_command(args.collect()),
        Some("run-uos") => qemu::run(args.collect()).await,
        Some("run-bundle") => qemu::run_bundle(args.collect()).await,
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
