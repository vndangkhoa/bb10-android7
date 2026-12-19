#!/usr/bin/env bash
set -euo pipefail

# build-art-compiler.sh - Cross-compile AOSP 7.1.2 ART Optimizing JIT compiler (libart-compiler.so)
# for BB10 QNX ARMv7.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
AOSP="$REPO_ROOT/build/aosp7"
OUT="$REPO_ROOT/build/aosp7-out"
OBJ="$OUT/obj/art-compiler"
GEN="$OUT/gen/art-compiler"
LIB="$OUT/lib"
STRIP="$OUT/stripped"
NINJA_FILE="$OUT/art-compiler.ninja"

if [ ! -d "$AOSP/art/compiler" ]; then
    echo "ERROR: Missing AOSP 7.1.2 art/compiler under $AOSP" >&2
    exit 1
fi

for req in libart.so libqnx_aosp_compat.a libcutils.so liblog.so libbase.so libutils.so libziparchive.so libnativehelper.so libz.so libbionic.so; do
    if [ ! -f "$LIB/$req" ]; then
        echo "ERROR: Missing $LIB/$req. Run ./rooted/aosp7/build-art.sh first." >&2
        exit 1
    fi
done

if [ ! -f "$OUT/obj/art/liblz4.a" ]; then
    echo "ERROR: Missing $OUT/obj/art/liblz4.a. Run ./rooted/aosp7/build-art.sh first." >&2
    exit 1
fi

mkdir -p "$OBJ" "$GEN" "$LIB" "$STRIP"

python3 - "$REPO_ROOT" "$AOSP" "$OUT" "$GEN" "$NINJA_FILE" <<'PY'
import os, subprocess, sys

REPO_ROOT, AOSP, OUT, GEN, NINJA_FILE = sys.argv[1:6]
OBJ = os.path.join(OUT, "obj", "art-compiler")
LIB = os.path.join(OUT, "lib")

CXX_WRAPPER = os.path.join(REPO_ROOT, "rooted/toolchain/qnx-armv7-clang++.sh")
COMPAT_INC = os.path.join(REPO_ROOT, "rooted/qnx_compat/include")
COMPAT_HDR = os.path.join(COMPAT_INC, "qnx_aosp_compat.h")

ART_RT = os.path.join(AOSP, "art/runtime")
ART_COMP = os.path.join(AOSP, "art/compiler")
GEN_OP_PY = os.path.join(AOSP, "art/tools/generate-operator-out.py")

OPERATOR_OUT_HEADERS = [
    "compiled_method.h",
    "dex/compiler_enums.h",
    "dex/dex_to_dex_compiler.h",
    "driver/compiler_driver.h",
    "driver/compiler_options.h",
    "image_writer.h",
    "optimizing/locations.h",
    "utils/arm/constants_arm.h",
]

gen_cc_files = []
for h in OPERATOR_OUT_HEADERS:
    src_h = os.path.join(ART_COMP, h)
    out_cc = os.path.join(GEN, h[:-2] + "_operator_out.cc")
    os.makedirs(os.path.dirname(out_cc), exist_ok=True)
    if not os.path.exists(out_cc) or os.path.getmtime(src_h) > os.path.getmtime(out_cc):
        out_txt = subprocess.check_output([sys.executable, GEN_OP_PY, ART_COMP, src_h], text=True)
        with open(out_cc, "w") as f:
            f.write(out_txt)
    gen_cc_files.append(out_cc)

