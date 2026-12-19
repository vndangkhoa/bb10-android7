#!/usr/bin/env bash
set -euo pipefail

# build-art.sh - Cross-compile AOSP 7.1.2 (android-7.1.2_r36) ART runtime (libart.so)
# + dalvikvm for BB10 QNX ARMv7 (interpreter + POSIX pthread TLS/dlopen bring-up).

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
AOSP="$REPO_ROOT/build/aosp7"
OUT="$REPO_ROOT/build/aosp7-out"
OBJ="$OUT/obj/art"
GEN="$OUT/gen/art"
LIB="$OUT/lib"
BIN="$OUT/bin"
NINJA_FILE="$OUT/art.ninja"

if [ ! -d "$AOSP/art/runtime" ] || [ ! -d "$AOSP/external/lz4" ]; then
    echo "ERROR: Missing AOSP 7.1.2 art/runtime or external/lz4 under $AOSP" >&2
    exit 1
fi

for req in liblog.so libbase.so libcutils.so libutils.so libziparchive.so libnativehelper.so libz.so libbionic.so; do
    if [ ! -f "$LIB/$req" ]; then
        echo "ERROR: Missing $LIB/$req. Run ./rooted/aosp7/build-core.sh first." >&2
        exit 1
    fi
done

mkdir -p "$OBJ" "$GEN" "$LIB" "$BIN"

python3 - "$REPO_ROOT" "$AOSP" "$OUT" "$GEN" "$NINJA_FILE" <<'PY'
import os, subprocess, sys

REPO_ROOT, AOSP, OUT, GEN, NINJA_FILE = sys.argv[1:6]
OBJ = os.path.join(OUT, "obj", "art")
LIB = os.path.join(OUT, "lib")
BIN = os.path.join(OUT, "bin")

CC_WRAPPER = os.path.join(REPO_ROOT, "rooted/toolchain/qnx-armv7-clang.sh")
CXX_WRAPPER = os.path.join(REPO_ROOT, "rooted/toolchain/qnx-armv7-clang++.sh")
ASM_WRAPPER = os.path.join(REPO_ROOT, "rooted/toolchain/qnx-armv7-as.sh")
AR_WRAPPER = os.path.join(REPO_ROOT, "rooted/toolchain/qnx-armv7-ar.sh")

COMPAT_INC = os.path.join(REPO_ROOT, "rooted/qnx_compat/include")
COMPAT_HDR = os.path.join(COMPAT_INC, "qnx_aosp_compat.h")

ART_RT = os.path.join(AOSP, "art/runtime")
GEN_OP_PY = os.path.join(AOSP, "art/tools/generate-operator-out.py")

OPERATOR_OUT_HEADERS = [
    "arch/instruction_set.h",
    "base/allocator.h",
    "base/mutex.h",
    "debugger.h",
    "base/unix_file/fd_file.h",
    "dex_file.h",
    "dex_instruction.h",
    "dex_instruction_utils.h",
    "gc_root.h",
    "gc/allocator_type.h",
    "gc/allocator/rosalloc.h",
    "gc/collector_type.h",
    "gc/collector/gc_type.h",
    "gc/heap.h",
    "gc/space/region_space.h",
    "gc/space/space.h",
    "gc/weak_root_state.h",
    "image.h",
    "instrumentation.h",
    "indirect_reference_table.h",
    "invoke_type.h",
    "jdwp/jdwp.h",
    "jdwp/jdwp_constants.h",
    "lock_word.h",
    "mirror/class.h",
    "oat.h",
    "object_callbacks.h",
    "process_state.h",
    "profiler_options.h",
    "quick/inline_method_analyser.h",
    "runtime.h",
    "stack.h",
    "thread.h",
    "thread_state.h",
    "verifier/method_verifier.h",
]

gen_cc_files = []
for h in OPERATOR_OUT_HEADERS:
    src_h = os.path.join(ART_RT, h)
    out_cc = os.path.join(GEN, h[:-2] + "_operator_out.cc")
    os.makedirs(os.path.dirname(out_cc), exist_ok=True)
    if not os.path.exists(out_cc) or os.path.getmtime(src_h) > os.path.getmtime(out_cc):
        out_txt = subprocess.check_output([sys.executable, GEN_OP_PY, ART_RT, src_h], text=True)
        with open(out_cc, "w") as f:
            f.write(out_txt)
    gen_cc_files.append(out_cc)

