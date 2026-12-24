#!/usr/bin/env bash
# Platform-side rendering callbacks required by Android 7 Chromium WebView.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root"
out="$root/build/aosp7-out"
aosp="$root/build/aosp7"
src="$aosp/frameworks/webview/chromium/plat_support"
obj="$out/obj/webview"
lib=libwebviewchromium_plat_support.so
mkdir -p "$obj" "$src" "$out/stripped"
base=https://android.googlesource.com/platform/frameworks/webview/+/android-7.1.2_r36/chromium/plat_support
while read -r checksum file; do
    if [[ ! -e "$src/$file" ]]; then
        curl -fsSL --retry 3 "$base/$file?format=TEXT" | base64 -d > "$obj/$file"
        echo "$checksum  $obj/$file" | sha256sum -c -
        mv "$obj/$file" "$src/$file"
    fi
    echo "$checksum  $src/$file" | sha256sum -c -
done <<'SOURCES'
e50860a5bf9515f2c5acf2f211a97d1b6d8ceeedeb080d33d3c106f01df3bd2e  draw_gl.h
c8b6ec8014aafc7b3ef5fff9e1205a6cd23b0fb0eb0a797fb3e61d9c4457cbce  draw_sw.h
88a91790a727fb27990a1f6fb308a34c13288bf5aa0dbb9a3cc5f54402690597  graphic_buffer_impl.h
fb6b768c6505ebb9643e85c094ffebaf3a1fa5329099f2d604d47c3fcb8eb134  draw_gl_functor.cpp
7d0f25bce64a1e38cfa61eb62615a79bb217413f434f7c1f25fb0ece0acbb1e9  graphic_buffer_impl.cpp
8c86a128b5ba1214ddd7e34550124484a5aeba19d3de5c84b820e8a908b495a6  graphics_utils.cpp
5d2a4507db7701e09658f88f29fd4bc0361d8206de28b90def55c806dcd09f50  jni_entry_point.cpp
SOURCES
cxx="$root/rooted/toolchain/qnx-armv7-clang++.sh"
compat="$root/rooted/qnx_compat/include"
objects=()
for unit in jni_entry_point graphic_buffer_impl graphics_utils draw_gl_functor; do
    "$cxx" -std=gnu++14 -fPIC -fno-rtti -O2 -g -Wno-pragma-pack -Wno-macro-redefined \
        -DANDROID -DNDEBUG -DSK_RELEASE -DHWUI_NEW_OPS=1 -D_GNU_SOURCE \
        -Wno-writable-strings -Wno-inconsistent-missing-override \
        -I"$compat" -include "$compat/qnx_aosp_compat.h" \
        -I"$aosp/frameworks/base/"{include,core/jni/android/graphics,libs/hwui} \
        -I"$aosp/frameworks/native/"{include,opengl/include} \
        -I"$aosp/hardware/libhardware/include" -I"$aosp/system/core/include" \
        -I"$aosp/libnativehelper/include/nativehelper" \
        -I"$aosp/external/skia/include/"{core,config,private,utils,android,effects,gpu,codec,images,ports} \
        -I"$aosp/external/skia/src/core" -c "$src/$unit.cpp" -o "$obj/$unit.o"
    objects+=("$obj/$unit.o")
done
"$cxx" -shared "${objects[@]}" -Wl,-soname,"$lib" -Wl,--enable-new-dtags \
    -Wl,-rpath,'$ORIGIN:/system/lib:/usr/lib' -L"$out/lib" \
    -landroid_runtime -lhwui -lskia -lui -lutils -llog -o "$out/lib/$lib"
scripts/bbndk-run.sh "ntoarmv7-strip -s build/aosp7-out/lib/$lib -o build/aosp7-out/stripped/$lib"
readelf -Ws "$out/stripped/$lib" | grep JNI_OnLoad
