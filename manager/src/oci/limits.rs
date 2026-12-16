//! OCI process limits and guest cgroup v2 resource policy.
use super::{config::Resources, invalid};
use gflux_abi::boot::CgroupResources;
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

fn limit(key: &str, value: &str, field: &mut Option<i64>) -> io::Result<()> {
    let n = match value {
        "max" => -1,
        s if s.bytes().all(|b| b.is_ascii_digit()) => {
            s.parse().map_err(|_| invalid(format!("invalid {key}")))?
        }
        _ => return Err(invalid(format!("invalid {key}"))),
    };
    if field.is_some_and(|old| old != n) {
        return Err(invalid(format!("conflicting {key} limits")));
    }
    *field = Some(n);
    Ok(())
}

fn id_list(value: Option<&str>) -> io::Result<Option<String>> {
    let Some(value) = value.filter(|s| !s.is_empty()) else {
        return Ok(None);
    };
    if value.len() > 4095
        || !value
            .bytes()
            .all(|c| c.is_ascii_digit() || matches!(c, b',' | b'-'))
    {
        return Err(invalid("invalid cpuset list"));
    }
    for range in value.split(',') {
        let (first, last) = range.split_once('-').unwrap_or((range, range));
        let parse = |s: &str| s.parse::<u32>().map_err(|_| invalid("invalid cpuset ID"));
        if parse(first)? > parse(last)? {
            return Err(invalid("descending cpuset range"));
        }
    }
    Ok(Some(value.to_owned()))
}

pub(super) fn cgroup(r: &Resources) -> io::Result<CgroupResources> {
    let mut policy = CgroupResources {
        cpu_period: r.cpu.period.filter(|n| *n != 0),
        cpu_quota: r.cpu.quota.filter(|n| *n != 0),
        cpus: id_list(r.cpu.cpus.as_deref())?,
        mems: id_list(r.cpu.mems.as_deref())?,
        memory_limit: r.memory.limit,
        pids_limit: r.pids.limit,
        ..Default::default()
    };
    if policy
        .cpu_period
        .is_some_and(|n| !(1000..=1000000).contains(&n))
        || policy.cpu_quota.is_some_and(|n| n != -1 && n < 1000)
        || policy.memory_limit.is_some_and(|n| n < -1)
        || policy.pids_limit.is_some_and(|n| n < -1)
    {
        return Err(invalid("invalid CPU, memory or PID limit"));
    }
    for (key, value) in &r.unified {
        match key.as_str() {
            "memory.oom.group" if value == "0" || value == "1" => {
                policy.oom_group = Some(value == "1")
            }
            "memory.high" => limit(key, value, &mut policy.memory_high)?,
            "memory.max" => limit(key, value, &mut policy.memory_limit)?,
            "pids.max" => limit(key, value, &mut policy.pids_limit)?,
            _ => return Err(invalid(format!("unsupported cgroup policy {key}={value}"))),
        }
    }
    Ok(policy)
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
    fn rejects_invalid_or_conflicting_cgroup_limits() {
        for json in [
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
