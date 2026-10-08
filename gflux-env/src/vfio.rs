//! Read-only checks. Binding or creating a VF is an explicit provisioning step.
use std::{collections::BTreeSet, fs, io, path::Path};
pub fn preflight(bdfs: &[String]) -> io::Result<()> {
    let requested: BTreeSet<&str> = bdfs.iter().map(String::as_str).collect();
    for bdf in bdfs {
        let device = Path::new("/sys/bus/pci/devices").join(bdf);
        let driver = fs::read_link(device.join("driver"))?;
        if driver.file_name().is_none_or(|d| d != "vfio-pci") {
            return Err(io::Error::other(format!(
                "{bdf} must already be bound to vfio-pci"
            )));
        }
        let group = fs::canonicalize(device.join("iommu_group"))?;
        for member in fs::read_dir(group.join("devices"))? {
            let name = member?.file_name();
            if !requested.contains(name.to_string_lossy().as_ref()) {
                return Err(io::Error::other(format!(
                    "{bdf}: IOMMU group member {} must also be assigned",
                    name.to_string_lossy()
                )));
            }
        }
    }
    Ok(())
}
