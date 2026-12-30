//! Host filesystem export policy and cache-alias validation.
use std::io;
use std::path::PathBuf;

use serde::{Deserialize, Serialize};

pub(crate) mod tree;

/// Guest page-cache coherence contract for one hostfs export.
#[derive(Clone, Copy, Debug, Default, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub(crate) enum Cache {
    /// Concurrent host/guest writers; no cached-data promise.
    #[default]
    Mutable,
    /// The guest is the sole writer for the export lifetime.
    Exclusive,
    /// Read-only publication whose backing files remain unchanged.
    Immutable,
}

/// One admitted host tree or file exported into the host process.
#[derive(Clone, Debug)]
pub(crate) struct Export {
    pub(crate) tag: String,
    pub(crate) source: PathBuf,
    pub(crate) read_only: bool,
    pub(crate) recursive: bool,
    pub(crate) cache: Cache,
}

/// Distinct hostfs mounts have distinct page caches. A second export of the
/// same tree (or a subtree) can otherwise write behind a cached export's back.
/// Sources must be canonicalized first; hard-link aliases and outside writers
/// still require the caller's exclusive/immutable lifetime contract.
pub(crate) fn validate_cache_aliases(exports: &[Export]) -> io::Result<()> {
    for (index, left) in exports.iter().enumerate() {
        for right in &exports[index + 1..] {
            if (left.source.starts_with(&right.source) || right.source.starts_with(&left.source))
                && (left.cache != Cache::Mutable || right.cache != Cache::Mutable)
                && !(left.cache == Cache::Immutable
                    && right.cache == Cache::Immutable
                    && left.read_only
                    && right.read_only)
            {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidInput,
                    format!(
                        "cached exports {} and {} overlap; use disjoint trees or immutable read-only exports",
                        left.tag, right.tag
                    ),
                ));
            }
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn export(tag: &str, source: &str, read_only: bool, cache: Cache) -> Export {
        Export {
            tag: tag.into(),
            source: source.into(),
            read_only,
            recursive: false,
            cache,
        }
    }

    #[test]
    fn cached_exports_cannot_have_writable_aliases() {
        let mut exports = vec![
            export("a", "/data", true, Cache::Exclusive),
            export("b", "/data/child", false, Cache::Mutable),
        ];
        assert!(validate_cache_aliases(&exports).is_err());

        exports[1].source = "/data-other".into();
        assert!(validate_cache_aliases(&exports).is_ok());

        exports[1].source = "/data".into();
        assert!(validate_cache_aliases(&exports).is_err());

        exports[0].cache = Cache::Mutable;
        assert!(validate_cache_aliases(&exports).is_ok());

        for item in &mut exports {
            item.cache = Cache::Immutable;
            item.read_only = true;
        }
        assert!(validate_cache_aliases(&exports).is_ok());

        exports[1].read_only = false;
        assert!(validate_cache_aliases(&exports).is_err());
    }
}
