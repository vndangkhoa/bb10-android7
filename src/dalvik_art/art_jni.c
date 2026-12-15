#include "art_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Portable JNI 1.6 ABI-compatible types (exact 233-slot JNINativeInterface & 8-slot JNIInvokeInterface) */
#define JNI_VERSION_1_6 0x00010006
#define JNI_OK          0
#define JNI_ERR         (-1)
#define JNI_TRUE        1
#define JNI_FALSE       0

typedef uint8_t  jboolean;
typedef int8_t   jbyte;
typedef uint16_t jchar;
typedef int16_t  jshort;
typedef int32_t  jint;
typedef int64_t  jlong;
typedef float    jfloat;
typedef double   jdouble;
typedef jint     jsize;

typedef art_object_t *jobject;
typedef jobject jclass;
typedef jobject jstring;
typedef jobject jarray;
typedef jobject jintArray;
typedef jobject jbyteArray;
typedef jobject jthrowable;

typedef union {
    jboolean z;
    jbyte    b;
    jchar    c;
    jshort   s;
    jint     i;
    jlong    j;
    jfloat   f;
    jdouble  d;
    jobject  l;
} jvalue;

typedef struct {
    char class_desc[192];
    char name[128];
    char sig[256];
} art_jmethod_id_t;

typedef struct {
    char class_desc[192];
    char name[128];
    char sig[64];
} art_jfield_id_t;

typedef art_jmethod_id_t *jmethodID;
typedef art_jfield_id_t  *jfieldID;

typedef struct {
    const char *name;
    const char *signature;
    void *fnPtr;
} JNINativeMethod;

typedef struct art_jni_env art_jni_env_t;
typedef struct art_java_vm art_java_vm_t;

struct art_jni_env {
    void **functions;
    art_vm_t *vm;
    void *fn_table[233];
    art_jmethod_id_t *method_ids;
    size_t method_id_count;
    art_jfield_id_t *field_ids;
    size_t field_id_count;
};

struct art_java_vm {
    void **functions;
    art_vm_t *vm;
    void *fn_table[8];
};

static art_vm_t *env_to_vm(art_jni_env_t *env) {
    return env ? env->vm : NULL;
}

static const char *jclass_desc(jclass clazz) {
    if (!clazz) return "Ljava/lang/Object;";
    if (clazz->kind == ART_OBJ_CLASS) {
        art_value_t nv = art_val_obj(NULL);
        if (art_obj_get_field(clazz, "name", &nv) == 0 && nv.v.l) {
            const char *s = art_obj_get_string(nv.v.l);
            if (s && *s) return s;
        }
    }
    return clazz->class_desc;
}

/* --- JNIEnv Functions --- */

static jint jni_GetVersion(art_jni_env_t *env) {
    (void)env;
    return JNI_VERSION_1_6;
}

static jclass jni_FindClass(art_jni_env_t *env, const char *name) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !name) return NULL;
    char norm[192];
    art_normalize_class_desc(name, norm, sizeof(norm));
    art_object_t *cls = art_vm_new_object(vm, "Ljava/lang/Class;");
    if (cls) {
        cls->kind = ART_OBJ_CLASS;
        art_obj_set_field(cls, "name", art_val_obj(art_vm_new_string(vm, norm)));
    }
    return cls;
}

static jint jni_ThrowNew(art_jni_env_t *env, jclass clazz, const char *msg) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm) return JNI_ERR;
    art_vm_throw(vm, jclass_desc(clazz), msg ? msg : "");
    return JNI_OK;
}

static jthrowable jni_ExceptionOccurred(art_jni_env_t *env) {
    art_vm_t *vm = env_to_vm(env);
    return vm ? vm->pending_exception : NULL;
}

static void jni_ExceptionClear(art_jni_env_t *env) {
    art_vm_t *vm = env_to_vm(env);
    if (vm) vm->pending_exception = NULL;
}

static jboolean jni_ExceptionCheck(art_jni_env_t *env) {
    art_vm_t *vm = env_to_vm(env);
    return (vm && vm->pending_exception != NULL) ? JNI_TRUE : JNI_FALSE;
}

static jobject jni_NewGlobalRef(art_jni_env_t *env, jobject lobj) {
    (void)env;
    return lobj; /* Arena-managed for VM lifetime */
}

static void jni_DeleteGlobalRef(art_jni_env_t *env, jobject gref) {
    (void)env; (void)gref;
}

static void jni_DeleteLocalRef(art_jni_env_t *env, jobject lref) {
    (void)env; (void)lref;
}

static jclass jni_GetObjectClass(art_jni_env_t *env, jobject obj) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !obj) return NULL;
    return jni_FindClass(env, obj->class_desc);
}

