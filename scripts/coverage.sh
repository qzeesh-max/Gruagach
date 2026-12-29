#!/usr/bin/env bash
set -euo pipefail

BUILD_DIR="build-coverage"
COMPILER=""
GCOV_BIN=""
MIN_LINE_COV="0"
JSON_OUT=""

usage() {
    cat <<'EOF'
Usage: scripts/coverage.sh [options]

Options:
  --build-dir <path>       Coverage build directory (default: build-coverage)
  --compiler <path>        C++26 compiler path (auto-detected if omitted)
  --gcov <path>            gcov binary path (auto-detected if omitted)
  --min-line-cov <pct>     Fail if total line coverage is below <pct>
  --json-out <path>        Write structured JSON coverage report to <path>
  -h, --help               Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-dir)
            BUILD_DIR="$2"
            shift 2
            ;;
        --compiler)
            COMPILER="$2"
            shift 2
            ;;
        --gcov)
            GCOV_BIN="$2"
            shift 2
            ;;
        --min-line-cov)
            MIN_LINE_COV="$2"
            shift 2
            ;;
        --json-out)
            JSON_OUT="$2"
            shift 2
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
        command -v g++
        return
    fi
    echo "Could not find GCC 16+ compiler." >&2
    exit 1
}

detect_gcov() {
    if [[ -n "$GCOV_BIN" ]]; then
        echo "$GCOV_BIN"
        return
    fi
    if [[ -x "/opt/homebrew/bin/gcov-16" ]]; then
        echo "/opt/homebrew/bin/gcov-16"
        return
    fi
    if command -v gcov-16 >/dev/null 2>&1; then
        command -v gcov-16
        return
    fi
    if command -v gcov >/dev/null 2>&1; then
        command -v gcov
        return
    fi
    echo "Could not find gcov binary." >&2
    exit 1
}

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
CXX="$(detect_compiler)"
GCOV="$(detect_gcov)"

cmake -S "$REPO_ROOT" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_CXX_COMPILER="$CXX" \
    -DCMAKE_BUILD_TYPE=Debug \
    -DGRUAGACH_ENABLE_COVERAGE=ON \
    -DGRUAGACH_BUILD_BENCHMARKS=OFF

cmake --build "$BUILD_DIR"
find "$BUILD_DIR" -name '*.gcda' -delete
ctest --test-dir "$BUILD_DIR" --output-on-failure

REPORT_ARGS=(
    --build-dir "$BUILD_DIR"
    --repo-root "$REPO_ROOT"
    --gcov "$GCOV"
    --min-line-cov "$MIN_LINE_COV"
)
if [[ -n "$JSON_OUT" ]]; then
    REPORT_ARGS+=(--json-out "$JSON_OUT")
fi

python3 "$SCRIPT_DIR/coverage-report.py" "${REPORT_ARGS[@]}"
