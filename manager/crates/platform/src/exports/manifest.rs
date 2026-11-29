//! Export manifest validation and QEMU arguments for the storage provider.
use super::{Cache, Export};
use serde::Deserialize;
use std::collections::BTreeSet;
use std::fs::{self, File};
use std::io::{self, Read};
use std::path::Path;

const MANIFEST_LIMIT: u64 = 1024 * 1024;

#[derive(Clone, Debug, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Manifest {
    pub version: u32,
    pub exports: Vec<Export>,
    pub host_cpu: Option<usize>,
}

fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message.into())
}

impl Manifest {
    pub fn load(path: &Path) -> io::Result<Self> {
        let path = fs::canonicalize(path)?;
        let mut bytes = Vec::new();
        File::open(&path)?
            .take(MANIFEST_LIMIT + 1)
            .read_to_end(&mut bytes)?;
        if bytes.len() as u64 > MANIFEST_LIMIT {
            return Err(invalid("hostfs manifest exceeds 1 MiB"));
        }
        let mut manifest: Self = serde_json::from_slice(&bytes).map_err(invalid_json)?;
        manifest.validate()?;
        for export in &mut manifest.exports {
            export.source = fs::canonicalize(path.parent().unwrap().join(&export.source))?;
        }
        validate_cache_aliases(&manifest.exports)?;
        Ok(manifest)
    }

    pub fn validate(&self) -> io::Result<()> {
        self.validate_resources(gflux_abi::platform::MAX_PCI_DEVICES)
    }

    pub fn validate_resources(&self, limit: usize) -> io::Result<()> {
        if self.version != 1 || self.exports.is_empty() || self.exports.len() > limit {
            return Err(invalid(
                "hostfs requires version=1 and a bounded nonempty export list",
            ));
        }
        if self
            .host_cpu
            .is_some_and(|cpu| cpu >= libc::CPU_SETSIZE as usize)
        {
            return Err(invalid("host_cpu exceeds Linux CPU set capacity"));
        }
        let mut tags = BTreeSet::new();
        for export in &self.exports {
            if export.tag.is_empty()
                || export.tag.len() > 36
                || !export
                    .tag
                    .bytes()
                    .all(|b| b.is_ascii_alphanumeric() || b"_-".contains(&b))
                || !tags.insert(&export.tag)
                || export.epoch == 0
            {
                return Err(invalid(
                    "export tags must be unique ASCII tokens (1..36 bytes), epoch nonzero",
                ));
            }
            if export.cache == Cache::Immutable && !export.read_only {
                return Err(invalid("immutable exports must be read_only"));
            }
        }
        Ok(())
    }

    pub fn check_cpus(&self, cpus: Option<&[usize]>) -> io::Result<()> {
        if let Some(cpus) = cpus {
            let export_cpu = self.host_cpu.ok_or_else(|| {
                invalid("pinned VMs require an explicit hostfs host_cpu outside --host-cpus")
            })?;
            if cpus.contains(&export_cpu) {
                return Err(invalid(
                    "hostfs host_cpu must not overlap VM CPU placement CPUs",
                ));
            }
        }
        Ok(())
    }

    pub fn qemu_args(&self, runtime: &Path, memory: &str) -> Vec<String> {
        let mut args = vec![
            "-object".into(),
            format!("memory-backend-memfd,id=gflux-ram,size={memory},share=on"),
            "-numa".into(),
            "node,memdev=gflux-ram".into(),
        ];
        for (index, export) in self.exports.iter().enumerate() {
            args.extend([
                "-chardev".into(),
                format!(
                    "socket,id=gflux-fs-{index},path={}/fs-{index}.sock",
                    runtime.display()
                ),
                "-device".into(),
                format!(
                    "vhost-user-fs-pci,chardev=gflux-fs-{index},tag={},queue-size=128",
                    export.tag
                ),
            ]);
        }
        args
    }
}

