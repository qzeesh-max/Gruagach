#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
IMAGE_TAG="gruagach-windows:toolchain"
MODE="both"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --mode)
            MODE="$2"
            shift 2
            ;;
        -h|--help)
            echo "Usage: $0 [--mode debug|release|both]"
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

if ! docker image inspect "$IMAGE_TAG" >/dev/null 2>&1; then
    "$SCRIPT_DIR/docker-windows-build.sh" --target toolchain --tag "$IMAGE_TAG"
fi

docker run --rm --platform linux/amd64 \
    -v "$REPO_ROOT":/workspace \
    -w /workspace \
    "$IMAGE_TAG" \
    bash -lc '
        set -euo pipefail
        run_mode() {
            local cfg="$1"
            local dir="/tmp/gruagach-win-${cfg,,}"
            echo "=== Gruagach Windows/Wine [${cfg}] (${dir}) ==="
            cmake -S /workspace -B "$dir" -G Ninja \
                -DCMAKE_TOOLCHAIN_FILE=/workspace/cmake/toolchain-mingw64.cmake \
                -DCMAKE_BUILD_TYPE="$cfg"
            cmake --build "$dir"
            ctest --test-dir "$dir" --output-on-failure -V
            wine "$dir/gruagach_demo.exe"
        }
        if [[ "'"$MODE"'" == "debug" || "'"$MODE"'" == "both" ]]; then
            run_mode Debug
        fi
        if [[ "'"$MODE"'" == "release" || "'"$MODE"'" == "both" ]]; then
            run_mode Release
        fi
        wineserver -k >/dev/null 2>&1 || true
    '