LIBART_COMMON_SRCS = [
    "art_field.cc",
    "art_method.cc",
    "atomic.cc",
    "barrier.cc",
    "base/allocator.cc",
    "base/arena_allocator.cc",
    "base/arena_bit_vector.cc",
    "base/bit_vector.cc",
    "base/file_magic.cc",
    "base/hex_dump.cc",
    "base/logging.cc",
    "base/mutex.cc",
    "base/scoped_arena_allocator.cc",
    "base/scoped_flock.cc",
    "base/stringpiece.cc",
    "base/stringprintf.cc",
    "base/time_utils.cc",
    "base/timing_logger.cc",
    "base/unix_file/fd_file.cc",
    "base/unix_file/random_access_file_utils.cc",
    "check_jni.cc",
    "class_linker.cc",
    "class_table.cc",
    "code_simulator_container.cc",
    "common_throws.cc",
    "compiler_filter.cc",
    "debugger.cc",
    "dex_file.cc",
    "dex_file_verifier.cc",
    "dex_instruction.cc",
    "elf_file.cc",
    "fault_handler.cc",
    "gc/allocation_record.cc",
    "gc/allocator/dlmalloc.cc",
    "gc/allocator/rosalloc.cc",
    "gc/accounting/bitmap.cc",
    "gc/accounting/card_table.cc",
    "gc/accounting/heap_bitmap.cc",
    "gc/accounting/mod_union_table.cc",
    "gc/accounting/remembered_set.cc",
    "gc/accounting/space_bitmap.cc",
    "gc/collector/concurrent_copying.cc",
    "gc/collector/garbage_collector.cc",
    "gc/collector/immune_region.cc",
    "gc/collector/immune_spaces.cc",
    "gc/collector/mark_compact.cc",
    "gc/collector/mark_sweep.cc",
    "gc/collector/partial_mark_sweep.cc",
    "gc/collector/semi_space.cc",
    "gc/collector/sticky_mark_sweep.cc",
    "gc/gc_cause.cc",
    "gc/heap.cc",
    "gc/reference_processor.cc",
    "gc/reference_queue.cc",
    "gc/scoped_gc_critical_section.cc",
    "gc/space/bump_pointer_space.cc",
    "gc/space/dlmalloc_space.cc",
    "gc/space/image_space.cc",
    "gc/space/large_object_space.cc",
    "gc/space/malloc_space.cc",
    "gc/space/region_space.cc",
    "gc/space/rosalloc_space.cc",
    "gc/space/space.cc",
    "gc/space/zygote_space.cc",
    "gc/task_processor.cc",
    "hprof/hprof.cc",
    "image.cc",
    "indirect_reference_table.cc",
    "instrumentation.cc",
    "intern_table.cc",
    "interpreter/interpreter.cc",
    "interpreter/interpreter_common.cc",
    "interpreter/interpreter_goto_table_impl.cc",
    "interpreter/interpreter_switch_impl.cc",
    "interpreter/unstarted_runtime.cc",
    "java_vm_ext.cc",
    "jdwp/jdwp_event.cc",
    "jdwp/jdwp_expand_buf.cc",
    "jdwp/jdwp_handler.cc",
    "jdwp/jdwp_main.cc",
    "jdwp/jdwp_request.cc",
    "jdwp/jdwp_socket.cc",
    "jdwp/object_registry.cc",
    "jni_env_ext.cc",
    "jit/debugger_interface.cc",
    "jit/jit.cc",
    "jit/jit_code_cache.cc",
    "jit/offline_profiling_info.cc",
    "jit/profiling_info.cc",
    "jit/profile_saver.cc",
    "lambda/art_lambda_method.cc",
    "lambda/box_table.cc",
    "lambda/closure.cc",
    "lambda/closure_builder.cc",
    "lambda/leaking_allocator.cc",
    "jni_internal.cc",
    "jobject_comparator.cc",
    "linear_alloc.cc",
    "mem_map.cc",
    "memory_region.cc",
    "mirror/abstract_method.cc",
    "mirror/array.cc",
    "mirror/class.cc",
    "mirror/dex_cache.cc",
    "mirror/field.cc",
    "mirror/method.cc",
    "mirror/object.cc",
    "mirror/reference.cc",
    "mirror/stack_trace_element.cc",
    "mirror/string.cc",
    "mirror/throwable.cc",
    "monitor.cc",
    "native_bridge_art_interface.cc",
    "native/dalvik_system_DexFile.cc",
    "native/dalvik_system_VMDebug.cc",
    "native/dalvik_system_VMRuntime.cc",
    "native/dalvik_system_VMStack.cc",
    "native/dalvik_system_ZygoteHooks.cc",
    "native/java_lang_Class.cc",
    "native/java_lang_DexCache.cc",
    "native/java_lang_Object.cc",
    "native/java_lang_String.cc",
    "native/java_lang_StringFactory.cc",
    "native/java_lang_System.cc",
    "native/java_lang_Thread.cc",
    "native/java_lang_Throwable.cc",
    "native/java_lang_VMClassLoader.cc",
    "native/java_lang_ref_FinalizerReference.cc",
    "native/java_lang_ref_Reference.cc",
    "native/java_lang_reflect_AbstractMethod.cc",
    "native/java_lang_reflect_Array.cc",
    "native/java_lang_reflect_Constructor.cc",
    "native/java_lang_reflect_Field.cc",
    "native/java_lang_reflect_Method.cc",
    "native/java_lang_reflect_Proxy.cc",
    "native/java_util_concurrent_atomic_AtomicLong.cc",
    "native/libcore_util_CharsetUtils.cc",
    "native/org_apache_harmony_dalvik_ddmc_DdmServer.cc",
    "native/org_apache_harmony_dalvik_ddmc_DdmVmInternal.cc",
    "native/sun_misc_Unsafe.cc",
    "oat.cc",
    "oat_file.cc",
    "oat_file_assistant.cc",
    "oat_file_manager.cc",
    "oat_quick_method_header.cc",
    "object_lock.cc",
    "offsets.cc",
    "os_linux.cc",
    "parsed_options.cc",
    "primitive.cc",
    "profiler.cc",
    "quick_exception_handler.cc",
    "quick/inline_method_analyser.cc",
    "reference_table.cc",
    "reflection.cc",
    "runtime.cc",
    "runtime_options.cc",
    "signal_catcher.cc",
    "stack.cc",
    "stack_map.cc",
    "thread.cc",
    "thread_list.cc",
    "thread_pool.cc",
    "trace.cc",
    "transaction.cc",
    "type_lookup_table.cc",
    "utf.cc",
    "utils.cc",
    "verifier/instruction_flags.cc",
    "verifier/method_verifier.cc",
    "verifier/reg_type.cc",
    "verifier/reg_type_cache.cc",
    "verifier/register_line.cc",
    "well_known_classes.cc",
    "zip_archive.cc",
    "arch/context.cc",
    "arch/instruction_set.cc",
    "arch/instruction_set_features.cc",
    "arch/memcmp16.cc",
    "arch/arm/instruction_set_features_arm.cc",
    "arch/arm/registers_arm.cc",
    "arch/arm64/instruction_set_features_arm64.cc",
    "arch/arm64/registers_arm64.cc",
    "arch/mips/instruction_set_features_mips.cc",
    "arch/mips/registers_mips.cc",
    "arch/mips64/instruction_set_features_mips64.cc",
    "arch/mips64/registers_mips64.cc",
    "arch/x86/instruction_set_features_x86.cc",
    "arch/x86/registers_x86.cc",
    "arch/x86_64/registers_x86_64.cc",
    "entrypoints/entrypoint_utils.cc",
    "entrypoints/jni/jni_entrypoints.cc",
    "entrypoints/math_entrypoints.cc",
    "entrypoints/quick/quick_alloc_entrypoints.cc",
    "entrypoints/quick/quick_cast_entrypoints.cc",
    "entrypoints/quick/quick_deoptimization_entrypoints.cc",
    "entrypoints/quick/quick_dexcache_entrypoints.cc",
    "entrypoints/quick/quick_field_entrypoints.cc",
    "entrypoints/quick/quick_fillarray_entrypoints.cc",
    "entrypoints/quick/quick_instrumentation_entrypoints.cc",
    "entrypoints/quick/quick_jni_entrypoints.cc",
    "entrypoints/quick/quick_lock_entrypoints.cc",
    "entrypoints/quick/quick_math_entrypoints.cc",
    "entrypoints/quick/quick_thread_entrypoints.cc",
    "entrypoints/quick/quick_throw_entrypoints.cc",
    "entrypoints/quick/quick_trampoline_entrypoints.cc",
    # POSIX / Linux-style runtime hooks (no Bionic TLS/namespaces) + ARM32 arch
    "monitor_linux.cc",
    "runtime_linux.cc",
    "thread_linux.cc",
    "interpreter/mterp/mterp.cc",
    "interpreter/mterp/out/mterp_arm.S",
    "arch/arm/context_arm.cc",
    "arch/arm/entrypoints_init_arm.cc",
    "arch/arm/instruction_set_features_assembly_tests.S",
    "arch/arm/jni_entrypoints_arm.S",
    "arch/arm/memcmp16_arm.S",
    "arch/arm/quick_entrypoints_arm.S",
    "arch/arm/quick_entrypoints_cc_arm.cc",
    "arch/arm/thread_arm.cc",
    "arch/arm/fault_handler_arm.cc",
]

