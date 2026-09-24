use std::path::PathBuf;
use std::process::Command;

fn main() {
    println!("cargo:rerun-if-changed=../tests/abi/irq_enable_guest.c");
    println!("cargo:rerun-if-changed=../tests/r0/direct_ipi_guest.c");
    println!("cargo:rerun-if-changed=../gflux-r3/arch/gflux/include/asm/notify.h");
    println!("cargo:rerun-if-changed=../gflux-r3/arch/gflux/include/asm/r0_call.h");
    println!("cargo:rerun-if-changed=../gflux-r3/arch/gflux/include/uapi/asm/gflux_boot.h");
    println!("cargo:rerun-if-changed=../gflux-r3/arch/gflux/include/uapi/gflux_abi.h");
    println!("cargo:rerun-if-env-changed=CC");
    println!("cargo:rerun-if-env-changed=CARGO_FEATURE_DIRECT_IPI_BENCH");
    if std::env::var("TARGET").unwrap() != "x86_64-unknown-none" {
        return;
    }
    let output = PathBuf::from(std::env::var_os("OUT_DIR").unwrap()).join("irq_enable_guest.o");
    let compiler = std::env::var_os("CC").unwrap_or_else(|| "cc".into());
    let common_args = [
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
    ];
    let mut irq = Command::new(&compiler);
    irq.args(common_args);
    let status = irq
        .args(["-c", "../tests/abi/irq_enable_guest.c", "-o"])
        .arg(&output)
        .status()
        .expect("failed to launch the x86-64 C compiler for the CPL3 IRQ probe");
    assert!(status.success(), "failed to compile the CPL3 IRQ probe");
    println!("cargo:rustc-link-arg-bin=gflux-r0={}", output.display());

    let direct_output =
        PathBuf::from(std::env::var_os("OUT_DIR").unwrap()).join("direct_ipi_guest.o");
    let mut direct = Command::new(&compiler);
    direct.args(common_args);
    if std::env::var_os("CARGO_FEATURE_DIRECT_IPI_BENCH").is_some() {
        direct.arg("-DGFLUX_DIRECT_IPI_BENCH");
    }
    let status = direct
        .args(["-c", "../tests/r0/direct_ipi_guest.c", "-o"])
        .arg(&direct_output)
        .status()
        .expect("failed to launch the x86-64 C compiler for the direct IPI benchmark");
    assert!(
        status.success(),
        "failed to compile the direct IPI benchmark"
    );
    println!(
        "cargo:rustc-link-arg-bin=gflux-r0={}",
        direct_output.display()
    );
}
