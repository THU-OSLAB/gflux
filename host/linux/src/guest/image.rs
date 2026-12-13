//! Fixed-base in-process ELF loader for the guest image shared object.
use crate::memory::Mapping;
use std::ffi::{CStr, CString};
use std::fs::File;
use std::io;
use std::os::fd::AsRawFd;
use std::os::unix::fs::FileExt;
use std::path::Path;
use std::ptr::NonNull;

const IMAGE_BASE: u64 = 0x7400_0000_0000;
const IMAGE_END: u64 = 0x7800_0000_0000;
const PAGE_SIZE: u64 = 4096;
const ELF_HEADER_SIZE: usize = 64;
const PROGRAM_HEADER_SIZE: usize = 56;
const SECTION_HEADER_SIZE: usize = 64;
const SYMBOL_SIZE: usize = 24;
const DYNAMIC_ENTRY_SIZE: usize = 16;
const RELA_SIZE: usize = 24;
const MAX_ALIGNMENT: u64 = 2 << 20;

const ET_DYN: u16 = 3;
const EM_X86_64: u16 = 62;
const PT_LOAD: u32 = 1;
const PT_DYNAMIC: u32 = 2;
const PF_EXECUTE: u32 = 1;
const PF_WRITE: u32 = 2;
const PF_READ: u32 = 4;
const SHT_STRTAB: u32 = 3;
const SHT_DYNSYM: u32 = 11;
const SHN_UNDEF: u16 = 0;
const DT_NULL: i64 = 0;
const DT_RELA: i64 = 7;
const DT_RELASZ: i64 = 8;
const DT_RELAENT: i64 = 9;
const R_X86_64_64: u32 = 1;
const R_X86_64_GLOB_DAT: u32 = 6;
const R_X86_64_RELATIVE: u32 = 8;

#[derive(Clone, Copy)]
struct ProgramHeader {
    kind: u32,
    flags: u32,
    offset: u64,
    vaddr: u64,
    filesz: u64,
    memsz: u64,
    align: u64,
}

struct Symbol {
    name: CString,
    value: u64,
    defined: bool,
    weak: bool,
}

struct Loaded {
    mapping: Mapping,
    protection: i32,
}

/// Loaded guest image held until the host process exits.
pub struct Image {
    symbols: Vec<Symbol>,
    _mappings: Vec<Mapping>,
}

