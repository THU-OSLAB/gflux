//! Install the OCI device access policy on a private guest cgroup v2 ancestor.
mod filter;
mod policy;

pub use policy::DeviceGroup;
