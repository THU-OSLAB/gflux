//! OCI lifecycle entry point; the implementation lives in the manager library.
use std::process::ExitCode;

#[cfg(target_os = "linux")]
#[tokio::main(flavor = "current_thread")]
async fn main() -> ExitCode {
    match gflux_manager::runtime::run().await {
        Ok(status) => ExitCode::from(status),
        Err(error) => {
            eprintln!("gflux-runtime: {error}");
            ExitCode::FAILURE
        }
    }
}

#[cfg(not(target_os = "linux"))]
fn main() -> ExitCode {
    ExitCode::FAILURE
}
