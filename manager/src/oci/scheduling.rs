//! Translate OCI process scheduling and I/O priorities to Linux values.
use super::invalid;
use gflux_abi::launch::Scheduler;
use serde::Deserialize;
use std::io;

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct Schedule {
    policy: String,
    #[serde(default)]
    nice: i32,
    #[serde(default)]
    priority: u32,
    #[serde(default)]
    flags: Vec<String>,
    #[serde(default)]
    runtime: u64,
    #[serde(default)]
    deadline: u64,
    #[serde(default)]
    period: u64,
}

impl Schedule {
    pub(super) fn normalize(&self) -> io::Result<Scheduler> {
        let policy = match self.policy.as_str() {
            "SCHED_OTHER" => libc::SCHED_OTHER,
            "SCHED_FIFO" => libc::SCHED_FIFO,
            "SCHED_RR" => libc::SCHED_RR,
            "SCHED_BATCH" => libc::SCHED_BATCH,
            "SCHED_IDLE" => libc::SCHED_IDLE,
            "SCHED_DEADLINE" => libc::SCHED_DEADLINE,
            _ => return Err(invalid("unsupported Linux scheduler policy")),
        };
        let mut flags = 0;
        for flag in &self.flags {
            flags |= match flag.as_str() {
                "SCHED_FLAG_RESET_ON_FORK" => 1,
                "SCHED_FLAG_RECLAIM" => 2,
                "SCHED_FLAG_DL_OVERRUN" => 4,
                "SCHED_FLAG_KEEP_POLICY" => 8,
                "SCHED_FLAG_KEEP_PARAMS" => 16,
                "SCHED_FLAG_UTIL_CLAMP_MIN" => 32,
                "SCHED_FLAG_UTIL_CLAMP_MAX" => 64,
                _ => return Err(invalid("unknown process scheduler flag")),
            };
        }
        if !(-20..=19).contains(&self.nice)
            || self.priority > 99
            || (matches!(policy, libc::SCHED_FIFO | libc::SCHED_RR) != (self.priority != 0))
            || (policy == libc::SCHED_DEADLINE
                && (self.runtime == 0
                    || self.runtime > self.deadline
                    || (self.period != 0 && self.deadline > self.period)))
        {
            return Err(invalid("invalid scheduler parameters"));
        }
        Ok(Scheduler {
            policy: policy as u32,
            nice: self.nice,
            priority: self.priority,
            flags,
            runtime: self.runtime,
            deadline: self.deadline,
            period: self.period,
        })
    }
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct IoPriority {
    class: String,
    priority: u32,
}

impl IoPriority {
    pub(super) fn normalize(&self) -> io::Result<u32> {
        let class = match self.class.as_str() {
            "IOPRIO_CLASS_RT" => 1,
            "IOPRIO_CLASS_BE" => 2,
            "IOPRIO_CLASS_IDLE" => 3,
            _ => return Err(invalid("unknown I/O priority class")),
        };
        if self.priority > 7 {
            return Err(invalid("invalid I/O priority"));
        }
        Ok((class << 13) | self.priority)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn admission_checks_linux_priority_ranges() {
        let parse = |s| serde_json::from_str::<Schedule>(s).unwrap().normalize();
        assert!(parse(r#"{"policy":"SCHED_RR","priority":1}"#).is_ok());
        for json in [
            r#"{"policy":"SCHED_OTHER","nice":20}"#,
            r#"{"policy":"SCHED_FIFO","priority":0}"#,
            r#"{"policy":"SCHED_DEADLINE","runtime":3,"deadline":2}"#,
            r#"{"policy":"SCHED_BATCH","flags":["unknown"]}"#,
        ] {
            assert!(parse(json).is_err(), "{json}");
        }
        let io: IoPriority =
            serde_json::from_str(r#"{"class":"IOPRIO_CLASS_BE","priority":8}"#).unwrap();
        assert!(io.normalize().is_err());
    }
}