impl Image {
    /// # Safety
    /// Map only a trusted, locally built guest artifact. Its executable
    /// segments become part of this address space.
    pub unsafe fn open(path: &Path) -> io::Result<Self> {
        let file = File::open(path)?;
        let file_size = file.metadata()?.len();
        let header = read_file_at(&file, 0, ELF_HEADER_SIZE)?;
        if &header[..4] != b"\x7fELF"
            || header[4] != 2
            || header[5] != 1
            || header[6] != 1
            || u16_at(&header, 16) != ET_DYN
            || u16_at(&header, 18) != EM_X86_64
            || u32_at(&header, 20) != 1
            || usize::from(u16_at(&header, 52)) != ELF_HEADER_SIZE
            || usize::from(u16_at(&header, 54)) != PROGRAM_HEADER_SIZE
        {
            return Err(invalid("unsupported guest image ELF header"));
        }
        let ph_offset = u64_at(&header, 32);
        let ph_count = usize::from(u16_at(&header, 56));
        if ph_count == 0 {
            return Err(invalid("guest image has no program headers"));
        }
        let ph_size = ph_count
            .checked_mul(PROGRAM_HEADER_SIZE)
            .ok_or_else(|| invalid("program header table overflow"))?;
        let ph_data = read_file_at(&file, ph_offset, ph_size)?;
        let mut headers = Vec::with_capacity(ph_count);
        for index in 0..ph_count {
            let raw = &ph_data[index * PROGRAM_HEADER_SIZE..];
            headers.push(ProgramHeader {
                kind: u32_at(raw, 0),
                flags: u32_at(raw, 4),
                offset: u64_at(raw, 8),
                vaddr: u64_at(raw, 16),
                filesz: u64_at(raw, 32),
                memsz: u64_at(raw, 40),
                align: u64_at(raw, 48),
            });
        }
        let loads: Vec<_> = headers
            .iter()
            .copied()
            .filter(|header| header.kind == PT_LOAD)
            .collect();
        if loads.is_empty() {
            return Err(invalid("guest image has no load segments"));
        }
        for load in &loads {
            validate_load(load, file_size)?;
        }
        let mut mapped = Vec::new();
        for load in &loads {
            if load.memsz == 0 {
                continue;
            }
            let start = usize::try_from(load.vaddr + IMAGE_BASE)
                .map_err(|_| invalid("guest image address exceeds address space"))?;
            let filesz = usize::try_from(load.filesz)
                .map_err(|_| invalid("guest image file size exceeds address space"))?;
            let memsz = usize::try_from(load.memsz)
                .map_err(|_| invalid("guest image memory size exceeds address space"))?;
            let file_len = round_up(load.filesz, PAGE_SIZE)?;
            let total_len = round_up(load.memsz, PAGE_SIZE)?;
            let protection = protection(load.flags);
            // Writable segments and their relocations belong to one instance.
            // Sparse shmem supplies zero BSS pages on demand in every mm.
            #[cfg(feature = "detach")]
            if protection & libc::PROT_WRITE != 0 {
                use std::os::fd::FromRawFd;
                if protection & libc::PROT_EXEC != 0 {
                    return Err(invalid("writable executable image segment"));
                }
                // SAFETY: memfd_create returns a new descriptor on success.
                let fd = unsafe { libc::memfd_create(c"gflux-image".as_ptr(), libc::MFD_CLOEXEC) };
                if fd < 0 {
                    return Err(io::Error::last_os_error());
                }
                // SAFETY: the descriptor has no other owner.
                let backing = unsafe { File::from_raw_fd(fd) };
                backing.set_len(total_len)?;
                copy_image_data(&file, load.offset, &backing, filesz)?;
                let mapping = map_fixed(
                    start,
                    total_len as usize,
                    libc::PROT_READ | libc::PROT_WRITE,
                    libc::MAP_SHARED | libc::MAP_FIXED_NOREPLACE,
                    backing.as_raw_fd(),
                    0,
                )?;
                mapped.push(Loaded {
                    mapping,
                    protection,
                });
                continue;
            }
            if file_len != 0 {
                let offset = libc::off_t::try_from(load.offset)
                    .map_err(|_| invalid("guest image file offset overflow"))?;
                let mapping = map_fixed(
                    start,
                    usize::try_from(file_len)
                        .map_err(|_| invalid("guest image segment exceeds address space"))?,
                    libc::PROT_READ | libc::PROT_WRITE,
                    libc::MAP_PRIVATE | libc::MAP_FIXED_NOREPLACE,
                    file.as_raw_fd(),
                    offset,
                )?;
                mapped.push(Loaded {
                    mapping,
                    protection,
                });
            }
            if total_len > file_len {
                let address = start
                    .checked_add(
                        usize::try_from(file_len)
                            .map_err(|_| invalid("guest image segment exceeds address space"))?,
                    )
                    .ok_or_else(|| invalid("guest image segment address overflow"))?;
                let length = usize::try_from(total_len - file_len)
                    .map_err(|_| invalid("guest image segment exceeds address space"))?;
                let mapping = map_fixed(
                    address,
                    length,
                    libc::PROT_READ | libc::PROT_WRITE,
                    libc::MAP_PRIVATE | libc::MAP_ANONYMOUS | libc::MAP_FIXED_NOREPLACE,
                    -1,
                    0,
                )?;
                mapped.push(Loaded {
                    mapping,
                    protection,
                });
            }
            // Anonymous BSS is already zero-filled. Only the last file page
            // can contain bytes beyond the segment's initialized contents.
            let tail = memsz.min(file_len as usize);
            if tail > filesz {
                // SAFETY: both offsets lie in the writable file mapping.
                unsafe {
                    ((load.vaddr + IMAGE_BASE) as *mut u8)
                        .add(filesz)
                        .write_bytes(0, tail - filesz);
                }
            }
        }
        let symbols = parse_symbols(&file, &header, file_size)?;
        apply_relocations(&file, &headers, &loads, &symbols, file_size)?;
        for loaded in &mut mapped {
            // SAFETY: no other thread can reach the image before open returns.
            unsafe { loaded.mapping.protect(loaded.protection)? };
        }
        Ok(Self {
            symbols,
            _mappings: mapped.into_iter().map(|loaded| loaded.mapping).collect(),
        })
    }

