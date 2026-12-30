//! Linux capability sets as named by the OCI runtime configuration.
use super::invalid;
use gflux_abi::launch::{CAP_COUNT, Capabilities as Sets};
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
pub(super) const CAPABILITY_NAMES: [&str; CAP_COUNT] = [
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

pub(super) fn normalize_capabilities(policy: Option<&Capabilities>) -> io::Result<Sets> {
    let mut sets = Sets::default();
    let Some(policy) = policy else {
        return Ok(sets);
    };
    for (set, names) in [
        (Sets::BOUNDING, &policy.bounding),
        (Sets::PERMITTED, &policy.permitted),
        (Sets::EFFECTIVE, &policy.effective),
        (Sets::INHERITABLE, &policy.inheritable),
        (Sets::AMBIENT, &policy.ambient),
    ] {
        let Some(names) = names else { continue };
        sets.present |= 1 << set;
        for name in names {
            let bit = CAPABILITY_NAMES
                .iter()
                .position(|known| known == name)
                .ok_or_else(|| invalid(format!("unknown capability {name}")))?;
            sets.masks[set] |= 1u64 << bit;
        }
    }
    // Docker serializes --cap-drop ALL as {}. Only omission leaves the policy unset.
    if sets.present == 0 {
        sets.present = Sets::ALL;
    }
    sets.validate().map_err(|_| {
        invalid("effective and ambient capabilities must be permitted. Ambient capabilities must also be inheritable")
    })?;
    Ok(sets)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn parse(json: &str) -> io::Result<Sets> {
        normalize_capabilities(serde_json::from_str::<Option<Capabilities>>(json)?.as_ref())
    }

    #[test]
    fn missing_empty_and_partial_capabilities_are_distinct() {
        assert_eq!(normalize_capabilities(None).unwrap(), Sets::default());
        assert_eq!(
            parse("{}").unwrap(),
            Sets {
                present: 0b11111,
                masks: [0; 5]
            }
        );
        let partial = parse(r#"{"bounding":[],"effective":[]}"#).unwrap();
        assert_eq!(partial.present, 0b00101);
        assert_eq!(partial.mask(Sets::BOUNDING), Some(0));
        assert_eq!(partial.mask(Sets::PERMITTED), None);
    }

    #[test]
    fn capability_masks_follow_wire_order_and_enforce_subsets() {
        let sets = parse(
            r#"{
            "bounding":["CAP_CHECKPOINT_RESTORE"],
            "permitted":["CAP_SYS_NICE","CAP_KILL"],
            "effective":["CAP_SYS_NICE"],
            "inheritable":["CAP_CHOWN","CAP_KILL"],
            "ambient":["CAP_KILL"]
        }"#,
        )
        .unwrap();
        assert_eq!(sets.present, 0b11111);
        let (chown, kill, nice, restore) = (1, 1 << 5, 1 << 23, 1 << 40);
        assert_eq!(sets.masks, [restore, nice | kill, nice, chown | kill, kill]);
        for json in [
            r#"{"effective":["CAP_KILL"],"permitted":[]}"#,
            r#"{"ambient":["CAP_CHOWN"],"inheritable":[]}"#,
            r#"{"ambient":["CAP_CHOWN"],"permitted":[]}"#,
            r#"{"permitted":["CAP_UNKNOWN"]}"#,
        ] {
            assert!(parse(json).is_err(), "{json}");
        }
    }
}
