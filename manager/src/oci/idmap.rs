//! OCI UID and GID ranges, rendered in the kernel's namespace map format.
use super::invalid;
use serde::Deserialize;
use std::io;

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct Range {
    #[serde(rename = "containerID")]
    inside: u32,
    #[serde(rename = "hostID")]
    outside: u32,
    size: u32,
}

fn render(kind: &str, ranges: &[Range]) -> io::Result<String> {
    let mut result = String::new();
    for (i, r) in ranges.iter().enumerate() {
        if r.size == 0
            || r.inside.checked_add(r.size).is_none()
            || r.outside.checked_add(r.size).is_none()
        {
            return Err(invalid(format!(
                "invalid {kind} mapping range containerID={} hostID={} size={}",
                r.inside, r.outside, r.size
            )));
        }
        if ranges[..i].iter().any(|s| {
            (s.inside < r.inside + r.size && r.inside < s.inside + s.size)
                || (s.outside < r.outside + r.size && r.outside < s.outside + s.size)
        }) {
            return Err(invalid(format!(
                "overlapping {kind} mapping range containerID={} hostID={} size={}",
                r.inside, r.outside, r.size
            )));
        }
        result.push_str(&format!("{} {} {}\n", r.inside, r.outside, r.size));
        if result.len() >= 4096 {
            return Err(invalid(format!("{kind} mapping exceeds 4095 bytes")));
        }
    }
    Ok(result)
}

/// Validate and format paired UID/GID mappings into kernel `uid_map`/`gid_map` lines.
pub(super) fn maps(uid: &[Range], gid: &[Range]) -> io::Result<Option<(String, String)>> {
    match (uid.is_empty(), gid.is_empty()) {
        (true, true) => Ok(None),
        (false, false) => Ok(Some((render("UID", uid)?, render("GID", gid)?))),
        _ => Err(invalid("UID and GID mappings must be provided together")),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn ranges_are_paired_and_disjoint_in_both_namespaces() {
        let range = |inside, outside| Range {
            inside,
            outside,
            size: 10,
        };
        assert!(maps(&[range(0, 100)], &[]).is_err());
        assert!(render("UID", &[range(0, 100), range(9, 200)]).is_err());
        assert!(render("UID", &[range(0, 100), range(20, 109)]).is_err());
        assert!(render("UID", &[range(u32::MAX, 0)]).is_err());
        assert_eq!(
            render("UID", &[range(0, 100), range(10, 200)]).unwrap(),
            "0 100 10\n10 200 10\n"
        );
    }
}