static jmethodID jni_GetMethodID(art_jni_env_t *env, jclass clazz,
                                 const char *name, const char *sig) {
    if (!env || !name) return NULL;
    const char *cd = jclass_desc(clazz);
    for (size_t i = 0; i < env->method_id_count; i++) {
        if (strcmp(env->method_ids[i].class_desc, cd) == 0 &&
            strcmp(env->method_ids[i].name, name) == 0 &&
            strcmp(env->method_ids[i].sig, sig ? sig : "") == 0) {
            return &env->method_ids[i];
        }
    }
    if (env->method_id_count >= 256) return NULL;
    art_jmethod_id_t *mid = &env->method_ids[env->method_id_count++];
    snprintf(mid->class_desc, sizeof(mid->class_desc), "%s", cd);
    snprintf(mid->name, sizeof(mid->name), "%s", name);
    snprintf(mid->sig, sizeof(mid->sig), "%s", sig ? sig : "");
    return mid;
}

static int unpack_va_args(const char *sig, va_list ap, art_value_t *out, int max_args) {
    int argc = 0;
    if (!sig || sig[0] != '(') return 0;
    const char *p = sig + 1;
    while (*p && *p != ')' && argc < max_args) {
        char c = *p++;
        if (c == 'J') {
            out[argc++] = art_val_long(va_arg(ap, jlong));
        } else if (c == 'D') {
            out[argc++] = art_val_double(va_arg(ap, double));
        } else if (c == 'F') {
            out[argc++] = art_val_float((float)va_arg(ap, double));
        } else if (c == 'L') {
            while (*p && *p != ';') p++;
            if (*p == ';') p++;
            out[argc++] = art_val_obj(va_arg(ap, jobject));
        } else if (c == '[') {
            while (*p == '[') p++;
            if (*p == 'L') { while (*p && *p != ';') p++; if (*p == ';') p++; }
            else if (*p) p++;
            out[argc++] = art_val_obj(va_arg(ap, jobject));
        } else {
            out[argc++] = art_val_int(va_arg(ap, jint));
        }
    }
    return argc;
}

static jobject jni_CallObjectMethodV(art_jni_env_t *env, jobject obj, jmethodID mid, va_list ap) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !obj || !mid) return NULL;
    art_value_t args[16];
    int argc = unpack_va_args(mid->sig, ap, args, 16);
    art_value_t ret = art_val_obj(NULL);
    art_vm_call_method(vm, obj, mid->name, mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
    return ret.kind == ART_VAL_OBJECT ? ret.v.l : NULL;
}

static jobject jni_CallObjectMethod(art_jni_env_t *env, jobject obj, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jobject r = jni_CallObjectMethodV(env, obj, mid, ap);
    va_end(ap);
    return r;
}

static jint jni_CallIntMethodV(art_jni_env_t *env, jobject obj, jmethodID mid, va_list ap) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !obj || !mid) return 0;
    art_value_t args[16];
    int argc = unpack_va_args(mid->sig, ap, args, 16);
    art_value_t ret = art_val_int(0);
    art_vm_call_method(vm, obj, mid->name, mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
    return ret.v.i;
}

static jint jni_CallIntMethod(art_jni_env_t *env, jobject obj, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jint r = jni_CallIntMethodV(env, obj, mid, ap);
    va_end(ap);
    return r;
}

static jlong jni_CallLongMethodV(art_jni_env_t *env, jobject obj, jmethodID mid, va_list ap) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !obj || !mid) return 0;
    art_value_t args[16];
    int argc = unpack_va_args(mid->sig, ap, args, 16);
    art_value_t ret = art_val_long(0);
    art_vm_call_method(vm, obj, mid->name, mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
    return ret.v.j;
}

static jlong jni_CallLongMethod(art_jni_env_t *env, jobject obj, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jlong r = jni_CallLongMethodV(env, obj, mid, ap);
    va_end(ap);
    return r;
}

static void jni_CallVoidMethodV(art_jni_env_t *env, jobject obj, jmethodID mid, va_list ap) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !obj || !mid) return;
    art_value_t args[16];
    int argc = unpack_va_args(mid->sig, ap, args, 16);
    art_value_t ret = art_val_void();
    art_vm_call_method(vm, obj, mid->name, mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
}

static void jni_CallVoidMethod(art_jni_env_t *env, jobject obj, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jni_CallVoidMethodV(env, obj, mid, ap);
    va_end(ap);
}

static jfieldID jni_GetFieldID(art_jni_env_t *env, jclass clazz, const char *name, const char *sig) {
    if (!env || !name) return NULL;
    const char *cd = jclass_desc(clazz);
    for (size_t i = 0; i < env->field_id_count; i++) {
        if (strcmp(env->field_ids[i].class_desc, cd) == 0 &&
            strcmp(env->field_ids[i].name, name) == 0) {
            return &env->field_ids[i];
        }
    }
    if (env->field_id_count >= 256) return NULL;
    art_jfield_id_t *fid = &env->field_ids[env->field_id_count++];
    snprintf(fid->class_desc, sizeof(fid->class_desc), "%s", cd);
    snprintf(fid->name, sizeof(fid->name), "%s", name);
    snprintf(fid->sig, sizeof(fid->sig), "%s", sig ? sig : "");
    return fid;
}

