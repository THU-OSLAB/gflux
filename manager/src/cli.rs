//! Manager diagnostics and inspection commands.
use std::process::ExitCode;

pub fn inspect_linux(args: Vec<String>) -> ExitCode {
    use gflux_abi::elf::ElfImage;
    if args.len() != 1 {
        eprintln!("usage: gflux-manager inspect-linux ELF_PATH");
        return ExitCode::from(2);
    }
    let bytes = match std::fs::read(&args[0]) {
        Ok(bytes) => bytes,
        Err(error) => {
            eprintln!("gflux-manager: {}: {error}", args[0]);
            return ExitCode::FAILURE;
        }
    };
    let image = match ElfImage::parse(&bytes) {
        Ok(image) => image,
        Err(error) => {
            eprintln!("gflux-manager: rejected Linux ELF: {error:?}");
            return ExitCode::FAILURE;
        }
    };
    println!("Linux ELF entry={:#x}", image.entry());
    for segment in image.segments() {
        println!(
            "  load pa={:#x} va={:#x} filesz={} memsz={} flags={:#x}",
            segment.physical_address,
            segment.virtual_address,
            segment.file_size,
            segment.memory_size,
            segment.flags
        );
    }
    ExitCode::SUCCESS
}

/// Check whether the host process can open the module device.
pub fn doctor() -> ExitCode {
    let path = gflux_abi::abi::DEVICE_PATH;
    match std::fs::OpenOptions::new()
        .read(true)
        .write(true)
        .open(path)
    {
        Ok(_) => {
            println!("{path} is accessible");
            ExitCode::SUCCESS
        }
        Err(error) => {
            eprintln!("{path}: {error}");
            ExitCode::FAILURE
        }
    }
}

pub fn usage() {
    println!(
        "gflux-manager - gflux instance lifecycle CLI\n\n\
         Usage:\n  gflux-manager doctor\n  \
         gflux-manager inspect-linux ELF_PATH\n  \
         gflux-manager run-bundle --bundle DIRECTORY --kernel GUEST_ELF --init INIT --host-cpus LIST [--counter-hz HZ] [--memory BYTES] [--host-executable EXECUTABLE] [--console-log NEW_PATH] [--net-ifname IFNAME] [--net-addr ADDR/PREFIX] [--net-gateway ADDR]"
    );
}
