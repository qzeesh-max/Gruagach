#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
IMAGE_TAG="gruagach-windows:toolchain"
MIN_LINE_COV="0"
JSON_OUT=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --min-line-cov)
            MIN_LINE_COV="$2"
            shift 2
            ;;
        --json-out)
            JSON_OUT="$2"
            shift 2
            ;;
        -h|--help)
            echo "Usage: $0 [--min-line-cov PCT] [--json-out PATH]"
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

CONTAINER_JSON_ARG=""
if [[ -n "$JSON_OUT" ]]; then
    ABS_OUT="$(mkdir -p "$(dirname "$JSON_OUT")" && cd "$(dirname "$JSON_OUT")" && pwd)/$(basename "$JSON_OUT")"
    REL_OUT="${ABS_OUT#$REPO_ROOT/}"
    CONTAINER_JSON_ARG="--json-out /workspace/$REL_OUT"
fi

docker run --rm --platform linux/amd64 \
    -v "$REPO_ROOT":/workspace \
    -w /workspace \
    "$IMAGE_TAG" \
    bash -lc "
        set -euo pipefail
        cmake -S /workspace -B /tmp/gruagach-win-cov -G Ninja \
            -DCMAKE_TOOLCHAIN_FILE=/workspace/cmake/toolchain-mingw64.cmake \
            -DCMAKE_BUILD_TYPE=Debug \
            -DGRUAGACH_ENABLE_COVERAGE=ON \
            -DGRUAGACH_BUILD_BENCHMARKS=OFF
        cmake --build /tmp/gruagach-win-cov
        ctest --test-dir /tmp/gruagach-win-cov --output-on-failure
        wineserver -k >/dev/null 2>&1 || true
        python3 /workspace/scripts/coverage-report.py \
            --build-dir /tmp/gruagach-win-cov \
            --repo-root /workspace \
            --gcov x86_64-w64-mingw32-gcov \
            --min-line-cov $MIN_LINE_COV \
            $CONTAINER_JSON_ARG
    "
