use std::path::PathBuf;
use std::process::Command;

fn main() {
    println!("cargo:rerun-if-changed=../gflux-r3/tests/irq_enable_guest.c");
    println!("cargo:rerun-if-changed=../gflux-r3/arch/gflux/include/asm/notify.h");
    println!("cargo:rerun-if-changed=../gflux-r3/arch/gflux/include/uapi/gflux_abi.h");
    println!("cargo:rerun-if-env-changed=CC");
    if std::env::var("TARGET").unwrap() != "x86_64-unknown-none" {
        return;
    }
    let output = PathBuf::from(std::env::var_os("OUT_DIR").unwrap()).join("irq_enable_guest.o");
    let compiler = std::env::var_os("CC").unwrap_or_else(|| "cc".into());
    let status = Command::new(compiler)
        .args([
            "-std=gnu11",
            "-O2",
            "-m64",
            "-ffreestanding",
            "-fno-stack-protector",
            "-fno-pic",
            "-fno-pie",
            "-mno-red-zone",
            "-mgeneral-regs-only",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I../gflux-r3/arch/gflux/include",
            "-c",
            "../gflux-r3/tests/irq_enable_guest.c",
            "-o",
        ])
        .arg(&output)
        .status()
        .expect("failed to launch the x86-64 C compiler for the CPL3 IRQ probe");
    assert!(status.success(), "failed to compile the CPL3 IRQ probe");
    println!("cargo:rustc-link-arg-bin=gflux-r0={}", output.display());
}
