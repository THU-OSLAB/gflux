//! Entry point: argv to command dispatch.
use gflux_manager::cli;
use std::process::ExitCode;

fn main() -> ExitCode {
    let mut args = std::env::args().skip(1);
    match args.next().as_deref() {
        Some("doctor") => cli::doctor(),
        Some("qemu-command") => cli::print_command(args.collect()),
        Some("run-uos") => cli::run(args.collect()),
        Some("run-bundle") => cli::run_bundle(args.collect()),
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
