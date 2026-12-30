//! Centralized runtime environment variable names and typed readers.
use std::env;
use std::ffi::OsString;
use std::io;

/// Path to a compiled guest AppArmor policy file.
pub(crate) const APPARMOR_POLICY: &str = "GFLUX_APPARMOR_POLICY";
/// Path to a compiled guest SELinux policy file.
pub(crate) const SELINUX_POLICY: &str = "GFLUX_SELINUX_POLICY";
/// Must be set to `"1"` to authorize OCI hook execution.
pub(crate) const TRUSTED_HOOKS: &str = "GFLUX_TRUSTED_HOOKS";
/// Containerd gRPC socket address passed by `containerd-shim-runc-v2`.
pub(crate) const GRPC_ADDRESS: &str = "GRPC_ADDRESS";
/// Containerd namespace passed by `containerd-shim-runc-v2`.
pub(crate) const NAMESPACE: &str = "NAMESPACE";

/// True when the runtime environment explicitly authorizes OCI hooks.
pub(crate) fn trusted_hooks() -> bool {
    env::var_os(TRUSTED_HOOKS).is_some_and(|v| v == "1")
}

/// Resolve the optional compiled guest LSM policy module and path.
/// Rejects simultaneous AppArmor and SELinux configuration.
pub(crate) fn guest_lsm_policy() -> io::Result<Option<(&'static str, OsString)>> {
    match (env::var_os(APPARMOR_POLICY), env::var_os(SELINUX_POLICY)) {
        (Some(path), None) => Ok(Some(("apparmor", path))),
        (None, Some(path)) => Ok(Some(("selinux", path))),
        (None, None) => Ok(None),
        (Some(_), Some(_)) => Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            format!("select only one of {APPARMOR_POLICY} and {SELINUX_POLICY}"),
        )),
    }
}

/// Return `(GRPC_ADDRESS, NAMESPACE)` when both containerd shim variables are set.
pub(crate) fn containerd_endpoint() -> Option<(OsString, OsString)> {
    Some((env::var_os(GRPC_ADDRESS)?, env::var_os(NAMESPACE)?))
}

/// Return UTF-8 `(GRPC_ADDRESS, NAMESPACE)` when both containerd shim variables are set.
pub(crate) fn containerd_endpoint_utf8() -> Option<(String, String)> {
    Some((env::var(GRPC_ADDRESS).ok()?, env::var(NAMESPACE).ok()?))
}
