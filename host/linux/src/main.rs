use gflux_abi::boot::LinuxBoot;
use gflux_host_linux::kernel::Kernel;
use std::io::{self, Read};
use std::path::Path;

fn main() {
    match command() {
        Ok(status) => std::process::exit(status),
        Err(error) => {
            eprintln!("gflux-host-linux: {error}");
            std::process::exit(1);
        }
    }
}

fn command() -> io::Result<i32> {
    let args: Vec<_> = std::env::args_os().skip(1).collect();
    match args.as_slice() {
        [command, option, path] if command == "describe" && option == "--kernel" => {
            // SAFETY: the operator supplies a trusted local guest artifact.
            let kernel = unsafe { Kernel::open(Path::new(path)) }?;
            println!("{}", serde_json::to_string(kernel.description())?);
            Ok(0)
        }
        [command, option, path] if command == "run" && option == "--config" => {
            let boot = load(Path::new(path))?;
            if let Some(score) = boot.oom_score_adj {
                std::fs::write("/proc/self/oom_score_adj", score.to_string())?;
            }
            // The filter is the default; GFLUX_HOST_SECCOMP=0 keeps the
            // behavior of a host process without it.
            let seccomp = match std::env::var_os("GFLUX_HOST_SECCOMP") {
                Some(value) => value.as_os_str() != std::ffi::OsStr::new("0"),
                None => true,
            };
            // The guest kernel applies the workload's umask before it asks
            // the host to create a file; the host must not narrow it again.
            // SAFETY: main has not started threads; umask is process-global and
            // run's single-call, trusted-artifact contract holds at this entry.
            unsafe {
                libc::umask(0);
                gflux_host_linux::runtime::run(&boot, seccomp)
            }
        }
        [] => {
            println!(
                "gflux-host-linux describe --kernel LIBRARY\ngflux-host-linux run --config BOOT_JSON"
            );
            Ok(0)
        }
        _ => Err(io::Error::other(
            "expected describe --kernel PATH or run --config PATH",
        )),
    }
}

fn load(path: &Path) -> io::Result<LinuxBoot> {
    let mut bytes = Vec::new();
    std::fs::File::open(path)?
        .take(1024 * 1024 + 1)
        .read_to_end(&mut bytes)?;
    if bytes.len() > 1024 * 1024 {
        return Err(io::Error::other("boot description exceeds 1 MiB"));
    }
    serde_json::from_slice(&bytes).map_err(io::Error::other)
}
