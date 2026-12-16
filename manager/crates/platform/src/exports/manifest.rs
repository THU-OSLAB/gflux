//! Validate host filesystem exports.
use super::{Cache, Export};
use serde::Deserialize;
use std::collections::BTreeSet;
use std::io;
#[derive(Clone, Debug, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Manifest {
    pub version: u32,
    pub exports: Vec<Export>,
}

fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message.into())
}

impl Manifest {
    pub fn validate_resources(&self, limit: usize) -> io::Result<()> {
        if self.version != 1 || self.exports.is_empty() || self.exports.len() > limit {
            return Err(invalid(
                "hostfs requires version=1 and a bounded nonempty export list",
            ));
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
}

/// Distinct hostfs mounts have distinct page caches. A second export of the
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

#[cfg(test)]
mod tests {
    use super::*;
    fn parse(text: &str) -> Manifest {
        serde_json::from_str(text).unwrap()
    }
    #[test]
    fn defaults_are_readonly_uncached() {
        let manifest = parse(r#"{"version":1,"exports":[{"tag":"data","source":"data"}]}"#);
        manifest.validate_resources(8).unwrap();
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
            assert!(parse(text).validate_resources(8).is_err());
        }
        assert!(
            serde_json::from_str::<Manifest>(r#"{"version":1,"exports":[],"sandbox":"none"}"#)
                .is_err()
        );
    }
}