static jobject jni_GetObjectField(art_jni_env_t *env, jobject obj, jfieldID fid) {
    (void)env;
    if (!obj || !fid) return NULL;
    art_value_t v = art_val_obj(NULL);
    art_obj_get_field(obj, fid->name, &v);
    return v.kind == ART_VAL_OBJECT ? v.v.l : NULL;
}

static jint jni_GetIntField(art_jni_env_t *env, jobject obj, jfieldID fid) {
    (void)env;
    if (!obj || !fid) return 0;
    art_value_t v = art_val_int(0);
    art_obj_get_field(obj, fid->name, &v);
    return v.v.i;
}

static jlong jni_GetLongField(art_jni_env_t *env, jobject obj, jfieldID fid) {
    (void)env;
    if (!obj || !fid) return 0;
    art_value_t v = art_val_long(0);
    art_obj_get_field(obj, fid->name, &v);
    return v.v.j;
}

static void jni_SetObjectField(art_jni_env_t *env, jobject obj, jfieldID fid, jobject val) {
    (void)env;
    if (!obj || !fid) return;
    art_obj_set_field(obj, fid->name, art_val_obj(val));
}

static void jni_SetIntField(art_jni_env_t *env, jobject obj, jfieldID fid, jint val) {
    (void)env;
    if (!obj || !fid) return;
    art_obj_set_field(obj, fid->name, art_val_int(val));
}

static void jni_SetLongField(art_jni_env_t *env, jobject obj, jfieldID fid, jlong val) {
    (void)env;
    if (!obj || !fid) return;
    art_obj_set_field(obj, fid->name, art_val_long(val));
}

static jobject jni_CallStaticObjectMethodV(art_jni_env_t *env, jclass clazz, jmethodID mid, va_list ap) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !mid) return NULL;
    art_value_t args[16];
    int argc = unpack_va_args(mid->sig, ap, args, 16);
    art_value_t ret = art_val_obj(NULL);
    art_vm_call_static(vm, jclass_desc(clazz), mid->name, mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
    return ret.kind == ART_VAL_OBJECT ? ret.v.l : NULL;
}

static jobject jni_CallStaticObjectMethod(art_jni_env_t *env, jclass clazz, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jobject r = jni_CallStaticObjectMethodV(env, clazz, mid, ap);
    va_end(ap);
    return r;
}

static jint jni_CallStaticIntMethodV(art_jni_env_t *env, jclass clazz, jmethodID mid, va_list ap) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !mid) return 0;
    art_value_t args[16];
    int argc = unpack_va_args(mid->sig, ap, args, 16);
    art_value_t ret = art_val_int(0);
    art_vm_call_static(vm, jclass_desc(clazz), mid->name, mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
    return ret.v.i;
}

static jint jni_CallStaticIntMethod(art_jni_env_t *env, jclass clazz, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jint r = jni_CallStaticIntMethodV(env, clazz, mid, ap);
    va_end(ap);
    return r;
}

static void jni_CallStaticVoidMethodV(art_jni_env_t *env, jclass clazz, jmethodID mid, va_list ap) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !mid) return;
    art_value_t args[16];
    int argc = unpack_va_args(mid->sig, ap, args, 16);
    art_value_t ret = art_val_void();
    art_vm_call_static(vm, jclass_desc(clazz), mid->name, mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
}

static void jni_CallStaticVoidMethod(art_jni_env_t *env, jclass clazz, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jni_CallStaticVoidMethodV(env, clazz, mid, ap);
    va_end(ap);
}

static jstring jni_NewStringUTF(art_jni_env_t *env, const char *utf) {
    art_vm_t *vm = env_to_vm(env);
    return vm ? art_vm_new_string(vm, utf ? utf : "") : NULL;
}

static jsize jni_GetStringUTFLength(art_jni_env_t *env, jstring str) {
    (void)env;
    const char *s = art_obj_get_string(str);
    return s ? (jsize)strlen(s) : 0;
}

static const char *jni_GetStringUTFChars(art_jni_env_t *env, jstring str, jboolean *isCopy) {
    (void)env;
    if (isCopy) *isCopy = JNI_FALSE;
    const char *s = art_obj_get_string(str);
    return s ? s : "";
}

static void jni_ReleaseStringUTFChars(art_jni_env_t *env, jstring str, const char *chars) {
    (void)env; (void)str; (void)chars;
}

static jsize jni_GetArrayLength(art_jni_env_t *env, jarray arr) {
    (void)env;
    int32_t len = art_array_length(arr);
    return len >= 0 ? (jsize)len : 0;
}

