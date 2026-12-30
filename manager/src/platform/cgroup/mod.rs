//! Container cgroup state owned by the manager's OCI runtime.
mod placement;

pub(crate) use placement::{Placement, cleanup, discard_previous, lock_state_root};
