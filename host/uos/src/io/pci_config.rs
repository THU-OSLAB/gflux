//! Admission for firmware-assigned virtio transports and physical mlx5 VFs.
//! This is not a PCI bus emulator: ungranted functions and writes fail closed.

use gflux_abi::uos::syscall::{MMIO_DIRECT, MMIO_MSIX};

pub const HOSTFS_ID: u32 = 0x105a_1af4;
pub const CONSOLE_ID: u32 = 0x1043_1af4;
pub const MLX5_VF_ID: u32 = 0x1016_15b3;
pub const fn mlx5_network_id(id: u32) -> bool {
    id == MLX5_VF_ID
}

pub const fn transport_id(id: u32) -> bool {
    id == HOSTFS_ID || id == CONSOLE_ID || mlx5_network_id(id)
}

pub const MAX_DEVICES: usize = gflux_abi::platform::MAX_PCI_DEVICES;
pub const CONFIG_BYTES: usize = 256;
pub const EINVAL: i64 = -22;
pub const EPERM: i64 = -1;
// The host direct map ends here. BARs above it have no cached host alias; guest may
// map admitted register pages UC through its vmalloc-only ioremap path.
pub const HIGH_MMIO_START: u64 = crate::mm::layout::DIRECT_SIZE;
pub const HIGH_MMIO_END: u64 = 1 << gflux_abi::uos::abi::MAX_PHYS_BITS;
const LOW_MMIO_START: u64 = 0xc000_0000;
const LOW_MMIO_END: u64 = 0xfec0_0000;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MsixLayout {
    pub capability: usize,
    pub table: u64,
    pub entries: u16,
}

impl MsixLayout {
    pub fn contains(&self, address: u64, size: u64) -> bool {
        size != 0
            && address >= self.table
            && address
                .checked_add(size)
                .is_some_and(|end| end <= self.table + u64::from(self.entries) * 16)
    }
}

#[derive(Clone, Copy)]
pub struct Device {
    pub devfn: u8,
    config: [u32; CONFIG_BYTES / 4],
    masks: [u32; 6],
    probing: u8,
}

impl Device {
    pub const EMPTY: Self = Self {
        devfn: 0,
        config: [0; CONFIG_BYTES / 4],
        masks: [0; 6],
        probing: 0,
    };

    pub fn new(devfn: u8, config: [u32; CONFIG_BYTES / 4], masks: [u32; 6]) -> Result<Self, i64> {
        // Only modern file/console endpoints on the root bus. Bridges, legacy
        // I/O, direct-map aliases of high BARs and unassigned BARs are denied.
        if !transport_id(config[0]) || (config[3] >> 16) & 0x7f != 0 {
            return Err(EPERM);
        }
        let mut bar = 0;
        while bar < 6 {
            let value = config[4 + bar];
            let mask = masks[bar];
            if mask == 0 {
                if value != 0 {
                    return Err(EINVAL);
                }
                bar += 1;
                continue;
            }
            if value & 1 != 0 || value & 6 != 0 && value & 6 != 4 {
                return Err(EPERM);
            }
            let wide = value & 6 == 4;
            if wide && (bar == 5 || masks[bar + 1] != u32::MAX) {
                return Err(EPERM);
            }
            let start = u64::from(value & !15)
                | if wide {
                    u64::from(config[5 + bar]) << 32
                } else {
                    0
                };
            let size = u64::from((!(mask & !15)).wrapping_add(1));
            let low = start >= LOW_MMIO_START
                && start
                    .checked_add(size)
                    .is_some_and(|end| end <= LOW_MMIO_END);
            let high = wide
                && start >= HIGH_MMIO_START
                && start
                    .checked_add(size)
                    .is_some_and(|end| end <= HIGH_MMIO_END);
            if size == 0 || !size.is_power_of_two() || start % size != 0 || !(low || high) {
                return Err(EPERM);
            }
            bar += if wide { 2 } else { 1 };
        }
        let device = Self {
            devfn,
            config,
            masks,
            probing: 0,
        };
        // MSI-X table accesses use host's UC low direct map. They must never
        // resolve to a high BAR, even if guest can safely map that BAR UC.
        device.msix_layout()?;
        Ok(device)
    }