static jbyteArray jni_NewByteArray(art_jni_env_t *env, jsize len) {
    art_vm_t *vm = env_to_vm(env);
    return vm ? art_vm_new_array(vm, "[B", len) : NULL;
}

static jintArray jni_NewIntArray(art_jni_env_t *env, jsize len) {
    art_vm_t *vm = env_to_vm(env);
    return vm ? art_vm_new_array(vm, "[I", len) : NULL;
}

static jint *jni_GetIntArrayElements(art_jni_env_t *env, jintArray arr, jboolean *isCopy) {
    (void)env;
    if (!arr || arr->kind != ART_OBJ_ARRAY) return NULL;
    jint *buf = (jint *)malloc((size_t)(arr->array_len > 0 ? arr->array_len : 1) * sizeof(jint));
    if (!buf) return NULL;
    for (int32_t i = 0; i < arr->array_len; i++) {
        buf[i] = arr->array_data[i].v.i;
    }
    if (isCopy) *isCopy = JNI_TRUE;
    return buf;
}

static void jni_ReleaseIntArrayElements(art_jni_env_t *env, jintArray arr, jint *elems, jint mode) {
    (void)env;
    if (!elems) return;
    if (arr && arr->kind == ART_OBJ_ARRAY && mode != 2 /* JNI_ABORT */) {
        for (int32_t i = 0; i < arr->array_len; i++) {
            arr->array_data[i] = art_val_int(elems[i]);
        }
    }
    if (mode != 1 /* JNI_COMMIT */) {
        free(elems);
    }
}

static jint jni_RegisterNatives(art_jni_env_t *env, jclass clazz,
                                const JNINativeMethod *methods, jint nMethods) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !clazz || !methods || nMethods < 0) return JNI_ERR;
    const char *cd = jclass_desc(clazz);
    for (jint i = 0; i < nMethods; i++) {
        if (art_vm_register_native_fn(vm, cd, methods[i].name, methods[i].signature,
                                      methods[i].fnPtr) != 0) {
            return JNI_ERR;
        }
    }
    return JNI_OK;
}

static jint jni_UnregisterNatives(art_jni_env_t *env, jclass clazz) {
    (void)env; (void)clazz;
    return JNI_OK;
}

static jint jni_GetJavaVM(art_jni_env_t *env, void **out_jvm) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !out_jvm) return JNI_ERR;
    *out_jvm = vm->java_vm;
    return JNI_OK;
}

/* --- JavaVM Functions --- */

static jint jvm_DestroyJavaVM(art_java_vm_t *jvm) { (void)jvm; return JNI_OK; }
static jint jvm_AttachCurrentThread(art_java_vm_t *jvm, void **penv, void *args) {
    (void)args;
    if (!jvm || !penv) return JNI_ERR;
    *penv = jvm->vm->jni_env;
    return JNI_OK;
}
static jint jvm_DetachCurrentThread(art_java_vm_t *jvm) { (void)jvm; return JNI_OK; }
static jint jvm_GetEnv(art_java_vm_t *jvm, void **penv, jint version) {
    (void)version;
    if (!jvm || !penv) return JNI_ERR;
    *penv = jvm->vm->jni_env;
    return JNI_OK;
}

/* --- Init / Destroy --- */

