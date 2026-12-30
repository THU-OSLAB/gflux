//! OCI process limits and guest cgroup v2 resource policy.
use super::{config::Resources, invalid};
use gflux_abi::boot::CgroupResources;
use gflux_abi::launch;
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
        _ => Err(invalid(format!(
            "cpu.shares {shares} must be 0 or within 2..=262144"
        ))),
    }
}

fn merge<T: PartialEq>(key: &str, field: &mut Option<T>, value: T) -> io::Result<()> {
    if field.as_ref().is_some_and(|old| *old != value) {
        return Err(invalid(format!("conflicting {key} settings")));
    }
    *field = Some(value);
    Ok(())
}

fn number<T: std::str::FromStr>(key: &str, value: &str) -> io::Result<T> {
    if !value.bytes().all(|b| b.is_ascii_digit()) {
        return Err(invalid(format!(
            "invalid {key} value {value:?}: expected non-negative integer"
        )));
    }
    value
        .parse()
        .map_err(|_| invalid(format!("invalid {key} value {value:?}")))
}

fn limit(key: &str, value: &str) -> io::Result<i64> {
    match value {
        "max" => Ok(-1),
        s => number(key, s),
    }
}

fn id_list(field: &str, value: Option<&str>) -> io::Result<Option<String>> {
    let Some(value) = value.filter(|s| !s.is_empty()) else {
        return Ok(None);
    };
    if value.len() > 4095
        || !value
            .bytes()
            .all(|c| c.is_ascii_digit() || matches!(c, b',' | b'-'))
    {
        return Err(invalid(format!(
            "{field} value {value:?} is invalid or exceeds 4095 bytes"
        )));
    }
    for range in value.split(',') {
        let (first, last) = range.split_once('-').unwrap_or((range, range));
        let parse = |s: &str| {
            s.parse::<u32>()
                .map_err(|_| invalid(format!("invalid ID {s:?} in {field}")))
        };
        if parse(first)? > parse(last)? {
            return Err(invalid(format!(
                "descending range {first}-{last} in {field}"
            )));
        }
    }
    Ok(Some(value.to_owned()))
}

/// Merge structured and `unified` OCI resource controls into one guest cgroup v2 policy.
pub(super) fn cgroup(r: &Resources) -> io::Result<CgroupResources> {
    let mut policy = CgroupResources {
        cpu_period: r.cpu.period.filter(|n| *n != 0),
        cpu_quota: r.cpu.quota.filter(|n| *n != 0),
        cpus: id_list("cpu.cpus", r.cpu.cpus.as_deref())?,
        mems: id_list("cpu.mems", r.cpu.mems.as_deref())?,
        memory_limit: r.memory.limit,
        memory_low: r.memory.reservation,
        pids_limit: r.pids.limit,
        ..Default::default()
    };
    for (key, value) in &r.unified {
        match key.as_str() {
            "memory.oom.group" if value == "0" || value == "1" => {
                policy.oom_group = Some(value == "1")
            }
            "cpu.max" => {
                let mut parts = value.split_ascii_whitespace();
                let quota = limit(key, parts.next().unwrap_or_default())?;
                merge(key, &mut policy.cpu_quota, quota)?;
                if let Some(period) = parts.next() {
                    merge(key, &mut policy.cpu_period, number(key, period)?)?;
                }
                if parts.next().is_some() {
                    return Err(invalid(format!(
                        "cpu.max {value:?} takes a quota and optional period"
                    )));
                }
            }
            "cpu.weight" => {
                let weight = number(key, value)?;
                if !(1..=10000).contains(&weight) {
                    return Err(invalid(format!(
                        "cpu.weight {weight} must be within 1..=10000"
                    )));
                }
                policy.cpu_weight = Some(weight);
            }
            "cpuset.cpus" | "cpuset.mems" => {
                let list = id_list(key, Some(value))?
                    .ok_or_else(|| invalid(format!("{key} must not be empty")))?;
                let field = if key == "cpuset.cpus" {
                    &mut policy.cpus
                } else {
                    &mut policy.mems
                };
                merge(key, field, list)?;
            }
            "memory.min" => policy.memory_min = Some(limit(key, value)?),
            "memory.low" => merge(key, &mut policy.memory_low, limit(key, value)?)?,
            "memory.high" => policy.memory_high = Some(limit(key, value)?),
            "memory.max" => merge(key, &mut policy.memory_limit, limit(key, value)?)?,
            "pids.max" => merge(key, &mut policy.pids_limit, limit(key, value)?)?,
            _ => return Err(invalid(format!("unsupported cgroup policy {key}={value}"))),
        }
    }
    if let Some(n) = policy.cpu_period
        && !(1000..=1_000_000).contains(&n)
    {
        return Err(invalid(format!(
            "cpu.period {n} must be within 1000..=1000000 microseconds"
        )));
    }
    if let Some(n) = policy.cpu_quota
        && n != -1
        && n < 1000
    {
        return Err(invalid(format!(
            "cpu.quota {n} must be -1 or at least 1000 microseconds"
        )));
    }
    if let Some(n) = r.memory.reservation
        && n < 0
    {
        return Err(invalid(format!(
            "memory.reservation {n} must be non-negative"
        )));
    }
    if let Some(n) = policy.memory_limit
        && n < -1
    {
        return Err(invalid(format!(
            "memory.limit {n} must be -1 or non-negative"
        )));
    }
    if let Some(n) = policy.pids_limit
        && n < -1
    {
        return Err(invalid(format!(
            "pids.limit {n} must be -1 or non-negative"
        )));
    }
    super::storage::apply(r, &mut policy)?;
    Ok(policy)
}

