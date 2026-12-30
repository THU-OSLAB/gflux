//! Bounded workload launch contract shared by the manager and guest init.
//! The manager validates external OCI input; init only decodes and validates this contract.
mod types;

pub use types::*;

#[cfg(feature = "serde")]
impl Launch {
    /// Validate policy invariants and serialize the launch contract as bounded JSON.
    pub fn encode(&self) -> Result<alloc::vec::Vec<u8>, Error> {
        self.validate()?;
        let bytes = serde_json::to_vec(self)
            .map_err(|error| Error::Format(alloc::string::ToString::to_string(&error)))?;
        if bytes.len() > MAX_BYTES {
            return Err(Error::TooLarge {
                bytes: bytes.len(),
                max: MAX_BYTES,
            });
        }
        Ok(bytes)
    }

    /// Deserialize a bounded JSON launch contract and validate all policy invariants.
    pub fn decode(bytes: &[u8]) -> Result<Self, Error> {
        if bytes.len() > MAX_BYTES {
            return Err(Error::TooLarge {
                bytes: bytes.len(),
                max: MAX_BYTES,
            });
        }
        let launch: Self = serde_json::from_slice(bytes)
            .map_err(|error| Error::Format(alloc::string::ToString::to_string(&error)))?;
        launch.validate()?;
        Ok(launch)
    }
}

#[cfg(all(test, feature = "serde"))]
mod tests {
    use super::*;
    use alloc::{format, string::String, vec};

    fn example() -> Launch {
        Launch {
            cwd: "/".into(),
            argv: vec!["/bin/echo".into(), "hello".into()],
            env: vec!["LANG=C".into()],
            umask: 0o022,
            scheduler: Some(Scheduler {
                policy: 3,
                nice: -3,
                flags: 1,
                ..Default::default()
            }),
            io_priority: Some(16388),
            apparmor_profile: Some("example".into()),
            namespaces: NEWUSER,
            uid_map: "0 100000 1\n".into(),
            gid_map: "0 100000 1\n".into(),
            mounts: vec![Mount {
                target: "/mapped".into(),
                idmap: Some(IdMap {
                    uid: "0 100000 1\n".into(),
                    gid: "0 100000 1\n".into(),
                    recursive: true,
                }),
                ..Mount::default()
            }],
            devices: vec![
                DeviceRule {
                    allow: false,
                    kind: DEVICE_ALL,
                    major: None,
                    minor: None,
                    access: DEVICE_ACCESS_MASK,
                },
                DeviceRule {
                    allow: true,
                    kind: DEVICE_CHAR,
                    major: Some(1),
                    minor: Some(3),
                    access: DEVICE_READ | DEVICE_WRITE | DEVICE_MKNOD,
                },
            ],
            device_nodes: vec![DeviceNode {
                path: "/dev/net/tun".into(),
                mode: 0o020_666,
                major: 10,
                minor: 200,
                uid: 0,
                gid: 0,
            }],
            seccomp: vec![0x7fff_0000_0000_0006],
            limits: vec![ResourceLimit {
                resource: 7,
                soft: 1024,
                hard: 4096,
            }],
            capabilities: Capabilities {
                present: Capabilities::ALL,
                masks: [0x1f; CAP_SETS],
            },
            masked_paths: vec!["/proc/kcore".into()],
            readonly_paths: vec!["/proc/sys".into()],
            root_propagation: 0x4000 | (1 << 19),
            ..Launch::default()
        }
    }

    #[test]
    fn json_roundtrip_truncations_and_trailing_bytes() {
        let plan = example();
        let bytes = plan.encode().unwrap();
        assert_eq!(Launch::decode(&bytes), Ok(plan));

        for end in 0..bytes.len() {
            assert!(
                matches!(Launch::decode(&bytes[..end]), Err(Error::Format(_))),
                "prefix of length {end} must fail"
            );
        }
        let mut trailing = bytes;
        trailing.extend_from_slice(b" 0");
        assert!(matches!(Launch::decode(&trailing), Err(Error::Format(_))));
    }

    #[test]
    fn overlay_roundtrips_with_and_without_an_oom_adjustment() {
        let mut launch = example();
        launch.flags = ROOT_OVERLAY;
        for score in [None, Some(-1000), Some(100), Some(1000)] {
            launch.oom_score_adj = score;
            assert_eq!(Launch::decode(&launch.encode().unwrap()).unwrap(), launch);
        }
        launch.oom_score_adj = Some(1001);
        assert!(matches!(launch.encode(), Err(Error::Invalid(_))));
    }

    #[test]
    fn rejects_unknown_fields_at_trust_boundary() {
        let unknown_top = br#"{"cwd":"/","argv":["/bin/true"],"bogus":1}"#;
        assert!(matches!(Launch::decode(unknown_top), Err(Error::Format(_))));

        let unknown_nested =
            br#"{"cwd":"/","argv":["/bin/true"],"scheduler":{"policy":0,"extra":true}}"#;
        assert!(matches!(
            Launch::decode(unknown_nested),
            Err(Error::Format(_))
        ));
    }

