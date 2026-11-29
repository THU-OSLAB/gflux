use gflux_abi::{bootstrap::LinuxBoot, linux as wire};
use gflux_backend_linux::{device, kernel::Kernel};
use std::ffi::{CString, OsStr};
use std::io::{self, Read};
use std::os::unix::ffi::OsStrExt;
use std::path::Path;

#[global_allocator]
static ALLOCATOR: gflux_backend_linux::arena::SharedAllocator =
    gflux_backend_linux::arena::SharedAllocator;

fn main() {
    match command() {
        Ok(status) => std::process::exit(status),
        Err(error) => {
            eprintln!("gflux-backend-linux: {error}");
            std::process::exit(1);
        }
    }
}

fn command() -> io::Result<i32> {
    let args: Vec<_> = std::env::args_os().skip(1).collect();
    match args.as_slice() {
        [command, option, path] if command == "describe" && option == "--kernel" => {
            let kernel = unsafe { Kernel::open(Path::new(path))? };
            println!("{}", serde_json::to_string(kernel.description())?);
            Ok(0)
        }
        [command, option, path] if command == "run" && option == "--config" => {
            // The manager owns this file until the backend process exits.
            let _ = load(Path::new(path))?;
            reexec(path)
        }
        [command, path] if command == "__boot" => {
            let boot = load(Path::new(path))?;
            if let Some(score) = boot.oom_score_adj {
                std::fs::write("/proc/self/oom_score_adj", score.to_string())?;
            }
            unsafe { gflux_backend_linux::runtime::run(&boot) }
        }
        [] => {
            println!(
                "gflux-backend-linux describe --kernel LIBRARY\ngflux-backend-linux run --config BOOT_JSON"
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

fn reexec(config: &OsStr) -> io::Result<i32> {
    let executable = std::env::current_exe()?;
    let strings = [
        CString::new(executable.as_os_str().as_bytes())?,
        CString::new("__boot")?,
        CString::new(config.as_bytes())?,
    ];
    let mut arguments: Vec<_> = strings.iter().map(|value| value.as_ptr()).collect();
    arguments.push(std::ptr::null());
    let environment: Vec<_> = std::env::vars_os()
        .map(|(key, value)| {
            let mut entry = key.into_encoded_bytes();
            entry.push(b'=');
            entry.extend_from_slice(value.as_bytes());
            CString::new(entry).map_err(io::Error::other)
        })
        .collect::<Result<_, _>>()?;
    let mut envp: Vec<_> = environment.iter().map(|value| value.as_ptr()).collect();
    envp.push(std::ptr::null());
    #[repr(C)]
    struct Exec {
        filename: *const libc::c_char,
        argv: *const *const libc::c_char,
        envp: *const *const libc::c_char,
    }
    let request = Exec {
        filename: strings[0].as_ptr(),
        argv: arguments.as_ptr(),
        envp: envp.as_ptr(),
    };
    let control = device::open("/dev/flux")?;
    device::command(&control, wire::START_SHARED, 0)?;
    device::command(&control, wire::EXECVE, &request as *const _ as usize)?;
    Err(io::Error::other("module exec unexpectedly returned"))
}
