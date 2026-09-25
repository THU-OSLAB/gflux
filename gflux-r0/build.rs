use std::path::PathBuf;
use std::process::Command;

// One wire-number registry feeds the Rust enum, C enum and assembly symbols.
fn generate_syscalls() {
    use std::collections::HashSet;
    use std::fmt::Write;
    let path = "../gflux-r3/arch/gflux/include/uapi/gflux/syscall_defs.h";
    println!("cargo:rerun-if-changed={path}");
    let source = std::fs::read_to_string(path).expect("read syscall registry");
    let mut entries = Vec::new();
    let mut numbers = HashSet::new();
    let mut names = HashSet::new();
    for line in source
        .lines()
        .map(str::trim)
        .filter(|line| line.starts_with("GFLUX_R0_OP("))
    {
        let args = line
            .strip_prefix("GFLUX_R0_OP(")
            .unwrap()
            .strip_suffix(')')
            .expect("registry syntax");
        let parts: Vec<_> = args.split(',').map(str::trim).collect();
        assert_eq!(parts.len(), 3, "syscall registry arity");
        for name in &parts[..2] {
            assert!(
                !name.is_empty() && name.chars().all(|c| c.is_ascii_alphanumeric() || c == '_')
            );
            assert!(names.insert(name.to_string()), "duplicate syscall name");
        }
        let number = if let Some(hex) = parts[2].strip_prefix("0x") {
            u64::from_str_radix(hex, 16).expect("hex syscall number")
        } else {
            parts[2].parse::<u64>().expect("syscall number")
        };
        assert!(
            number > 0 && number <= i32::MAX as u64 && numbers.insert(number),
            "invalid/duplicate syscall number"
        );
        entries.push((parts[0].to_string(), number));
    }
    assert!(!entries.is_empty());
    let mut generated = String::from(
        "#[repr(u64)]\n#[derive(Clone, Copy, Debug, Eq, PartialEq)]\npub enum Syscall {\n",
    );
    for (name, number) in &entries {
        writeln!(generated, "    {name} = {number},").unwrap();
    }
    generated.push_str("}\nimpl TryFrom<u64> for Syscall {\n type Error = ();\n fn try_from(raw: u64) -> Result<Self, ()> {\n match raw {\n");
    for (name, number) in &entries {
        writeln!(generated, "    {number} => Ok(Self::{name}),").unwrap();
    }
    generated.push_str("    _ => Err(()),\n }\n }\n}\n");
    writeln!(
        generated,
        "pub const SYSCALL_MAX_OPCODE: u64 = {};",
        entries.iter().map(|(_, n)| n).max().unwrap()
    )
    .unwrap();
    generated.push_str("#[cfg(test)]\nconst ALL_SYSCALLS: &[Syscall] = &[\n");
    for (name, _) in &entries {
        writeln!(generated, "Syscall::{name},").unwrap();
    }
    generated.push_str("];\n");
    std::fs::write(
        PathBuf::from(std::env::var_os("OUT_DIR").unwrap()).join("syscalls.rs"),
        generated,
    )
    .expect("write syscall enum");
}

// Path counters are not used by assembly: the public C enum is the registry.
fn generate_path_counters() {
    use std::fmt::Write;
    let path = "../gflux-r3/arch/gflux/include/uapi/gflux/path_stats.h";
    println!("cargo:rerun-if-changed={path}");
    let source = std::fs::read_to_string(path).expect("read path counter enum");
    let mut names = Vec::new();
    let mut generated = String::from(
        "#[repr(usize)]\n#[derive(Clone, Copy, Debug, Eq, PartialEq)]\npub enum PathCounter {\n",
    );
    for line in source.lines().map(str::trim) {
        let Some(entry) = line.strip_prefix("GFLUX_PATH_") else {
            continue;
        };
        if entry == "COUNTER_COUNT," {
            break;
        }
        let (name, number) = entry
            .trim_end_matches(',')
            .split_once(" = ")
            .expect("counter syntax");
        let index: usize = number.parse().expect("counter index");
        assert_eq!(
            index,
            names.len(),
            "counter indices must be dense and ordered"
        );
        let variant: String = name
            .split('_')
            .map(|part| {
                assert!(
                    !part.is_empty()
                        && part
                            .bytes()
                            .all(|c| c.is_ascii_uppercase() || c.is_ascii_digit())
                );
                format!("{}{}", &part[..1], part[1..].to_ascii_lowercase())
            })
            .collect();
        assert!(!names.contains(&variant), "duplicate counter name");
        writeln!(generated, "    {variant} = {index},").unwrap();
        names.push(variant);
    }
    assert!(!names.is_empty());
    generated.push_str("}\nimpl PathCounter {\n");
    writeln!(generated, "    pub const COUNT: usize = {};", names.len()).unwrap();
    generated.push_str("    pub const ALL: [Self; Self::COUNT] = [\n");
    for name in &names {
        writeln!(generated, "        Self::{name},").unwrap();
    }
    generated.push_str("    ];\n}\n");
    std::fs::write(
        PathBuf::from(std::env::var_os("OUT_DIR").unwrap()).join("path_counters.rs"),
        generated,
    )
    .expect("write path counter enum");
}

fn main() {
    println!("cargo:rerun-if-changed=linker.ld");
    generate_syscalls();
    generate_path_counters();
    println!("cargo:rerun-if-changed=../tests/abi/irq_enable_guest.c");
    println!("cargo:rerun-if-changed=../tests/r0/direct_ipi_guest.c");
    println!("cargo:rerun-if-changed=../gflux-r3/arch/gflux/include/asm/notify.h");
    println!("cargo:rerun-if-changed=../gflux-r3/arch/gflux/include/asm/r0_call.h");
    println!("cargo:rerun-if-changed=../gflux-r3/arch/gflux/include/uapi/gflux/boot.h");
    println!("cargo:rerun-if-changed=../gflux-r3/arch/gflux/include/uapi/gflux/syscall.h");
    println!("cargo:rerun-if-changed=../gflux-r3/arch/gflux/include/uapi/gflux/abi.h");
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
