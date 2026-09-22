//! Admission for the fixed, firmware-assigned PCI hostfs transport.
//! This is not a PCI bus emulator: ungranted functions and writes fail closed.

pub const HOSTFS_ID: u32 = 0x105a_1af4;
pub const MAX_DEVICES: usize = 8;
pub const CONFIG_BYTES: usize = 256;
pub const EINVAL: i64 = -22;
pub const EPERM: i64 = -1;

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
        // Only modern virtio-fs endpoints on the root bus. Bridges, legacy I/O,
        // DAX BARs above the R0 direct window and unassigned BARs are not admitted.
        if config[0] != HOSTFS_ID || (config[3] >> 16) & 0x7f != 0 {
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
            if wide && (bar == 5 || config[5 + bar] != 0 || masks[bar + 1] != u32::MAX) {
                return Err(EPERM);
            }
            let start = u64::from(value & !15);
            let size = u64::from((!(mask & !15)).wrapping_add(1));
            if size == 0
                || !size.is_power_of_two()
                || start % size != 0
                || start < 0xc000_0000
                || start + size > 0xfec0_0000
            {
                return Err(EPERM);
            }
            bar += if wide { 2 } else { 1 };
        }
        Ok(Self {
            devfn,
            config,
            masks,
            probing: 0,
        })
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

    /// True means an authorized command-register write must reach hardware.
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
            // Memory decode, bus mastering, INTx disable only. R3 remains the
            // trusted DMA producer; this is not an IOMMU isolation guarantee.
            if value & !0x406 != 0 {
                return Err(EPERM);
            }
            self.config[1] = (self.config[1] & 0xffff_0000) | value;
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
}
