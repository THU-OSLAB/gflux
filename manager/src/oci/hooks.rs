//! Freeze the runtime and container hook lists from the admitted bundle.
use super::invalid;
use crate::platform::env::trusted_hooks;
use gflux_abi::boot::control;
use gflux_hooks::{ContainerHooks, Hook, Identity, Phase, State};
use serde::{Deserialize, Serialize};
use std::fs::{self, File};
use std::io;
use std::os::unix::fs::PermissionsExt;
use std::path::Path;

/// Full OCI `hooks` section parsed during `create`.
#[derive(Default, Deserialize)]
#[serde(default, deny_unknown_fields, rename_all = "camelCase")]
pub(crate) struct Hooks {
    prestart: Vec<Hook>,
    create_runtime: Vec<Hook>,
    create_container: Vec<Hook>,
    start_container: Vec<Hook>,
    poststart: Vec<Hook>,
    poststop: Vec<Hook>,
    /// True once container hooks have been extracted into `create.json` while a
    /// start gate is still required.
    #[serde(skip)]
    gate_staged: bool,
}

/// Host-side post-lifecycle stage executed via [`PostHooks::notify`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum PostStage {
    /// OCI `poststart` hook invoked once the workload is running.
    Started,
    /// OCI `poststop` hook invoked during container retirement.
    Stopped,
}

impl PostStage {
    fn phase(self) -> Phase {
        match self {
            Self::Started => Phase::Running,
            Self::Stopped => Phase::Stopped,
        }
    }

    fn marker_prefix(self) -> &'static str {
        match self {
            Self::Started => "poststart",
            Self::Stopped => "poststop",
        }
    }
}

/// Only post hooks survive the create command. No guest callback can be
/// deserialized as a runtime callback by a subsequent start or delete.
#[derive(Default, Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct PostHooks {
    poststart: Vec<Hook>,
    poststop: Vec<Hook>,
}

pub(super) fn trusted() -> bool {
    trusted_hooks()
}

impl Hooks {
    pub(super) fn validate(&self) -> io::Result<()> {
        // Runtime hooks have the authority of the manager. A bundle alone
        // cannot authorize execution of external programs.
        let trusted = trusted();
        for list in [
            &self.prestart,
            &self.create_runtime,
            &self.create_container,
            &self.start_container,
            &self.poststart,
            &self.poststop,
        ] {
            if !trusted && !list.is_empty() {
                return Err(invalid(
                    "OCI hooks require GFLUX_TRUSTED_HOOKS=1 in the runtime environment",
                ));
            }
            for hook in list {
                hook.validate()?;
            }
        }
        Ok(())
    }

    /// True when guest init must pause at the `hooks-ready`/`hooks-done` gate.
    pub(crate) fn needs_gate(&self) -> bool {
        self.gate_staged
            || !self.prestart.is_empty()
            || !self.create_runtime.is_empty()
            || !self.create_container.is_empty()
            || !self.start_container.is_empty()
    }

    /// Extract container-namespace hooks for staging in `create.json` when a
    /// hook gate is needed, preserving [`Self::needs_gate`].
    pub(super) fn take_container(&mut self, identity: Identity) -> Option<ContainerHooks> {
        if !self.needs_gate() {
            return None;
        }
        self.gate_staged = true;
        Some(ContainerHooks {
            create_container: std::mem::take(&mut self.create_container),
            start_container: std::mem::take(&mut self.start_container),
            identity,
        })
    }

    pub(crate) fn create(&self, state: &State<'_>) -> io::Result<()> {
        for hook in self.prestart.iter().chain(&self.create_runtime) {
            hook.run(state)?;
        }
        Ok(())
    }

    pub(crate) fn take_post(&mut self) -> PostHooks {
        PostHooks {
            poststart: std::mem::take(&mut self.poststart),
            poststop: std::mem::take(&mut self.poststop),
        }
    }
}

/// Stage container-namespace hooks and copy `createContainer` executables into
/// the guest control directory.
pub(super) fn stage_container(control: &Path, mut guest: ContainerHooks) -> io::Result<()> {
    // Resolve createContainer executables on the runtime side. The
    // pre-pivot guest filesystem has no image loader, so use static hooks.
    for (index, hook) in guest.create_container.iter_mut().enumerate() {
        let file = format!("create-hook-{index}");
        let path = control.join(&file);
        if hook.args.is_empty() {
            hook.args.push(hook.path.clone());
        }
        let mut source = File::open(&hook.path)?;
        if !source.metadata()?.is_file() {
            return Err(invalid(format!(
                "createContainer hook {:?} must be a regular file",
                hook.path
            )));
        }
        let mut output = File::create_new(&path)?;
        io::copy(&mut source, &mut output)?;
        output.set_permissions(fs::Permissions::from_mode(0o500))?;
        hook.path = format!("{}/{file}", control::CONTROL_MOUNT);
    }
    serde_json::to_writer(File::create_new(control.join(control::HOOKS_FILE))?, &guest)?;
    Ok(())
}

impl PostHooks {
    /// Acknowledge each completed attempt, including OCI warning-only errors.
    /// An interrupted hook may run again, so its effects must be idempotent.
    pub(crate) fn notify(
        &self,
        stage: PostStage,
        identity: &Identity,
        pid: i32,
        dir: &Path,
        recovering: bool,
    ) -> io::Result<()> {
        let hooks = match stage {
            PostStage::Started => &self.poststart,
            PostStage::Stopped => &self.poststop,
        };
        let state = identity.state(stage.phase(), pid);
        let prefix = stage.marker_prefix();
        for (index, hook) in hooks.iter().enumerate() {
            let done = dir.join(format!("{prefix}-{index}"));
            if done.try_exists()? {
                continue;
            }
            if recovering && !trusted() {
                return Err(invalid(
                    "recovering pending hooks requires GFLUX_TRUSTED_HOOKS=1",
                ));
            }
            if let Err(e) = hook.run(&state) {
                eprintln!("gflux-runtime: warning: {e}");
            }
            File::create_new(done)?.sync_all()?;
            File::open(dir)?.sync_all()?;
        }
        Ok(())
    }
}