const RESOURCE_LIMITS: [(&str, u32); launch::MAX_RLIMITS] = [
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

pub(super) fn normalize_rlimits(
    limits: &[ResourceLimit],
) -> io::Result<Vec<launch::ResourceLimit>> {
    if limits.len() > RESOURCE_LIMITS.len() {
        return Err(invalid(format!(
            "process.rlimits has {} entries, maximum is {}",
            limits.len(),
            RESOURCE_LIMITS.len()
        )));
    }
    let mut result = Vec::with_capacity(limits.len());
    let mut seen = 0u32;
    for limit in limits {
        let resource = RESOURCE_LIMITS
            .iter()
            .find(|(name, _)| *name == limit.kind)
            .map(|(_, value)| *value)
            .ok_or_else(|| invalid(format!("unknown rlimit {}", limit.kind)))?;
        if seen & (1 << resource) != 0 {
            return Err(invalid(format!("duplicate rlimit {}", limit.kind)));
        }
        if limit.soft > limit.hard {
            return Err(invalid(format!(
                "{} soft limit {} exceeds hard limit {}",
                limit.kind, limit.soft, limit.hard
            )));
        }
        seen |= 1 << resource;
        result.push(launch::ResourceLimit {
            resource,
            soft: limit.soft,
            hard: limit.hard,
        });
    }
    Ok(result)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn policy(json: &str) -> io::Result<CgroupResources> {
        cgroup(&serde_json::from_str(json)?)
    }

    #[test]
    fn cgroup_limits_distinguish_absent_zero_and_unlimited() {
        assert_eq!(policy("{}").unwrap(), CgroupResources::default());
        assert_eq!(
            policy(r#"{"pids":{"limit":0}}"#).unwrap().pids_limit,
            Some(0)
        );
        let p = policy(
            r#"{"cpu":{"cpus":"0,2-3","mems":"0"},"pids":{"limit":-1},
            "memory":{"limit":67108864},"unified":{"memory.high":"12582912",
            "memory.max":"67108864","memory.oom.group":"1","pids.max":"max"}}"#,
        )
        .unwrap();
        assert_eq!(p.cpus.as_deref(), Some("0,2-3"));
        assert_eq!(p.mems.as_deref(), Some("0"));
        assert_eq!(p.pids_limit, Some(-1));
        assert_eq!(p.memory_high, Some(12582912));
        assert_eq!(p.memory_limit, Some(67108864));
        assert_eq!(p.oom_group, Some(true));
        let p = policy(r#"{"unified":{"memory.high":"max","pids.max":"64"}}"#).unwrap();
        assert_eq!(p.memory_high, Some(-1));
        assert_eq!(p.pids_limit, Some(64));
    }

    #[test]
    fn unified_limits_match_structured_fields() {
        let structured = policy(
            r#"{"cpu":{"quota":50000,"period":100000,"cpus":"1","mems":"0"},
            "memory":{"reservation":4194304}}"#,
        )
        .unwrap();
        let unified = policy(
            r#"{"unified":{"cpu.max":"50000 100000","cpuset.cpus":"1",
            "cpuset.mems":"0","memory.low":"4194304"}}"#,
        )
        .unwrap();
        assert_eq!(structured, unified);
        let mixed = policy(
            r#"{"cpu":{"period":20000},"unified":{"cpu.max":"max",
            "cpu.weight":"250","memory.min":"4096","memory.low":"max"}}"#,
        )
        .unwrap();
        assert_eq!(mixed.cpu_period, Some(20000));
        assert_eq!(mixed.cpu_quota, Some(-1));
        assert_eq!(mixed.cpu_weight, Some(250));
        assert_eq!(mixed.memory_min, Some(4096));
        assert_eq!(mixed.memory_low, Some(-1));
    }

    #[test]
    fn rejects_invalid_or_conflicting_cgroup_limits() {
        for json in [
            r#"{"unified":{"cpu.max":"0"}}"#,
            r#"{"unified":{"cpu.max":"max 100000 extra"}}"#,
            r#"{"unified":{"cpu.max":"max 999"}}"#,
            r#"{"unified":{"cpu.weight":"10001"}}"#,
            r#"{"cpu":{"quota":20000},"unified":{"cpu.max":"30000"}}"#,
            r#"{"cpu":{"cpus":"1"},"unified":{"cpuset.cpus":"0"}}"#,
            r#"{"memory":{"reservation":-1}}"#,
            r#"{"memory":{"reservation":1024},"unified":{"memory.low":"2048"}}"#,
            r#"{"pids":{"limit":-2}}"#,
            r#"{"pids":{"limit":3},"unified":{"pids.max":"5"}}"#,
            r#"{"memory":{"limit":4096},"unified":{"memory.max":"max"}}"#,
            r#"{"unified":{"memory.high":"-1"}}"#,
            r#"{"unified":{"memory.high":"9223372036854775808"}}"#,
            r#"{"unified":{"pids.max":"4 5"}}"#,
            r#"{"unified":{"memory.oom.group":"2"}}"#,
            r#"{"unified":{"unknown":"1"}}"#,
            r#"{"cpu":{"period":999}}"#,
            r#"{"cpu":{"cpus":"3-1"}}"#,
            r#"{"cpu":{"mems":"0,,1"}}"#,
        ] {
            assert!(policy(json).is_err(), "{json}");
        }
    }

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
                launch::ResourceLimit {
                    resource: libc::RLIMIT_NOFILE,
                    soft: 24,
                    hard: 40
                },
                launch::ResourceLimit {
                    resource: libc::RLIMIT_AS,
                    soft: u64::MAX,
                    hard: u64::MAX
                },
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
