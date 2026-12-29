#!/usr/bin/env bash
set -euo pipefail

IMAGE_TAG="gruagach-linux:toolchain"

if [[ "${1:-}" == "--tag" && $# -ge 2 ]]; then
    IMAGE_TAG="$2"
    shift 2
fi

if ! docker info >/dev/null 2>&1; then
    echo "Docker daemon is not reachable. Start Docker (e.g., 'colima start') and retry." >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

if ! docker image inspect "$IMAGE_TAG" >/dev/null 2>&1; then
    "$SCRIPT_DIR/docker-build.sh" --target toolchain --tag "$IMAGE_TAG"
fi

exec docker run --rm -it \
    -v "$REPO_ROOT":/workspace \
    -w /workspace \
    "$IMAGE_TAG" \
    bash "$@"
