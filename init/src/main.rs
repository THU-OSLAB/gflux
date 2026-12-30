//! Dispatch guest init, Pod member and agent invocations.

use gflux_abi::boot::control::MARKER_RESULT;

fn main() {
    let args = std::env::args().skip(1).collect::<Vec<_>>();
    match args.as_slice() {
        [] => (),
        [option] if option == "--pod" => {
            if let Err(error) = gflux_init::pod_control() {
                eprintln!("gflux-init: mount Pod control: {error}");
                std::process::exit(126);
            }
        }
        [option, id] if option == "--member" => match gflux_init::run_member(id) {
            Ok(status) => std::process::exit(status.into()),
            Err(error) => {
                eprintln!("gflux-member: {error}");
                std::process::exit(126);
            }
        },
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
    match gflux_init::run() {
        Ok(status) => std::process::exit(status.into()),
        Err(error) => {
            eprintln!("[gflux-oci] failed: {error}");
            let _ = gflux_init::publish_failure(&format!("{error}\n"));
            let _ = gflux_init::publish(MARKER_RESULT, "exit 126\n");
            std::process::exit(126);
        }
    }
}
