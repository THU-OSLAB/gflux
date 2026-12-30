//! Convert OCI storage limits to guest cgroup v2 controls.
use super::{config::Resources, invalid};
use gflux_abi::boot::CgroupResources;
use serde::Deserialize;
use std::collections::{BTreeMap, BTreeSet};
use std::io;

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub(super) struct HugePage {
    page_size: String,
    limit: u64,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Rate {
    major: u32,
    minor: u32,
    rate: u64,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Weight {
    major: u32,
    minor: u32,
    weight: u16,
}

#[derive(Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
pub(super) struct BlockIo {
    weight: Option<u16>,
    #[serde(rename = "weightDevice")]
    devices: Vec<Weight>,
    #[serde(rename = "throttleReadBpsDevice")]
    read: Vec<Rate>,
    #[serde(rename = "throttleWriteBpsDevice")]
    write: Vec<Rate>,
    #[serde(rename = "throttleReadIOPSDevice")]
    read_iops: Vec<Rate>,
    #[serde(rename = "throttleWriteIOPSDevice")]
    write_iops: Vec<Rate>,
}

fn weight(value: u16) -> io::Result<u32> {
    if !(10..=1000).contains(&value) {
        return Err(invalid(format!(
            "blockIO weight {value} must be within 10..=1000"
        )));
    }
    Ok(1 + (u32::from(value) - 10) * 9999 / 990)
}

pub(super) fn apply(r: &Resources, policy: &mut CgroupResources) -> io::Result<()> {
    for h in &r.hugepage_limits {
        let size = &h.page_size;
        let Some(number) = ["KB", "MB", "GB"]
            .iter()
            .find_map(|unit| size.strip_suffix(unit))
        else {
            return Err(invalid(format!(
                "hugepage size {size:?} must end in KB, MB or GB"
            )));
        };
        if number.starts_with('0')
            || !number.bytes().all(|b| b.is_ascii_digit())
            || !number.parse::<u32>().is_ok_and(|n| n.is_power_of_two())
        {
            return Err(invalid(format!(
                "hugepage size {size:?} must be a positive power of two without leading zeros"
            )));
        }
        if policy.hugepages.insert(size.clone(), h.limit).is_some() {
            return Err(invalid(format!("duplicate hugepage size {size:?}")));
        }
    }
    let Some(io) = &r.block_io else { return Ok(()) };
    if let Some(n) = io.weight {
        policy.io_weight.push(format!("default {}", weight(n)?));
    }
    let mut weighted = BTreeSet::new();
    for dev in &io.devices {
        if !weighted.insert((dev.major, dev.minor)) {
            return Err(invalid(format!(
                "duplicate blockIO weight device {}:{}",
                dev.major, dev.minor
            )));
        }
        policy.io_weight.push(format!(
            "{}:{} {}",
            dev.major,
            dev.minor,
            weight(dev.weight)?
        ));
    }
    let mut limits = BTreeMap::new();
    for (name, rates) in [
        ("rbps", &io.read),
        ("wbps", &io.write),
        ("riops", &io.read_iops),
        ("wiops", &io.write_iops),
    ] {
        for rate in rates {
            let entry = limits
                .entry((rate.major, rate.minor))
                .or_insert_with(BTreeMap::new);
            if entry.insert(name, rate.rate).is_some() {
                return Err(invalid(format!(
                    "duplicate blockIO {name} throttle for device {}:{}",
                    rate.major, rate.minor
                )));
            }
        }
    }
    for ((major, minor), values) in limits {
        let mut line = format!("{major}:{minor}");
        for (name, rate) in values {
            let value = if rate == 0 {
                "max".into()
            } else {
                rate.to_string()
            };
            line.push_str(&format!(" {name}={value}"));
        }
        policy.io_max.push(line);
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn storage_limits_reject_duplicates_and_invalid_identifiers() {
        for json in [
            r#"{"blockIO":{"weight":9}}"#,
            r#"{"hugepageLimits":[{"pageSize":"2MB","limit":0},{"pageSize":"2MB","limit":1}]}"#,
            r#"{"hugepageLimits":[{"pageSize":"02MB","limit":1}]}"#,
            r#"{"hugepageLimits":[{"pageSize":"invalid","limit":1}]}"#,
            r#"{"blockIO":{"weightDevice":[{"major":1,"minor":1,"weight":100},{"major":1,"minor":1,"weight":200}]}}"#,
            r#"{"blockIO":{"throttleWriteIOPSDevice":[{"major":1,"minor":1,"rate":1},{"major":1,"minor":1,"rate":2}]}}"#,
        ] {
            let r: Resources = serde_json::from_str(json).unwrap();
            assert!(apply(&r, &mut CgroupResources::default()).is_err());
        }
    }
}
