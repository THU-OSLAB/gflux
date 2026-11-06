#!/usr/bin/env bash
# Local entry deploys source to 5418. Compilation/VM execution happens there.
set -euo pipefail
repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source "$repo_root/scripts/kernel-paths.sh"
host=${GFLUX_PLAYGROUND_HOST:-oslab-xeon-5418}
play_root=${GFLUX_PLAYGROUND_DIR:-/home/tiankaifu/gflux-playground}
glibc=${GFLUX_GLIBC_PREFIX:-/home/tiankaifu/flux-sosp26-ae/flux/third-party/install}
virtiofsd=${GFLUX_VIRTIOFSD:-/tmp/gflux-native-mpk.C16Ag1zd/virtiofsd}
on_host=0 prepare=0 rebuild=0 no_build=0
for option in "$@"; do
    case "$option" in
        --on-host) on_host=1 ;;
        --prepare) prepare=1 ;;
        --rebuild) rebuild=1 ;;
        --no-build) no_build=1 ;;
        -h|--help)
            echo 'Usage: scripts/playground.sh [--prepare | --rebuild | --no-build]'
            echo 'Default: sync source to 5418, prepare/build if needed, enter bash.'
            echo '--prepare: build only; --rebuild: force build; --no-build: use last built image.'
            echo "Guest /work persists at $play_root/state/bundle/rootfs/work on 5418."
            exit 0 ;;
        *) echo "Unknown option: $option" >&2; exit 2 ;;
    esac
done
die() { echo "playground: $*" >&2; exit 1; }
[[ $play_root =~ ^/home/[a-zA-Z0-9_-]+/gflux-playground(-[a-zA-Z0-9_-]+)?$ ]] ||
    die 'GFLUX_PLAYGROUND_DIR must be /home/USER/gflux-playground or a named suffix'
(( !(no_build && rebuild) )) || die '--no-build and --rebuild conflict'

if (( !on_host )); then
    command -v ssh >/dev/null
    command -v rsync >/dev/null
    # Refuse to adopt/overwrite an unrelated directory. Only the source mirror
    # is synchronized; guest files and completed artifacts live outside it.
    ssh "$host" bash -s -- "$play_root" <<'REMOTE'
set -euo pipefail
root=$1
[[ ! -L $root && ! -L $root/repo ]] || exit 1
if [[ -d $root && ! -f $root/.gflux-playground ]]; then
    [[ -z $(ls -A "$root") ]] || { echo 'Refusing unmanaged playground directory' >&2; exit 1; }
fi
mkdir -p "$root/repo" "$root/state"
touch "$root/.gflux-playground"
REMOTE
    mkdir -p "$repo_root/.cache/playground"
    manifest=$(mktemp "$repo_root/.cache/playground/files.XXXXXXXX")
    trap 'rm -f -- "$manifest"' EXIT
    git -C "$repo_root" ls-files -z --cached --others --exclude-standard -- \
        .cargo Cargo.toml Cargo.lock Makefile rust-toolchain.toml \
        abi manager backends kernel init include kmod configs scripts tests playground > "$manifest"
    [[ -s $manifest ]] || die 'empty source manifest'
    source_id=$({
        git -C "$repo_root" rev-parse HEAD
        git -C "$repo_root" diff --binary HEAD -- .cargo Cargo.toml Cargo.lock Makefile rust-toolchain.toml \
            abi manager backends kernel init include kmod configs scripts tests playground
        while IFS= read -r -d '' file; do
            if [[ -L $repo_root/$file ]]; then
                printf '%s\0%s\0' "$file" "$(readlink "$repo_root/$file")"
            else
                sha256sum "$repo_root/$file"
            fi
        done < <(git -C "$repo_root" ls-files -z --others --exclude-standard -- \
            .cargo Cargo.toml Cargo.lock Makefile rust-toolchain.toml \
            abi manager backends kernel init include kmod configs scripts tests playground)
    } | sha256sum | cut -d ' ' -f 1)
    deployed_id=$(ssh "$host" "test ! -f $play_root/state/deployed-id || head -n 1 $play_root/state/deployed-id")
    if [[ $source_id != "$deployed_id" ]]; then
        echo "playground: syncing source to $host:$play_root/repo"
        # The same lock is held for the entire build/VM session on the host.
        rsync -rlpc --from0 --files-from="$manifest" \
            --rsync-path="flock -n $play_root/.lock rsync" \
            "$repo_root/" "$host:$play_root/repo/"
        ssh "$host" "flock -n $play_root/.lock bash -c 'printf \"%s\\n\" $source_id > $play_root/state/deployed-id'"
    fi
    forwarded=(--on-host)
    (( !prepare )) || forwarded+=(--prepare)
    (( !rebuild )) || forwarded+=(--rebuild)
    (( !no_build )) || forwarded+=(--no-build)
    printf -v remote_command '%q ' env \
        "GFLUX_PLAYGROUND_DIR=$play_root" "GFLUX_GLIBC_PREFIX=$glibc" \
        "GFLUX_VIRTIOFSD=$virtiofsd" "KERNEL_VERSION=$KERNEL_VERSION" \
        "GFLUX_HOST_CPUS=${GFLUX_HOST_CPUS:-20,4,5,6}" \
        "GFLUX_BACKEND_CPU=${GFLUX_BACKEND_CPU:-0}" \
        "$play_root/repo/scripts/playground.sh" "${forwarded[@]}"
    rm -f -- "$manifest"
    trap - EXIT
    if (( prepare )); then
        exec ssh "$host" "$remote_command"
    else
        [[ -t 0 && -t 1 ]] || die 'interactive launch requires a terminal; use --prepare for build-only'
        exec ssh -tt "$host" "$remote_command"
    fi
