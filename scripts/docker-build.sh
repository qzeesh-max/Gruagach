#!/usr/bin/env bash
set -euo pipefail

IMAGE_TAG="gruagach-linux:latest"
TARGET=""
PLATFORM=""

usage() {
    cat <<'EOF'
Usage: scripts/docker-build.sh [options]

Options:
  --tag <name>          Image tag (default: gruagach-linux:latest)
  --target <stage>      Build target stage (e.g., toolchain or gruagach-linux)
  --platform <os/arch>  Target platform (e.g., linux/arm64 or linux/amd64)
  -h, --help            Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --tag)
            IMAGE_TAG="$2"
            shift 2
            ;;
        --target)
            TARGET="$2"
            shift 2
            ;;
        --platform)
            PLATFORM="$2"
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

if ! docker info >/dev/null 2>&1; then
    echo "Docker daemon is not reachable. Start Docker (e.g., 'colima start') and retry." >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

ARGS=(build -t "$IMAGE_TAG")
if [[ -n "$TARGET" ]]; then
    ARGS+=(--target "$TARGET")
fi
if [[ -n "$PLATFORM" ]]; then
    ARGS+=(--platform "$PLATFORM")
fi
ARGS+=("$REPO_ROOT")

exec docker "${ARGS[@]}"