    pub fn read(&self, offset: usize, width: usize) -> Result<u32, i64> {
        let mask = access_mask(offset, width)?;
        let mut value = self.config[offset / 4];
        if (0x10..0x28).contains(&offset) {
            let bar = (offset - 0x10) / 4;
            if self.probing & (1 << bar) != 0 {
                value = self.masks[bar];
            }
        }
        Ok((value >> ((offset & 3) * 8)) & mask)
    }

    fn bar_range(&self, bar: usize) -> Option<(u64, u64)> {
        let mut index = 0;
        while index < 6 {
            let value = self.config[4 + index];
            if index == bar && self.masks[index] != 0 {
                let start = u64::from(value & !15)
                    | if value & 6 == 4 {
                        u64::from(self.config[5 + index]) << 32
                    } else {
                        0
                    };
                let size = u64::from((!(self.masks[index] & !15)).wrapping_add(1));
                return Some((start, size));
            }
            index += if value & 6 == 4 { 2 } else { 1 };
        }
        None
    }

    fn region(&self, bar: usize, offset: u64, size: u64) -> Option<(u64, u64)> {
        let (base, bar_size) = self.bar_range(bar)?;
        if size == 0 || offset.checked_add(size)? > bar_size {
            return None;
        }
        Some((
            (base + offset) & !4095,
            (base + offset + size + 4095) & !4095,
        ))
    }

    /// Exact table bounds for scalar register gates (never a CPL3 mapping).
    pub fn msix_layout(&self) -> Result<Option<MsixLayout>, i64> {
        let mut next = (self.config[0x34 / 4] & 255) as usize;
        let mut visited = 0u64;
        let mut layout = None;
        while next != 0 {
            if !(0x40..=0xfc).contains(&next) || next & 3 != 0 || visited & (1 << (next / 4)) != 0 {
                return Err(EINVAL);
            }
            visited |= 1 << (next / 4);
            let header = self.config[next / 4];
            if header & 255 == 0x11 {
                if next > 0xf4 || layout.is_some() {
                    return Err(EINVAL);
                }
                let entries = ((header >> 16) & 0x7ff) as u16 + 1;
                let table = self.config[next / 4 + 1];
                let pba = self.config[next / 4 + 2];
                let (base, size) = self.bar_range((table & 7) as usize).ok_or(EINVAL)?;
                let offset = u64::from(table & !7);
                if offset + u64::from(entries) * 16 > size
                    || self
                        .region(
                            (pba & 7) as usize,
                            u64::from(pba & !7),
                            u64::from(entries).div_ceil(64) * 8,
                        )
                        .is_none()
                {
                    return Err(EINVAL);
                }
                let table_start = base + offset;
                if table_start < LOW_MMIO_START
                    || table_start + u64::from(entries) * 16 > LOW_MMIO_END
                {
                    return Err(EPERM);
                }
                layout = Some(MsixLayout {
                    capability: next,
                    table: table_start,
                    entries,
                });
            }
            next = ((header >> 8) & 255) as usize;
        }
        Ok(layout)
    }

    /// Classify the original byte range once; direct mappings authorize every
    /// rounded page, while MSI-X cookies never create a direct mapping.
    pub fn classify_mmio(&self, address: u64, size: u64) -> Option<i64> {
        if size == 0 {
            return None;
        }
        let end = address.checked_add(size)?;
        if self
            .msix_layout()
            .ok()
            .flatten()
            .is_some_and(|layout| layout.contains(address, size))
        {
            return Some(MMIO_MSIX);
        }
        let start = address & !4095;
        let end = end.checked_add(4095)? & !4095;
        if self.direct_mmio_allowed(start, end - start) {
            return Some(MMIO_DIRECT);
        }
        // mlx5's initialization struct includes reserved tail bytes on the
        // MSI-X page. Keep the entire control view unmapped and use checked
        // scalar register gates, rather than exposing the table to CPL3.
        (mlx5_network_id(self.config[0])
            && start >= LOW_MMIO_START
            && end <= LOW_MMIO_END
            && (0..6).any(|bar| {
                self.bar_range(bar)
                    .is_some_and(|(base, size)| start >= base && end <= base + size)
            }))
        .then_some(MMIO_MSIX)
    }

