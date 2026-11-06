# Source from build scripts; the selector is shared with Python tooling.
gflux_paths_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
if ! gflux_path_exports=$(python3 "$gflux_paths_root/scripts/kernel_layout.py" --shell); then
    unset gflux_paths_root
    return 1
fi
eval "$gflux_path_exports"
unset gflux_paths_root gflux_path_exports
