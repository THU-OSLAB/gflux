//! Manager diagnostics and inspection commands.
use std::process::ExitCode;

use crate::launch::options::run_bundle_usage;

/// Validate and print the entry point and `PT_LOAD` segments of a guest ELF image.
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
            eprintln!("gflux-manager: rejected guest ELF: {error:?}");
            return ExitCode::FAILURE;
        }
    };
    println!("Linux ELF entry={:#x}", image.entry());
    for segment in image.segments() {
        println!(
            "  load va={:#x} filesz={} memsz={} flags={:#x}",
            segment.virtual_address, segment.file_size, segment.memory_size, segment.flags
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

/// Print the `gflux-manager` CLI synopsis.
pub fn usage() {
    println!(
        "gflux-manager - gflux instance lifecycle CLI\n\n\
         Usage:\n  gflux-manager doctor\n  \
         gflux-manager inspect-linux ELF_PATH\n  \
         gflux-manager run-bundle {}",
        run_bundle_usage()
    );
}
