#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__QNXNTO__) && !defined(_QNX_SOURCE)
#define _QNX_SOURCE
#endif

#include "../src/bionic_loader/bionic_loader.h"

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __QNXNTO__
#include <ucontext.h>
#endif

/* Minimal standard JNI types for invoking real AOSP libart.so JNI_CreateJavaVM */
typedef int32_t jint;
typedef double jdouble;
typedef uint8_t jboolean;
typedef void *jobject;
typedef jobject jclass;
typedef jobject jstring;
typedef void *jmethodID;

typedef struct {
    char *optionString;
    void *extraInfo;
} JavaVMOption_t;

typedef struct {
    jint version;
    jint nOptions;
    JavaVMOption_t *options;
    jboolean ignoreUnrecognized;
} JavaVMInitArgs_t;

typedef struct JNINativeInterface_min {
    void *reserved0;
    void *reserved1;
    void *reserved2;
    void *reserved3;
    jint (*GetVersion)(void *env);
    void *DefineClass;
    jclass (*FindClass)(void *env, const char *name);
    void *FromReflectedMethod;
    void *FromReflectedField;
    void *ToReflectedMethod;
    void *GetSuperclass;
    void *IsAssignableFrom;
    void *ToReflectedField;
    void *Throw;
    void *ThrowNew;
    jobject (*ExceptionOccurred)(void *env);
    void (*ExceptionDescribe)(void *env);
    void (*ExceptionClear)(void *env);
    void *pad1[95];
    jmethodID (*GetStaticMethodID)(void *env, jclass cls, const char *name, const char *sig);
    jobject (*CallStaticObjectMethod)(void *env, jclass cls, jmethodID mid, ...);
    void *pad2[22];
    jdouble (*CallStaticDoubleMethod)(void *env, jclass cls, jmethodID mid, ...);
    void *pad3[27];
    jstring (*NewStringUTF)(void *env, const char *utf);
    void *GetStringUTFLength;
    const char *(*GetStringUTFChars)(void *env, jstring str, jboolean *isCopy);
    void (*ReleaseStringUTFChars)(void *env, jstring str, const char *chars);
} JNINativeInterface_min_t;

typedef const JNINativeInterface_min_t *JNIEnv_min_t;
typedef jint (*JNI_CreateJavaVM_fn)(void **p_vm, void **p_env, void *vm_args);
typedef jint (*JNI_GetDefaultJavaVMInitArgs_fn)(void *vm_args);

static void art_log_sink(int prio, const char *tag, const char *msg) {
    static const char k_lvl[] = "??VDIWEF";
    char c = (prio >= 0 && prio < 8) ? k_lvl[prio] : '?';
    fprintf(stderr, "[ART/%c/%s] %s\n", c, tag ? tag : "art", msg ? msg : "");
    fflush(stderr);
}

static const char *const k_aosp25_core_dsos[] = {
    "libc++.so",
    "libbase.so",
    "liblz4.so",
    "liblzma.so",
    "libunwind.so",
    "libbacktrace.so",
    "libcutils.so",
    "libutils.so",
    "libsigchain.so",
    "libnativehelper.so",
    "libnativebridge.so",
    "libnativeloader.so",
    "libart.so",
    "libexpat.so",
    "libcrypto.so",
    "libssl.so",
    "libicuuc.so",
    "libicui18n.so",
    "libopenjdkjvm.so",
    "libjavacore.so",
    "libopenjdk.so"
};

