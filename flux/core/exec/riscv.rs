//! RVC permits entry at every halfword, including bytes inside an operand.
pub fn scan(code: &[u8], address: usize) -> Result<(), usize> {
    if code.is_empty() {
        return Ok(());
    }
    if address & 1 != 0 || code.len() & 1 != 0 {
        return Err(0);
    }
    let first = u16::from_le_bytes(code[..2].try_into().unwrap());
    if first & 0xfff0 == 0x8c00 {
        return Err(0);
    }
    for position in (0..code.len().saturating_sub(3)).step_by(2) {
        let instruction = u32::from_le_bytes(code[position..position + 4].try_into().unwrap());
        if instruction & 0xfff0_007f == 0x8c00_0073 && instruction & 0x7000 != 0 {
            return Err(position);
        }
    }
    let last = code.len() - 2;
    let instruction = u16::from_le_bytes(code[last..].try_into().unwrap());
    if instruction & 0x7f == 0x73 && instruction & 0x7000 != 0 {
        return Err(last);
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn forbids_csr_forms_and_neighbors_completing_a_pkru_access() {
        for function in [1u32, 2, 3, 5, 6, 7] {
            assert!(scan(&(0x8c00_0073 | function << 12).to_le_bytes(), 0x1000).is_err());
        }
        assert!(scan(&[0x73, 0x10], 0x1000).is_err());
        assert!(scan(&[0x00, 0x8c], 0x1000).is_err());
        assert!(scan(&[1, 0, 1, 0], 0x1000).is_ok());
    }
}
