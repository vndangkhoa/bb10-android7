#!/usr/bin/env bash
set -euo pipefail

# fetch-aosp7.sh - Shallow-clone targeted AOSP 7.1.2 (android-7.1.2_r36) repos into build/aosp7/.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
AOSP_DIR="$REPO_ROOT/build/aosp7"
TAG="${AOSP7_TAG:-android-7.1.2_r36}"
BASE_URL="${AOSP7_BASE_URL:-https://android.googlesource.com}"

mkdir -p "$AOSP_DIR"

clone_repo() {
    local remote_path="$1"
    local local_rel="$2"
    local dest="$AOSP_DIR/$local_rel"

    if [ -d "$dest/.git" ]; then
        echo "[skip] $local_rel already cloned"
        return 0
    fi
    mkdir -p "$(dirname "$dest")"
    echo "[clone] $remote_path ($TAG) -> build/aosp7/$local_rel"
    git clone --depth 1 --branch "$TAG" --single-branch "$BASE_URL/$remote_path" "$dest"
}

clone_repo "platform/system/core"      "system/core"
clone_repo "platform/libnativehelper"  "libnativehelper"
clone_repo "platform/frameworks/native" "frameworks/native"
clone_repo "platform/frameworks/base"   "frameworks/base"
clone_repo "platform/art"               "art"
clone_repo "platform/libcore"           "libcore"
clone_repo "platform/external/lz4"      "external/lz4"
clone_repo "platform/external/dlmalloc" "external/dlmalloc"
clone_repo "platform/external/icu"      "external/icu"
clone_repo "platform/external/fdlibm"   "external/fdlibm"
clone_repo "platform/external/expat"    "external/expat"
clone_repo "platform/external/boringssl" "external/boringssl"
clone_repo "platform/external/conscrypt" "external/conscrypt"
clone_repo "platform/external/okhttp" "external/okhttp"
clone_repo "platform/external/bouncycastle" "external/bouncycastle"
clone_repo "platform/external/apache-xml" "external/apache-xml"
clone_repo "platform/external/sqlite"   "external/sqlite"
clone_repo "platform/external/libpng"   "external/libpng"
clone_repo "platform/external/libjpeg-turbo" "external/libjpeg-turbo"
clone_repo "platform/external/webp"     "external/webp"
clone_repo "platform/external/freetype" "external/freetype"
clone_repo "platform/external/harfbuzz_ng" "external/harfbuzz_ng"
clone_repo "platform/external/giflib"   "external/giflib"
clone_repo "platform/external/skia"     "external/skia"
clone_repo "platform/frameworks/minikin" "frameworks/minikin"
clone_repo "platform/hardware/libhardware" "hardware/libhardware"

echo "DONE: AOSP 7.1.2 ($TAG) sources ready under build/aosp7/"
du -sh "$AOSP_DIR"/*
df -h /mnt/data