LIBART_COMPILER_SRCS = [
    "compiled_method.cc",
    "debug/elf_debug_writer.cc",
    "dex/dex_to_dex_compiler.cc",
    "dex/verified_method.cc",
    "dex/verification_results.cc",
    "dex/quick_compiler_callbacks.cc",
    "dex/quick/dex_file_method_inliner.cc",
    "dex/quick/dex_file_to_method_inliner_map.cc",
    "driver/compiled_method_storage.cc",
    "driver/compiler_driver.cc",
    "driver/compiler_options.cc",
    "driver/dex_compilation_unit.cc",
    "linker/buffered_output_stream.cc",
    "linker/file_output_stream.cc",
    "linker/multi_oat_relative_patcher.cc",
    "linker/output_stream.cc",
    "linker/vector_output_stream.cc",
    "linker/relative_patcher.cc",
    "jit/jit_compiler.cc",
    "jni/quick/calling_convention.cc",
    "jni/quick/jni_compiler.cc",
    "optimizing/block_builder.cc",
    "optimizing/bounds_check_elimination.cc",
    "optimizing/builder.cc",
    "optimizing/code_generator.cc",
    "optimizing/code_generator_utils.cc",
    "optimizing/constant_folding.cc",
    "optimizing/dead_code_elimination.cc",
    "optimizing/dex_cache_array_fixups_arm.cc",
    "optimizing/graph_checker.cc",
    "optimizing/graph_visualizer.cc",
    "optimizing/gvn.cc",
    "optimizing/induction_var_analysis.cc",
    "optimizing/induction_var_range.cc",
    "optimizing/inliner.cc",
    "optimizing/instruction_builder.cc",
    "optimizing/instruction_simplifier.cc",
    "optimizing/intrinsics.cc",
    "optimizing/licm.cc",
    "optimizing/load_store_elimination.cc",
    "optimizing/locations.cc",
    "optimizing/nodes.cc",
    "optimizing/optimization.cc",
    "optimizing/optimizing_compiler.cc",
    "optimizing/parallel_move_resolver.cc",
    "optimizing/prepare_for_register_allocation.cc",
    "optimizing/reference_type_propagation.cc",
    "optimizing/register_allocator.cc",
    "optimizing/select_generator.cc",
    "optimizing/sharpening.cc",
    "optimizing/side_effects_analysis.cc",
    "optimizing/ssa_builder.cc",
    "optimizing/ssa_liveness_analysis.cc",
    "optimizing/ssa_phi_elimination.cc",
    "optimizing/stack_map_stream.cc",
    "trampolines/trampoline_compiler.cc",
    "utils/assembler.cc",
    "utils/swap_space.cc",
    "compiler.cc",
    "elf_writer.cc",
    "elf_writer_quick.cc",
    "image_writer.cc",
    "oat_writer.cc",
    # ARM32 codegen
    "jni/quick/arm/calling_convention_arm.cc",
    "linker/arm/relative_patcher_arm_base.cc",
    "linker/arm/relative_patcher_thumb2.cc",
    "optimizing/code_generator_arm.cc",
    "optimizing/instruction_simplifier_arm.cc",
    "optimizing/instruction_simplifier_shared.cc",
    "optimizing/intrinsics_arm.cc",
    "utils/arm/assembler_arm.cc",
    "utils/arm/assembler_arm32.cc",
    "utils/arm/assembler_thumb2.cc",
    "utils/arm/managed_register_arm.cc",
]

ART_INC = " ".join([
    f"-I{COMPAT_INC}",
    f"-I{ART_COMP}",
    f"-I{ART_RT}",
    f"-I{AOSP}/art",
    f"-I{AOSP}/art/disassembler",
    f"-I{AOSP}/art/cmdline",
    f"-I{AOSP}/art/sigchainlib",
    f"-I{AOSP}/external/lz4/lib",
    f"-I{AOSP}/system/core/include",
    f"-I{AOSP}/system/core/base/include",
    f"-I{AOSP}/system/core/libnativebridge/include",
    f"-I{AOSP}/system/core/libnativeloader/include",
    f"-I{AOSP}/system/core/libziparchive/include",
    f"-I{AOSP}/libnativehelper/include",
    f"-I{AOSP}/libnativehelper/include/nativehelper",
    f"-I{AOSP}/libcore/include",
])

