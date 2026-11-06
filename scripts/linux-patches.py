#!/usr/bin/env python3
"""Ordered Linux text patches, guarded transactions and build provenance."""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shlex
import shutil
import signal
import stat
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
from kernel_layout import Layout
STOP = 0


class PatchError(RuntimeError):
    pass


def interrupted(signum, _frame):
    # Do not raise between replacing a file and recording transaction state.
    global STOP
    STOP = signum


def checkpoint():
    if STOP:
        raise PatchError(f"interrupted by signal {STOP}")


def digest(data):
    return hashlib.sha256(data).hexdigest()


def file_digest(file):
    with file.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def relative(name):
    parts = PurePosixPath(name).parts
    if (not re.fullmatch(r"[A-Za-z0-9_./+-]+", name) or name.startswith("/") or
            not parts or any(part in (".", "..", ".git") for part in name.split("/"))):
        raise PatchError(f"unsafe patch path: {name!r}")
    return name


def target(source, name):
    result = source
    for part in PurePosixPath(relative(name)).parts:
        result = result / part
        if result.is_symlink():
            raise PatchError(f"symlink in patch target: {result}")
    return result


def read_file(file):
    with file.open("rb") as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
            raise PatchError(f"patch targets must be regular, non-hardlinked files: {file}")
        return (stream.read(), stat.S_IMODE(info.st_mode), info.st_uid, info.st_gid)


def atomic_write(file, data, mode=0o600, owner=None):
    fd, temporary = tempfile.mkstemp(prefix=".gflux-patch-", dir=file.parent)
    try:
        with os.fdopen(fd, "wb") as stream:
            stream.write(data)
            stream.flush()
            if owner is not None:
                os.fchown(stream.fileno(), *owner)
            os.fchmod(stream.fileno(), mode)
            os.fsync(stream.fileno())
        os.replace(temporary, file)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def write_json(file, value):
    if file.is_symlink():
        raise PatchError(f"refusing symlink output: {file}")
    atomic_write(file, (json.dumps(value, indent=2, sort_keys=True) + "\n").encode())


def git(args, cwd, data=None):
    # A caller's GIT_DIR/GIT_WORK_TREE must not redirect scratch validation.
    env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
    return subprocess.run(["git", "--no-pager", *args], cwd=cwd, input=data,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)


