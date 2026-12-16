//! Freeze the runtime and container hook lists from the admitted bundle.
use super::invalid;
use gflux_hooks::{ContainerHooks, Hook, Identity, State};
use serde::{Deserialize, Serialize};
use std::fs::{self, File};
use std::io;
use std::os::unix::fs::PermissionsExt;
use std::path::Path;

#[derive(Default, Deserialize)]
#[serde(default, deny_unknown_fields, rename_all = "camelCase")]
pub(crate) struct Hooks {
    prestart: Vec<Hook>,
    create_runtime: Vec<Hook>,
    create_container: Vec<Hook>,
    start_container: Vec<Hook>,
    poststart: Vec<Hook>,
    poststop: Vec<Hook>,
}

/// Only post hooks survive the create command. No guest callback can be
/// deserialized as a runtime callback by a subsequent start or delete.
#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct PostHooks {
    poststart: Vec<Hook>,
    poststop: Vec<Hook>,
}

pub(super) fn trusted() -> bool {
    std::env::var_os("GFLUX_TRUSTED_HOOKS").is_some_and(|v| v == "1")
}

impl Hooks {
    pub(super) fn validate(&self) -> io::Result<()> {
        // Runtime hooks have the authority of the manager. A bundle alone
        // cannot opt the operator into running external programs.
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
                    "OCI hooks require GFLUX_TRUSTED_HOOKS=1 from the runtime operator",
                ));
            }
            for hook in list {
                hook.validate()?;
            }
        }
        Ok(())
    }

    pub(crate) fn needs_gate(&self) -> bool {
        !self.prestart.is_empty()
            || !self.create_runtime.is_empty()
            || !self.create_container.is_empty()
            || !self.start_container.is_empty()
    }

    pub(super) fn stage(self, control: &Path, identity: Identity) -> io::Result<()> {
        let mut guest = ContainerHooks {
            create_container: self.create_container,
            start_container: self.start_container,
            identity,
        };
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
                return Err(invalid("createContainer hook must be a file"));
            }
            let mut output = File::create_new(&path)?;
            io::copy(&mut source, &mut output)?;
            output.set_permissions(fs::Permissions::from_mode(0o500))?;
            hook.path = format!("/gflux-control/{file}");
        }
        serde_json::to_writer(
            File::create_new(control.join("container-hooks.json"))?,
            &guest,
        )?;
        Ok(())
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

fn notify(hook: &Hook, state: &State<'_>) {
    if let Err(e) = hook.run(state) {
        eprintln!("gflux-runtime: warning: {e}");
    }
}

impl PostHooks {
    pub(crate) fn poststart(&self, state: &State<'_>) {
        for hook in &self.poststart {
            notify(hook, state);
        }
    }

    pub(crate) fn poststop(&self, state: &State<'_>, pending: &Path) -> io::Result<()> {
        for (index, hook) in self.poststop.iter().enumerate() {
            let done = pending.join(format!("poststop-{index}"));
            if !done.try_exists()? {
                notify(hook, state);
                // OCI treats a hook error as a warning. Only an interrupted
                // attempt lacks acknowledgement and may run again on retry.
                File::create_new(done)?;
            }
        }
        Ok(())
    }
}
