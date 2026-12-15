#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BBNDK_IMAGE="${BBNDK_IMAGE:-novelprofessor/bbndk:latest}"
BBNDK_ENV="${BBNDK_ENV:-/home/admin/bin/bbndk/bbndk-env_10_3_1_995.sh}"

if [ "$#" -eq 0 ]; then
    echo "Usage: $0 <command...>" >&2
    exit 1
fi

mkdir -p "$REPO_ROOT/build/.bbndk_home"

exec docker run --rm \
    -u "$(id -u):$(id -g)" \
    -e HOME=/work/build/.bbndk_home \
    -v "$REPO_ROOT:/work" \
    -w /work \
    --entrypoint /bin/bash \
    "$BBNDK_IMAGE" \
    -lc "source '$BBNDK_ENV' && $*"
