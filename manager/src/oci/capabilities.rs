//! Linux capability sets as named by the OCI runtime configuration.
use super::invalid;
use serde::Deserialize;
use std::io;

#[derive(Default, Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct Capabilities {
    pub(super) bounding: Option<Vec<String>>,
    pub(super) permitted: Option<Vec<String>>,
    pub(super) effective: Option<Vec<String>>,
    pub(super) inheritable: Option<Vec<String>>,
    pub(super) ambient: Option<Vec<String>>,
}

// Linux uapi capability bit order (CAP_CHOWN=0 through CAP_CHECKPOINT_RESTORE=40).
pub(super) const CAPABILITY_NAMES: &[&str] = &[
    "CAP_CHOWN",
    "CAP_DAC_OVERRIDE",
    "CAP_DAC_READ_SEARCH",
    "CAP_FOWNER",
    "CAP_FSETID",
    "CAP_KILL",
    "CAP_SETGID",
    "CAP_SETUID",
    "CAP_SETPCAP",
    "CAP_LINUX_IMMUTABLE",
    "CAP_NET_BIND_SERVICE",
    "CAP_NET_BROADCAST",
    "CAP_NET_ADMIN",
    "CAP_NET_RAW",
    "CAP_IPC_LOCK",
    "CAP_IPC_OWNER",
    "CAP_SYS_MODULE",
    "CAP_SYS_RAWIO",
    "CAP_SYS_CHROOT",
    "CAP_SYS_PTRACE",
    "CAP_SYS_PACCT",
    "CAP_SYS_ADMIN",
    "CAP_SYS_BOOT",
    "CAP_SYS_NICE",
    "CAP_SYS_RESOURCE",
    "CAP_SYS_TIME",
    "CAP_SYS_TTY_CONFIG",
    "CAP_MKNOD",
    "CAP_LEASE",
    "CAP_AUDIT_WRITE",
    "CAP_AUDIT_CONTROL",
    "CAP_SETFCAP",
    "CAP_MAC_OVERRIDE",
    "CAP_MAC_ADMIN",
    "CAP_SYSLOG",
    "CAP_WAKE_ALARM",
    "CAP_BLOCK_SUSPEND",
    "CAP_AUDIT_READ",
    "CAP_PERFMON",
    "CAP_BPF",
    "CAP_CHECKPOINT_RESTORE",
];
const CAP_BOUNDING: usize = 0;
const CAP_PERMITTED: usize = 1;
const CAP_EFFECTIVE: usize = 2;
const CAP_INHERITABLE: usize = 3;
const CAP_AMBIENT: usize = 4;
const CAP_SET_COUNT: usize = 5;

pub(super) fn normalize_capabilities(
    policy: Option<&Capabilities>,
) -> io::Result<(u32, [u64; CAP_SET_COUNT])> {
    let Some(policy) = policy else {
        return Ok((0, [0; CAP_SET_COUNT]));
    };
    let mut present = 0;
    let mut masks = [0; CAP_SET_COUNT];
    for (set, names) in [
        (CAP_BOUNDING, &policy.bounding),
        (CAP_PERMITTED, &policy.permitted),
        (CAP_EFFECTIVE, &policy.effective),
        (CAP_INHERITABLE, &policy.inheritable),
        (CAP_AMBIENT, &policy.ambient),
    ] {
        if let Some(names) = names {
            present |= 1 << set;
            for name in names {
                let bit = CAPABILITY_NAMES
                    .iter()
                    .position(|known| known == name)
                    .ok_or_else(|| {
                        invalid(format!(
                            "unknown capability {name}; refusing an unapplied policy"
                        ))
                    })?;
                masks[set] |= 1u64 << bit;
            }
        }
    }
    // Docker serializes --cap-drop ALL as an empty capabilities object.
    // Only an omitted object leaves the whole policy unspecified.
    if present == 0 {
        return Ok(((1 << CAP_SET_COUNT) - 1, masks));
    }
    if present & (1 << CAP_PERMITTED | 1 << CAP_EFFECTIVE)
        == (1 << CAP_PERMITTED | 1 << CAP_EFFECTIVE)
        && masks[CAP_EFFECTIVE] & !masks[CAP_PERMITTED] != 0
    {
        return Err(invalid(
            "effective capabilities must be a subset of permitted",
        ));
    }
    for required in [CAP_PERMITTED, CAP_INHERITABLE] {
        if present & (1 << CAP_AMBIENT | 1 << required) == (1 << CAP_AMBIENT | 1 << required)
            && masks[CAP_AMBIENT] & !masks[required] != 0
        {
            return Err(invalid(
                "ambient capabilities must be permitted and inheritable",
            ));
        }
    }
    Ok((present, masks))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn capability_fields_preserve_absent_versus_empty_and_validate_subsets() {
        assert_eq!(
            normalize_capabilities(None).unwrap(),
            (0, [0; CAP_SET_COUNT])
        );
        let drop_all: Capabilities = serde_json::from_str("{}").unwrap();
        assert_eq!(
            normalize_capabilities(Some(&drop_all)).unwrap(),
            (31, [0; CAP_SET_COUNT])
        );
        let empty: Capabilities =
            serde_json::from_str(r#"{"bounding":[],"effective":[]}"#).unwrap();
        assert_eq!(
            normalize_capabilities(Some(&empty)).unwrap().0,
            (1 << CAP_BOUNDING) | (1 << CAP_EFFECTIVE)
        );
        let cap: Capabilities = serde_json::from_str(r#"{"bounding":["CAP_SYS_NICE"],"permitted":["CAP_SYS_NICE"],"effective":["CAP_SYS_NICE"],"inheritable":["CAP_SYS_NICE"],"ambient":["CAP_SYS_NICE"]}"#).unwrap();
        assert_eq!(
            normalize_capabilities(Some(&cap)).unwrap(),
            (31, [1 << 23; CAP_SET_COUNT])
        );
        let high: Capabilities =
            serde_json::from_str(r#"{"bounding":["CAP_CHECKPOINT_RESTORE"]}"#).unwrap();
        assert_eq!(
            normalize_capabilities(Some(&high)).unwrap().1[CAP_BOUNDING],
            1 << 40
        );
        for json in [
            r#"{"effective":["CAP_KILL"],"permitted":[]}"#,
            r#"{"ambient":["CAP_CHOWN"],"inheritable":[]}"#,
            r#"{"permitted":["CAP_UNKNOWN"]}"#,
        ] {
            assert!(normalize_capabilities(Some(&serde_json::from_str(json).unwrap())).is_err());
        }
    }
}
