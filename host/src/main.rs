use gflux_abi::boot::LinuxBoot;
use gflux_host_linux::kernel::Kernel;
use gflux_host_linux::runtime::{Confinement, FS_UNCONFINED_ENV, SECCOMP_ENV};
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
            // SAFETY: `path` names a trusted local guest ELF artifact.
            let kernel = unsafe { Kernel::open(Path::new(path)) }?;
            println!("{}", serde_json::to_string(kernel.description())?);
            Ok(0)
        }
        [command, option, path] if command == "run" && option == "--config" => {
            let boot = load(Path::new(path))?;
            if let Some(score) = boot.oom_score_adj {
                std::fs::write("/proc/self/oom_score_adj", score.to_string())?;
            }
            let confinement = Confinement {
                // The seccomp filter is on by default; SECCOMP_ENV=0 disables it.
                seccomp: std::env::var_os(SECCOMP_ENV).is_none_or(|value| value != "0"),
                // Landlock is on by default; FS_UNCONFINED_ENV=1 disables it.
                filesystem: std::env::var_os(FS_UNCONFINED_ENV).is_none_or(|value| value != "1"),
            };
            // The guest kernel applies the workload's umask before it asks
            // the host to create a file; the host must not narrow it again.
            // SAFETY: single-threaded startup before any host threads or signal handlers exist.
            unsafe {
                libc::umask(0);
                gflux_host_linux::runtime::run(&boot, confinement)
            }
        }
        [] => {
            println!(
                "gflux-host-linux describe --kernel GUEST_ELF\ngflux-host-linux run --config BOOT_JSON"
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