ART_DEFS = " ".join([
    "-DNDEBUG",
    "-U__ANDROID__",
    "-DBUILDING_LIBART=1",
    "-DART_DEFAULT_GC_TYPE_IS_CMS=1",
    "-DIMT_SIZE=64",
    "-DART_STACK_OVERFLOW_GAP_arm=8192",
    "-DART_BASE_ADDRESS=0x70000000",
    '-DART_DEFAULT_INSTRUCTION_SET_FEATURES=\\"default\\"',
    "-DART_FRAME_SIZE_LIMIT=1736",
    "-DART_BASE_ADDRESS_MIN_DELTA=-0x1000000",
    "-DART_BASE_ADDRESS_MAX_DELTA=0x1000000",
    "-DART_ENABLE_CODEGEN_arm=1",
    "-fno-rtti",
    "-fPIC",
    "-O2",
    "-g",
    "-fno-strict-aliasing",
    "-Wno-unused-parameter",
    "-Wno-sign-compare",
    "-Wno-deprecated-declarations",
    "-Wno-missing-field-initializers",
    "-Wno-shadow",
    "-Wno-unused-variable",
    "-Wno-unused-function",
    "-Wno-inconsistent-missing-override",
    "-Wno-pragma-pack",
    "-Wno-dtor-typedef",
    f"-include {COMPAT_HDR}",
])

lines = [
    "# Auto-generated by rooted/aosp7/build-art-compiler.sh",
    "ninja_required_version = 1.5",
    "",
    "rule cxx",
    f"  command = {CXX_WRAPPER} -std=c++14 {ART_DEFS} {ART_INC} $cxxflags -c $in -o $out",
    "  description = CXX $out",
    "",
    "rule link_so",
    f"  command = {CXX_WRAPPER} -shared $in $ldflags -o $out",
    "  description = LINK_SO $out",
    "",
]

def obj_for(mod, path):
    safe = path.replace("/", "_").replace(".", "_") + ".o"
    return os.path.join(OBJ, mod, safe)

comp_objs = []
for s in LIBART_COMPILER_SRCS:
    in_p = os.path.join(ART_COMP, s)
    out_p = obj_for("compiler", s)
    os.makedirs(os.path.dirname(out_p), exist_ok=True)
    lines.append(f"build {out_p}: cxx {in_p}")
    comp_objs.append(out_p)

for g in gen_cc_files:
    rel = os.path.relpath(g, GEN)
    out_p = obj_for("gen", rel)
    os.makedirs(os.path.dirname(out_p), exist_ok=True)
    lines.append(f"build {out_p}: cxx {g}")
    comp_objs.append(out_p)

lz4_a = os.path.join(OUT, "obj/art/liblz4.a")
compat_a = os.path.join(LIB, "libqnx_aosp_compat.a")
RPATH_SO = r"-Wl,--enable-new-dtags -Wl,-rpath,'$$ORIGIN:/system/lib:/usr/lib'"

out_so = os.path.join(LIB, "libart-compiler.so")
lines.append(f"build {out_so}: link_so {' '.join(comp_objs)} | {os.path.join(LIB, 'libart.so')} {lz4_a} {compat_a}")
lines.append(f"  ldflags = -Wl,-soname,libart-compiler.so {RPATH_SO} -L{LIB} -lart -lcutils -llog -lbase -lutils -lziparchive -lnativehelper -lz -lbionic -lsocket {lz4_a} {compat_a} -lm")

with open(NINJA_FILE, "w") as f:
    f.write("\n".join(lines) + "\n")
print(f"Generated {NINJA_FILE} ({len(comp_objs)} compiler objs)")
PY

NPROC=$(nproc 2>/dev/null || echo 4)
echo "=== Building libart-compiler.so with ninja -j$NPROC ==="
ninja -j"$NPROC" -k 0 -f "$NINJA_FILE"

"$REPO_ROOT/scripts/bbndk-run.sh" 'ntoarmv7-strip -s build/aosp7-out/lib/libart-compiler.so -o build/aosp7-out/stripped/libart-compiler.so'

echo "=== Verifying JIT exports & UND symbols ==="
readelf -d "$STRIP/libart-compiler.so" | grep NEEDED || true
readelf -Ws "$STRIP/libart-compiler.so" | grep -E "jit_load|jit_unload|jit_compile_method|jit_types_loaded" || true
readelf -Ws "$STRIP/libart-compiler.so" | grep "NOTYPE  GLOBAL DEFAULT  UND" | head -n 30 || true
ls -lh "$LIB/libart-compiler.so" "$STRIP/libart-compiler.so"