class Series:
    def __init__(self, directory):
        series = directory / "series"
        self.series_bytes = series.read_bytes()
        names = [line.strip() for line in self.series_bytes.decode().splitlines()
                 if line.strip() and not line.lstrip().startswith("#")]
        if not names or len(set(names)) != len(names):
            raise PatchError("series must contain unique patch names")
        self.patches, paths = [], set()
        for name in names:
            if "/" in relative(name) or not name.endswith(".patch"):
                raise PatchError(f"patch must be a .patch basename: {name}")
            blob = target(directory, name).read_bytes()
            text = blob.decode()
            if re.search(r"^(new file mode|deleted file mode|old mode|new mode|rename |copy |GIT binary patch)", text, re.M):
                raise PatchError("only modifications to existing regular text files are supported")
            # Both git-format and ordinary unified diffs are valid series
            # entries. Parse the file headers, then cross-check with the same
            # git parser used by transform; neither step modifies the source.
            headers = re.findall(r"^--- a/([^\t\n]+)(?:\t[^\n]*)?\n\+\+\+ b/([^\t\n]+)(?:\t[^\n]*)?$", text, re.M)
            if not headers:
                raise PatchError(f"no unified file patches in {name}")
            patch_paths = set()
            for old, new in headers:
                if relative(old) != relative(new):
                    raise PatchError("renames are not supported")
                patch_paths.add(old)
            for old, new in re.findall(r"^diff --git a/(\S+) b/(\S+)$", text, re.M):
                if relative(old) != relative(new) or old not in patch_paths:
                    raise PatchError("inconsistent git and unified file headers")
            # Inside a repository subdirectory git silently filters paths
            # outside that prefix, even for --numstat.
            with tempfile.TemporaryDirectory(prefix="gflux-patch-headers.") as scratch:
                parsed = git(["apply", "--numstat", "-z", "-"], scratch, blob)
            if parsed.returncode:
                raise PatchError(f"{name}: {parsed.stderr.decode().strip()}")
            entries = [entry.split(b"\t", 2) for entry in parsed.stdout.split(b"\0") if entry]
            if (any(len(entry) != 3 or not entry[0].isdigit() or not entry[1].isdigit()
                    for entry in entries) or
                    {relative(entry[2].decode()) for entry in entries} != patch_paths):
                raise PatchError("unsupported or inconsistent patch targets")
            paths.update(patch_paths)
            self.patches.append((name, blob))
        self.paths = sorted(paths)

    def snapshot(self, source):
        return {name: read_file(target(source, name)) for name in self.paths}

    def transform(self, before, reverse):
        with tempfile.TemporaryDirectory(prefix="gflux-linux-patch-check.") as temporary:
            stage = Path(temporary)
            for name, (data, mode, _uid, _gid) in before.items():
                file = stage / name
                file.parent.mkdir(parents=True, exist_ok=True)
                file.write_bytes(data)
                file.chmod(mode)
            patches = reversed(self.patches) if reverse else self.patches
            for name, blob in patches:
                result = git(["apply", "--whitespace=nowarn", *( ["--reverse"] if reverse else []), "-"], stage, blob)
                if result.returncode:
                    raise PatchError(f"{name}: {result.stderr.decode().strip()}")
            # Reject hidden extra paths not represented by the parsed headers.
            actual = {str(file.relative_to(stage)) for file in stage.rglob("*") if file.is_file()}
            if actual != set(before):
                raise PatchError("patch changed the target file set")
            return {name: ((stage / name).read_bytes(), *original[1:])
                    for name, original in before.items()}

    def state(self, before):
        candidates = []
        for state_name, reverse in (("base", False), ("applied", True)):
            try:
                candidates.append((state_name, self.transform(before, reverse)))
            except PatchError:
                pass
        if len(candidates) != 1:
            raise PatchError("patch series is mixed, conflicting, or ambiguous; no source files changed")
        return candidates[0]

    def manifest(self, source, state_name, snapshot):
        return {"schema": 1, "source": str(source), "state": state_name,
                "series_sha256": digest(self.series_bytes),
                "patches": [{"name": name, "sha256": digest(blob)} for name, blob in self.patches],
                "files": {name: {"sha256": digest(value[0]), "mode": value[1]}
                          for name, value in snapshot.items()}}


def source_git(source):
    root = git(["rev-parse", "--show-toplevel"], source)
    if root.returncode:
        return None
    top = Path(root.stdout.decode().strip())
    prefix = source.relative_to(top).as_posix()
    head = git(["rev-parse", "HEAD"], top)
    tree = git(["rev-parse", "HEAD^{tree}" if prefix == "." else f"HEAD:{prefix}"], top)
    if head.returncode:
        raise PatchError("cannot fingerprint tracked kernel source")
    if tree.returncode:
        # A directory move may be staged before the commit naming the new
        # prefix exists. Fingerprint the staged tree and its worktree delta.
        index = git(["ls-files", "--stage", "--", prefix], top)
        if index.returncode:
            raise PatchError("cannot fingerprint kernel index")
        if not index.stdout:
            return None
        tree_id = "index-sha256:" + digest(index.stdout)
        delta_args = ["diff", "--binary", "--full-index", "--no-ext-diff", "--", prefix]
    else:
        tree_id = tree.stdout.decode().strip()
        delta_args = ["diff", "--binary", "--full-index", "--no-ext-diff", "HEAD", "--", prefix]
    delta = git(delta_args, top)
    if delta.returncode:
        raise PatchError("cannot fingerprint tracked kernel source")
    return {"head": head.stdout.decode().strip(), "tree": tree_id,
            "tracked_diff_sha256": digest(delta.stdout)}