    /// Resolve an exported entry symbol from `.dynsym`.
    pub fn resolve(&self, name: &CStr) -> io::Result<usize> {
        let symbol = self
            .symbols
            .iter()
            .find(|symbol| symbol.defined && symbol.name.as_c_str() == name)
            .ok_or_else(|| {
                io::Error::new(
                    io::ErrorKind::InvalidData,
                    format!("missing guest image symbol {}", name.to_string_lossy()),
                )
            })?;
        usize::try_from(IMAGE_BASE + symbol.value)
            .map_err(|_| invalid("guest symbol value overflow"))
    }
}

/// Retain holes in the new memfd even when the linker emitted zero pages
/// inside p_filesz. Only the initialized runs need private storage.
#[cfg(feature = "detach")]
fn copy_image_data(file: &File, offset: u64, backing: &File, len: usize) -> io::Result<()> {
    let mut block = [0u8; 16 * PAGE_SIZE as usize];
    for base in (0..len).step_by(block.len()) {
        let size = block.len().min(len - base);
        file.read_exact_at(&mut block[..size], offset + base as u64)?;
        let mut start = 0;
        for (index, page) in block[..size].chunks(PAGE_SIZE as usize).enumerate() {
            if page.iter().any(|&byte| byte != 0) {
                continue;
            }
            let end = index * PAGE_SIZE as usize;
            if start < end {
                backing.write_all_at(&block[start..end], (base + start) as u64)?;
            }
            start = end + page.len();
        }
        if start < size {
            backing.write_all_at(&block[start..size], (base + start) as u64)?;
        }
    }
    Ok(())
}

fn validate_load(load: &ProgramHeader, file_size: u64) -> io::Result<()> {
    if load.filesz > load.memsz {
        return Err(invalid("ELF segment file size exceeds memory size"));
    }
    if load.align > MAX_ALIGNMENT || (load.align != 0 && !load.align.is_power_of_two()) {
        return Err(invalid("unsupported ELF segment alignment"));
    }
    if !load.vaddr.is_multiple_of(PAGE_SIZE) || !load.offset.is_multiple_of(PAGE_SIZE) {
        return Err(invalid("unaligned ELF segment"));
    }
    let end = load
        .vaddr
        .checked_add(load.memsz)
        .and_then(|end| end.checked_add(IMAGE_BASE))
        .ok_or_else(|| invalid("ELF segment address overflow"))?;
    if end > IMAGE_END {
        return Err(invalid("ELF segment outside the guest image window"));
    }
    if load
        .offset
        .checked_add(load.filesz)
        .is_none_or(|end| end > file_size)
    {
        return Err(invalid("ELF segment outside the image file"));
    }
    Ok(())
}

fn protection(flags: u32) -> i32 {
    let mut protection = 0;
    if flags & PF_READ != 0 {
        protection |= libc::PROT_READ;
    }
    if flags & PF_WRITE != 0 {
        protection |= libc::PROT_WRITE;
    }
    if flags & PF_EXECUTE != 0 {
        protection |= libc::PROT_EXEC;
    }
    protection
}

fn round_up(value: u64, alignment: u64) -> io::Result<u64> {
    value
        .checked_add(alignment - 1)
        .map(|sum| sum & !(alignment - 1))
        .ok_or_else(|| invalid("ELF segment size overflow"))
}

fn map_fixed(
    address: usize,
    length: usize,
    protection: i32,
    flags: i32,
    fd: i32,
    offset: libc::off_t,
) -> io::Result<Mapping> {
    let raw = unsafe {
        libc::mmap(
            address as *mut libc::c_void,
            length,
            protection,
            flags,
            fd,
            offset,
        )
    };
    if raw == libc::MAP_FAILED {
        return Err(io::Error::last_os_error());
    }
    let pointer = NonNull::new(raw.cast::<u8>()).ok_or_else(|| invalid("mapping at zero"))?;
    if raw as usize != address {
        unsafe {
            libc::munmap(raw, length);
        }
        return Err(io::Error::other(
            "fixed mapping returned a different address",
        ));
    }
    Ok(unsafe { Mapping::from_raw(pointer, length) })
}

fn read_file_at(file: &File, offset: u64, length: usize) -> io::Result<Vec<u8>> {
    let mut data = vec![0; length];
    file.read_exact_at(&mut data, offset).map_err(|error| {
        io::Error::new(
            io::ErrorKind::InvalidData,
            format!("truncated ELF file: {error}"),
        )
    })?;
    Ok(data)
}