    pub fn mlx5_control_register(&self, address: u64, width: usize) -> bool {
        mlx5_network_id(self.config[0])
            && matches!(width, 1 | 2 | 4)
            && address.is_multiple_of(width as u64)
            && self.classify_mmio(address, width as u64) == Some(MMIO_DIRECT)
    }

    /// Authorize whole pages, never a byte range that aliases a protected
    /// MSI-X table/PBA page. The initial transport rejects mixed pages rather
    /// than exposing them; a bounded register gate can support those later.
    pub fn direct_mmio_allowed(&self, address: u64, size: u64) -> bool {
        let Some(end) = address.checked_add(size) else {
            return false;
        };
        if size == 0 || address & 4095 != 0 || size & 4095 != 0 {
            return false;
        }
        let mut next = (self.config[0x34 / 4] & 255) as usize;
        let mut visited = 0u64;
        // Physical device register windows are the firmware-assigned BARs.
        // The same walk still excludes every MSI-X table/PBA page.
        let mut allowed = mlx5_network_id(self.config[0])
            && (0..6).any(|bar| {
                self.bar_range(bar)
                    .is_some_and(|(start, length)| address >= start && end <= start + length)
            });
        while next != 0 {
            if !(0x40..=0xfc).contains(&next) || next & 3 != 0 || visited & (1 << (next / 4)) != 0 {
                return false;
            }
            visited |= 1 << (next / 4);
            let header = self.config[next / 4];
            let id = header & 255;
            if id == 0x11 {
                if next > 0xf4 {
                    return false;
                }
                let entries = u64::from((header >> 16) & 0x7ff) + 1;
                for (field, length) in [
                    (next + 4, entries * 16),
                    (next + 8, entries.div_ceil(64) * 8),
                ] {
                    let value = self.config[field / 4];
                    let Some((start, limit)) =
                        self.region((value & 7) as usize, u64::from(value & !7), length)
                    else {
                        return false;
                    };
                    if address < limit && end > start {
                        return false;
                    }
                }
            } else if id == 9 && !mlx5_network_id(self.config[0]) {
                let length = ((header >> 16) & 255) as usize;
                let kind = header >> 24;
                if length < 16 || next + length > CONFIG_BYTES {
                    return false;
                }
                if matches!(kind, 1..=4) {
                    if kind == 2 && length < 20 {
                        return false;
                    }
                    let bar = (self.config[next / 4 + 1] & 255) as usize;
                    let offset = u64::from(self.config[next / 4 + 2]);
                    let length = u64::from(self.config[next / 4 + 3]);
                    let Some((start, limit)) = self.region(bar, offset, length) else {
                        return false;
                    };
                    allowed |= address >= start && end <= limit;
                }
            }
            next = ((header >> 8) & 255) as usize;
        }
        allowed
    }