def replace(source, expected, desired):
    # Preflight every file before the first write; recheck each immediately
    # before replacement. The source lock serializes cooperating invocations.
    for name, value in expected.items():
        if read_file(target(source, name)) != value:
            raise PatchError(f"source changed before patch transaction: {name}")
    for name, value in desired.items():
        checkpoint()
        file = target(source, name)
        if read_file(file) != expected[name]:
            raise PatchError(f"source changed during patch transaction: {name}")
        if value != expected[name]:
            if value[2] != os.geteuid() and os.geteuid() != 0:
                raise PatchError(f"cannot preserve target ownership: {name}")
            atomic_write(file, value[0], value[1], value[2:])


def rollback(source, before, patched):
    conflicts = []
    for name, value in before.items():
        try:
            file = target(source, name)
            current = read_file(file)
        except (OSError, PatchError):
            conflicts.append(name)
            continue
        if current == value:
            continue
        if current != patched[name]:
            conflicts.append(name)
            continue
        atomic_write(file, value[0], value[1], value[2:])
    if conflicts:
        raise PatchError("refusing to overwrite changed targets: " + ", ".join(conflicts))


def run_command(command, cwd):
    checkpoint()
    # GNU make's pipe jobserver must survive this transaction wrapper. FIFO
    # jobservers need no descriptors; ignore stale pipe numbers from callers.
    jobserver = re.search(r"(?:^|\s)--jobserver-(?:auth|fds)=(\d+),(\d+)(?=\s|$)",
                          os.environ.get("MAKEFLAGS", ""))
    descriptors = ()
    if jobserver:
        candidates = tuple(int(value) for value in jobserver.groups())
        try:
            if all(value >= 3 and stat.S_ISFIFO(os.fstat(value).st_mode)
                   for value in candidates):
                descriptors = candidates
        except OSError:
            pass
    process = subprocess.Popen(command, cwd=cwd, start_new_session=True,
                               pass_fds=descriptors)
    try:
        while True:
            if STOP:
                os.killpg(process.pid, STOP)
                try:
                    process.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.wait()
                return 128 + STOP
            try:
                return process.wait(timeout=0.1)
            except subprocess.TimeoutExpired:
                pass
    finally:
        if process.poll() is None:
            os.killpg(process.pid, signal.SIGTERM)
            try:
                process.wait(timeout=8)
            except subprocess.TimeoutExpired:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait()


def build_inputs(args, manifest):
    compiler = shlex.split(args.compiler)
    version = subprocess.run([*compiler, "--version"], check=True, capture_output=True)
    # Ordinary source changes remain Kbuild's dependency-tracking job. A
    # commit of unchanged bytes must not force a full rebuild. Record Git
    # provenance separately and check that it stayed stable during the build.
    return {"patch_manifest": manifest,
            "config_sha256": digest(args.config.read_bytes()),
            "compiler": compiler, "compiler_path": shutil.which(compiler[0]),
            "compiler_version": version.stdout.decode(), "command": args.command,
            "environment": {key: os.environ.get(key) for key in
                            ("ARCH", "CC", "LD", "CROSS_COMPILE", "LLVM", "KCFLAGS", "KCPPFLAGS", "KBUILD_CFLAGS")}}