fi

[[ $(hostname -s) == x13dei-5418y ]] || die 'build/run is restricted to 5418'
[[ $repo_root -ef "$play_root/repo" && -f $play_root/.gflux-playground ]] ||
    die 'run the local entry first to prepare the managed source mirror'
state="$play_root/state"
mkdir -p "$state" "$play_root/run"
export TMPDIR="$play_root/run"
exec 9>"$play_root/.lock"
flock -n 9 || die 'another playground session/build is active'
sudo -n true || die 'passwordless sudo is required for the KVM/virtiofs runner'
if ps -eo comm= | grep -q '^qemu-system'; then
    die 'another QEMU is active; finish it before building/running this playground'
fi
if [[ ! -c /dev/kvm ]]; then
    echo 'playground: loading standard Intel KVM modules (no Flux kmod; left loaded)'
    sudo -n modprobe kvm_intel
    [[ -c /dev/kvm ]] || die 'standard KVM loaded but /dev/kvm is unavailable'
fi
command -v jq >/dev/null
command -v gcc >/dev/null
cd "$repo_root"

if [[ ! -x $state/virtiofsd ]]; then
    [[ -x $virtiofsd ]] || die "set GFLUX_VIRTIOFSD to an existing daemon (missing: $virtiofsd)"
    install -m 0755 "$virtiofsd" "$state/virtiofsd"
fi

bundle="$state/bundle"
if [[ ! -d $bundle/rootfs ]]; then
    mkdir -p "$bundle"
    stage=$(mktemp -d "$state/rootfs-stage.XXXXXXXX")
    mkdir -p "$stage"/{bin,dev,proc,tmp,work,root,etc,usr/bin}
    chmod 1777 "$stage/tmp"
    # Copy trusted host programs and dependencies, never bind the host root.
    for program in bash cat ls cp mv mkdir rm touch head tail wc grep sed awk sleep uname id env ps stty date find; do
        executable=$(type -P "$program") || die "missing host program $program"
        install -D -m 0755 "$executable" "$stage/bin/$program"
        while IFS= read -r library; do
            [[ -f $library ]] || die "missing dependency $library"
            install -D -m 0755 "$library" "$stage$library"
        done < <(ldd "$executable" | awk '/=> \// {print $3} /^[[:space:]]*\// {print $1}')
    done
    ln -s bash "$stage/bin/sh"
    printf 'root:x:0:0:root:/root:/bin/bash\n' > "$stage/etc/passwd"
    printf 'root:x:0:\n' > "$stage/etc/group"
    printf 'passwd: files\ngroup: files\n' > "$stage/etc/nsswitch.conf"
    for directory in /lib/terminfo /usr/share/terminfo; do
        if [[ -f $directory/x/xterm-256color ]]; then
            install -D -m 0644 "$directory/x/xterm-256color" "$stage$directory/x/xterm-256color"
        fi
    done
    mv "$stage" "$bundle/rootfs"
    echo "playground: created independent rootfs at $bundle/rootfs"
fi
[[ -x $bundle/rootfs/bin/bash ]] || die 'existing rootfs lacks bash; refusing to replace your files'
if [[ ! -f $bundle/config.json ]]; then
    install -m 0644 "$repo_root/playground/bash.json" "$bundle/config.json"
fi

stamp="$state/build-complete"
needs_build=$rebuild
cached_kernel=$(cat "$state/kernel-version" 2>/dev/null || printf '6.6')
if [[ $cached_kernel != "$KERNEL_VERSION" ]]; then
    needs_build=1
