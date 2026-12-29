#!/usr/bin/env bash
set -euo pipefail

MODE="both"
BUILD_DIR="build"
COMPILER=""
DO_BUILD=1
DO_TEST=1

usage() {
    cat <<'EOF'
Usage: scripts/build-and-test.sh [options]

Options:
  --mode <debug|release|both>   Build/test mode (default: both)
  --build-dir <path>            Base build directory (default: build)
  --compiler <path>             C++26 compiler path (auto-detected if omitted)
  --build-only                  Configure and build only
  --test-only                   Run tests and demo on existing builds only
  -h, --help                    Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --mode)
            MODE="$2"
            shift 2
            ;;
        --build-dir)
            BUILD_DIR="$2"
            shift 2
            ;;
        --compiler)
            COMPILER="$2"
            shift 2
            ;;
        --build-only)
            DO_TEST=0
            shift
            ;;
        --test-only)
            DO_BUILD=0
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            usage >&2
            exit 1
            ;;
    esac
done

case "$MODE" in
    debug|release|both) ;;
    *)
        echo "Invalid --mode: $MODE (expected debug, release, or both)" >&2
        exit 1
        ;;
esac

detect_compiler() {
    if [[ -n "$COMPILER" ]]; then
        echo "$COMPILER"
        return
    fi
    if [[ -x "/opt/homebrew/bin/g++-16" ]]; then
        echo "/opt/homebrew/bin/g++-16"
        return
    fi
    if command -v g++-16 >/dev/null 2>&1; then
        command -v g++-16
        return
    fi
    if command -v g++ >/dev/null 2>&1; then
        local ver
        ver="$(g++ -dumpversion | cut -d. -f1)"
        if [[ "$ver" -ge 16 ]]; then
            command -v g++
            return
        fi
    fi
    echo "Could not find GCC 16+ compiler. Pass --compiler <path>." >&2
    exit 1
}

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

run_one() {
    local cfg="$1"
    local cmake_type
    local dir
    if [[ "$cfg" == "debug" ]]; then
        cmake_type="Debug"
    else
        cmake_type="Release"
    fi
    if [[ "$MODE" == "both" ]]; then
        dir="${BUILD_DIR}-${cfg}"
    else
        dir="${BUILD_DIR}"
    fi

    echo "=== Gruagach [$cmake_type] ($dir) ==="
    if [[ "$DO_BUILD" -eq 1 ]]; then
        local cxx
        cxx="$(detect_compiler)"
        cmake -S "$REPO_ROOT" -B "$dir" -G Ninja \
            -DCMAKE_CXX_COMPILER="$cxx" \
            -DCMAKE_BUILD_TYPE="$cmake_type"
        cmake --build "$dir"
    fi

    if [[ "$DO_TEST" -eq 1 ]]; then
        ctest --test-dir "$dir" --output-on-failure -V
        "$dir/gruagach_demo"
    fi
}

if [[ "$MODE" == "both" ]]; then
    run_one debug
    run_one release
else
    run_one "$MODE"
fi