void art_jni_init(art_vm_t *vm) {
    if (!vm) return;
    art_jni_env_t *env = (art_jni_env_t *)calloc(1, sizeof(art_jni_env_t));
    art_java_vm_t *jvm = (art_java_vm_t *)calloc(1, sizeof(art_java_vm_t));
    if (!env || !jvm) {
        free(env);
        free(jvm);
        return;
    }

    env->vm = vm;
    env->functions = env->fn_table;
    env->method_ids = (art_jmethod_id_t *)calloc(256, sizeof(art_jmethod_id_t));
    env->field_ids = (art_jfield_id_t *)calloc(256, sizeof(art_jfield_id_t));

    /* Exact JNI 1.6 JNINativeInterface slot indices (verified against NDK r22b jni.h) */
    env->fn_table[4]   = (void *)(uintptr_t)jni_GetVersion;
    env->fn_table[6]   = (void *)(uintptr_t)jni_FindClass;
    env->fn_table[14]  = (void *)(uintptr_t)jni_ThrowNew;
    env->fn_table[15]  = (void *)(uintptr_t)jni_ExceptionOccurred;
    env->fn_table[17]  = (void *)(uintptr_t)jni_ExceptionClear;
    env->fn_table[21]  = (void *)(uintptr_t)jni_NewGlobalRef;
    env->fn_table[22]  = (void *)(uintptr_t)jni_DeleteGlobalRef;
    env->fn_table[23]  = (void *)(uintptr_t)jni_DeleteLocalRef;
    env->fn_table[31]  = (void *)(uintptr_t)jni_GetObjectClass;
    env->fn_table[33]  = (void *)(uintptr_t)jni_GetMethodID;
    env->fn_table[34]  = (void *)(uintptr_t)jni_CallObjectMethod;
    env->fn_table[35]  = (void *)(uintptr_t)jni_CallObjectMethodV;
    env->fn_table[49]  = (void *)(uintptr_t)jni_CallIntMethod;
    env->fn_table[50]  = (void *)(uintptr_t)jni_CallIntMethodV;
    env->fn_table[52]  = (void *)(uintptr_t)jni_CallLongMethod;
    env->fn_table[53]  = (void *)(uintptr_t)jni_CallLongMethodV;
    env->fn_table[61]  = (void *)(uintptr_t)jni_CallVoidMethod;
    env->fn_table[62]  = (void *)(uintptr_t)jni_CallVoidMethodV;
    env->fn_table[94]  = (void *)(uintptr_t)jni_GetFieldID;
    env->fn_table[95]  = (void *)(uintptr_t)jni_GetObjectField;
    env->fn_table[100] = (void *)(uintptr_t)jni_GetIntField;
    env->fn_table[101] = (void *)(uintptr_t)jni_GetLongField;
    env->fn_table[104] = (void *)(uintptr_t)jni_SetObjectField;
    env->fn_table[109] = (void *)(uintptr_t)jni_SetIntField;
    env->fn_table[110] = (void *)(uintptr_t)jni_SetLongField;
    env->fn_table[113] = (void *)(uintptr_t)jni_GetMethodID; /* GetStaticMethodID */
    env->fn_table[114] = (void *)(uintptr_t)jni_CallStaticObjectMethod;
    env->fn_table[115] = (void *)(uintptr_t)jni_CallStaticObjectMethodV;
    env->fn_table[129] = (void *)(uintptr_t)jni_CallStaticIntMethod;
    env->fn_table[130] = (void *)(uintptr_t)jni_CallStaticIntMethodV;
    env->fn_table[141] = (void *)(uintptr_t)jni_CallStaticVoidMethod;
    env->fn_table[142] = (void *)(uintptr_t)jni_CallStaticVoidMethodV;
    env->fn_table[167] = (void *)(uintptr_t)jni_NewStringUTF;
    env->fn_table[168] = (void *)(uintptr_t)jni_GetStringUTFLength;
    env->fn_table[169] = (void *)(uintptr_t)jni_GetStringUTFChars;
    env->fn_table[170] = (void *)(uintptr_t)jni_ReleaseStringUTFChars;
    env->fn_table[171] = (void *)(uintptr_t)jni_GetArrayLength;
    env->fn_table[176] = (void *)(uintptr_t)jni_NewByteArray;
    env->fn_table[179] = (void *)(uintptr_t)jni_NewIntArray;
    env->fn_table[187] = (void *)(uintptr_t)jni_GetIntArrayElements;
    env->fn_table[195] = (void *)(uintptr_t)jni_ReleaseIntArrayElements;
    env->fn_table[215] = (void *)(uintptr_t)jni_RegisterNatives;
    env->fn_table[216] = (void *)(uintptr_t)jni_UnregisterNatives;
    env->fn_table[219] = (void *)(uintptr_t)jni_GetJavaVM;
    env->fn_table[228] = (void *)(uintptr_t)jni_ExceptionCheck;

    jvm->vm = vm;
    jvm->functions = jvm->fn_table;
    jvm->fn_table[3] = (void *)(uintptr_t)jvm_DestroyJavaVM;
    jvm->fn_table[4] = (void *)(uintptr_t)jvm_AttachCurrentThread;
    jvm->fn_table[5] = (void *)(uintptr_t)jvm_DetachCurrentThread;
    jvm->fn_table[6] = (void *)(uintptr_t)jvm_GetEnv;
    jvm->fn_table[7] = (void *)(uintptr_t)jvm_AttachCurrentThread;

    vm->jni_env = env;
    vm->java_vm = jvm;
}

void art_jni_destroy(art_vm_t *vm) {
    if (!vm) return;
    for (size_t i = 0; i < vm->native_lib_count; i++) {
        if (vm->native_libs[i].handle) {
            bionic_dlclose(vm->native_libs[i].handle);
        }
    }
    free(vm->native_libs);
    vm->native_libs = NULL;
    vm->native_lib_count = 0;

    if (vm->jni_env) {
        art_jni_env_t *env = (art_jni_env_t *)vm->jni_env;
        free(env->method_ids);
        free(env->field_ids);
        free(env);
        vm->jni_env = NULL;
    }
    free(vm->java_vm);
    vm->java_vm = NULL;
}

void *art_vm_get_jni_env(art_vm_t *vm) {
    return vm ? vm->jni_env : NULL;
}

