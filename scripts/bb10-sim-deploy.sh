#!/usr/bin/env bash
set -euo pipefail

if [ "$#" -lt 1 ]; then
    echo "Usage: $0 <SIMULATOR_IP> [bar_path] [device_password]" >&2
    exit 1
fi

SIM_IP="$1"
BAR_PATH="${2:-dist/bb10-android7-m1-x86.bar}"
SIM_PASS="${3:-}"

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BBNDK_IMAGE="${BBNDK_IMAGE:-novelprofessor/bbndk:latest}"
BBNDK_ENV="${BBNDK_ENV:-/home/admin/bin/bbndk/bbndk-env_10_3_1_995.sh}"

mkdir -p "$REPO_ROOT/build/.bbndk_home"

PASS_ARGS=""
if [ -n "$SIM_PASS" ]; then
    PASS_ARGS="-password '$SIM_PASS'"
fi

exec docker run --rm \
    --network host \
    -u "$(id -u):$(id -g)" \
    -e HOME=/work/build/.bbndk_home \
    -v "$REPO_ROOT:/work" \
    -w /work \
    --entrypoint /bin/bash \
    "$BBNDK_IMAGE" \
    -lc "source '$BBNDK_ENV' && blackberry-deploy -installApp -launchApp -device '$SIM_IP' $PASS_ARGS -package '$BAR_PATH'"