fn parse_symbols(file: &File, header: &[u8], file_size: u64) -> io::Result<Vec<Symbol>> {
    let sh_offset = u64_at(header, 40);
    let shentsize = usize::from(u16_at(header, 58));
    let shnum = usize::from(u16_at(header, 60));
    if shentsize != SECTION_HEADER_SIZE || shnum == 0 {
        return Err(invalid("guest image has no section headers"));
    }
    let table_size = shnum
        .checked_mul(SECTION_HEADER_SIZE)
        .ok_or_else(|| invalid("section header table overflow"))?;
    let sections = read_file_at(file, sh_offset, table_size)?;
    let mut dynsym = None;
    for index in 0..shnum {
        let section = &sections[index * SECTION_HEADER_SIZE..];
        if u32_at(section, 4) == SHT_DYNSYM {
            let offset = u64_at(section, 24);
            let size = u64_at(section, 32);
            let link = u32_at(section, 40) as usize;
            let entsize = u64_at(section, 56);
            if entsize as usize != SYMBOL_SIZE
                || !size.is_multiple_of(SYMBOL_SIZE as u64)
                || link >= shnum
            {
                return Err(invalid("invalid .dynsym section"));
            }
            dynsym = Some((offset, size, link));
            break;
        }
    }
    let Some((symbol_offset, symbol_size, string_index)) = dynsym else {
        return Err(invalid("guest image has no .dynsym"));
    };
    let string_section = &sections[string_index * SECTION_HEADER_SIZE..];
    if u32_at(string_section, 4) != SHT_STRTAB {
        return Err(invalid("invalid .dynstr section"));
    }
    let string_offset = u64_at(string_section, 24);
    let string_size = u64_at(string_section, 32);
    if symbol_offset
        .checked_add(symbol_size)
        .is_none_or(|end| end > file_size)
        || string_offset
            .checked_add(string_size)
            .is_none_or(|end| end > file_size)
    {
        return Err(invalid("ELF symbol table outside the file"));
    }
    let symbol_data = read_file_at(
        file,
        symbol_offset,
        usize::try_from(symbol_size).map_err(|_| invalid("symbol table too large"))?,
    )?;
    let string_data = read_file_at(
        file,
        string_offset,
        usize::try_from(string_size).map_err(|_| invalid("string table too large"))?,
    )?;
    let count = symbol_data.len() / SYMBOL_SIZE;
    let mut symbols = Vec::with_capacity(count);
    for index in 0..count {
        let entry = &symbol_data[index * SYMBOL_SIZE..];
        let name_offset = u32_at(entry, 0) as usize;
        let weak = entry[4] >> 4 == 2;
        let shndx = u16_at(entry, 6);
        let value = u64_at(entry, 8);
        let Some(tail) = string_data.get(name_offset..) else {
            return Err(invalid("symbol name outside .dynstr"));
        };
        let Some(length) = tail.iter().position(|&byte| byte == 0) else {
            return Err(invalid("unterminated symbol name"));
        };
        let name = CString::new(&tail[..length])
            .map_err(|_| invalid("symbol name contains a NUL byte"))?;
        symbols.push(Symbol {
            name,
            value,
            defined: shndx != SHN_UNDEF,
            weak,
        });
    }
    Ok(symbols)
}

