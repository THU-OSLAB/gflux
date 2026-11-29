//! Compile OCI syscall policies with libseccomp. Only the guest child loads the filter.
mod libseccomp;
mod policy;

pub(crate) use policy::Policy;
