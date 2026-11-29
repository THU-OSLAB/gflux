//! Container cgroup state owned by the manager's Linux runtime.
mod placement;

pub use placement::{Placement, cleanup, lock_state_root};
