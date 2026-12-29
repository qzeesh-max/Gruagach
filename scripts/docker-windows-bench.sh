#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
RESULTS_DIR="$REPO_ROOT/benchmarks/results"
IMAGE_TAG="gruagach-windows:toolchain"

mkdir -p "$RESULTS_DIR"

if ! docker image inspect "$IMAGE_TAG" >/dev/null 2>&1; then
    "$SCRIPT_DIR/docker-windows-build.sh" --target toolchain --tag "$IMAGE_TAG"
fi

docker run --rm --platform linux/amd64 \
    -v "$REPO_ROOT":/workspace \
    -w /workspace \
    "$IMAGE_TAG" \
    bash -lc '
        set -euo pipefail
        cmake -S /workspace -B /tmp/gruagach-win-bench -G Ninja \
            -DCMAKE_TOOLCHAIN_FILE=/workspace/cmake/toolchain-mingw64.cmake \
            -DCMAKE_BUILD_TYPE=Release \
            -DGRUAGACH_BUILD_BENCHMARKS=ON
        cmake --build /tmp/gruagach-win-bench --target gruagach_bench
        wine /tmp/gruagach-win-bench/gruagach_bench.exe --json /workspace/benchmarks/results/bench-windows.json
        wineserver -k >/dev/null 2>&1 || true
    '