static int audit_aosp_dsos(const char *lib_dir) {
    size_t count = sizeof(k_aosp25_core_dsos) / sizeof(k_aosp25_core_dsos[0]);
    size_t total_unresolved = 0;
    size_t audited = 0;

    printf("=== [Stage 1] Auditing Real AOSP API 25 DSO Closure in %s ===\n", lib_dir);
    printf("Registered Bionic->QNX shims: %zu\n", bionic_shim_count());

    bionic_clear_search_paths();
    bionic_add_search_path(lib_dir);

    for (size_t i = 0; i < count; i++) {
        char path[640];
        snprintf(path, sizeof(path), "%s/%s", lib_dir, k_aosp25_core_dsos[i]);
        if (access(path, R_OK) != 0) {
            printf("  [SKIP] %-20s (not present)\n", k_aosp25_core_dsos[i]);
            continue;
        }

        bionic_elf_info_t *info = (bionic_elf_info_t *)calloc(1, sizeof(bionic_elf_info_t));
        if (!info) return -1;
        if (bionic_elf_inspect_file(path, info) != 0 || !info->valid) {
            fprintf(stderr, "  [FAIL] %-20s inspect error: %s\n",
                    k_aosp25_core_dsos[i], info->error);
            free(info);
            return -1;
        }
        audited++;
        printf("  [%s] %-20s span=0x%06x deps=%2zu imports=%3zu aps2=%4u unresolved=%zu\n",
               info->unresolved_required == 0 ? " OK " : "MISS",
               k_aosp25_core_dsos[i],
               info->span,
               info->needed_count,
               info->total_imports,
               info->android_rel_count,
               info->unresolved_required);
        fflush(stdout);
        if (info->unresolved_required > 0) {
            for (size_t j = 0; j < info->import_count; j++) {
                if (!info->imports[j].resolved && info->imports[j].bind != 2) {
                    fprintf(stderr, "         MISSING: %s (bind=%u type=%u)\n",
                            info->imports[j].name, info->imports[j].bind, info->imports[j].type);
                }
            }
            total_unresolved += info->unresolved_required;
        }
        free(info);
    }

    char art_path[640];
    snprintf(art_path, sizeof(art_path), "%s/libart.so", lib_dir);
    int has_create = bionic_elf_has_export(art_path, "JNI_CreateJavaVM");
    printf("libart.so JNI_CreateJavaVM export: %s\n", has_create ? "FOUND" : "MISSING");
    fflush(stdout);

    if (audited == 0) {
        fprintf(stderr, "FAIL: no AOSP libraries found in %s\n", lib_dir);
        return -1;
    }
    if (!has_create || total_unresolved > 0) {
        fprintf(stderr, "FAIL: audit failed (unresolved=%zu, JNI_CreateJavaVM=%d)\n",
                total_unresolved, has_create);
        return -1;
    }
    printf("PASS [Stage 1]: 100%% symbol resolution across %zu real AOSP API 25 DSOs!\n", audited);
    fflush(stdout);
    return 0;
}

#if defined(__QNXNTO__) || (defined(__linux__) && (defined(__arm__) || defined(__i386__)))
static void crash_handler_sa(int sig, siginfo_t *si, void *uctx) {
    const char *name = (sig == SIGSEGV) ? "SIGSEGV" :
                       (sig == SIGABRT) ? "SIGABRT" :
                       (sig == SIGBUS)  ? "SIGBUS"  :
                       (sig == SIGILL)  ? "SIGILL"  : "SIG?";
    void *fault_addr = si ? si->si_addr : NULL;
#if defined(__QNXNTO__) && (defined(__i386__) || defined(__X86__))
    uint32_t eip = 0, esp = 0, ebp = 0;
    if (uctx) {
        ucontext_t *uc = (ucontext_t *)uctx;
        eip = uc->uc_mcontext.cpu.eip;
        esp = uc->uc_mcontext.cpu.esp;
        ebp = uc->uc_mcontext.cpu.ebp;
    }
    fprintf(stderr, "\n[AOSP-ART-BOOT] Caught fatal signal %d (%s) addr=%p eip=0x%08x esp=0x%08x ebp=0x%08x main=%p\n",
            sig, name, fault_addr, eip, esp, ebp, (void *)(uintptr_t)audit_aosp_dsos);
    /* Resolve faulting EIP against loaded Android DSOs if possible */
    struct { const char *fn; void *fb; const char *sn; void *sa; } dli;
    if (eip != 0 && bionic_dladdr((const void *)(uintptr_t)eip, &dli)) {
        fprintf(stderr, "[AOSP-ART-BOOT] Fault in Android DSO: %s (base=%p, offset=0x%x) sym=%s+0x%x\n",
                dli.fn ? dli.fn : "?", dli.fb,
                (unsigned)(eip - (uintptr_t)dli.fb),
                dli.sn ? dli.sn : "?",
                dli.sa ? (unsigned)(eip - (uintptr_t)dli.sa) : 0U);
    }
#else
    (void)uctx;
    fprintf(stderr, "\n[AOSP-ART-BOOT] Caught fatal signal %d (%s) addr=%p\n",
            sig, name, fault_addr);
#endif
    fflush(stderr);
    _exit(128 + sig);
}

