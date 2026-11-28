//! Structural x86 decoding replaces the old formatted-disassembly parser.
use iced_x86::{Decoder, DecoderOptions, Mnemonic, Register};

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
#[repr(u8)]
pub enum Kind {
    Syscall,
    Redzone,
    Wrpkru,
    Xrstor,
    Move32,
    Compare64,
}

#[derive(Clone, Copy, Debug)]
pub struct Patch {
    pub offset: usize,
    pub length: usize,
    pub bytes: [u8; 15],
    pub kind: Kind,
}

fn patch(output: &mut Vec<Patch>, offset: usize, bytes: &[u8], kind: Kind) -> Result<(), usize> {
    output.try_reserve(1).map_err(|_| offset)?;
    let mut replacement = [0; 15];
    replacement[..bytes.len()].copy_from_slice(bytes);
    output.push(Patch {
        offset,
        length: bytes.len(),
        bytes: replacement,
        kind,
    });
    Ok(())
}
fn crosses(base: usize, offset: usize, length: usize) -> bool {
    (base.wrapping_add(offset) & 4095) + length > 4096
}
fn wrpkru(code: &[u8]) -> bool {
    code.starts_with(&[0x0f, 0x01, 0xef])
}
fn xrstor(code: &[u8]) -> bool {
    code.len() >= 3
        && code[0] == 0x0f
        && code[1] == 0xae
        && code[2] & 0xc0 != 0xc0
        && code[2] & 0x38 == 0x28
}
fn xrstors(code: &[u8]) -> bool {
    code.len() >= 3
        && code[0] == 0x0f
        && code[1] == 0xc7
        && code[2] & 0xc0 != 0xc0
        && code[2] & 0x38 == 0x18
}
fn compare64(code: &[u8]) -> bool {
    code.len() == 7 && code[0] & 0xf8 == 0x48 && code[1] == 0x3b && code[2] & 0xc7 == 0x05
}
fn checked_switch(code: &[u8], position: usize, rights: u32) -> bool {
    let Some(start) = position.checked_sub(9) else {
        return false;
    };
    let Some(bytes) = code.get(start..) else {
        return false;
    };
    if bytes.len() < 19
        || bytes[..5] != [0x31, 0xc9, 0x31, 0xd2, 0xb8]
        || !wrpkru(&bytes[9..])
        || bytes[12] != 0x3d
        || bytes[5..9] != rights.to_le_bytes()
        || bytes[13..17] != rights.to_le_bytes()
    {
        return false;
    }
    bytes[17..19] == [0x75, 0xed]
        || bytes.len() >= 23 && bytes[17..23] == [0x0f, 0x85, 0xe9, 0xff, 0xff, 0xff]
}
fn trap(
    output: &mut Vec<Patch>,
    base: usize,
    offset: usize,
    length: usize,
    kind: Kind,
) -> Result<(), usize> {
    if length < 2
        || crosses(base, offset, length)
        || output
            .iter()
            .any(|p| p.offset < offset + length && offset < p.offset + p.length)
    {
        return Err(offset);
    }
    let mut bytes = [0x90; 15];
    bytes[..2].copy_from_slice(&[0x0f, 0x0b]);
    patch(output, offset, &bytes[..length], kind)?;
    Ok(())
}

fn finish(
    output: &mut Vec<Patch>,
    start: usize,
    syscall: bool,
    bad: Option<usize>,
) -> Result<(), usize> {
    if syscall {
        return bad.map_or(Ok(()), Err);
    }
    let mut write = start;
    for read in start..output.len() {
        if output[read].kind != Kind::Redzone {
            output[write] = output[read];
            write += 1;
        }
    }
    output.truncate(write);
    Ok(())
}

