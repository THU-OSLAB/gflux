//! Host boot inputs, distinct from the workload's OCI-derived launch data.
use alloc::{string::String, vec::Vec};

#[derive(Clone, Debug, serde::Serialize, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct HostMount {
    pub source: String,
    pub target: String,
    #[serde(default)]
    pub readonly: bool,
}

#[derive(Clone, Debug, serde::Serialize, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct LinuxBoot {
    pub version: u32,
    pub kernel: String,
    pub interpreter: String,
    pub program: String,
    pub arguments: Vec<String>,
    pub environment: Vec<String>,
    pub cpus: Vec<u32>,
    /// Legacy boot field. Clock events are delivered to the owning host thread.
    pub timer_cpu: Option<u32>,
    pub memory_bytes: u64,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub oom_score_adj: Option<i32>,
    #[serde(default)]
    pub dma_bytes: u64,
    #[serde(default)]
    pub counter_hz: u64,
    #[serde(default)]
    pub command_line: String,
    #[serde(default)]
    pub diagnostics: Option<String>,
    #[serde(default)]
    pub mounts: Vec<HostMount>,
}