    /// True means an authorized 16-bit control write must reach hardware.
    /// BAR size probing is local and cannot transiently relocate an active BAR.
    pub fn write(&mut self, offset: usize, width: usize, value: u32) -> Result<bool, i64> {
        let mask = access_mask(offset, width)?;
        if value & !mask != 0 {
            return Err(EINVAL);
        }
        if (0x10..0x28).contains(&offset) && width == 4 {
            let bar = (offset - 0x10) / 4;
            if value == u32::MAX {
                self.probing |= 1 << bar;
            } else if value == self.config[offset / 4] {
                self.probing &= !(1 << bar);
            } else {
                return Err(EPERM);
            }
            return Ok(false);
        }
        if offset == 4 && width == 2 {
            // Memory decode, bus mastering, INTx disable only. guest remains the
            // trusted DMA producer; this is not an IOMMU isolation guarantee.
            if value & !0x406 != 0 {
                return Err(EPERM);
            }
            self.config[1] = (self.config[1] & 0xffff_0000) | value;
            return Ok(true);
        }
        if let Some(layout) = self.msix_layout()?
            && offset == layout.capability + 2
            && width == 2
        {
            // Only MSI-X enable/function-mask; table size is immutable.
            if (self.read(offset, width)? ^ value) & !0xc000 != 0 {
                return Err(EPERM);
            }
            self.config[offset / 4] = (self.config[offset / 4] & 0xffff) | value << 16;
            return Ok(true);
        }
        // Generic probing may restore unchanged fields (including ROM=0).
        // Do not forward these: W1C and indirect PCI_CFG accesses have effects.
        if self.read(offset, width)? == value {
            Ok(false)
        } else {
            Err(EPERM)
        }
    }
}

pub fn access_mask(offset: usize, width: usize) -> Result<u32, i64> {
    if !matches!(width, 1 | 2 | 4)
        || offset >= CONFIG_BYTES
        || !offset.is_multiple_of(width)
        || width > CONFIG_BYTES - offset
    {
        return Err(EINVAL);
    }
    Ok(u32::MAX >> (32 - width * 8))
}

#[cfg(test)]
mod tests {
    use super::*;

    fn fixture() -> Device {
        let mut config = [0; 64];
        config[0] = HOSTFS_ID;
        config[4] = 0xfe00_0000;
        config[8] = 0xfd00_000c;
        Device::new(0x20, config, [0xffff_f000, 0, 0, 0, 0xffff_c00c, u32::MAX]).unwrap()
    }

    #[test]
    fn mlx5_control_registers_exclude_msix_and_pba_pages() {
        let mut config = [0; 64];
        config[0] = MLX5_VF_ID;
        config[4] = 0xe000_000c;
        config[0x34 / 4] = 0x9c;
        config[0x9c / 4] = 0x003f_0011;
        config[0xa0 / 4] = 0x2000;
        config[0xa4 / 4] = 0x3000;
        let device = Device::new(0x30, config, [0xfe00_000c, u32::MAX, 0, 0, 0, 0]).unwrap();
        assert!(device.direct_mmio_allowed(0xe000_0000, 4096));
        assert!(device.direct_mmio_allowed(0xe000_4000, 4096));
        assert!(!device.direct_mmio_allowed(0xe000_0000, 4 * 4096));
        assert!(!device.direct_mmio_allowed(0xe000_2000, 4096));
        assert!(!device.direct_mmio_allowed(0xe000_3000, 4096));
        assert!(!device.direct_mmio_allowed(0xe200_0000, 4096));
        assert_eq!(device.classify_mmio(0xe000_2000, 16), Some(MMIO_MSIX));
        assert_eq!(device.classify_mmio(0xe000_0000, 0x2010), Some(MMIO_MSIX));
        assert_eq!(device.classify_mmio(0xe200_0000, 4), None);
        assert!(device.mlx5_control_register(0xe000_023d, 1));
        assert!(device.mlx5_control_register(0xe000_023e, 2));
        assert!(!device.mlx5_control_register(0xe000_023d, 2));
        assert!(!device.mlx5_control_register(0xe000_0000, 8));
        for width in [1, 2, 4] {
            assert!(!device.mlx5_control_register(0xe000_2000, width));
            assert!(!device.mlx5_control_register(0xe000_3000, width));
        }
    }

    #[test]
    fn admits_the_virtio_console_transport_id() {
        let mut config = [0; 64];
        config[0] = CONSOLE_ID;
        config[4] = 0xfebd_0000;
        assert!(Device::new(0x21, config, [0xffff_f000, 0, 0, 0, 0, 0]).is_ok());
        assert!(transport_id(HOSTFS_ID));
        assert!(transport_id(CONSOLE_ID));
        assert!(!transport_id(0x1000_1af4));
    }