int art_vm_register_native_fn(art_vm_t *vm,
                              const char *class_name,
                              const char *method_name,
                              const char *method_sig,
                              void *fn_ptr) {
    if (!vm || !class_name || !method_name || !fn_ptr) return -1;
    char norm[192];
    art_normalize_class_desc(class_name, norm, sizeof(norm));

    for (size_t i = 0; i < vm->native_fn_count; i++) {
        if (strcmp(vm->native_fns[i].class_desc, norm) == 0 &&
            strcmp(vm->native_fns[i].method_name, method_name) == 0 &&
            strcmp(vm->native_fns[i].method_sig, method_sig ? method_sig : "") == 0) {
            vm->native_fns[i].fn_ptr = fn_ptr;
            return 0;
        }
    }
    if (vm->native_fn_count >= vm->native_fn_cap) {
        size_t ncap = vm->native_fn_cap ? vm->native_fn_cap * 2 : 16;
        art_native_binding_t *nb = (art_native_binding_t *)realloc(vm->native_fns, ncap * sizeof(art_native_binding_t));
        if (!nb) return -1;
        vm->native_fns = nb;
        vm->native_fn_cap = ncap;
    }
    art_native_binding_t *b = &vm->native_fns[vm->native_fn_count++];
    snprintf(b->class_desc, sizeof(b->class_desc), "%s", norm);
    snprintf(b->method_name, sizeof(b->method_name), "%s", method_name);
    snprintf(b->method_sig, sizeof(b->method_sig), "%s", method_sig ? method_sig : "");
    b->fn_ptr = fn_ptr;
    return 0;
}

typedef jint (*jni_onload_fn_t)(void *jvm, void *reserved);

int art_vm_load_native_library(art_vm_t *vm, const char *lib_name) {
    if (!vm || !lib_name || !*lib_name) return -1;

    /* Already loaded? */
    for (size_t i = 0; i < vm->native_lib_count; i++) {
        if (strcmp(vm->native_libs[i].name, lib_name) == 0) {
            return 0;
        }
    }

    /* On 64-bit host/Docker emu, 32-bit Android ARM/x86 .so cannot be mapped directly into
     * the 64-bit process; fail cleanly so Java try/catch or registered host fns handle it. */
#if defined(__LP64__) || defined(_LP64) || defined(__x86_64__) || defined(__aarch64__)
    {
        char nmsg[192];
        snprintf(nmsg, sizeof(nmsg), "lib%s.so (64-bit host ABI mismatch)", lib_name);
        art_compat_record_missing_native(vm, nmsg);
    }
    art_vm_set_error(vm, "native library '%s' unavailable in 64-bit host process", lib_name);
    return -1;
#else
    char path[640];
    if (strchr(lib_name, '/') != NULL) {
        snprintf(path, sizeof(path), "%s", lib_name);
    } else if (vm->native_lib_dir[0] != '\0') {
        snprintf(path, sizeof(path), "%s/lib%s.so", vm->native_lib_dir, lib_name);
    } else {
        snprintf(path, sizeof(path), "lib%s.so", lib_name);
    }

    char err[256] = {0};
    bionic_handle_t *h = bionic_dlopen(path, err, sizeof(err));
    if (!h) {
        char nmsg[192];
        snprintf(nmsg, sizeof(nmsg), "lib%.60s.so: %.110s", lib_name, err);
        art_compat_record_missing_native(vm, nmsg);
        art_vm_set_error(vm, "bionic_dlopen(%s) failed: %s", path, err);
        return -1;
    }

    if (vm->native_lib_count >= vm->native_lib_cap) {
        size_t ncap = vm->native_lib_cap ? vm->native_lib_cap * 2 : 8;
        art_native_lib_t *nl = (art_native_lib_t *)realloc(vm->native_libs, ncap * sizeof(art_native_lib_t));
        if (!nl) {
            bionic_dlclose(h);
            return -1;
        }
        vm->native_libs = nl;
        vm->native_lib_cap = ncap;
    }
    snprintf(vm->native_libs[vm->native_lib_count].name, 128, "%s", lib_name);
    vm->native_libs[vm->native_lib_count].handle = h;
    vm->native_lib_count++;

    /* Invoke JNI_OnLoad if exported */
    void *onload_sym = bionic_dlsym(h, "JNI_OnLoad");
    if (onload_sym) {
        jni_onload_fn_t fn = (jni_onload_fn_t)(uintptr_t)onload_sym;
        fn(vm->java_vm, NULL);
    }
    return 0;
#endif
}

/* --- JNI Name Mangling & Native Method Dispatch --- */