    #[test]
    fn terminal_dimensions_must_fit_linux_winsize() {
        let mut launch = example();
        assert_eq!(launch.console_size(), None);
        launch.flags = TERMINAL;
        assert_eq!(launch.console_size(), Some((0, 0)));
        launch.width = 65535;
        launch.height = 0;
        let bytes = launch.encode().unwrap();
        assert_eq!(Launch::decode(&bytes).unwrap(), launch);

        for bad in [
            r#"{"cwd":"/","argv":["/bin/true"],"flags":2,"width":65536}"#,
            r#"{"cwd":"/","argv":["/bin/true"],"flags":2,"height":65536}"#,
            r#"{"cwd":"/","argv":["/bin/true"],"flags":2,"width":-1}"#,
        ] {
            assert!(
                matches!(Launch::decode(bad.as_bytes()), Err(Error::Format(_))),
                "{bad} must fail u16 deserialization"
            );
        }
    }

    #[test]
    fn user_maps_require_a_private_namespace_and_both_maps() {
        let mut launch = example();
        launch.namespaces = 0;
        assert!(matches!(launch.encode(), Err(Error::Invalid(_))));

        launch.namespaces = NEWUSER;
        launch.gid_map.clear();
        assert!(matches!(launch.encode(), Err(Error::Invalid(_))));

        launch.uid_map.clear();
        assert!(matches!(launch.encode(), Err(Error::Invalid(_))));

        launch.namespaces = 0;
        assert_eq!(Launch::decode(&launch.encode().unwrap()).unwrap(), launch);

        launch.mounts[0].idmap.as_mut().unwrap().uid.clear();
        assert!(matches!(launch.encode(), Err(Error::Invalid(_))));
    }

    #[test]
    fn rejects_policy_escalation_and_invalid_strings() {
        let mut plan = example();
        plan.cwd = "relative".into();
        assert!(matches!(plan.validate(), Err(Error::Invalid(_))));

        plan.cwd = "/work/../outside".into();
        assert!(matches!(plan.encode(), Err(Error::Invalid(_))));

        plan.cwd = "/".into();
        plan.device_nodes[0].mode = 0o100_644;
        assert!(matches!(plan.validate(), Err(Error::Invalid(_))));

        plan.device_nodes.clear();
        plan.root_propagation = (1 << 19) | (1 << 20);
        assert!(matches!(plan.encode(), Err(Error::Invalid(_))));

        plan.root_propagation = 0;
        plan.capabilities = Capabilities {
            present: 0b00110,
            masks: [0, 0, 1, 0, 0],
        };
        assert!(matches!(plan.encode(), Err(Error::Invalid(_))));

        plan.capabilities = Capabilities::default();
        plan.devices[0].kind = 3;
        assert!(matches!(plan.encode(), Err(Error::Invalid(_))));

        plan.devices[0].kind = DEVICE_BLOCK;
        plan.devices[0].access = 0;
        assert!(matches!(plan.encode(), Err(Error::Invalid(_))));

        plan.devices.clear();
        plan.argv[0] = "/bin/echo\0evil".into();
        assert!(matches!(plan.encode(), Err(Error::Invalid(_))));

        plan.argv[0] = format!("/{}", "a".repeat(MAX_STRING_BYTES));
        assert!(matches!(plan.encode(), Err(Error::Invalid(_))));

        let oversized = vec![b' '; MAX_BYTES + 1];
        assert_eq!(
            Launch::decode(&oversized),
            Err(Error::TooLarge {
                bytes: MAX_BYTES + 1,
                max: MAX_BYTES,
            })
        );
    }

    #[test]
    fn exec_request_stays_compact_within_agent_data_max() {
        let exec = Launch {
            cwd: "/workspace".into(),
            argv: vec!["/bin/sh".into(), "-c".into(), "echo ok".into()],
            env: vec!["PATH=/usr/bin:/bin".into(), "HOME=/root".into()],
            uid: 1000,
            gid: 1000,
            flags: TERMINAL | NO_NEW_PRIVILEGES,
            width: 80,
            height: 24,
            ..Launch::default()
        };
        let bytes = exec.encode().unwrap();
        assert!(
            bytes.len() < crate::agent::DATA_MAX,
            "exec JSON ({} bytes) must fit within agent::DATA_MAX ({})",
            bytes.len(),
            crate::agent::DATA_MAX
        );
        assert_eq!(Launch::decode(&bytes), Ok(exec));
        let json = String::from_utf8(bytes).unwrap();
        assert!(!json.contains("mounts"));
        assert!(!json.contains("seccomp"));
    }
}