    #[test]
    fn config_access_is_bounded_and_aligned() {
        let device = fixture();
        assert_eq!(device.read(0, 2), Ok(0x1af4));
        assert_eq!(device.read(2, 2), Ok(0x105a));
        for (off, width) in [
            (1, 2),
            (2, 4),
            (255, 2),
            (256, 1),
            (0, 0),
            (0, 8),
            (usize::MAX, 4),
        ] {
            assert_eq!(device.read(off, width), Err(EINVAL));
        }
    }

    #[test]
    fn sizing_never_writes_hardware_or_relocates() {
        let mut device = fixture();
        assert_eq!(device.write(0x10, 4, u32::MAX), Ok(false));
        assert_eq!(device.read(0x10, 4), Ok(0xffff_f000));
        assert_eq!(device.write(0x10, 4, 0xfd00_0000), Err(EPERM));
        assert_eq!(device.write(0x10, 4, 0xfe00_0000), Ok(false));
        assert_eq!(device.read(0x10, 4), Ok(0xfe00_0000));
        assert_eq!(device.write(0x24, 4, u32::MAX), Ok(false));
        assert_eq!(device.read(0x24, 4), Ok(u32::MAX));
        assert_eq!(device.write(0x24, 4, 0), Ok(false));
    }

    #[test]
    fn reject_foreign_resources_and_configuration() {
        let mut device = fixture();
        assert_eq!(device.write(4, 2, 0x406), Ok(true));
        assert_eq!(device.write(4, 2, 1), Err(EPERM));
        assert_eq!(device.write(4, 4, 0x406), Ok(false));
        assert_eq!(device.write(4, 4, 0x400), Err(EPERM));
        assert_eq!(device.write(0x40, 4, 1), Err(EPERM));
        assert_eq!(device.write(0x30, 4, u32::MAX), Err(EPERM));
        assert_eq!(device.write(0, 1, 0x100), Err(EINVAL));
        for bad in [0, 0xbfff_f000, 0xfec0_0000, 0xfe00_0001, 0xfe00_0002] {
            let mut config = device.config;
            config[4] = bad;
            assert!(Device::new(0, config, device.masks).is_err());
        }
        let mut config = device.config;
        config[0] = 0x1000_1af4;
        assert!(Device::new(0, config, device.masks).is_err());
    }

    fn with_caps() -> Device {
        let mut device = fixture();
        device.config[0x34 / 4] = 0x40;
        device.config[0x40 / 4] = 0x0110_6009; // vendor=9, next=0x60, common
        device.config[0x44 / 4] = 4;
        device.config[0x48 / 4] = 0;
        device.config[0x4c / 4] = 56;
        device.config[0x60 / 4] = 0x0002_0011; // MSI-X, three entries
        device.config[0x64 / 4] = 0; // table BAR0 offset0
        device.config[0x68 / 4] = 0x800; // PBA same protected page
        device
    }

    #[test]
    fn mmio_admits_only_virtio_pages_not_msix_or_ram() {
        let device = with_caps();
        assert!(device.direct_mmio_allowed(0xfd00_0000, 4096));
        for (address, size) in [
            (0xfd00_0000, 8192),
            (0xfd00_0001, 4096),
            (0xfe00_0000, 4096),
            (0x800_0000, 4096),
            (u64::MAX - 4095, 8192),
            (0xfd00_0000, 0),
        ] {
            assert!(!device.direct_mmio_allowed(address, size));
        }
    }