static void mangle_jni_component(const char *src, char *dst, size_t dst_sz, size_t *pos) {
    for (size_t i = 0; src[i] && *pos + 6 < dst_sz; i++) {
        char c = src[i];
        if (c == '/' || c == '.') {
            dst[(*pos)++] = '_';
        } else if (c == '_') {
            dst[(*pos)++] = '_';
            dst[(*pos)++] = '1';
        } else if (c == ';') {
            dst[(*pos)++] = '_';
            dst[(*pos)++] = '2';
        } else if (c == '[') {
            dst[(*pos)++] = '_';
            dst[(*pos)++] = '3';
        } else if (c == '$') {
            /* Standard JNI mangles '$' as _00024 */
            memcpy(dst + *pos, "_00024", 6);
            *pos += 6;
        } else {
            dst[(*pos)++] = c;
        }
    }
    dst[*pos] = '\0';
}

static void build_jni_symbol(const char *class_desc, const char *method_name,
                             char *out, size_t out_sz) {
    size_t pos = 0;
    if (out_sz < 16) return;
    memcpy(out, "Java_", 5);
    pos = 5;

    /* Strip leading 'L' and trailing ';' */
    char cls_clean[192];
    size_t clen = strlen(class_desc);
    if (clen >= 2 && class_desc[0] == 'L' && class_desc[clen - 1] == ';') {
        size_t copy = clen - 2 < sizeof(cls_clean) - 1 ? clen - 2 : sizeof(cls_clean) - 1;
        memcpy(cls_clean, class_desc + 1, copy);
        cls_clean[copy] = '\0';
    } else {
        snprintf(cls_clean, sizeof(cls_clean), "%s", class_desc);
    }

    mangle_jni_component(cls_clean, out, out_sz, &pos);
    if (pos + 2 < out_sz) out[pos++] = '_';
    mangle_jni_component(method_name, out, out_sz, &pos);
}

static void *resolve_native_fn(art_vm_t *vm, const char *class_desc,
                               const char *method_name, const char *method_sig) {
    /* 1. RegisterNatives / art_vm_register_native_fn table */
    for (size_t i = 0; i < vm->native_fn_count; i++) {
        if (strcmp(vm->native_fns[i].class_desc, class_desc) == 0 &&
            strcmp(vm->native_fns[i].method_name, method_name) == 0) {
            if (!method_sig || !vm->native_fns[i].method_sig[0] ||
                strcmp(vm->native_fns[i].method_sig, method_sig) == 0) {
                return vm->native_fns[i].fn_ptr;
            }
        }
    }

    /* 2. Dynamic lookup via bionic_dlsym across loaded native libraries */
    char sym[384];
    build_jni_symbol(class_desc, method_name, sym, sizeof(sym));
    for (size_t i = 0; i < vm->native_lib_count; i++) {
        void *fn = bionic_dlsym(vm->native_libs[i].handle, sym);
        if (fn) return fn;
    }
    return NULL;
}

static char sig_return_type(const char *sig) {
    if (!sig) return 'V';
    const char *rp = strchr(sig, ')');
    return (rp && rp[1]) ? rp[1] : 'V';
}

