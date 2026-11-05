use gflux_init::Transport;

#[cfg(target_arch = "x86_64")]
core::arch::global_asm!(include_str!("entry-x86.S"), options(att_syntax));

#[unsafe(no_mangle)]
static mut gflux_libc_entry_pkru: u32 = 0;

fn main() {
    let args = std::env::args().skip(1).collect::<Vec<_>>();
    let (mode, rights) = match args.as_slice() {
        [] if unsafe { libc::getpid() } == 1 => (Transport::Monitor, None),
        [option, value, rights, number]
            if option == "--transport" && value == "linux" && rights == "--rights" =>
        {
            (Transport::Linux, Some(number.as_str()))
        }
        _ => {
            eprintln!("gflux-init runs inside a prepared LibOS instance");
            std::process::exit(2);
        }
    };
    let result = (|| {
        #[cfg(target_arch = "x86_64")]
        {
            let expected = rights
                .or(option_env!("GFLUX_INIT_APP_RIGHTS"))
                .unwrap_or("4294967267")
                .parse::<u32>()
                .map_err(std::io::Error::other)?;
            if (mode == Transport::Monitor || expected != 0)
                && unsafe { gflux_libc_entry_pkru } != expected
            {
                return Err(std::io::Error::other(
                    "initial application protection domain",
                ));
            }
        }
        #[cfg(target_arch = "riscv64")]
        if let Some(rights) = rights {
            let expected = rights.parse::<u32>().map_err(std::io::Error::other)?;
            if expected != 0 {
                let actual: usize;
                unsafe {
                    core::arch::asm!("csrr {}, 0x8c0", out(reg) actual, options(nostack));
                }
                if actual != expected as usize {
                    return Err(std::io::Error::other("application protection domain"));
                }
            }
        }
        gflux_init::run(mode)
    })();
    match result {
        Ok(status) if mode == Transport::Linux => std::process::exit(status as _),
        Ok(status) => eprintln!("[gflux-oci] application exit={status}"),
        Err(error) => {
            eprintln!("[gflux-oci] failed: {error}");
            let _ = gflux_init::publish("failed", &format!("{error}\n"));
            let _ = gflux_init::publish("result", "exit 126\n");
            if mode == Transport::Linux {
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
