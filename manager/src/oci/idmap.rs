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

fn render(ranges: &[Range]) -> io::Result<String> {
    let mut result = String::new();
    for (i, r) in ranges.iter().enumerate() {
        if r.size == 0
            || r.inside.checked_add(r.size).is_none()
            || r.outside.checked_add(r.size).is_none()
        {
            return Err(invalid("invalid ID mapping range"));
        }
        if ranges[..i].iter().any(|s| {
            (s.inside < r.inside + r.size && r.inside < s.inside + s.size)
                || (s.outside < r.outside + r.size && r.outside < s.outside + s.size)
        }) {
            return Err(invalid("overlapping ID mappings"));
        }
        result.push_str(&format!("{} {} {}\n", r.inside, r.outside, r.size));
        if result.len() >= 4096 {
            return Err(invalid("ID map exceeds one page"));
        }
    }
    Ok(result)
}

pub(super) fn maps(uid: &[Range], gid: &[Range]) -> io::Result<Option<(String, String)>> {
    match (uid.is_empty(), gid.is_empty()) {
        (true, true) => Ok(None),
        (false, false) => Ok(Some((render(uid)?, render(gid)?))),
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
        assert!(render(&[range(0, 100), range(9, 200)]).is_err());
        assert!(render(&[range(0, 100), range(20, 109)]).is_err());
        assert!(render(&[range(u32::MAX, 0)]).is_err());
        assert_eq!(
            render(&[range(0, 100), range(10, 200)]).unwrap(),
            "0 100 10\n10 200 10\n"
        );
    }
}