fn apply_relocations(
    file: &File,
    headers: &[ProgramHeader],
    loads: &[ProgramHeader],
    symbols: &[Symbol],
    file_size: u64,
) -> io::Result<()> {
    let Some(dynamic) = headers.iter().find(|header| header.kind == PT_DYNAMIC) else {
        return Ok(());
    };
    if !dynamic.filesz.is_multiple_of(DYNAMIC_ENTRY_SIZE as u64) {
        return Err(invalid("invalid PT_DYNAMIC size"));
    }
    let dynamic_size =
        usize::try_from(dynamic.filesz).map_err(|_| invalid("PT_DYNAMIC too large"))?;
    let data = read_file_at(file, dynamic.offset, dynamic_size)?;
    let mut rela = None;
    let mut relasz = 0;
    let mut relaent = 0;
    for index in 0..data.len() / DYNAMIC_ENTRY_SIZE {
        let entry = &data[index * DYNAMIC_ENTRY_SIZE..];
        let tag = u64_at(entry, 0) as i64;
        let value = u64_at(entry, 8);
        if tag == DT_NULL {
            break;
        }
        match tag {
            DT_RELA => rela = Some(value),
            DT_RELASZ => relasz = value,
            DT_RELAENT => relaent = value,
            _ => {}
        }
    }
    if relasz == 0 {
        return Ok(());
    }
    if relaent as usize != RELA_SIZE {
        return Err(invalid("unsupported DT_RELAENT"));
    }
    let rela = rela.ok_or_else(|| invalid("missing DT_RELA"))?;
    if !relasz.is_multiple_of(RELA_SIZE as u64) || relasz > file_size {
        return Err(invalid("invalid DT_RELASZ"));
    }
    let offset = vaddr_file_offset(loads, rela, relasz)?;
    let table = read_file_at(
        file,
        offset,
        usize::try_from(relasz).map_err(|_| invalid("relocation table too large"))?,
    )?;
    for entry in table.chunks_exact(RELA_SIZE) {
        let r_offset = u64_at(entry, 0);
        let r_info = u64_at(entry, 8);
        let r_addend = i64::from_le_bytes(entry[16..24].try_into().unwrap());
        let kind = r_info as u32;
        let symbol_index = usize::try_from(r_info >> 32)
            .map_err(|_| invalid("relocation symbol index overflow"))?;
        let value = match kind {
            R_X86_64_RELATIVE => IMAGE_BASE.wrapping_add(r_addend as u64),
            R_X86_64_GLOB_DAT => symbol_value(symbols, symbol_index)?
                .map_or(0, |value| IMAGE_BASE.wrapping_add(value)),
            R_X86_64_64 => symbol_value(symbols, symbol_index)?
                .map_or(0, |value| IMAGE_BASE.wrapping_add(value))
                .wrapping_add(r_addend as u64),
            _ => {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    format!("unsupported guest image relocation type {kind}"),
                ));
            }
        };
        write_image_u64(loads, r_offset, value)?;
    }
    Ok(())
}

/* Weak undefined symbols resolve to zero, as in any ELF loader. */
fn symbol_value(symbols: &[Symbol], index: usize) -> io::Result<Option<u64>> {
    let symbol = symbols
        .get(index)
        .ok_or_else(|| invalid("relocation symbol index out of range"))?;
    if symbol.defined {
        return Ok(Some(symbol.value));
    }
    if symbol.weak {
        return Ok(None);
    }
    Err(invalid("relocation references an undefined symbol"))
}

fn vaddr_file_offset(loads: &[ProgramHeader], address: u64, length: u64) -> io::Result<u64> {
    let end = address
        .checked_add(length)
        .ok_or_else(|| invalid("ELF virtual address overflow"))?;
    for load in loads {
        if load.filesz == 0 {
            continue;
        }
        let load_end = load
            .vaddr
            .checked_add(load.filesz)
            .ok_or_else(|| invalid("ELF segment address overflow"))?;
        if address >= load.vaddr && end <= load_end {
            return load
                .offset
                .checked_add(address - load.vaddr)
                .ok_or_else(|| invalid("ELF file offset overflow"));
        }
    }
    Err(invalid("ELF virtual address outside file-backed segments"))
}

fn write_image_u64(loads: &[ProgramHeader], address: u64, value: u64) -> io::Result<()> {
    let end = address
        .checked_add(8)
        .ok_or_else(|| invalid("relocation address overflow"))?;
    let mapped = loads.iter().any(|load| {
        let Some(load_end) = load.vaddr.checked_add(load.memsz) else {
            return false;
        };
        // Detach maps immutable segments directly from the ELF. A
        // relocation in one would only update the control mm's COW page.
        address >= load.vaddr
            && end <= load_end
            && (!cfg!(feature = "detach") || load.flags & PF_WRITE != 0)
    });
    if !mapped {
        return Err(invalid("relocation outside relocatable load segments"));
    }
    // SAFETY: the range lies in a mapped load segment, which stays writable
    // until the final protections are applied.
    unsafe {
        ((IMAGE_BASE + address) as *mut u64).write_unaligned(value);
    }
    Ok(())
}

fn u16_at(bytes: &[u8], offset: usize) -> u16 {
    u16::from_le_bytes(bytes[offset..offset + 2].try_into().unwrap())
}

fn u32_at(bytes: &[u8], offset: usize) -> u32 {
    u32::from_le_bytes(bytes[offset..offset + 4].try_into().unwrap())
}

fn u64_at(bytes: &[u8], offset: usize) -> u64 {
    u64::from_le_bytes(bytes[offset..offset + 8].try_into().unwrap())
}

fn invalid(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message)
}