/// Distinct FUSE devices have distinct page caches. A second export of the
/// same tree (or a subtree) can otherwise write behind a cached export's back.
/// Sources must be canonicalized first; hard-link aliases and outside writers
/// still require the caller's exclusive/immutable lifetime contract.
pub fn validate_cache_aliases(exports: &[Export]) -> io::Result<()> {
    for (index, left) in exports.iter().enumerate() {
        for right in &exports[index + 1..] {
            if (left.source.starts_with(&right.source) || right.source.starts_with(&left.source))
                && (left.cache != Cache::Mutable || right.cache != Cache::Mutable)
                && !(left.cache == Cache::Immutable
                    && right.cache == Cache::Immutable
                    && left.read_only
                    && right.read_only)
            {
                return Err(invalid(format!(
                    "cached exports {} and {} overlap; use disjoint trees or immutable read-only exports",
                    left.tag, right.tag
                )));
            }
        }
    }
    Ok(())
}

fn invalid_json(error: serde_json::Error) -> io::Error {
    invalid(format!("hostfs JSON: {error}"))
}

#[cfg(test)]
mod tests {
    use super::*;
    fn parse(text: &str) -> Manifest {
        serde_json::from_str(text).unwrap()
    }
    #[test]
    fn defaults_are_readonly_uncached() {
        let manifest = parse(r#"{"version":1,"exports":[{"tag":"data","source":"data"}]}"#);
        manifest.validate().unwrap();
        assert!(manifest.exports[0].read_only);
        assert_eq!(manifest.exports[0].cache, Cache::Mutable);
    }
    #[test]
    fn cached_exports_cannot_have_writable_aliases() {
        let mut manifest = parse(
            r#"{"version":1,"exports":[
            {"tag":"a","source":"/data","cache":"exclusive"},
            {"tag":"b","source":"/data/child","read_only":false}
        ]}"#,
        );
        assert!(validate_cache_aliases(&manifest.exports).is_err());
        manifest.exports[1].source = "/data-other".into();
        assert!(validate_cache_aliases(&manifest.exports).is_ok());
        manifest.exports[1].source = "/data".into();
        assert!(validate_cache_aliases(&manifest.exports).is_err());
        manifest.exports[0].cache = Cache::Mutable;
        assert!(validate_cache_aliases(&manifest.exports).is_ok());
        for export in &mut manifest.exports {
            export.cache = Cache::Immutable;
            export.read_only = true;
        }
        assert!(validate_cache_aliases(&manifest.exports).is_ok());
    }
    #[test]
    fn denies_ambiguous_or_unsafe_policy() {
        for text in [
            r#"{"version":2,"exports":[{"tag":"x","source":"x"}]}"#,
            r#"{"version":1,"exports":[]}"#,
            r#"{"version":1,"exports":[{"tag":"x,driver=other","source":"x"}]}"#,
            r#"{"version":1,"exports":[{"tag":"x","source":"x","cache":"immutable","read_only":false}]}"#,
            r#"{"version":1,"exports":[{"tag":"x","source":"x"},{"tag":"x","source":"y"}]}"#,
        ] {
            assert!(parse(text).validate().is_err());
        }
        assert!(
            serde_json::from_str::<Manifest>(r#"{"version":1,"exports":[],"sandbox":"none"}"#)
                .is_err()
        );
    }
    #[test]
    fn separates_export_daemon_and_vm_cpu_placement() {
        let mut manifest = parse(r#"{"version":1,"exports":[{"tag":"x","source":"x"}]}"#);
        assert!(manifest.check_cpus(Some(&[2, 3])).is_err());
        manifest.host_cpu = Some(2);
        assert!(manifest.check_cpus(Some(&[2, 3])).is_err());
        manifest.host_cpu = Some(0);
        manifest.check_cpus(Some(&[2, 3])).unwrap();
        let args = manifest.qemu_args(Path::new("/tmp/test"), "256M");
        assert!(args.iter().any(|arg| arg.contains("memory-backend-memfd")));
        assert!(args.iter().any(|arg| arg.contains("tag=x")));
    }
}
