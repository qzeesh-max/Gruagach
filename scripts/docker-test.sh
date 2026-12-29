#!/usr/bin/env bash
set -euo pipefail

IMAGE_TAG="gruagach-linux:toolchain"
REBUILD=0
PASS_ARGS=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --rebuild)
            REBUILD=1
            shift
            ;;
        --tag)
            IMAGE_TAG="$2"
            shift 2
            ;;
        *)
            PASS_ARGS+=("$1")
            shift
            ;;
    esac
done

if ! docker info >/dev/null 2>&1; then
    echo "Docker daemon is not reachable. Start Docker (e.g., 'colima start') and retry." >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

if [[ "$REBUILD" -eq 1 ]] || ! docker image inspect "$IMAGE_TAG" >/dev/null 2>&1; then
    "$SCRIPT_DIR/docker-build.sh" --target toolchain --tag "$IMAGE_TAG"
fi

if [[ "${#PASS_ARGS[@]}" -eq 0 ]]; then
    exec docker run --rm \
        -v "$REPO_ROOT":/workspace \
        -w /workspace \
        "$IMAGE_TAG" \
        ./scripts/build-and-test.sh --build-dir /tmp/gruagach-build
else
    exec docker run --rm \
        -v "$REPO_ROOT":/workspace \
        -w /workspace \
        "$IMAGE_TAG" \
        ./scripts/build-and-test.sh --build-dir /tmp/gruagach-build "${PASS_ARGS[@]}"
fi