    #[test]
    fn classify_exact_cookies_and_rounded_direct_pages() {
        let device = with_caps();
        assert_eq!(device.classify_mmio(0xfd00_0001, 55), Some(MMIO_DIRECT));
        assert_eq!(device.classify_mmio(0xfe00_0000, 48), Some(MMIO_MSIX));
        assert_eq!(device.classify_mmio(0xfe00_0004, 4), Some(MMIO_MSIX));
        for (address, size) in [
            (0xfe00_0000, 49), // extends beyond the exact table
            (0xfe00_0800, 8),  // PBA is never exposed
            (0xfe00_0100, 4),  // table's page is protected too
            (0xfd00_0fff, 2),  // rounding would expose an ungranted page
            (0xfd00_0000, 0),
            (0xfee0_0000, 4096),
            (0x800_0000, 8),
            (u64::MAX - 7, 16),
            (u64::MAX - 7, 4),
        ] {
            assert_eq!(
                device.classify_mmio(address, size),
                None,
                "{address:x}+{size}"
            );
        }
    }

    #[test]
    fn high_bar_has_no_cached_alias_and_msix_stays_low() {
        let mut config = [0; 64];
        config[0] = HOSTFS_ID;
        config[4] = 0xfebd_0000; // BAR0: low MSI-X table
        config[8] = 0x0000_000c; // BAR4: 64-bit prefetchable registers
        config[9] = 0x380;
        config[0x34 / 4] = 0x40;
        config[0x40 / 4] = 0x0110_6009; // vendor common config, next=0x60
        config[0x44 / 4] = 4;
        config[0x48 / 4] = 0;
        config[0x4c / 4] = 4096;
        config[0x60 / 4] = 0x0000_0011; // MSI-X, one entry
        config[0x64 / 4] = 0; // table BAR0 offset 0
        config[0x68 / 4] = 0x800; // PBA BAR0 offset 0x800
        let masks = [0xffff_f000, 0, 0, 0, 0xffff_c00c, u32::MAX];
        let device = Device::new(0x18, config, masks).unwrap();
        assert!(device.direct_mmio_allowed(0x380_0000_0000, 4096));
        assert!(!device.direct_mmio_allowed(0x380_0000_4000, 4096));
        assert_eq!(device.msix_layout().unwrap().unwrap().table, 0xfebd_0000);

        for high in [0x0e, 0x0f, 0x4000] {
            config[9] = high;
            assert!(Device::new(0x18, config, masks).is_err());
        }
        config[9] = 0x380;
        config[0x64 / 4] = 4; // a host MSI-X table on high BAR4 is forbidden
        assert_eq!(Device::new(0x18, config, masks).err(), Some(EPERM));
    }

    #[test]
    fn msix_exact_bounds_and_control_only() {
        let mut device = with_caps();
        let layout = device.msix_layout().unwrap().unwrap();
        assert_eq!(layout.entries, 3);
        assert!(layout.contains(0xfe00_0000, 48));
        assert!(!layout.contains(0xfe00_0000, 49));
        assert!(!layout.contains(0xfe00_0800, 4));
        assert!(!layout.contains(u64::MAX, 4));
        assert_eq!(device.write(0x62, 2, 0xc002), Ok(true));
        assert_eq!(device.write(0x62, 2, 0x8002), Ok(true));
        assert_eq!(device.write(0x62, 2, 0x8003), Err(EPERM));
        assert_eq!(device.write(0x64, 4, 4), Err(EPERM));
        device.config[0x64 / 4] = 0xff8;
        assert_eq!(device.msix_layout(), Err(EINVAL));
    }

    #[test]
    fn mmio_rejects_mixed_pages_and_malformed_capabilities() {
        let device = with_caps();
        for (word, value) in [
            (0x64, 4 | 0x800),
            (0x68, 4 | 0x800),
            (0x44, 5),
            (0x4c, 0x10000),
            (0x60, 0x0002_4011),
            (0x40, 0x0110_fd09),
            (0x40, 0x0110_4009),
        ] {
            let mut bad = device;
            bad.config[word / 4] = value;
            assert!(!bad.direct_mmio_allowed(0xfd00_0000, 4096), "word={word:x}");
        }
    }
}
