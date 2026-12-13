//! Options passed by the containerd runc-v2 shim.
use std::fs::{File, OpenOptions};
use std::io::{self, Write};
use std::iter::Peekable;
use std::os::unix::fs::OpenOptionsExt;
use std::path::PathBuf;

/// Parsed command-line options; `parse` consumes them so the caller passes the
/// remaining arguments to one lifecycle command.
pub(super) struct Options {
    pub(super) root: PathBuf,
    log: Option<File>,
    json: bool,
}

impl Options {
    pub(super) fn parse(args: &mut Peekable<impl Iterator<Item = String>>) -> io::Result<Self> {
        let mut root = PathBuf::from("/run/gflux");
        let mut log = None;
        let mut json = false;
        while matches!(
            args.peek().map(String::as_str),
            Some("--root" | "--log" | "--log-format")
        ) {
            let name = args.next().unwrap();
            let value = args
                .next()
                .ok_or_else(|| io::Error::other(format!("{name} requires a value")))?;
            match name.as_str() {
                "--root" => root = value.into(),
                "--log" => {
                    log = Some(
                        OpenOptions::new()
                            .append(true)
                            .create(true)
                            .mode(0o600)
                            .open(value)?,
                    )
                }
                "--log-format" => {
                    json = match value.as_str() {
                        "text" => false,
                        "json" => true,
                        _ => return Err(io::Error::other("unknown --log-format")),
                    }
                }
                _ => unreachable!(),
            }
        }
        Ok(Self { root, log, json })
    }

    pub(super) fn report(&mut self, error: &io::Error) -> io::Result<()> {
        let Some(file) = self.log.as_mut() else {
            return Ok(());
        };
        if self.json {
            let now = std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .map_err(io::Error::other)?;
            let seconds = now.as_secs() as libc::time_t;
            let mut tm = std::mem::MaybeUninit::uninit();
            // SAFETY: `seconds` and `tm` are valid storage, and gmtime_r
            // initializes `tm` when it returns non-null.
            if unsafe { libc::gmtime_r(&seconds, tm.as_mut_ptr()) }.is_null() {
                return Err(io::Error::last_os_error());
            }
            // SAFETY: gmtime_r returned non-null and initialized `tm`.
            let tm = unsafe { tm.assume_init() };
            let time = format!(
                "{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:09}Z",
                tm.tm_year + 1900,
                tm.tm_mon + 1,
                tm.tm_mday,
                tm.tm_hour,
                tm.tm_min,
                tm.tm_sec,
                now.subsec_nanos()
            );
            writeln!(
                file,
                "{}",
                serde_json::json!({"level":"error","time":time,"msg":error.to_string()})
            )
        } else {
            writeln!(file, "{error}")
        }
    }
}
