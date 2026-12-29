#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
RESULTS_DIR="$REPO_ROOT/benchmarks/results"
IMAGE_TAG="gruagach-linux:toolchain"

mkdir -p "$RESULTS_DIR"

echo "=== Building & Running macOS Release Benchmark ==="
cmake -S "$REPO_ROOT" -B "$REPO_ROOT/build-bench" -G Ninja \
    -DCMAKE_CXX_COMPILER=/opt/homebrew/bin/g++-16 \
    -DCMAKE_BUILD_TYPE=Release \
    -DGRUAGACH_BUILD_BENCHMARKS=ON
cmake --build "$REPO_ROOT/build-bench" --target gruagach_bench
"$REPO_ROOT/build-bench/gruagach_bench" --json "$RESULTS_DIR/bench-macos.json"

echo ""
echo "=== Building & Running Linux (Docker) Release Benchmark ==="
if ! docker info >/dev/null 2>&1; then
    echo "Docker daemon is not reachable. Start Docker (e.g., 'colima start') and retry." >&2
    exit 1
fi
if ! docker image inspect "$IMAGE_TAG" >/dev/null 2>&1; then
    "$SCRIPT_DIR/docker-build.sh" --target toolchain --tag "$IMAGE_TAG"
fi

docker run --rm \
    -v "$REPO_ROOT":/workspace \
    -w /workspace \
    "$IMAGE_TAG" \
    bash -lc '
        set -euo pipefail
        cmake -S /workspace -B /tmp/gruagach-bench -G Ninja \
            -DCMAKE_BUILD_TYPE=Release \
            -DGRUAGACH_BUILD_BENCHMARKS=ON
        cmake --build /tmp/gruagach-bench --target gruagach_bench
        /tmp/gruagach-bench/gruagach_bench --json /workspace/benchmarks/results/bench-linux.json
    '

echo ""
echo "=== Generating Side-by-Side Comparison Report ==="
COMPARE_ARGS=(
    --macos "$RESULTS_DIR/bench-macos.json"
    --linux "$RESULTS_DIR/bench-linux.json"
    --out "$RESULTS_DIR/comparison-report.md"
)
if [[ -f "$RESULTS_DIR/coverage-macos.json" ]]; then
    COMPARE_ARGS+=(--cov-macos "$RESULTS_DIR/coverage-macos.json")
fi
if [[ -f "$RESULTS_DIR/coverage-linux.json" ]]; then
    COMPARE_ARGS+=(--cov-linux "$RESULTS_DIR/coverage-linux.json")
fi

python3 "$SCRIPT_DIR/compare-benchmarks.py" "${COMPARE_ARGS[@]}"