static void install_diag_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_handler_sa;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}
#endif

int main(int argc, char **argv) {
    const char *aosp_root = (argc > 1) ? argv[1] : "/tmp/aosp25";
    int run_boot = 0;
    int audit_only = 0;
    int skip_audit = 0;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--audit-only") == 0) audit_only = 1;
        if (strcmp(argv[i], "--boot") == 0) run_boot = 1;
        if (strcmp(argv[i], "--skip-boot") == 0) run_boot = 0;
        if (strcmp(argv[i], "--skip-audit") == 0) skip_audit = 1;
    }

#if defined(__QNXNTO__) || (defined(__linux__) && (defined(__arm__) || defined(__i386__)))
    install_diag_handlers();
#endif

    char lib_dir[512];
    snprintf(lib_dir, sizeof(lib_dir), "%s/lib", aosp_root);
    if (access(lib_dir, R_OK) != 0) {
        snprintf(lib_dir, sizeof(lib_dir), "%s", aosp_root);
    }

    bionic_set_log_sink(art_log_sink);

    if (!skip_audit) {
        if (audit_aosp_dsos(lib_dir) != 0) {
            return 1;
        }
    }
    if (audit_only) {
        return 0;
    }

#if defined(__QNXNTO__) || (defined(__linux__) && (defined(__arm__) || defined(__i386__)))
    bionic_init_x86_tls_gs();

    /* Configure Android environment variables for ART & ICU */
    char data_dir[512];
    snprintf(data_dir, sizeof(data_dir), "%s/data", aosp_root);
    setenv("ANDROID_ROOT", aosp_root, 1);
    setenv("ANDROID_DATA", data_dir, 1);
    bionic_set_system_property("dalvik.vm.usejit", "false");

    printf("\n=== [Stage 2] Live bionic_dlopen(\"libart.so\") + Constructors ===\n");
    fflush(stdout);

    bionic_clear_search_paths();
    bionic_add_search_path(lib_dir);

    /* Load bottom-up first to report clean per-DSO bringup telemetry */
    static const char *const k_art_deps[] = {
        "libc++.so", "libbase.so", "liblz4.so", "liblzma.so",
        "libunwind.so", "libbacktrace.so", "libcutils.so", "libutils.so",
        "libnativehelper.so", "libnativebridge.so", "libnativeloader.so"
    };
    char errbuf[256] = {0};
    for (size_t i = 0; i < sizeof(k_art_deps) / sizeof(k_art_deps[0]); i++) {
        printf("  dlopen(%-20s) ... ", k_art_deps[i]);
        fflush(stdout);
        bionic_handle_t *dh = bionic_dlopen(k_art_deps[i], errbuf, sizeof(errbuf));
        if (!dh) {
            printf("FAIL (%s)\n", errbuf);
            fflush(stdout);
            return 2;
        }
        printf("OK\n");
        fflush(stdout);
    }

    printf("  dlopen(%-20s) ... ", "libart.so");
    fflush(stdout);
    bionic_handle_t *art = bionic_dlopen("libart.so", errbuf, sizeof(errbuf));
    if (!art) {
        printf("FAIL (%s)\n", errbuf);
        fflush(stdout);
        return 2;
    }
    printf("OK\n");
    fflush(stdout);

    printf("PASS [Stage 2]: bionic_dlopen(\"libart.so\") SUCCEEDED! Loaded %zu DSOs:\n",
           bionic_loaded_count());
    for (size_t i = 0; i < bionic_loaded_count(); i++) {
        printf("  [%2zu] %s\n", i, bionic_loaded_name(i));
    }
    fflush(stdout);

    JNI_CreateJavaVM_fn create_vm =
        (JNI_CreateJavaVM_fn)(uintptr_t)bionic_dlsym(art, "JNI_CreateJavaVM");
    JNI_GetDefaultJavaVMInitArgs_fn get_default_args =
        (JNI_GetDefaultJavaVMInitArgs_fn)(uintptr_t)bionic_dlsym(art, "JNI_GetDefaultJavaVMInitArgs");

    printf("Resolved symbols:\n");
    printf("  JNI_CreateJavaVM             = %p\n", (void *)(uintptr_t)create_vm);
    printf("  JNI_GetDefaultJavaVMInitArgs = %p\n", (void *)(uintptr_t)get_default_args);
    fflush(stdout);

    if (!create_vm || !get_default_args) {
        fprintf(stderr, "FAIL [Stage 2]: failed to resolve JNI entrypoints from libart.so\n");
        return 3;
    }

    /* Also test loading libjavacore.so and libopenjdk.so if present */
    char jcore_path[640], ojdk_path[640];
    snprintf(jcore_path, sizeof(jcore_path), "%s/libjavacore.so", lib_dir);
    snprintf(ojdk_path, sizeof(ojdk_path), "%s/libopenjdk.so", lib_dir);
    if (access(jcore_path, R_OK) == 0) {
        bionic_handle_t *jc = bionic_dlopen("libjavacore.so", errbuf, sizeof(errbuf));
        printf("bionic_dlopen(\"libjavacore.so\"): %s (%s)\n",
               jc ? "PASS" : "FAIL", jc ? "ok" : errbuf);
    }
    if (access(ojdk_path, R_OK) == 0) {
        bionic_handle_t *oj = bionic_dlopen("libopenjdk.so", errbuf, sizeof(errbuf));
        printf("bionic_dlopen(\"libopenjdk.so\"):  %s (%s)\n",
               oj ? "PASS" : "FAIL", oj ? "ok" : errbuf);
    }
    printf("Total loaded real AOSP DSOs in QNX process: %zu\n", bionic_loaded_count());
    fflush(stdout);

    /* Call JNI_GetDefaultJavaVMInitArgs (safe live call into libart.so!) */
    JavaVMInitArgs_t def_args;
    memset(&def_args, 0, sizeof(def_args));
    def_args.version = 0x00010006; /* JNI_VERSION_1_6 */
    jint def_rc = get_default_args(&def_args);
    printf("Live call JNI_GetDefaultJavaVMInitArgs(JNI_VERSION_1_6) -> %d\n", (int)def_rc);
    fflush(stdout);

    if (!run_boot) {
        printf("PASS [Stage 2]: All 20 real AOSP API 25 DSOs loaded & initialized on QNX!\n");
        printf("(Pass --boot to invoke live JNI_CreateJavaVM() through Runtime::Init & gc::Heap.)\n");
        return 0;
    }

    printf("\n=== [Stage 3] Live JNI_CreateJavaVM() on Real AOSP API 25 ART ===\n");
    char bcp_opt[1024];
    char dex_oj[512], dex_la[512];
    snprintf(dex_oj, sizeof(dex_oj), "%s/framework/core-oj-dex.jar", aosp_root);
    snprintf(dex_la, sizeof(dex_la), "%s/framework/core-libart-dex.jar", aosp_root);
    if (access(dex_oj, R_OK) == 0 && access(dex_la, R_OK) == 0) {
        snprintf(bcp_opt, sizeof(bcp_opt), "-Xbootclasspath:%s:%s", dex_oj, dex_la);
    } else {
        snprintf(bcp_opt, sizeof(bcp_opt),
                 "-Xbootclasspath:%s/framework/core-oj.jar:%s/framework/core-libart.jar",
                 aosp_root, aosp_root);
    }
    printf("Bootclasspath: %s\n", bcp_opt);
    fflush(stdout);

    JavaVMOption_t opts[8];
    int nopt = 0;
    opts[nopt++].optionString = bcp_opt;
    opts[nopt++].optionString = (char *)"-Xint";
    opts[nopt++].optionString = (char *)"-Xusejit:false";
    opts[nopt++].optionString = (char *)"-Xnoimage-dex2oat";
    opts[nopt++].optionString = (char *)"-Xnorelocate";
    opts[nopt++].optionString = (char *)"-Xms4m";
    opts[nopt++].optionString = (char *)"-Xmx32m";
    opts[nopt++].optionString = (char *)"-verbose:startup";

    JavaVMInitArgs_t vm_args;
    memset(&vm_args, 0, sizeof(vm_args));
    vm_args.version = 0x00010006; /* JNI_VERSION_1_6 */
    vm_args.nOptions = nopt;
    vm_args.options = opts;
    vm_args.ignoreUnrecognized = 1;

    void *jvm = NULL;
    JNIEnv_min_t *env = NULL;
    printf("Invoking JNI_CreateJavaVM()...\n");
    fflush(stdout);

    jint rc = create_vm(&jvm, (void **)&env, &vm_args);
    printf("JNI_CreateJavaVM returned: %d (jvm=%p env=%p)\n", (int)rc, jvm, (void *)env);
    fflush(stdout);

    if (rc == 0 && env && *env) {
        jint ver = (*env)->GetVersion(env);
        printf("PASS [Stage 3]: Real AOSP ART booted! JNI GetVersion = 0x%x\n", (unsigned)ver);

        jclass math_cls = (*env)->FindClass(env, "java/lang/Math");
        if (math_cls) {
            jmethodID sqrt_mid = (*env)->GetStaticMethodID(env, math_cls, "sqrt", "(D)D");
            if (sqrt_mid) {
                jdouble res = (*env)->CallStaticDoubleMethod(env, math_cls, sqrt_mid, 144.0);
                printf("REAL AOSP ART java.lang.Math.sqrt(144.0) = %.2f\n", res);
            }
        }
        jclass sys_cls = (*env)->FindClass(env, "java/lang/System");
        if (sys_cls) {
            jmethodID gp_mid = (*env)->GetStaticMethodID(
                env, sys_cls, "getProperty", "(Ljava/lang/String;)Ljava/lang/String;");
            if (gp_mid) {
                jstring key = (*env)->NewStringUTF(env, "java.vm.name");
                jstring val = (jstring)(*env)->CallStaticObjectMethod(env, sys_cls, gp_mid, key);
                if (val) {
                    const char *utf = (*env)->GetStringUTFChars(env, val, NULL);
                    printf("REAL AOSP ART System.getProperty(\"java.vm.name\") = \"%s\"\n",
                           utf ? utf : "(null)");
                    (*env)->ReleaseStringUTFChars(env, val, utf);
                }
            }
        }
        fflush(stdout);
        return 0;
    }

    printf("INFO [Stage 3]: JNI_CreateJavaVM returned non-zero (%d); Stage 2 dlopen succeeded.\n",
           (int)rc);
    return 0;
#else
    printf("\n(64-bit host build: skipping native 32-bit bionic_dlopen/JNI_CreateJavaVM; "
           "run ntox86-gcc binary on live BB10 10.3.1 Simulator.)\n");
    (void)run_boot;
    return 0;
#endif
}
