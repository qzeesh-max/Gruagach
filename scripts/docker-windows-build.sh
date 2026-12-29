#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

TARGET=""
TAG="gruagach-windows:latest"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --target)
            TARGET="$2"
            shift 2
            ;;
        --tag)
            TAG="$2"
            shift 2
            ;;
        -h|--help)
            echo "Usage: $0 [--target toolchain|gruagach-windows] [--tag IMAGE_TAG]"
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

BUILD_ARGS=(docker build --platform linux/amd64 -f "$REPO_ROOT/Dockerfile.windows" -t "$TAG")
if [[ -n "$TARGET" ]]; then
    BUILD_ARGS+=(--target "$TARGET")
fi
BUILD_ARGS+=("$REPO_ROOT")

echo "=== Building Windows/Wine image: $TAG ==="
"${BUILD_ARGS[@]}"
