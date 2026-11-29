//! OCI lifecycle entry point; the implementation lives in the manager library.
use std::process::ExitCode;

fn main() -> ExitCode {
    #[cfg(target_os = "linux")]
    match gflux_manager::runtime::run() {
        Ok(status) => ExitCode::from(status),
        Err(error) => {
            eprintln!("gflux-runtime: {error}");
            ExitCode::FAILURE
        }
    }
    #[cfg(not(target_os = "linux"))]
    {
        ExitCode::FAILURE
    }
}