fi
if [[ ! -s $state/gflux-oci.iso || ! -x $state/gflux-manager || ! -f $stamp ]]; then
    needs_build=1
elif [[ -n $(find "$repo_root" \( -name build -o -name target -o -name __pycache__ -o -name .git \) -prune -o \
    -type f -newer "$stamp" -print -quit) ]]; then
    needs_build=1
fi
if (( no_build )); then
    [[ -s $state/gflux-oci.iso && -x $state/gflux-manager ]] || die 'no completed image; run --prepare first'
    [[ $cached_kernel == "$KERNEL_VERSION" ]] || die 'completed image uses a different kernel; rebuild first'
    needs_build=0
fi
if (( needs_build )); then
    [[ -s $glibc/lib/libc.a ]] || die "missing fixed Flux libc: $glibc"
    output="$repo_root/build/$KERNEL_VERSION/oci-image"
    mkdir -p "$output"
    echo "playground: building on 5418 (16 jobs); log: $state/build.log"
    if ! (
        if [[ ! -f $output/.config ]]; then
            make -C "$GFLUX_LINUX_SOURCE" O="$output" ARCH=gflux defconfig || exit
        fi
        "$GFLUX_LINUX_SOURCE/scripts/config" --file "$output/.config" \
            -e MMU -e SMP --set-val NR_CPUS 4 -e GFLUX_MPK \
            -e PCI -e PCI_MSI -e VIRTIO_MENU -e VIRTIO_PCI -d VIRTIO_PCI_LEGACY \
            -e FUSE_FS -e VIRTIO_FS \
            -e VIRTIO_CONSOLE -e TMPFS -e PROC_FS -e DEVTMPFS -e BINFMT_ELF \
            -e NAMESPACES -e PID_NS -e TTY -e VT -d VGA_CONSOLE \
            -d GFLUX_SELFTEST -d GFLUX_IPI_BENCH || exit
        make -C "$GFLUX_LINUX_SOURCE" O="$output" ARCH=gflux olddefconfig || exit
        for required in GFLUX_MPK PCI_MSI VIRTIO_PCI VIRTIO_FS VIRTIO_CONSOLE GFLUX_CONSOLE_TTY; do
            grep -qx "CONFIG_$required=y" "$output/.config" || die "missing required Kconfig: $required"
        done
        config_id=$(sha256sum "$output/.config" | cut -d ' ' -f 1)
        previous_config=''
        [[ ! -f $state/kernel-config-id ]] || previous_config=$(head -n 1 "$state/kernel-config-id")
        # A fresh profile or changed Kconfig must not reuse objects built with
        # removed options, including stale per-symbol dependency timestamps.
        if [[ -f $output/vmlinux.o && $config_id != "$previous_config" ]]; then
            make -C "$GFLUX_LINUX_SOURCE" O="$output" ARCH=gflux clean || exit
        fi
        COMPILER_PATH=/usr/bin MAKEFLAGS=AR=/usr/bin/ar GFLUX_BUILD_JOBS=16 \
            GFLUX_GLIBC_PREFIX="$glibc" ./scripts/build-oci-image.sh
    ) > "$state/build.log" 2>&1; then
        tail -60 "$state/build.log" >&2
        die 'build failed; previous completed playground image is preserved'
    fi
    install -m 0644 "build/$KERNEL_VERSION/gflux-oci.iso" "$state/gflux-oci.iso"
    install -m 0755 target/release/gflux-manager "$state/gflux-manager"
    sha256sum "$output/.config" | cut -d ' ' -f 1 > "$state/kernel-config-id"
    printf '%s\n' "$KERNEL_VERSION" > "$state/kernel-version"
    touch "$stamp"
fi
echo "playground: ready; guest /work = $bundle/rootfs/work"
if (( prepare )); then exit 0; fi
[[ -t 0 && -t 1 ]] || die 'interactive launch requires a terminal'
echo 'playground: exit or Ctrl-D leaves the VM; guest files are retained.'
mkdir -p "$play_root/run"
sudo -n env TMPDIR="$play_root/run" "$state/gflux-manager" run-bundle --name gflux-playground \
    --bundle "$bundle" --image "$state/gflux-oci.iso" --virtiofsd "$state/virtiofsd" \
    --accel kvm --cpus 4 --memory 2G \
    --host-cpus "${GFLUX_HOST_CPUS:-20,4,5,6}" --backend-cpu "${GFLUX_BACKEND_CPU:-0}"
