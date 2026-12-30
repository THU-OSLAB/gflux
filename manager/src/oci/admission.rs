//! Authority admission for host paths and export caching policies.
use super::invalid;
use gflux_abi::launch::{MAX_STRING_BYTES, MAX_STRINGS};
use platform::exports::Cache;
use std::collections::BTreeMap;
use std::fs;
use std::io;
use std::path::{Component, Path, PathBuf};

pub(super) const ROOT_CACHE_ANNOTATION: &str = "org.gflux.hostfs.root-cache";

/// A host directory may be exported only when it is not an ambient host root.
pub fn authorized_source(path: &Path) -> io::Result<PathBuf> {
    let path = fs::canonicalize(path)?;
    if !path.is_dir()
        || ["/", "/proc", "/sys", "/dev"]
            .iter()
            .any(|root| path == Path::new(root))
    {
        return Err(invalid(format!(
            "refusing export source {}",
            path.display()
        )));
    }
    Ok(path)
}

/// Resolve a read-only root cache policy; execution images are gone, so the
/// default for an unspecified policy is exclusive caching.
pub(super) fn root_cache(
    annotations: &BTreeMap<String, String>,
    readonly: bool,
) -> io::Result<Cache> {
    let policy = match annotations.get(ROOT_CACHE_ANNOTATION) {
        Some(value) => serde_json::from_value(serde_json::Value::String(value.clone()))
            .map_err(|error| invalid(format!("invalid root cache policy: {error}")))?,
        None => Cache::Exclusive,
    };
    if policy == Cache::Immutable && !readonly {
        return Err(invalid("immutable root caching requires root.readonly"));
    }
    Ok(policy)
}

pub(super) fn check_count(field: &str, count: usize, max: usize) -> io::Result<()> {
    if count > max {
        return Err(invalid(format!(
            "{field} has {count} entries, maximum is {max}"
        )));
    }
    Ok(())
}

pub(super) fn valid_string(value: &str) -> io::Result<()> {
    if value.len() >= MAX_STRING_BYTES {
        return Err(invalid(format!(
            "OCI string is {} bytes, maximum is {}",
            value.len(),
            MAX_STRING_BYTES - 1
        )));
    }
    if value.as_bytes().contains(&0) {
        return Err(invalid("OCI strings cannot contain NUL"));
    }
    Ok(())
}

pub(super) fn container_path(value: &str) -> io::Result<()> {
    valid_string(value)?;
    if !value.starts_with('/')
        || Path::new(value)
            .components()
            .any(|part| matches!(part, Component::ParentDir))
    {
        return Err(invalid(format!(
            "container path must be absolute without '..': {value:?}"
        )));
    }
    Ok(())
}

pub(super) fn validate_policy_paths(paths: &[String]) -> io::Result<()> {
    check_count("OCI path policy", paths.len(), MAX_STRINGS)?;
    for path in paths {
        container_path(path)?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_ambient_host_roots() {
        for root in ["/", "/proc", "/sys", "/dev"] {
            assert!(authorized_source(Path::new(root)).is_err());
        }
    }

    #[test]
    fn checks_container_paths() {
        assert!(container_path("/work").is_ok());
        assert!(container_path("/work/../outside").is_err());
        assert!(container_path("relative").is_err());
        assert!(container_path("/nul\0tail").is_err());
        assert!(validate_policy_paths(&["/proc/sys".into(), "/missing".into()]).is_ok());
        assert!(validate_policy_paths(&["../outside".into()]).is_err());
        assert!(validate_policy_paths(&vec!["/same".into(); MAX_STRINGS + 1]).is_err());
    }

    #[test]
    fn root_cache_defaults_to_exclusive_and_requires_readonly() {
        let mut annotations = BTreeMap::new();
        assert_eq!(root_cache(&annotations, false).unwrap(), Cache::Exclusive);
        annotations.insert(ROOT_CACHE_ANNOTATION.into(), "immutable".into());
        assert_eq!(root_cache(&annotations, true).unwrap(), Cache::Immutable);
        assert!(root_cache(&annotations, false).is_err());
        annotations.insert(ROOT_CACHE_ANNOTATION.into(), "unknown".into());
        assert!(root_cache(&annotations, true).is_err());
    }
}
