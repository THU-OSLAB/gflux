//! Process resource limits as named by the OCI runtime configuration.
use super::invalid;
use serde::Deserialize;
use std::io;

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct ResourceLimit {
    #[serde(rename = "type")]
    pub(super) kind: String,
    pub(super) soft: u64,
    pub(super) hard: u64,
}

/// Convert OCI shares to cgroup v2 weight, matching opencontainers/cgroups.
pub(super) fn cpu_weight(shares: u64) -> io::Result<Option<u32>> {
    match shares {
        0 => Ok(None),
        2 => Ok(Some(1)),
        262144 => Ok(Some(10000)),
        3..262144 => {
            let log = (shares as f64).log2();
            let exponent = (log * log + 125.0 * log) / 612.0 - 7.0 / 34.0;
            Ok(Some(10.0_f64.powf(exponent).ceil() as u32))
        }
        _ => Err(invalid("cpu.shares must be zero or within 2..=262144")),
    }
}

const RESOURCE_LIMITS: &[(&str, u32)] = &[
    ("RLIMIT_CPU", libc::RLIMIT_CPU),
    ("RLIMIT_FSIZE", libc::RLIMIT_FSIZE),
    ("RLIMIT_DATA", libc::RLIMIT_DATA),
    ("RLIMIT_STACK", libc::RLIMIT_STACK),
    ("RLIMIT_CORE", libc::RLIMIT_CORE),
    ("RLIMIT_RSS", libc::RLIMIT_RSS),
    ("RLIMIT_NPROC", libc::RLIMIT_NPROC),
    ("RLIMIT_NOFILE", libc::RLIMIT_NOFILE),
    ("RLIMIT_MEMLOCK", libc::RLIMIT_MEMLOCK),
    ("RLIMIT_AS", libc::RLIMIT_AS),
    ("RLIMIT_LOCKS", libc::RLIMIT_LOCKS),
    ("RLIMIT_SIGPENDING", libc::RLIMIT_SIGPENDING),
    ("RLIMIT_MSGQUEUE", libc::RLIMIT_MSGQUEUE),
    ("RLIMIT_NICE", libc::RLIMIT_NICE),
    ("RLIMIT_RTPRIO", libc::RLIMIT_RTPRIO),
    ("RLIMIT_RTTIME", libc::RLIMIT_RTTIME),
];

pub(super) fn normalize_rlimits(limits: &[ResourceLimit]) -> io::Result<Vec<(u32, u64, u64)>> {
    let mut seen = std::collections::BTreeSet::new();
    let mut result = Vec::new();
    if limits.len() > RESOURCE_LIMITS.len() {
        return Err(invalid("too many process resource limits"));
    }
    for limit in limits {
        let resource = RESOURCE_LIMITS
            .iter()
            .find(|(name, _)| *name == limit.kind)
            .map(|(_, value)| *value)
            .ok_or_else(|| invalid(format!("unknown rlimit {}", limit.kind)))?;
        if !seen.insert(resource) {
            return Err(invalid(format!("duplicate rlimit {}", limit.kind)));
        }
        if limit.soft > limit.hard {
            return Err(invalid(format!(
                "{} soft limit exceeds hard limit",
                limit.kind
            )));
        }
        result.push((resource, limit.soft, limit.hard));
    }
    Ok(result)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn translates_cpu_shares() {
        for (shares, weight) in [
            (0, None),
            (2, Some(1)),
            (1024, Some(100)),
            (262144, Some(10000)),
        ] {
            assert_eq!(cpu_weight(shares).unwrap(), weight);
        }
        assert!(cpu_weight(1).is_err());
        assert!(cpu_weight(262145).is_err());
    }

    #[test]
    fn rlimits_preserve_u64_and_reject_invalid_policy() {
        let parse = |text: &str| serde_json::from_str::<Vec<ResourceLimit>>(text).unwrap();
        let limits = parse(
            r#"[{"type":"RLIMIT_NOFILE","soft":24,"hard":40},{"type":"RLIMIT_AS","soft":18446744073709551615,"hard":18446744073709551615}]"#,
        );
        assert_eq!(
            normalize_rlimits(&limits).unwrap(),
            vec![
                (libc::RLIMIT_NOFILE, 24, 40),
                (libc::RLIMIT_AS, u64::MAX, u64::MAX)
            ]
        );
        for text in [
            r#"[{"type":"RLIMIT_NOFILE","soft":41,"hard":40}]"#,
            r#"[{"type":"RLIMIT_UNKNOWN","soft":1,"hard":2}]"#,
            r#"[{"type":"RLIMIT_CORE","soft":0,"hard":0},{"type":"RLIMIT_CORE","soft":0,"hard":0}]"#,
        ] {
            assert!(normalize_rlimits(&parse(text)).is_err());
        }
        assert!(
            serde_json::from_str::<Vec<ResourceLimit>>(r#"[{"type":"RLIMIT_CORE","hard":0}]"#)
                .is_err()
        );
    }
}