ART_INC = " ".join([
    f"-I{COMPAT_INC}",
    f"-I{ART_RT}",
    f"-I{AOSP}/art",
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

ASM_DEFS = " ".join([
    "-U__ANDROID__",
    "-DART_DEFAULT_GC_TYPE_IS_CMS=1",
    "-DIMT_SIZE=64",
    "-DART_STACK_OVERFLOW_GAP_arm=8192",
    "-D__ASSEMBLY__",
    "-marm",
    "-fPIC",
    f"-I{ART_RT}",
    f"-I{AOSP}/art",
    f"-I{COMPAT_INC}",
])

lines = [
    "# Auto-generated by rooted/aosp7/build-art.sh",
    "ninja_required_version = 1.5",
    "",
    "rule cc",
    f"  command = {CC_WRAPPER} -std=gnu11 -fPIC -O2 -g -Wno-unused-parameter -I{COMPAT_INC} -I{AOSP}/external/lz4/lib -c $in -o $out",
    "  description = CC $out",
    "",
    "rule cxx",
    f"  command = {CXX_WRAPPER} -std=c++14 {ART_DEFS} {ART_INC} $cxxflags -c $in -o $out",
    "  description = CXX $out",
    "",
    "rule asm",
    f"  command = {ASM_WRAPPER} {ASM_DEFS} -c $in -o $out",
    "  description = ASM $out",
    "",
    "rule ar",
    f"  command = rm -f $out && {AR_WRAPPER} rcs $out $in",
    "  description = AR $out",
    "",
    "rule link_so",
    f"  command = {CXX_WRAPPER} -shared $in $ldflags -o $out",
    "  description = LINK_SO $out",
    "",
    "rule link_bin",
    f"  command = {CXX_WRAPPER} $in $ldflags -o $out",
    "  description = LINK_BIN $out",
    "",
]

def obj_for(mod, path):
    safe = path.replace("/", "_").replace(".", "_") + ".o"
    return os.path.join(OBJ, mod, safe)

# Support static archives needed by libart.so
lz4_objs = []
for s in ("lz4.c", "lz4hc.c"):
    in_p = os.path.join(AOSP, "external/lz4/lib", s)
    out_p = obj_for("lz4", s)
    os.makedirs(os.path.dirname(out_p), exist_ok=True)
    lines.append(f"build {out_p}: cc {in_p}")
    lz4_objs.append(out_p)
lz4_a = os.path.join(OUT, "obj/art/liblz4.a")
lines.append(f"build {lz4_a}: ar {' '.join(lz4_objs)}")

nb_in = os.path.join(AOSP, "system/core/libnativebridge/native_bridge.cc")
nb_o = obj_for("deps", "native_bridge.cc")
nl_in = os.path.join(AOSP, "system/core/libnativeloader/native_loader.cpp")
nl_o = obj_for("deps", "native_loader.cpp")
sig_in = os.path.join(AOSP, "art/sigchainlib/sigchain.cc")
sig_o = obj_for("deps", "sigchain.cc")
os.makedirs(os.path.dirname(nb_o), exist_ok=True)
lines.append(f"build {nb_o}: cxx {nb_in}")
lines.append(f"  cxxflags = -I{AOSP}/system/core/libnativebridge/include -fno-rtti")
lines.append(f"build {nl_o}: cxx {nl_in}")
lines.append(f"  cxxflags = -I{AOSP}/system/core/libnativeloader/include -fno-rtti")
lines.append(f"build {sig_o}: cxx {sig_in}")
deps_a = os.path.join(OUT, "obj/art/libart_deps.a")
lines.append(f"build {deps_a}: ar {nb_o} {nl_o}")

art_objs = []
for s in LIBART_COMMON_SRCS:
    in_p = os.path.join(ART_RT, s)
    out_p = obj_for("runtime", s)
    os.makedirs(os.path.dirname(out_p), exist_ok=True)
    if s.endswith(".S"):
        lines.append(f"build {out_p}: asm {in_p}")
    elif s in ("atomic.cc", "arch/arm/context_arm.cc"):
        lines.append(f"build {out_p}: cxx {in_p}")
        lines.append("  cxxflags = -marm")
    else:
        lines.append(f"build {out_p}: cxx {in_p}")
    art_objs.append(out_p)

for g in gen_cc_files:
    rel = os.path.relpath(g, GEN)
    out_p = obj_for("gen", rel)
    os.makedirs(os.path.dirname(out_p), exist_ok=True)
    lines.append(f"build {out_p}: cxx {g}")
    art_objs.append(out_p)

compat_a = os.path.join(LIB, "libqnx_aosp_compat.a")
RPATH_SO = r"-Wl,--enable-new-dtags -Wl,-rpath,'$$ORIGIN:/system/lib'"
RPATH_BIN = r"-Wl,--enable-new-dtags -Wl,-rpath,'$$ORIGIN/../lib:/system/lib'"

libart_so = os.path.join(LIB, "libart.so")
lines.append(f"build {libart_so}: link_so {' '.join(art_objs)} | {lz4_a} {deps_a} {compat_a}")
lines.append(f"  ldflags = -Wl,-soname,libart.so {RPATH_SO} -L{LIB} {deps_a} {lz4_a} -lnativehelper -lziparchive -lutils -lcutils -lbase -llog -lbionic -lz -lsocket {compat_a}")

# dalvikvm binary
dvm_in = os.path.join(AOSP, "art/dalvikvm/dalvikvm.cc")
dvm_o = obj_for("dalvikvm", "dalvikvm.cc")
os.makedirs(os.path.dirname(dvm_o), exist_ok=True)
lines.append(f"build {dvm_o}: cxx {dvm_in}")
dalvikvm_bin = os.path.join(BIN, "dalvikvm")
lines.append(f"build {dalvikvm_bin}: link_bin {dvm_o} | {libart_so} {deps_a} {compat_a}")
lines.append(f"  ldflags = -Wl,--export-dynamic {RPATH_BIN} -L{LIB} {sig_o} -lart -lnativehelper -lcutils -lbase -llog -lbionic {compat_a}")

with open(NINJA_FILE, "w") as f:
    f.write("\n".join(lines) + "\n")
print(f"Generated {NINJA_FILE} ({len(art_objs)} runtime objs)")
PY

NPROC=$(nproc 2>/dev/null || echo 4)
echo "=== Building AOSP 7.1.2 ART runtime + dalvikvm with ninja -j$NPROC ==="
ninja -j"$NPROC" -k 0 -f "$NINJA_FILE"
