use std::collections::{HashMap, HashSet};
use std::fmt::Write;
use std::fs;
use std::path::PathBuf;

fn header(name: &str) -> String {
    let path = format!("include/gflux/uos/{name}.h");
    println!("cargo:rerun-if-changed={path}");
    fs::read_to_string(path).expect("read ABI header")
}

fn number(raw: &str) -> u64 {
    let raw = raw.trim_end_matches(['U', 'L']);
    if let Some(hex) = raw.strip_prefix("0x") {
        u64::from_str_radix(hex, 16).expect("hexadecimal ABI number")
    } else {
        raw.parse().expect("decimal ABI number")
    }
}

fn expression(raw: &str) -> String {
    let raw = raw
        .strip_prefix('(')
        .and_then(|s| s.strip_suffix(')'))
        .unwrap_or(raw);
    if let Some((value, shift)) = raw.split_once("<<") {
        format!("{} << {}", number(value.trim()), number(shift.trim()))
    } else if let Some(value) = raw.strip_prefix('-') {
        format!("-{}", number(value))
    } else {
        number(raw).to_string()
    }
}

// Only object-like defines consumed by Rust are translated. Their value grammar
// is numeric literals and left shifts; the headers own the wire values.
fn constants(name: &str, types: &[(&str, &str, &str)]) -> String {
    let source = header(name);
    let mut definitions = HashMap::new();
    for line in source.lines() {
        let Some(definition) = line.strip_prefix("#define ") else {
            continue;
        };
        let Some((symbol, value)) = definition.split_once(char::is_whitespace) else {
            continue;
        };
        if !types.iter().any(|(name, _, _)| *name == symbol) {
            continue;
        }
        let value = value.split("/*").next().unwrap().trim();
        assert!(
            definitions.insert(symbol, value).is_none(),
            "duplicate definition of {symbol}"
        );
    }
    let mut output = String::new();
    for &(symbol, rust, ty) in types {
        let value = definitions
            .get(symbol)
            .unwrap_or_else(|| panic!("{symbol} missing from {name}.h"));
        writeln!(output, "pub const {rust}: {ty} = {};", expression(value)).unwrap();
    }
    output
}

// One wire-number registry feeds the Rust enum, C enum and assembly symbols.
fn syscalls() -> String {
    let source = header("syscall_defs");
    let mut entries = Vec::new();
    let mut numbers = HashSet::new();
    let mut names = HashSet::new();
    for line in source.lines().map(str::trim) {
        let Some(args) = line.strip_prefix("GFLUX_HOST_OP(") else {
            continue;
        };
        let parts: Vec<_> = args
            .strip_suffix(')')
            .expect("registry syntax")
            .split(',')
            .map(str::trim)
            .collect();
        assert_eq!(parts.len(), 3, "syscall registry arity");
        for name in &parts[..2] {
            assert!(
                !name.is_empty() && name.chars().all(|c| c.is_ascii_alphanumeric() || c == '_')
            );
            assert!(names.insert(*name), "duplicate syscall name");
        }
        let opcode = number(parts[2]);
        assert!(
            opcode > 0 && opcode <= i32::MAX as u64 && numbers.insert(opcode),
            "invalid/duplicate syscall number"
        );
        entries.push((parts[0], opcode));
    }
    let (&last, ordinary) = entries.split_last().expect("syscall registry is empty");
    assert_eq!(last, ("NotifySend", 0x100));
    assert!(entries.len() <= 0x100);
    for (index, (_, opcode)) in ordinary.iter().enumerate() {
        assert_eq!(
            *opcode,
            index as u64 + 1,
            "ordinary syscall numbers must be dense and ordered"
        );
    }
    let mut output = String::from(
        "#[repr(u64)]\n#[derive(Clone, Copy, Debug, Eq, PartialEq)]\npub enum Syscall {\n",
    );
    for (name, opcode) in &entries {
        writeln!(output, "    {name} = {opcode},").unwrap();
    }
    output.push_str("}\nimpl TryFrom<u64> for Syscall {\n type Error = ();\n fn try_from(raw: u64) -> Result<Self, ()> {\n match raw {\n");
    for (name, opcode) in &entries {
        writeln!(output, "    {opcode} => Ok(Self::{name}),").unwrap();
    }
    output.push_str("    _ => Err(()),\n }\n }\n}\n");
    writeln!(output, "pub const SYSCALL_MAX_OPCODE: u64 = {};", last.1).unwrap();
    output.push_str("#[cfg(test)]\nconst ALL_SYSCALLS: &[Syscall] = &[\n");
    for (name, _) in &entries {
        writeln!(output, "    Syscall::{name},").unwrap();
    }
    output.push_str("];\n");
    output
}