int art_jni_invoke_native(art_vm_t *vm,
                          const char *class_desc,
                          const char *method_name,
                          const char *method_sig,
                          art_object_t *this_obj,
                          const art_value_t *args,
                          int arg_count,
                          art_value_t *out_ret) {
    void *fn = resolve_native_fn(vm, class_desc, method_name, method_sig);
    if (!fn) {
        char msg[256];
        snprintf(msg, sizeof(msg), "%s.%s%s", class_desc, method_name, method_sig ? method_sig : "");
        art_compat_record_missing_native(vm, msg);
        art_vm_throw(vm, "Ljava/lang/UnsatisfiedLinkError;", msg);
        return -1;
    }

    art_jni_env_t *env = (art_jni_env_t *)vm->jni_env;
    jobject target = this_obj ? this_obj : jni_FindClass(env, class_desc);
    char rtype = sig_return_type(method_sig);

    /* Portable signature-driven C99 JNI trampoline supporting common signatures cleanly */
    if (rtype == 'V') {
        if (arg_count == 0) {
            ((void (*)(void *, jobject))(uintptr_t)fn)(env, target);
        } else if (arg_count == 1 && args[0].kind == ART_VAL_INT) {
            ((void (*)(void *, jobject, jint))(uintptr_t)fn)(env, target, args[0].v.i);
        } else if (arg_count == 1 && args[0].kind == ART_VAL_OBJECT) {
            ((void (*)(void *, jobject, jobject))(uintptr_t)fn)(env, target, args[0].v.l);
        } else if (arg_count == 2 && args[0].kind == ART_VAL_INT && args[1].kind == ART_VAL_INT) {
            ((void (*)(void *, jobject, jint, jint))(uintptr_t)fn)(env, target, args[0].v.i, args[1].v.i);
        } else {
            ((void (*)(void *, jobject, jobject, jint))(uintptr_t)fn)(
                env, target,
                args[0].kind == ART_VAL_OBJECT ? args[0].v.l : NULL,
                arg_count >= 2 ? args[1].v.i : 0);
        }
        if (out_ret) *out_ret = art_val_void();
        return vm->pending_exception ? -1 : 0;
    }

    if (rtype == 'I' || rtype == 'Z' || rtype == 'B' || rtype == 'C' || rtype == 'S') {
        jint r = 0;
        if (arg_count == 0) {
            r = ((jint (*)(void *, jobject))(uintptr_t)fn)(env, target);
        } else if (arg_count == 1 && args[0].kind == ART_VAL_INT) {
            r = ((jint (*)(void *, jobject, jint))(uintptr_t)fn)(env, target, args[0].v.i);
        } else if (arg_count == 1 && args[0].kind == ART_VAL_OBJECT) {
            r = ((jint (*)(void *, jobject, jobject))(uintptr_t)fn)(env, target, args[0].v.l);
        } else if (arg_count == 2 && args[0].kind == ART_VAL_INT && args[1].kind == ART_VAL_INT) {
            r = ((jint (*)(void *, jobject, jint, jint))(uintptr_t)fn)(env, target, args[0].v.i, args[1].v.i);
        } else if (arg_count == 3 && args[0].kind == ART_VAL_INT &&
                   args[1].kind == ART_VAL_INT && args[2].kind == ART_VAL_INT) {
            r = ((jint (*)(void *, jobject, jint, jint, jint))(uintptr_t)fn)(
                env, target, args[0].v.i, args[1].v.i, args[2].v.i);
        } else if (arg_count == 2 && args[0].kind == ART_VAL_OBJECT && args[1].kind == ART_VAL_INT) {
            r = ((jint (*)(void *, jobject, jobject, jint))(uintptr_t)fn)(
                env, target, args[0].v.l, args[1].v.i);
        } else {
            r = ((jint (*)(void *, jobject, jobject, jobject))(uintptr_t)fn)(
                env, target,
                args[0].kind == ART_VAL_OBJECT ? args[0].v.l : NULL,
                (arg_count >= 2 && args[1].kind == ART_VAL_OBJECT) ? args[1].v.l : NULL);
        }
        if (out_ret) *out_ret = art_val_int(r);
        return vm->pending_exception ? -1 : 0;
    }

    if (rtype == 'J') {
        jlong r = 0;
        if (arg_count == 0) {
            r = ((jlong (*)(void *, jobject))(uintptr_t)fn)(env, target);
        } else if (arg_count == 1 && args[0].kind == ART_VAL_LONG) {
            r = ((jlong (*)(void *, jobject, jlong))(uintptr_t)fn)(env, target, args[0].v.j);
        } else if (arg_count == 2 && args[0].kind == ART_VAL_LONG && args[1].kind == ART_VAL_LONG) {
            r = ((jlong (*)(void *, jobject, jlong, jlong))(uintptr_t)fn)(env, target, args[0].v.j, args[1].v.j);
        } else if (arg_count == 1 && args[0].kind == ART_VAL_INT) {
            r = ((jlong (*)(void *, jobject, jint))(uintptr_t)fn)(env, target, args[0].v.i);
        }
        if (out_ret) *out_ret = art_val_long(r);
        return vm->pending_exception ? -1 : 0;
    }

    if (rtype == 'L' || rtype == '[') {
        jobject r = NULL;
        if (arg_count == 0) {
            r = ((jobject (*)(void *, jobject))(uintptr_t)fn)(env, target);
        } else if (arg_count == 1 && args[0].kind == ART_VAL_INT) {
            r = ((jobject (*)(void *, jobject, jint))(uintptr_t)fn)(env, target, args[0].v.i);
        } else if (arg_count == 1 && args[0].kind == ART_VAL_OBJECT) {
            r = ((jobject (*)(void *, jobject, jobject))(uintptr_t)fn)(env, target, args[0].v.l);
        } else if (arg_count == 2 && args[0].kind == ART_VAL_INT && args[1].kind == ART_VAL_INT) {
            r = ((jobject (*)(void *, jobject, jint, jint))(uintptr_t)fn)(env, target, args[0].v.i, args[1].v.i);
        } else if (arg_count == 2 && args[0].kind == ART_VAL_OBJECT && args[1].kind == ART_VAL_INT) {
            r = ((jobject (*)(void *, jobject, jobject, jint))(uintptr_t)fn)(env, target, args[0].v.l, args[1].v.i);
        } else {
            r = ((jobject (*)(void *, jobject, jobject, jobject))(uintptr_t)fn)(
                env, target,
                args[0].kind == ART_VAL_OBJECT ? args[0].v.l : NULL,
                (arg_count >= 2 && args[1].kind == ART_VAL_OBJECT) ? args[1].v.l : NULL);
        }
        if (out_ret) *out_ret = art_val_obj(r);
        return vm->pending_exception ? -1 : 0;
    }

    art_vm_throw(vm, "Ljava/lang/UnsatisfiedLinkError;", "unsupported JNI return signature");
    return -1;
}