def execute(args, series, before, state_name, alternative):
    if args.mode == "check":
        if args.expect != "any" and args.expect != state_name:
            raise PatchError(f"expected {args.expect}, found {state_name}")
        print(f"Linux patches: {state_name}; {len(series.patches)} ordered patch(es)")
        return 0
    if args.mode == "manifest":
        data = series.manifest(args.source, state_name, before)
        data["git"] = source_git(args.source)
        print(json.dumps(data, indent=2, sort_keys=True))
        return 0
    desired_state = "base" if args.mode == "reverse" else "applied"
    desired = before if state_name == desired_state else alternative
    recovery = Path(tempfile.mkdtemp(prefix="gflux-linux-patches-recovery."))
    for name, value in before.items():
        file = recovery / name
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_bytes(value[0])
        file.chmod(value[1])
    write_json(recovery / "manifest.json", series.manifest(args.source, state_name, before))
    print(f"Linux patch recovery snapshot: {recovery}", file=sys.stderr, flush=True)
    committed, cleaned, result = False, False, 0
    stamp = None
    try:
        replace(args.source, before, desired)
        checkpoint()
        if args.mode != "run":
            committed = True
            print(f"Linux patches: {desired_state}")
            return 0
        manifest = series.manifest(args.source, "applied", desired)
        command = list(args.command)
        if args.stamp:
            inputs = build_inputs(args, manifest)
            previous = json.loads(args.stamp.read_text()) if args.stamp.exists() else {}
            artifacts = {str(file): file_digest(file) if file.is_file() else None
                         for file in args.artifact}
            if (previous.get("status") != "complete" or previous.get("inputs") != inputs or
                    previous.get("artifacts") != artifacts):
                if not args.rebuild_arg:
                    raise PatchError("build inputs changed; provide --rebuild-arg or use a fresh output")
                command.append(args.rebuild_arg)
                print("Linux build inputs changed: forcing a complete rebuild", flush=True)
            stamp = {"status": "building", "inputs": inputs, "git": source_git(args.source),
                     "executed_command": command}
            write_json(args.stamp, stamp)
        result = run_command(command, args.cwd)
        checkpoint()
        if series.snapshot(args.source) != desired:
            raise PatchError("patched source changed during command")
        if stamp is not None:
            if build_inputs(args, manifest) != inputs:
                raise PatchError("build inputs changed during command; build stamp remains incomplete")
            if source_git(args.source) != stamp["git"]:
                raise PatchError("tracked source changed during command; build stamp remains incomplete")
            if result == 0:
                stamp["artifacts"] = {str(file): file_digest(file) for file in args.artifact}
            checkpoint()
            stamp.update(status="complete" if result == 0 else "failed", exit_code=result)
        return result if result >= 0 else 128 - result
    finally:
        try:
            if not committed:
                rollback(args.source, before, desired)
            if stamp is not None:
                write_json(args.stamp, stamp)
            cleaned = True
        finally:
            if cleaned:
                shutil.rmtree(recovery)  # Only this invocation's mkdtemp snapshot.
            else:
                print(f"Source was not overwritten; recovery retained at {recovery}", file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=Layout(ROOT).source)
    parser.add_argument("--patch-dir", type=Path, default=Layout(ROOT).patch_dir("monitor"))
    parser.add_argument("--cwd", type=Path, default=ROOT)
    parser.add_argument("--expect", choices=("base", "applied", "any"), default="applied")
    parser.add_argument("--config", type=Path)
    parser.add_argument("--stamp", type=Path)
    parser.add_argument("--compiler", default=os.environ.get("CC", "gcc"))
    parser.add_argument("--rebuild-arg")
    parser.add_argument("--artifact", type=Path, action="append", default=[])
    parser.add_argument("mode", choices=("check", "apply", "reverse", "manifest", "run"))
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    args.source, args.patch_dir, args.cwd = (file.resolve(strict=True) for file in
                                          (args.source, args.patch_dir, args.cwd))
    if args.command[:1] == ["--"]:
        args.command.pop(0)
    if (args.mode == "run") != bool(args.command):
        parser.error("only run takes a command; use run -- COMMAND [ARG ...]")
    if args.stamp and (args.mode != "run" or not args.config):
        parser.error("--stamp requires run and --config")
    for sig in (signal.SIGHUP, signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, interrupted)
    lock = Path(tempfile.gettempdir()) / ("gflux-linux-patches-" + digest(str(args.source).encode()) + ".lock")
    fd = os.open(lock, os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
    try:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or info.st_uid != os.geteuid():
            raise PatchError(f"unsafe source lock: {lock}")
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise PatchError("another patch/build transaction owns this source") from None
        series = Series(args.patch_dir)
        before = series.snapshot(args.source)
        state_name, alternative = series.state(before)
        checkpoint()
        return execute(args, series, before, state_name, alternative)
    finally:
        os.close(fd)  # Never unlink a lock another process may already have opened.


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (PatchError, OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"linux-patches: {error}", file=sys.stderr)
        raise SystemExit(128 + STOP if STOP else 1)