pub fn analyze(
    code: &[u8],
    base: usize,
    protected: bool,
    rights: u32,
    apx: bool,
) -> Result<Vec<Patch>, usize> {
    let mut decoder = Decoder::with_ip(64, code, base as u64, DecoderOptions::NONE);
    let mut output = Vec::new();
    let mut start = 0;
    let mut has_syscall = false;
    let mut bad_redzone = None;
    while decoder.can_decode() {
        let position = decoder.position();
        let instruction = decoder.decode();
        let length = decoder.position() - position;
        if length == 0 || length > 15 || position + length > code.len() {
            return Err(position);
        }
        let bytes = &code[position..position + length];
        let prefix = [0x48, 0xc7, 0xc0, 0x0f, 0, 0, 0];
        let restorer =
            position >= prefix.len() && code[position - prefix.len()..position] == prefix;
        if restorer && bytes == [0xff, 0x14, 0x25, 8, 0, 0x10, 0] {
            patch(
                &mut output,
                position,
                &[0xff, 0x24, 0x25, 0x18, 0, 0x10, 0],
                Kind::Syscall,
            )?;
            has_syscall = true;
        } else if instruction.mnemonic() == Mnemonic::Syscall {
            if bytes != [0x0f, 0x05] || crosses(base, position, 2) {
                if apx || bytes[0] != 0xd5 {
                    return Err(position);
                }
            } else {
                if restorer {
                    patch(
                        &mut output,
                        position - 4,
                        &0x220u32.to_le_bytes(),
                        Kind::Syscall,
                    )?;
                    patch(&mut output, position, &[0xff, 0xe0], Kind::Syscall)?;
                } else {
                    patch(&mut output, position, &[0xff, 0xd0], Kind::Syscall)?;
                }
                has_syscall = true;
            }
        }
        if protected {
            let mut embedded = false;
            for offset in position..position + length {
                if offset + 3 > code.len() {
                    break;
                }
                let gadget = &code[offset..];
                if xrstors(gadget) {
                    continue;
                }
                if wrpkru(gadget) || xrstor(gadget) {
                    if offset + 3 > position + length {
                        return Err(offset);
                    }
                    embedded |= offset != position;
                }
            }
            if embedded {
                let kind = if compare64(bytes) {
                    Kind::Compare64
                } else if length == 5 && (0xb8..=0xbf).contains(&bytes[0]) {
                    Kind::Move32
                } else {
                    return Err(position);
                };
                trap(&mut output, base, position, length, kind)?;
            } else if wrpkru(bytes) {
                if length != 3 {
                    return Err(position);
                }
                if !checked_switch(code, position, rights) {
                    trap(&mut output, base, position, length, Kind::Wrpkru)?;
                }
            } else if xrstor(bytes) {
                if instruction.is_ip_rel_memory_operand() {
                    return Err(position);
                }
                trap(&mut output, base, position, length, Kind::Xrstor)?;
            }
        }
        let residual = protected && (wrpkru(bytes) || xrstor(bytes));
        if !residual
            && instruction.memory_base() == Register::RSP
            && instruction.memory_index() == Register::None
            && instruction.segment_prefix() == Register::None
        {
            let displacement = instruction.memory_displacement64() as i64;
            if (-128..0).contains(&displacement) {
                let constant = decoder.get_constant_offsets(&instruction);
                if displacement < -120
                    || constant.displacement_size() == 0
                    || crosses(base, position, length)
                {
                    bad_redzone.get_or_insert(position);
                } else {
                    patch(
                        &mut output,
                        position + constant.displacement_offset(),
                        &[(displacement - 8) as u8],
                        Kind::Redzone,
                    )?;
                }
            }
        }
        if matches!(
            instruction.mnemonic(),
            Mnemonic::Ret
                | Mnemonic::Retf
                | Mnemonic::Jmp
                | Mnemonic::Ud2
                | Mnemonic::Int3
                | Mnemonic::Hlt
        ) {
            finish(&mut output, start, has_syscall, bad_redzone)?;
            start = output.len();
            has_syscall = false;
            bad_redzone = None;
        }
    }
    finish(&mut output, start, has_syscall, bad_redzone)?;
    Ok(output)
}