fn main() {
    let output = PathBuf::from(std::env::var_os("OUT_DIR").unwrap());
    for (name, definitions) in [
        (
            "abi",
            &[
                ("GFLUX_MAX_HOST_CPUS", "MAX_HOST_CPUS", "usize"),
                ("GFLUX_MAX_PHYS_BITS", "MAX_PHYS_BITS", "u32"),
                ("GFLUX_NOTIFY_ENABLED", "NOTIFY_ENABLED", "u64"),
                ("GFLUX_NOTIFY_IN_HANDLER", "NOTIFY_IN_HANDLER", "u64"),
                ("GFLUX_HOST_SYSCALL_TAG", "HOST_SYSCALL_TAG", "u64"),
                ("GFLUX_GATE_SUCCESS", "GATE_SUCCESS", "i64"),
                (
                    "GFLUX_GATE_PERMISSION_DENIED",
                    "GATE_PERMISSION_DENIED",
                    "i64",
                ),
                (
                    "GFLUX_GATE_INVALID_ARGUMENT",
                    "GATE_INVALID_ARGUMENT",
                    "i64",
                ),
                ("GFLUX_CACHE_LINE_SIZE", "CACHE_LINE_SIZE", "usize"),
                ("GFLUX_IRQ_VECTOR_OFFSET", "FRAME_VECTOR_OFFSET", "usize"),
                ("GFLUX_IRQ_RIP_OFFSET", "FRAME_RIP_OFFSET", "usize"),
                ("GFLUX_IRQ_RFLAGS_OFFSET", "FRAME_RFLAGS_OFFSET", "usize"),
                ("GFLUX_IRQ_RSP_OFFSET", "FRAME_RSP_OFFSET", "usize"),
            ][..],
        ),
        (
            "boot",
            &[
                ("GFLUX_BOOT_MAGIC", "BOOT_MAGIC", "u32"),
                ("GFLUX_BOOT_VERSION", "BOOT_VERSION", "u16"),
                ("GFLUX_BOOT_RESERVED_MAX", "BOOT_RESERVED_CAPACITY", "usize"),
            ],
        ),
        (
            "context",
            &[
                ("GFLUX_CONTEXT_VERSION", "CONTEXT_VERSION", "u64"),
                (
                    "GFLUX_CPU_REGISTRATION_VERSION",
                    "CPU_REGISTRATION_VERSION",
                    "u64",
                ),
                ("GFLUX_CONTEXT_IRQ_ENABLED", "SOFT_IRQ_ENABLED", "u64"),
                ("GFLUX_CONTEXT_IN_KERNEL", "IN_KERNEL", "u64"),
                ("GFLUX_CONTEXT_LOCAL_PF_RF_SAFE", "LOCAL_PF_RF_SAFE", "u64"),
                ("GFLUX_CONTEXT_RED_ZONE", "RED_ZONE", "u64"),
                ("GFLUX_GPR_COUNT", "GENERAL_REGISTERS", "usize"),
            ],
        ),
        (
            "notify",
            &[
                ("GFLUX_NOTIFY_TIMER", "NOTIFY_TIMER", "u8"),
                ("GFLUX_NOTIFY_IPI_BASE", "NOTIFY_IPI_BASE", "u8"),
                ("GFLUX_NOTIFY_CONSOLE", "NOTIFY_CONSOLE", "u8"),
                ("GFLUX_NOTIFY_DEVICE_BASE", "NOTIFY_DEVICE_BASE", "u8"),
                ("GFLUX_NOTIFY_DEVICE_COUNT", "NOTIFY_DEVICE_COUNT", "usize"),
                ("GFLUX_NOTIFY_BITS", "NOTIFY_BITS", "usize"),
            ],
        ),
        (
            "return",
            &[("GFLUX_RETURN_POLICY_RF_SAFE", "POLICY_RF_SAFE", "u64")],
        ),
        (
            "syscall",
            &[
                ("GFLUX_CONSOLE_WRITE_RAW", "CONSOLE_WRITE_RAW", "u64"),
                ("GFLUX_CONSOLE_WRITE_TEXT", "CONSOLE_WRITE_TEXT", "u64"),
                ("GFLUX_MMIO_DIRECT", "MMIO_DIRECT", "i64"),
                ("GFLUX_MMIO_MSIX", "MMIO_MSIX", "i64"),
            ],
        ),
        ("timer", &[("GFLUX_TIMER_PENDING", "TIMER_PENDING", "u64")]),
    ] {
        fs::write(
            output.join(format!("{name}.rs")),
            constants(name, definitions),
        )
        .expect("write ABI constants");
    }
    fs::write(output.join("syscall_registry.rs"), syscalls()).expect("write syscall enum");
}
