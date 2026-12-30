//! OCI mount normalization into the launch mount table.
use super::admission::{authorized_source, container_path, valid_string};
use super::invalid;
use crate::platform::exports::{Cache, Export};
use gflux_abi::launch;
use gflux_abi::launch::Mount as LaunchMount;
use serde::Deserialize;
use std::collections::BTreeMap;
use std::fs;
use std::io;
use std::path::Path;

pub(super) const BIND_CACHE_ANNOTATION: &str = "org.gflux.hostfs.bind-cache";

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct Mount {
    #[serde(default, rename = "uidMappings")]
    pub(super) uid_mappings: Vec<super::idmap::Range>,
    #[serde(default, rename = "gidMappings")]
    pub(super) gid_mappings: Vec<super::idmap::Range>,
    pub(super) destination: String,
    pub(super) source: Option<String>,
    #[serde(rename = "type", default)]
    pub(super) kind: String,
    #[serde(default)]
    pub(super) options: Vec<String>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct BindCache {
    pub(super) destination: String,
    cache: Cache,
}

pub(super) fn bind_cache_policies(
    annotations: &BTreeMap<String, String>,
    mounts: &[Mount],
) -> io::Result<BTreeMap<String, Cache>> {
    let mut policies = BTreeMap::new();
    let Some(json) = annotations.get(BIND_CACHE_ANNOTATION) else {
        return Ok(policies);
    };
    let entries: Vec<BindCache> = serde_json::from_str(json)
        .map_err(|error| invalid(format!("{BIND_CACHE_ANNOTATION}: {error}")))?;
    if entries.len() > launch::MAX_MOUNTS {
        return Err(invalid("too many bind cache policies"));
    }
    for entry in entries {
        container_path(&entry.destination)?;
        let mut targets = mounts
            .iter()
            .filter(|m| Path::new(&m.destination) == Path::new(&entry.destination));
        let target = targets
            .next()
            .filter(|m| m.kind == "bind" || m.options.iter().any(|o| o == "bind" || o == "rbind"));
        let Some(target) = target else {
            return Err(invalid("cache policy must name an OCI bind destination"));
        };
        if targets.next().is_some()
            || policies
                .insert(target.destination.clone(), entry.cache)
                .is_some()
        {
            return Err(invalid(
                "cache policy must name one unique OCI bind destination",
            ));
        }
    }
    Ok(policies)
}

pub(super) fn normalize_mount(
    mount: Mount,
    base: &Path,
    exports: &mut Vec<Export>,
    cache: Cache,
    user_maps: Option<&(String, String)>,
) -> io::Result<LaunchMount> {
    container_path(&mount.destination)?;
    if mount.destination == "/" {
        return Err(invalid("mounts must not replace the OCI root"));
    }
    let mut flags = 0;
    let mut data = Vec::new();
    let mut bind = mount.kind == "bind";
    let maps = super::idmap::maps(&mount.uid_mappings, &mount.gid_mappings)?;
    let mut idmap = None;
    let mut recursive = false;
    for option in mount.options {
        valid_string(&option)?;
        match option.as_str() {
            "bind" => bind = true,
            "rbind" => {
                bind = true;
                recursive = true;
            }
            "ro" => flags |= libc::MS_RDONLY,
            "rw" => flags &= !libc::MS_RDONLY,
            "nodev" => flags |= libc::MS_NODEV,
            "dev" => flags &= !libc::MS_NODEV,
            "nosuid" => flags |= libc::MS_NOSUID,
            "suid" => flags &= !libc::MS_NOSUID,
            "noexec" => flags |= libc::MS_NOEXEC,
            "exec" => flags &= !libc::MS_NOEXEC,
            "noatime" => flags |= libc::MS_NOATIME,
            "atime" => flags &= !libc::MS_NOATIME,
            "nodiratime" => flags |= libc::MS_NODIRATIME,
            "diratime" => flags &= !libc::MS_NODIRATIME,
            "relatime" => flags |= libc::MS_RELATIME,
            "norelatime" => flags &= !libc::MS_RELATIME,
            "strictatime" => flags |= libc::MS_STRICTATIME,
            "nostrictatime" => flags &= !libc::MS_STRICTATIME,
            "dirsync" => flags |= libc::MS_DIRSYNC,
            "lazytime" => flags |= libc::MS_LAZYTIME,
            "nolazytime" => flags &= !libc::MS_LAZYTIME,
            "sync" => flags |= libc::MS_SYNCHRONOUS,
            "async" => flags &= !libc::MS_SYNCHRONOUS,
            "defaults" => (),
            "private" | "rprivate" => (), // whole guest mount namespace is private
            "idmap" | "ridmap" => idmap = Some(option == "ridmap"),
            "shared" | "rshared" | "slave" | "rslave" | "unbindable" | "runbindable"
            | "remount" => {
                return Err(invalid(format!("unsupported mount option {option}")));
            }
            _ if option.contains(',') => return Err(invalid("comma inside one mount option")),
            _ => data.push(option),
        }
    }
    let idmap = if maps.is_some() || idmap.is_some() {
        if !bind {
            return Err(invalid("ID mapping requires a bind mount"));
        }
        let (uid, gid) = maps
            .or_else(|| user_maps.cloned())
            .ok_or_else(|| invalid("idmap requires UID and GID mappings"))?;
        Some(launch::IdMap {
            uid,
            gid,
            recursive: idmap.unwrap_or(false),
        })
    } else {
        None
    };
    let (source, kind) = if bind {
        if cache == Cache::Immutable && flags & libc::MS_RDONLY == 0 {
            return Err(invalid("immutable bind exports require ro"));
        }
        let requested = base.join(
            mount
                .source
                .ok_or_else(|| invalid("bind mount requires source"))?,
        );
        let canonical = fs::canonicalize(requested)?;
        let file = canonical.is_file();
        let source = if file {
            canonical
        } else {
            authorized_source(&canonical)?
        };
        let tag = format!("gflux-bind-{}", exports.len());
        exports.push(Export {
            tag: tag.clone(),
            source,
            read_only: flags & libc::MS_RDONLY != 0,
            recursive: recursive && !file,
            cache,
        });
        flags |= libc::MS_NODEV | libc::MS_NOSUID;
        (
            tag,
            if file {
                launch::FILE_EXPORT
            } else {
                launch::EXPORT_FILESYSTEM
            }
            .into(),
        )
    } else {
        let kind = if mount.kind == "cgroup" {
            "cgroup2".to_owned()
        } else {
            mount.kind
        };
        match kind.as_str() {
            "proc" | "sysfs" | "tmpfs" | "devpts" | "mqueue" | "cgroup2" => (),
            _ => {
                return Err(invalid(format!("unsupported guest filesystem {:?}", kind)));
            }
        }
        (mount.source.unwrap_or_else(|| kind.clone()), kind)
    };
    Ok(LaunchMount {
        idmap,
        target: mount.destination,
        source,
        kind,
        data: data.join(","),
        flags,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn cache_mounts() -> Vec<Mount> {
        serde_json::from_str(
            r#"[
            {"destination":"/scratch","source":"/tmp","type":"bind","options":["bind","rw"]},
            {"destination":"/proc","source":"proc","type":"proc","options":[]}
        ]"#,
        )
        .unwrap()
    }

    #[test]
    fn bind_cache_is_explicit_and_destination_scoped() {
        let mounts = cache_mounts();
        assert!(
            bind_cache_policies(&BTreeMap::new(), &mounts)
                .unwrap()
                .is_empty()
        );
        let annotations = BTreeMap::from([(
            BIND_CACHE_ANNOTATION.into(),
            r#"[{"destination":"/scratch","cache":"exclusive"}]"#.into(),
        )]);
        let policies = bind_cache_policies(&annotations, &mounts).unwrap();
        assert_eq!(policies["/scratch"], Cache::Exclusive);
        let type_only_bind: Vec<Mount> = serde_json::from_str(
            r#"[{"destination":"/scratch","source":"/tmp","type":"bind","options":["rw"]}]"#,
        )
        .unwrap();
        assert_eq!(
            bind_cache_policies(&annotations, &type_only_bind).unwrap()["/scratch"],
            Cache::Exclusive
        );
        let mut exports = Vec::new();
        let guest = normalize_mount(
            cache_mounts().remove(0),
            Path::new("/"),
            &mut exports,
            policies["/scratch"],
            None,
        )
        .unwrap();
        assert_eq!(guest.kind, launch::EXPORT_FILESYSTEM);
        assert_eq!(guest.data, "");
        assert_eq!(exports[0].cache, Cache::Exclusive);
        assert!(!exports[0].read_only);
        assert!(
            normalize_mount(
                cache_mounts().remove(0),
                Path::new("/"),
                &mut Vec::new(),
                Cache::Immutable,
                None,
            )
            .is_err()
        );
        let mut ro = cache_mounts().remove(0);
        ro.options.push("ro".into());
        normalize_mount(ro, Path::new("/"), &mut exports, Cache::Immutable, None).unwrap();
        assert!(exports[1].read_only);
    }

    #[test]
    fn rejects_ambiguous_or_mistyped_bind_cache_annotations() {
        for json in [
            r#"[{"destination":"/missing","cache":"exclusive"}]"#,
            r#"[{"destination":"/proc","cache":"exclusive"}]"#,
            r#"[{"destination":"/scratch","cache":"unsafe"}]"#,
            r#"[{"destination":"/scratch","cache":"exclusive","writeback":true}]"#,
            r#"[{"destination":"/scratch","cache":"mutable"},{"destination":"/scratch","cache":"exclusive"}]"#,
            r#"{"/scratch":"exclusive"}"#,
        ] {
            let annotations = BTreeMap::from([(BIND_CACHE_ANNOTATION.into(), json.into())]);
            assert!(bind_cache_policies(&annotations, &cache_mounts()).is_err());
        }
        let annotations = BTreeMap::from([(
            BIND_CACHE_ANNOTATION.into(),
            r#"[{"destination":"/scratch","cache":"exclusive"}]"#.into(),
        )]);
        let mut mounts = cache_mounts();
        mounts.push(cache_mounts().remove(0));
        assert!(bind_cache_policies(&annotations, &mounts).is_err());
        mounts[2].destination = "/scratch/./".into();
        assert!(bind_cache_policies(&annotations, &mounts).is_err());
    }
}