pub fn scan(code: &[u8], rights: u32) -> Result<(), usize> {
    let mut decoder = Decoder::with_ip(64, code, 0, DecoderOptions::NONE);
    let mut checked = Vec::new();
    while decoder.can_decode() {
        let position = decoder.position();
        let instruction = decoder.decode();
        if instruction.len() == 3
            && wrpkru(&code[position..])
            && checked_switch(code, position, rights)
        {
            checked.try_reserve(1).map_err(|_| position)?;
            checked.push(position);
        }
    }
    for position in 0..code.len().saturating_sub(2) {
        if xrstor(&code[position..]) || wrpkru(&code[position..]) && !checked.contains(&position) {
            return Err(position);
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    fn apply(code: &[u8], plan: &[Patch]) -> Vec<u8> {
        let mut bytes = code.to_vec();
        for p in plan {
            bytes[p.offset..p.offset + p.length].copy_from_slice(&p.bytes[..p.length]);
        }
        bytes
    }
    #[test]
    fn syscall_and_redzone_are_one_region_transaction() {
        let code = [0x48, 0x89, 0x44, 0x24, 0xf8, 0x0f, 0x05, 0xc3];
        let result = apply(&code, &analyze(&code, 0x1000, false, 0, false).unwrap());
        assert_eq!(result, [0x48, 0x89, 0x44, 0x24, 0xf0, 0xff, 0xd0, 0xc3]);
        let no_syscall = [0x48, 0x89, 0x44, 0x24, 0xf8, 0xc3];
        assert!(
            analyze(&no_syscall, 0x1000, false, 0, false)
                .unwrap()
                .is_empty()
        );
        assert!(
            analyze(
                &[0x48, 0x89, 0x44, 0x24, 0x80, 0x0f, 0x05, 0xc3],
                0x1000,
                false,
                0,
                false
            )
            .is_err()
        );
        assert!(analyze(&[0x0f, 0x05], 0xfff, false, 0, false).is_err());
    }
    #[test]
    fn signal_restorer_uses_the_non_writing_tail_gate() {
        let code = [0x48, 0xc7, 0xc0, 0x0f, 0, 0, 0, 0x0f, 0x05];
        let result = apply(&code, &analyze(&code, 0x1000, false, 0, false).unwrap());
        assert_eq!(result, [0x48, 0xc7, 0xc0, 0x20, 2, 0, 0, 0xff, 0xe0]);
    }
    #[test]
    fn embedded_protection_gadgets_are_residuals_not_executable_operands() {
        let code = [0xb8, 0x0f, 0x01, 0xef, 0];
        let plan = analyze(&code, 0x1000, true, 0xffffffe3, false).unwrap();
        assert_eq!(plan[0].kind, Kind::Move32);
        assert!(scan(&apply(&code, &plan), 0xffffffe3).is_ok());
        assert!(
            analyze(
                &[0x0f, 0xae, 0x2d, 0, 0, 0, 0],
                0x1000,
                true,
                0xffffffe3,
                false
            )
            .is_err()
        );
    }
    #[test]
    fn checked_application_switch_is_the_only_untrapped_wrpkru() {
        let mut code = vec![0x31, 0xc9, 0x31, 0xd2, 0xb8];
        code.extend_from_slice(&0xffffffe3u32.to_le_bytes());
        code.extend_from_slice(&[0x0f, 0x01, 0xef, 0x3d]);
        code.extend_from_slice(&0xffffffe3u32.to_le_bytes());
        code.extend_from_slice(&[0x75, 0xed]);
        assert!(
            analyze(&code, 0x1000, true, 0xffffffe3, false)
                .unwrap()
                .is_empty()
        );
        assert!(scan(&code, 0xffffffe3).is_ok());
        code[5] = 0;
        assert!(scan(&code, 0xffffffe3).is_err());
    }
}
