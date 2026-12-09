//! Entry point: an argv-derived host mode, then the init exit status.
use gflux_init::{Host, run};

fn main() {
    let args = std::env::args().skip(1).collect::<Vec<_>>();
    let mode = match args.as_slice() {
        [] if unsafe { libc::getpid() } == 1 => Host::Uos,
        [option, value] if option == "--transport" && value == "linux" => Host::Linux,
        [option] if option == "--agent" => match gflux_init::agent() {
            Ok(never) => match never {},
            Err(error) => {
                eprintln!("gflux-agent: {error}");
                std::process::exit(1);
            }
        },
        _ => {
            eprintln!("gflux-init runs inside a prepared guest instance");
            std::process::exit(2);
        }
    };
    match run(mode) {
        Ok(status) if mode == Host::Linux => std::process::exit(status as _),
        Ok(status) => eprintln!("[gflux-oci] application exit={status}"),
        Err(error) => {
            eprintln!("[gflux-oci] failed: {error}");
            let _ = gflux_init::publish("failed", &format!("{error}\n"));
            let _ = gflux_init::publish("result", "exit 126\n");
            if mode == Host::Linux {
                std::process::exit(126);
            }
        }
    }
    loop {
        unsafe {
            libc::pause();
        }
    }
}
