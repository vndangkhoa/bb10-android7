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
typedef jobject jbooleanArray;
typedef jobject jcharArray;
typedef jobject jshortArray;
typedef jobject jlongArray;
typedef jobject jfloatArray;
typedef jobject jdoubleArray;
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

static void jni_ExceptionDescribe(art_jni_env_t *env) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !vm->pending_exception) return;
    if (getenv("ART_TRACE_EXC")) {
        art_value_t msgv = art_val_obj(NULL);
        (void)art_obj_get_field(vm->pending_exception, "detailMessage", &msgv);
        const char *m = msgv.v.l ? art_obj_get_string(msgv.v.l) : "";
        fprintf(stderr, "[JNI ExceptionDescribe] %s: %s\n",
                vm->pending_exception->class_desc, m ? m : "");
    }
    vm->pending_exception = NULL;
}

static jint jni_PushLocalFrame(art_jni_env_t *env, jint capacity) {
    (void)env; (void)capacity;
    return JNI_OK;
}

static jobject jni_PopLocalFrame(art_jni_env_t *env, jobject result) {
    (void)env;
    return result;
}

static jint jni_EnsureLocalCapacity(art_jni_env_t *env, jint capacity) {
    (void)env; (void)capacity;
    return JNI_OK;
}

static jboolean jni_IsInstanceOf(art_jni_env_t *env, jobject obj, jclass clazz) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !obj) return JNI_TRUE;
    return art_obj_is_instance_of(vm, obj, jclass_desc(clazz)) ? JNI_TRUE : JNI_FALSE;
}

static const char *jni_super_desc(art_vm_t *vm, const char *desc) {
    if (!vm || !desc || !*desc) return NULL;
    if (strcmp(desc, "Ljava/lang/Object;") == 0 || desc[1] == '\0') return NULL;
    dex_class_def_t *cd = art_vm_find_class_def(vm, desc);
    if (!cd) cd = art_vm_find_boot_class_def(vm, desc);
    if (cd && cd->super_desc && cd->super_desc[0] != '\0') return cd->super_desc;
    return "Ljava/lang/Object;";
}

static jclass jni_GetSuperclass(art_jni_env_t *env, jclass clazz) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !clazz) return NULL;
    const char *sup = jni_super_desc(vm, jclass_desc(clazz));
    return sup ? jni_FindClass(env, sup) : NULL;
}

static jboolean jni_IsAssignableFrom(art_jni_env_t *env, jclass sub, jclass sup) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !sub || !sup) return JNI_FALSE;
    const char *sub_cd = jclass_desc(sub);
    const char *sup_cd = jclass_desc(sup);
    if (strcmp(sub_cd, sup_cd) == 0 || strcmp(sup_cd, "Ljava/lang/Object;") == 0) return JNI_TRUE;
    const char *cur = sub_cd;
    for (int i = 0; i < 16 && cur; i++) {
        if (strcmp(cur, sup_cd) == 0) return JNI_TRUE;
        dex_class_def_t *cd = art_vm_find_class_def(vm, cur);
        if (!cd) cd = art_vm_find_boot_class_def(vm, cur);
        if (cd) {
            (void)dex_ensure_class_loaded(cd);
            for (size_t k = 0; k < cd->interface_count; k++) {
                if (cd->interfaces[k] && strcmp(cd->interfaces[k], sup_cd) == 0) return JNI_TRUE;
            }
        }
        cur = jni_super_desc(vm, cur);
    }
    return JNI_FALSE;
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
    if (env->method_id_count >= 512) return NULL;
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

static int unpack_jvalue_args(const char *sig, const jvalue *jargs, art_value_t *out, int max_args) {
    int argc = 0;
    if (!sig || sig[0] != '(' || !jargs) return 0;
    const char *p = sig + 1;
    while (*p && *p != ')' && argc < max_args) {
        char c = *p++;
        const jvalue jv = jargs[argc];
        if (c == 'J') {
            out[argc++] = art_val_long(jv.j);
        } else if (c == 'D') {
            out[argc++] = art_val_double(jv.d);
        } else if (c == 'F') {
            out[argc++] = art_val_float(jv.f);
        } else if (c == 'L' || c == '[') {
            if (c == '[') { while (*p == '[') p++; }
            if (c == 'L' || *p == 'L') { while (*p && *p != ';') p++; if (*p == ';') p++; }
            else if (c == '[' && *p) p++;
            out[argc++] = art_val_obj(jv.l);
        } else if (c == 'Z') {
            out[argc++] = art_val_int(jv.z ? 1 : 0);
        } else if (c == 'B') {
            out[argc++] = art_val_int((jint)jv.b);
        } else if (c == 'C') {
            out[argc++] = art_val_int((jint)jv.c);
        } else if (c == 'S') {
            out[argc++] = art_val_int((jint)jv.s);
        } else {
            out[argc++] = art_val_int(jv.i);
        }
    }
    return argc;
}

static art_value_t jni_call_instance_a(art_jni_env_t *env, jobject obj, jmethodID mid,
                                       const jvalue *jargs, art_value_t def) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !obj || !mid) return def;
    art_value_t args[16];
    int argc = unpack_jvalue_args(mid->sig, jargs, args, 16);
    art_value_t ret = def;
    art_vm_call_method(vm, obj, mid->name, mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
    return ret;
}

static art_value_t jni_call_static_a(art_jni_env_t *env, jclass clazz, jmethodID mid,
                                     const jvalue *jargs, art_value_t def) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !mid) return def;
    art_value_t args[16];
    int argc = unpack_jvalue_args(mid->sig, jargs, args, 16);
    art_value_t ret = def;
    art_vm_call_static(vm, jclass_desc(clazz), mid->name, mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
    return ret;
}

static jobject jni_NewObjectA(art_jni_env_t *env, jclass clazz, jmethodID mid, const jvalue *jargs) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !clazz) return NULL;
    art_object_t *obj = art_vm_new_object(vm, jclass_desc(clazz));
    if (!obj) return NULL;
    if (mid) {
        art_value_t args[16];
        int argc = unpack_jvalue_args(mid->sig, jargs, args, 16);
        art_value_t ret = art_val_void();
        art_vm_call_method(vm, obj, mid->name[0] ? mid->name : "<init>",
                           mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
    }
    return obj;
}

static jobject jni_CallObjectMethodA(art_jni_env_t *env, jobject obj, jmethodID mid, const jvalue *a) {
    art_value_t r = jni_call_instance_a(env, obj, mid, a, art_val_obj(NULL));
    return r.kind == ART_VAL_OBJECT ? r.v.l : NULL;
}
static jboolean jni_CallBooleanMethodA(art_jni_env_t *env, jobject obj, jmethodID mid, const jvalue *a) {
    return jni_call_instance_a(env, obj, mid, a, art_val_int(0)).v.i ? JNI_TRUE : JNI_FALSE;
}
static jint jni_CallIntMethodA(art_jni_env_t *env, jobject obj, jmethodID mid, const jvalue *a) {
    return jni_call_instance_a(env, obj, mid, a, art_val_int(0)).v.i;
}
static jlong jni_CallLongMethodA(art_jni_env_t *env, jobject obj, jmethodID mid, const jvalue *a) {
    return jni_call_instance_a(env, obj, mid, a, art_val_long(0)).v.j;
}
static jfloat jni_CallFloatMethodA(art_jni_env_t *env, jobject obj, jmethodID mid, const jvalue *a) {
    return jni_call_instance_a(env, obj, mid, a, art_val_float(0.0f)).v.f;
}
static jdouble jni_CallDoubleMethodA(art_jni_env_t *env, jobject obj, jmethodID mid, const jvalue *a) {
    return jni_call_instance_a(env, obj, mid, a, art_val_double(0.0)).v.d;
}
static void jni_CallVoidMethodA(art_jni_env_t *env, jobject obj, jmethodID mid, const jvalue *a) {
    (void)jni_call_instance_a(env, obj, mid, a, art_val_void());
}

static jobject jni_CallStaticObjectMethodA(art_jni_env_t *env, jclass clazz, jmethodID mid, const jvalue *a) {
    art_value_t r = jni_call_static_a(env, clazz, mid, a, art_val_obj(NULL));
    return r.kind == ART_VAL_OBJECT ? r.v.l : NULL;
}
static jboolean jni_CallStaticBooleanMethodA(art_jni_env_t *env, jclass clazz, jmethodID mid, const jvalue *a) {
    return jni_call_static_a(env, clazz, mid, a, art_val_int(0)).v.i ? JNI_TRUE : JNI_FALSE;
}
static jint jni_CallStaticIntMethodA(art_jni_env_t *env, jclass clazz, jmethodID mid, const jvalue *a) {
    return jni_call_static_a(env, clazz, mid, a, art_val_int(0)).v.i;
}
static jlong jni_CallStaticLongMethodA(art_jni_env_t *env, jclass clazz, jmethodID mid, const jvalue *a) {
    return jni_call_static_a(env, clazz, mid, a, art_val_long(0)).v.j;
}
static jfloat jni_CallStaticFloatMethodV(art_jni_env_t *env, jclass clazz, jmethodID mid, va_list ap) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !mid) return 0.0f;
    art_value_t args[16];
    int argc = unpack_va_args(mid->sig, ap, args, 16);
    art_value_t ret = art_val_float(0.0f);
    art_vm_call_static(vm, jclass_desc(clazz), mid->name, mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
    return ret.v.f;
}
static jfloat jni_CallStaticFloatMethod(art_jni_env_t *env, jclass clazz, jmethodID mid, ...) {
    va_list ap; va_start(ap, mid); jfloat r = jni_CallStaticFloatMethodV(env, clazz, mid, ap); va_end(ap); return r;
}
static jfloat jni_CallStaticFloatMethodA(art_jni_env_t *env, jclass clazz, jmethodID mid, const jvalue *a) {
    return jni_call_static_a(env, clazz, mid, a, art_val_float(0.0f)).v.f;
}
static jdouble jni_CallStaticDoubleMethodV(art_jni_env_t *env, jclass clazz, jmethodID mid, va_list ap) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !mid) return 0.0;
    art_value_t args[16];
    int argc = unpack_va_args(mid->sig, ap, args, 16);
    art_value_t ret = art_val_double(0.0);
    art_vm_call_static(vm, jclass_desc(clazz), mid->name, mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
    return ret.v.d;
}
static jdouble jni_CallStaticDoubleMethod(art_jni_env_t *env, jclass clazz, jmethodID mid, ...) {
    va_list ap; va_start(ap, mid); jdouble r = jni_CallStaticDoubleMethodV(env, clazz, mid, ap); va_end(ap); return r;
}
static jdouble jni_CallStaticDoubleMethodA(art_jni_env_t *env, jclass clazz, jmethodID mid, const jvalue *a) {
    return jni_call_static_a(env, clazz, mid, a, art_val_double(0.0)).v.d;
}
static void jni_CallStaticVoidMethodA(art_jni_env_t *env, jclass clazz, jmethodID mid, const jvalue *a) {
    (void)jni_call_static_a(env, clazz, mid, a, art_val_void());
}

static jobject jni_NewObjectV(art_jni_env_t *env, jclass clazz, jmethodID mid, va_list ap) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !clazz) return NULL;
    const char *cd = jclass_desc(clazz);
    art_object_t *obj = art_vm_new_object(vm, cd);
    if (!obj) return NULL;
    if (mid) {
        art_value_t args[16];
        int argc = unpack_va_args(mid->sig, ap, args, 16);
        art_value_t ret = art_val_void();
        art_vm_call_method(vm, obj, mid->name[0] ? mid->name : "<init>",
                           mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
    }
    return obj;
}

static jobject jni_NewObject(art_jni_env_t *env, jclass clazz, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jobject r = jni_NewObjectV(env, clazz, mid, ap);
    va_end(ap);
    return r;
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
    if (env->field_id_count >= 512) return NULL;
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

static jfieldID jni_GetStaticFieldID(art_jni_env_t *env, jclass clazz, const char *name, const char *sig) {
    return jni_GetFieldID(env, clazz, name, sig);
}

static jobject jni_GetStaticObjectField(art_jni_env_t *env, jclass clazz, jfieldID fid) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !clazz || !fid) return NULL;
    art_value_t v = art_val_obj(NULL);
    (void)art_vm_get_static_field(vm, jclass_desc(clazz), fid->name, &v);
    return v.kind == ART_VAL_OBJECT ? v.v.l : NULL;
}

static jint jni_GetStaticIntField(art_jni_env_t *env, jclass clazz, jfieldID fid) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !clazz || !fid) return 0;
    art_value_t v = art_val_int(0);
    (void)art_vm_get_static_field(vm, jclass_desc(clazz), fid->name, &v);
    return v.v.i;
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

static jobject jni_NewObjectArray(art_jni_env_t *env, jsize len, jclass elemCls, jobject init) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm) return NULL;
    const char *cd = elemCls ? jclass_desc(elemCls) : "Ljava/lang/Object;";
    char arr_desc[200];
    snprintf(arr_desc, sizeof(arr_desc), "[%s", cd);
    art_object_t *arr = art_vm_new_array(vm, arr_desc, len);
    if (arr && init) {
        for (int32_t i = 0; i < arr->array_len; i++) {
            arr->array_data[i] = art_val_obj(init);
        }
    }
    return arr;
}

static jobject jni_GetObjectArrayElement(art_jni_env_t *env, jobject arr, jsize idx) {
    art_vm_t *vm = env_to_vm(env);
    if (!arr || arr->kind != ART_OBJ_ARRAY || idx < 0 || idx >= arr->array_len) {
        if (vm && (!arr || idx < 0 || idx >= arr->array_len)) {
            art_vm_throw(vm, "Ljava/lang/ArrayIndexOutOfBoundsException;", "array index");
        }
        return NULL;
    }
    return arr->array_data[idx].v.l;
}

static void jni_SetObjectArrayElement(art_jni_env_t *env, jobject arr, jsize idx, jobject val) {
    art_vm_t *vm = env_to_vm(env);
    if (!arr || arr->kind != ART_OBJ_ARRAY || idx < 0 || idx >= arr->array_len) {
        if (vm) art_vm_throw(vm, "Ljava/lang/ArrayIndexOutOfBoundsException;", "array index");
        return;
    }
    arr->array_data[idx] = art_val_obj(val);
}

static size_t jni_prim_elem_size(char pt) {
    if (pt == 'J' || pt == 'D') return 8;
    if (pt == 'I' || pt == 'F') return 4;
    if (pt == 'C' || pt == 'S') return 2;
    return 1;
}

static void jni_copy_array_to_buf(jarray arr, char pt, jsize start, jsize len, void *buf) {
    for (jsize i = 0; i < len; i++) {
        art_value_t v = arr->array_data[start + i];
        if (pt == 'Z') ((jboolean *)buf)[i] = v.v.i ? JNI_TRUE : JNI_FALSE;
        else if (pt == 'B') ((jbyte *)buf)[i] = (jbyte)(v.v.i & 0xFF);
        else if (pt == 'C') ((jchar *)buf)[i] = (jchar)(v.v.i & 0xFFFF);
        else if (pt == 'S') ((jshort *)buf)[i] = (jshort)(v.v.i & 0xFFFF);
        else if (pt == 'I') ((jint *)buf)[i] = v.v.i;
        else if (pt == 'J') ((jlong *)buf)[i] = v.v.j;
        else if (pt == 'F') ((jfloat *)buf)[i] = v.v.f;
        else if (pt == 'D') ((jdouble *)buf)[i] = v.v.d;
    }
}

static void jni_copy_buf_to_array(jarray arr, char pt, jsize start, jsize len, const void *buf) {
    for (jsize i = 0; i < len; i++) {
        if (pt == 'Z') arr->array_data[start + i] = art_val_int(((const jboolean *)buf)[i] ? 1 : 0);
        else if (pt == 'B') arr->array_data[start + i] = art_val_int(((const jbyte *)buf)[i]);
        else if (pt == 'C') arr->array_data[start + i] = art_val_int((int32_t)((const jchar *)buf)[i]);
        else if (pt == 'S') arr->array_data[start + i] = art_val_int((int32_t)((const jshort *)buf)[i]);
        else if (pt == 'I') arr->array_data[start + i] = art_val_int(((const jint *)buf)[i]);
        else if (pt == 'J') arr->array_data[start + i] = art_val_long(((const jlong *)buf)[i]);
        else if (pt == 'F') arr->array_data[start + i] = art_val_float(((const jfloat *)buf)[i]);
        else if (pt == 'D') arr->array_data[start + i] = art_val_double(((const jdouble *)buf)[i]);
    }
}

static void *jni_GetPrimElems(jarray arr, char pt, jboolean *isCopy) {
    if (!arr || arr->kind != ART_OBJ_ARRAY) return NULL;
    size_t cnt = (size_t)(arr->array_len > 0 ? arr->array_len : 1);
    void *buf = malloc(cnt * jni_prim_elem_size(pt));
    if (!buf) return NULL;
    jni_copy_array_to_buf(arr, pt, 0, arr->array_len, buf);
    if (isCopy) *isCopy = JNI_TRUE;
    return buf;
}

static void jni_ReleasePrimElems(jarray arr, char pt, void *elems, jint mode) {
    if (!elems) return;
    if (arr && arr->kind == ART_OBJ_ARRAY && mode != 2 /* JNI_ABORT */) {
        jni_copy_buf_to_array(arr, pt, 0, arr->array_len, elems);
    }
    if (mode != 1 /* JNI_COMMIT */) free(elems);
}

static void jni_GetPrimRegion(art_jni_env_t *env, jarray arr, char pt,
                              jsize start, jsize len, void *buf, const char *tag) {
    art_vm_t *vm = env_to_vm(env);
    if (!arr || arr->kind != ART_OBJ_ARRAY || !buf) return;
    if (start < 0 || len < 0 || start > arr->array_len || len > arr->array_len - start) {
        if (vm) art_vm_throw(vm, "Ljava/lang/ArrayIndexOutOfBoundsException;", tag);
        return;
    }
    jni_copy_array_to_buf(arr, pt, start, len, buf);
}

static void jni_SetPrimRegion(art_jni_env_t *env, jarray arr, char pt,
                              jsize start, jsize len, const void *buf, const char *tag) {
    art_vm_t *vm = env_to_vm(env);
    if (!arr || arr->kind != ART_OBJ_ARRAY || !buf) return;
    if (start < 0 || len < 0 || start > arr->array_len || len > arr->array_len - start) {
        if (vm) art_vm_throw(vm, "Ljava/lang/ArrayIndexOutOfBoundsException;", tag);
        return;
    }
    jni_copy_buf_to_array(arr, pt, start, len, buf);
}

static jboolean *jni_GetBooleanArrayElements(art_jni_env_t *e, jbooleanArray a, jboolean *ic) { (void)e; return (jboolean *)jni_GetPrimElems(a, 'Z', ic); }
static jbyte *jni_GetByteArrayElements(art_jni_env_t *e, jbyteArray a, jboolean *ic) { (void)e; return (jbyte *)jni_GetPrimElems(a, 'B', ic); }
static jchar *jni_GetCharArrayElements(art_jni_env_t *e, jcharArray a, jboolean *ic) { (void)e; return (jchar *)jni_GetPrimElems(a, 'C', ic); }
static jshort *jni_GetShortArrayElements(art_jni_env_t *e, jshortArray a, jboolean *ic) { (void)e; return (jshort *)jni_GetPrimElems(a, 'S', ic); }
static jint *jni_GetIntArrayElements(art_jni_env_t *e, jintArray a, jboolean *ic) { (void)e; return (jint *)jni_GetPrimElems(a, 'I', ic); }
static jlong *jni_GetLongArrayElements(art_jni_env_t *e, jlongArray a, jboolean *ic) { (void)e; return (jlong *)jni_GetPrimElems(a, 'J', ic); }
static jfloat *jni_GetFloatArrayElements(art_jni_env_t *e, jfloatArray a, jboolean *ic) { (void)e; return (jfloat *)jni_GetPrimElems(a, 'F', ic); }
static jdouble *jni_GetDoubleArrayElements(art_jni_env_t *e, jdoubleArray a, jboolean *ic) { (void)e; return (jdouble *)jni_GetPrimElems(a, 'D', ic); }

static void jni_ReleaseBooleanArrayElements(art_jni_env_t *e, jbooleanArray a, jboolean *el, jint m) { (void)e; jni_ReleasePrimElems(a, 'Z', el, m); }
static void jni_ReleaseByteArrayElements(art_jni_env_t *e, jbyteArray a, jbyte *el, jint m) { (void)e; jni_ReleasePrimElems(a, 'B', el, m); }
static void jni_ReleaseCharArrayElements(art_jni_env_t *e, jcharArray a, jchar *el, jint m) { (void)e; jni_ReleasePrimElems(a, 'C', el, m); }
static void jni_ReleaseShortArrayElements(art_jni_env_t *e, jshortArray a, jshort *el, jint m) { (void)e; jni_ReleasePrimElems(a, 'S', el, m); }
static void jni_ReleaseIntArrayElements(art_jni_env_t *e, jintArray a, jint *el, jint m) { (void)e; jni_ReleasePrimElems(a, 'I', el, m); }
static void jni_ReleaseLongArrayElements(art_jni_env_t *e, jlongArray a, jlong *el, jint m) { (void)e; jni_ReleasePrimElems(a, 'J', el, m); }
static void jni_ReleaseFloatArrayElements(art_jni_env_t *e, jfloatArray a, jfloat *el, jint m) { (void)e; jni_ReleasePrimElems(a, 'F', el, m); }
static void jni_ReleaseDoubleArrayElements(art_jni_env_t *e, jdoubleArray a, jdouble *el, jint m) { (void)e; jni_ReleasePrimElems(a, 'D', el, m); }

static void jni_GetBooleanArrayRegion(art_jni_env_t *e, jbooleanArray a, jsize s, jsize l, jboolean *b) { jni_GetPrimRegion(e, a, 'Z', s, l, b, "GetBooleanArrayRegion"); }
static void jni_GetByteArrayRegion(art_jni_env_t *e, jbyteArray a, jsize s, jsize l, jbyte *b) { jni_GetPrimRegion(e, a, 'B', s, l, b, "GetByteArrayRegion"); }
static void jni_GetCharArrayRegion(art_jni_env_t *e, jcharArray a, jsize s, jsize l, jchar *b) { jni_GetPrimRegion(e, a, 'C', s, l, b, "GetCharArrayRegion"); }
static void jni_GetShortArrayRegion(art_jni_env_t *e, jshortArray a, jsize s, jsize l, jshort *b) { jni_GetPrimRegion(e, a, 'S', s, l, b, "GetShortArrayRegion"); }
static void jni_GetIntArrayRegion(art_jni_env_t *e, jintArray a, jsize s, jsize l, jint *b) { jni_GetPrimRegion(e, a, 'I', s, l, b, "GetIntArrayRegion"); }
static void jni_GetLongArrayRegion(art_jni_env_t *e, jlongArray a, jsize s, jsize l, jlong *b) { jni_GetPrimRegion(e, a, 'J', s, l, b, "GetLongArrayRegion"); }
static void jni_GetFloatArrayRegion(art_jni_env_t *e, jfloatArray a, jsize s, jsize l, jfloat *b) { jni_GetPrimRegion(e, a, 'F', s, l, b, "GetFloatArrayRegion"); }
static void jni_GetDoubleArrayRegion(art_jni_env_t *e, jdoubleArray a, jsize s, jsize l, jdouble *b) { jni_GetPrimRegion(e, a, 'D', s, l, b, "GetDoubleArrayRegion"); }

static void jni_SetBooleanArrayRegion(art_jni_env_t *e, jbooleanArray a, jsize s, jsize l, const jboolean *b) { jni_SetPrimRegion(e, a, 'Z', s, l, b, "SetBooleanArrayRegion"); }
static void jni_SetByteArrayRegion(art_jni_env_t *e, jbyteArray a, jsize s, jsize l, const jbyte *b) { jni_SetPrimRegion(e, a, 'B', s, l, b, "SetByteArrayRegion"); }
static void jni_SetCharArrayRegion(art_jni_env_t *e, jcharArray a, jsize s, jsize l, const jchar *b) { jni_SetPrimRegion(e, a, 'C', s, l, b, "SetCharArrayRegion"); }
static void jni_SetShortArrayRegion(art_jni_env_t *e, jshortArray a, jsize s, jsize l, const jshort *b) { jni_SetPrimRegion(e, a, 'S', s, l, b, "SetShortArrayRegion"); }
static void jni_SetIntArrayRegion(art_jni_env_t *e, jintArray a, jsize s, jsize l, const jint *b) { jni_SetPrimRegion(e, a, 'I', s, l, b, "SetIntArrayRegion"); }
static void jni_SetLongArrayRegion(art_jni_env_t *e, jlongArray a, jsize s, jsize l, const jlong *b) { jni_SetPrimRegion(e, a, 'J', s, l, b, "SetLongArrayRegion"); }
static void jni_SetFloatArrayRegion(art_jni_env_t *e, jfloatArray a, jsize s, jsize l, const jfloat *b) { jni_SetPrimRegion(e, a, 'F', s, l, b, "SetFloatArrayRegion"); }
static void jni_SetDoubleArrayRegion(art_jni_env_t *e, jdoubleArray a, jsize s, jsize l, const jdouble *b) { jni_SetPrimRegion(e, a, 'D', s, l, b, "SetDoubleArrayRegion"); }

static char jni_array_prim_type(jarray arr) {
    if (!arr) return 'B';
    const char *ed = arr->elem_desc[0] ? arr->elem_desc : arr->class_desc;
    while (*ed == '[') ed++;
    return *ed ? *ed : 'B';
}

static void *jni_GetPrimitiveArrayCritical(art_jni_env_t *env, jarray arr, jboolean *isCopy) {
    (void)env;
    return jni_GetPrimElems(arr, jni_array_prim_type(arr), isCopy);
}

static void jni_ReleasePrimitiveArrayCritical(art_jni_env_t *env, jarray arr, void *carray, jint mode) {
    (void)env;
    jni_ReleasePrimElems(arr, jni_array_prim_type(arr), carray, mode);
}

static jint jni_Throw(art_jni_env_t *env, jthrowable obj) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !obj) return JNI_ERR;
    vm->pending_exception = obj;
    return JNI_OK;
}

static void jni_FatalError(art_jni_env_t *env, const char *msg) {
    art_vm_t *vm = env_to_vm(env);
    fprintf(stderr, "[JNI FatalError] %s\n", msg ? msg : "");
    if (vm) art_vm_throw(vm, "Ljava/lang/InternalError;", msg ? msg : "JNI FatalError");
}

static jboolean jni_IsSameObject(art_jni_env_t *env, jobject ref1, jobject ref2) {
    (void)env;
    return (ref1 == ref2) ? JNI_TRUE : JNI_FALSE;
}

static jobject jni_NewLocalRef(art_jni_env_t *env, jobject ref) {
    (void)env;
    return ref;
}

static jobject jni_AllocObject(art_jni_env_t *env, jclass clazz) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !clazz) return NULL;
    return art_vm_new_object(vm, jclass_desc(clazz));
}

static jboolean jni_CallBooleanMethodV(art_jni_env_t *env, jobject obj, jmethodID mid, va_list ap) {
    return jni_CallIntMethodV(env, obj, mid, ap) ? JNI_TRUE : JNI_FALSE;
}

static jboolean jni_CallBooleanMethod(art_jni_env_t *env, jobject obj, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jboolean r = jni_CallBooleanMethodV(env, obj, mid, ap);
    va_end(ap);
    return r;
}

static jfloat jni_CallFloatMethodV(art_jni_env_t *env, jobject obj, jmethodID mid, va_list ap) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !obj || !mid) return 0.0f;
    art_value_t args[16];
    int argc = unpack_va_args(mid->sig, ap, args, 16);
    art_value_t ret = art_val_float(0.0f);
    art_vm_call_method(vm, obj, mid->name, mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
    return ret.v.f;
}

static jfloat jni_CallFloatMethod(art_jni_env_t *env, jobject obj, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jfloat r = jni_CallFloatMethodV(env, obj, mid, ap);
    va_end(ap);
    return r;
}

static jdouble jni_CallDoubleMethodV(art_jni_env_t *env, jobject obj, jmethodID mid, va_list ap) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !obj || !mid) return 0.0;
    art_value_t args[16];
    int argc = unpack_va_args(mid->sig, ap, args, 16);
    art_value_t ret = art_val_double(0.0);
    art_vm_call_method(vm, obj, mid->name, mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
    return ret.v.d;
}

static jdouble jni_CallDoubleMethod(art_jni_env_t *env, jobject obj, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jdouble r = jni_CallDoubleMethodV(env, obj, mid, ap);
    va_end(ap);
    return r;
}

static jboolean jni_CallStaticBooleanMethodV(art_jni_env_t *env, jclass clazz, jmethodID mid, va_list ap) {
    return jni_CallStaticIntMethodV(env, clazz, mid, ap) ? JNI_TRUE : JNI_FALSE;
}

static jboolean jni_CallStaticBooleanMethod(art_jni_env_t *env, jclass clazz, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jboolean r = jni_CallStaticBooleanMethodV(env, clazz, mid, ap);
    va_end(ap);
    return r;
}

static jlong jni_CallStaticLongMethodV(art_jni_env_t *env, jclass clazz, jmethodID mid, va_list ap) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !mid) return 0;
    art_value_t args[16];
    int argc = unpack_va_args(mid->sig, ap, args, 16);
    art_value_t ret = art_val_long(0);
    art_vm_call_static(vm, jclass_desc(clazz), mid->name, mid->sig[0] ? mid->sig : NULL, args, argc, &ret);
    return ret.v.j;
}

static jlong jni_CallStaticLongMethod(art_jni_env_t *env, jclass clazz, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jlong r = jni_CallStaticLongMethodV(env, clazz, mid, ap);
    va_end(ap);
    return r;
}

static jboolean jni_GetBooleanField(art_jni_env_t *env, jobject obj, jfieldID fid) {
    return jni_GetIntField(env, obj, fid) ? JNI_TRUE : JNI_FALSE;
}
static jbyte jni_GetByteField(art_jni_env_t *env, jobject obj, jfieldID fid) {
    return (jbyte)jni_GetIntField(env, obj, fid);
}
static jchar jni_GetCharField(art_jni_env_t *env, jobject obj, jfieldID fid) {
    return (jchar)jni_GetIntField(env, obj, fid);
}
static jshort jni_GetShortField(art_jni_env_t *env, jobject obj, jfieldID fid) {
    return (jshort)jni_GetIntField(env, obj, fid);
}
static jfloat jni_GetFloatField(art_jni_env_t *env, jobject obj, jfieldID fid) {
    (void)env;
    if (!obj || !fid) return 0.0f;
    art_value_t v = art_val_float(0.0f);
    art_obj_get_field(obj, fid->name, &v);
    return v.v.f;
}
static jdouble jni_GetDoubleField(art_jni_env_t *env, jobject obj, jfieldID fid) {
    (void)env;
    if (!obj || !fid) return 0.0;
    art_value_t v = art_val_double(0.0);
    art_obj_get_field(obj, fid->name, &v);
    return v.v.d;
}
static void jni_SetBooleanField(art_jni_env_t *env, jobject obj, jfieldID fid, jboolean val) {
    jni_SetIntField(env, obj, fid, val ? 1 : 0);
}
static void jni_SetByteField(art_jni_env_t *env, jobject obj, jfieldID fid, jbyte val) {
    jni_SetIntField(env, obj, fid, (jint)val);
}
static void jni_SetCharField(art_jni_env_t *env, jobject obj, jfieldID fid, jchar val) {
    jni_SetIntField(env, obj, fid, (jint)val);
}
static void jni_SetShortField(art_jni_env_t *env, jobject obj, jfieldID fid, jshort val) {
    jni_SetIntField(env, obj, fid, (jint)val);
}
static void jni_SetFloatField(art_jni_env_t *env, jobject obj, jfieldID fid, jfloat val) {
    (void)env;
    if (!obj || !fid) return;
    art_obj_set_field(obj, fid->name, art_val_float(val));
}
static void jni_SetDoubleField(art_jni_env_t *env, jobject obj, jfieldID fid, jdouble val) {
    (void)env;
    if (!obj || !fid) return;
    art_obj_set_field(obj, fid->name, art_val_double(val));
}

static jboolean jni_GetStaticBooleanField(art_jni_env_t *env, jclass clazz, jfieldID fid) {
    return jni_GetStaticIntField(env, clazz, fid) ? JNI_TRUE : JNI_FALSE;
}
static jlong jni_GetStaticLongField(art_jni_env_t *env, jclass clazz, jfieldID fid) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !clazz || !fid) return 0;
    art_value_t v = art_val_long(0);
    (void)art_vm_get_static_field(vm, jclass_desc(clazz), fid->name, &v);
    return v.v.j;
}
static void jni_SetStaticObjectField(art_jni_env_t *env, jclass clazz, jfieldID fid, jobject val) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !clazz || !fid) return;
    (void)art_vm_set_static_field(vm, jclass_desc(clazz), fid->name, art_val_obj(val));
}
static void jni_SetStaticIntField(art_jni_env_t *env, jclass clazz, jfieldID fid, jint val) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !clazz || !fid) return;
    (void)art_vm_set_static_field(vm, jclass_desc(clazz), fid->name, art_val_int(val));
}
static void jni_SetStaticLongField(art_jni_env_t *env, jclass clazz, jfieldID fid, jlong val) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !clazz || !fid) return;
    (void)art_vm_set_static_field(vm, jclass_desc(clazz), fid->name, art_val_long(val));
}

static jsize jni_GetStringLength(art_jni_env_t *env, jstring str) {
    return jni_GetStringUTFLength(env, str);
}

static void jni_GetStringUTFRegion(art_jni_env_t *env, jstring str, jsize start, jsize len, char *buf) {
    (void)env;
    if (!buf || start < 0 || len < 0) return;
    const char *s = art_obj_get_string(str);
    size_t slen = s ? strlen(s) : 0;
    if ((size_t)start > slen) { buf[0] = '\0'; return; }
    size_t avail = slen - (size_t)start;
    size_t copy = ((size_t)len < avail) ? (size_t)len : avail;
    if (copy > 0) memcpy(buf, s + start, copy);
    buf[copy] = '\0';
}

static jarray jni_NewBooleanArray(art_jni_env_t *env, jsize len) {
    art_vm_t *vm = env_to_vm(env);
    return vm ? art_vm_new_array(vm, "[Z", len) : NULL;
}
static jarray jni_NewCharArray(art_jni_env_t *env, jsize len) {
    art_vm_t *vm = env_to_vm(env);
    return vm ? art_vm_new_array(vm, "[C", len) : NULL;
}
static jarray jni_NewShortArray(art_jni_env_t *env, jsize len) {
    art_vm_t *vm = env_to_vm(env);
    return vm ? art_vm_new_array(vm, "[S", len) : NULL;
}
static jarray jni_NewLongArray(art_jni_env_t *env, jsize len) {
    art_vm_t *vm = env_to_vm(env);
    return vm ? art_vm_new_array(vm, "[J", len) : NULL;
}
static jarray jni_NewFloatArray(art_jni_env_t *env, jsize len) {
    art_vm_t *vm = env_to_vm(env);
    return vm ? art_vm_new_array(vm, "[F", len) : NULL;
}
static jarray jni_NewDoubleArray(art_jni_env_t *env, jsize len) {
    art_vm_t *vm = env_to_vm(env);
    return vm ? art_vm_new_array(vm, "[D", len) : NULL;
}

static jint jni_MonitorEnter(art_jni_env_t *env, jobject obj) { (void)env; (void)obj; return JNI_OK; }
static jint jni_MonitorExit(art_jni_env_t *env, jobject obj) { (void)env; (void)obj; return JNI_OK; }

static jobject jni_NewDirectByteBuffer(art_jni_env_t *env, void *address, jlong capacity) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm) return NULL;
    art_object_t *bb = art_vm_new_object(vm, "Ljava/nio/DirectByteBuffer;");
    if (bb) {
        art_obj_set_field(bb, "__directAddr", art_val_long((int64_t)(uintptr_t)address));
        art_obj_set_field(bb, "__cap", art_val_int((int32_t)capacity));
        art_obj_set_field(bb, "__limit", art_val_int((int32_t)capacity));
        art_obj_set_field(bb, "__pos", art_val_int(0));
    }
    return bb;
}

static void *jni_GetDirectBufferAddress(art_jni_env_t *env, jobject buf) {
    (void)env;
    if (!buf) return NULL;
    art_value_t av = art_val_long(0);
    if (art_obj_get_field(buf, "__directAddr", &av) == 0 && av.v.j != 0) {
        return (void *)(uintptr_t)av.v.j;
    }
    return NULL;
}

static jlong jni_GetDirectBufferCapacity(art_jni_env_t *env, jobject buf) {
    (void)env;
    if (!buf) return -1;
    art_value_t cv = art_val_int(0);
    if (art_obj_get_field(buf, "__cap", &cv) == 0) {
        return (jlong)cv.v.i;
    }
    return -1;
}

static jint jni_GetObjectRefType(art_jni_env_t *env, jobject obj) {
    (void)env;
    return obj ? 1 /* JNILocalRefType */ : 0 /* JNIInvalidRefType */;
}

static jint jni_RegisterNatives(art_jni_env_t *env, jclass clazz,
                                const JNINativeMethod *methods, jint nMethods) {
    art_vm_t *vm = env_to_vm(env);
    if (!vm || !clazz || !methods || nMethods < 0) return JNI_ERR;
    const char *cd = jclass_desc(clazz);
    if (getenv("ART_TRACE_EXC")) {
        fprintf(stderr, "[JNI] RegisterNatives %s (%d methods)\n", cd, (int)nMethods);
    }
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
    env->method_ids = (art_jmethod_id_t *)calloc(512, sizeof(art_jmethod_id_t));
    env->field_ids = (art_jfield_id_t *)calloc(512, sizeof(art_jfield_id_t));

    /* Exact JNI 1.6 JNINativeInterface slot indices (verified against NDK r22b jni.h) */
    env->fn_table[4]   = (void *)(uintptr_t)jni_GetVersion;
    env->fn_table[6]   = (void *)(uintptr_t)jni_FindClass;
    env->fn_table[10]  = (void *)(uintptr_t)jni_GetSuperclass;
    env->fn_table[11]  = (void *)(uintptr_t)jni_IsAssignableFrom;
    env->fn_table[13]  = (void *)(uintptr_t)jni_Throw;
    env->fn_table[14]  = (void *)(uintptr_t)jni_ThrowNew;
    env->fn_table[15]  = (void *)(uintptr_t)jni_ExceptionOccurred;
    env->fn_table[16]  = (void *)(uintptr_t)jni_ExceptionDescribe;
    env->fn_table[17]  = (void *)(uintptr_t)jni_ExceptionClear;
    env->fn_table[18]  = (void *)(uintptr_t)jni_FatalError;
    env->fn_table[19]  = (void *)(uintptr_t)jni_PushLocalFrame;
    env->fn_table[20]  = (void *)(uintptr_t)jni_PopLocalFrame;
    env->fn_table[21]  = (void *)(uintptr_t)jni_NewGlobalRef;
    env->fn_table[22]  = (void *)(uintptr_t)jni_DeleteGlobalRef;
    env->fn_table[23]  = (void *)(uintptr_t)jni_DeleteLocalRef;
    env->fn_table[24]  = (void *)(uintptr_t)jni_IsSameObject;
    env->fn_table[25]  = (void *)(uintptr_t)jni_NewLocalRef;
    env->fn_table[26]  = (void *)(uintptr_t)jni_EnsureLocalCapacity;
    env->fn_table[27]  = (void *)(uintptr_t)jni_AllocObject;
    env->fn_table[28]  = (void *)(uintptr_t)jni_NewObject;
    env->fn_table[29]  = (void *)(uintptr_t)jni_NewObjectV;
    env->fn_table[30]  = (void *)(uintptr_t)jni_NewObjectA;
    env->fn_table[31]  = (void *)(uintptr_t)jni_GetObjectClass;
    env->fn_table[32]  = (void *)(uintptr_t)jni_IsInstanceOf;
    env->fn_table[33]  = (void *)(uintptr_t)jni_GetMethodID;
    env->fn_table[34]  = (void *)(uintptr_t)jni_CallObjectMethod;
    env->fn_table[35]  = (void *)(uintptr_t)jni_CallObjectMethodV;
    env->fn_table[36]  = (void *)(uintptr_t)jni_CallObjectMethodA;
    env->fn_table[37]  = (void *)(uintptr_t)jni_CallBooleanMethod;
    env->fn_table[38]  = (void *)(uintptr_t)jni_CallBooleanMethodV;
    env->fn_table[39]  = (void *)(uintptr_t)jni_CallBooleanMethodA;
    env->fn_table[49]  = (void *)(uintptr_t)jni_CallIntMethod;
    env->fn_table[50]  = (void *)(uintptr_t)jni_CallIntMethodV;
    env->fn_table[51]  = (void *)(uintptr_t)jni_CallIntMethodA;
    env->fn_table[52]  = (void *)(uintptr_t)jni_CallLongMethod;
    env->fn_table[53]  = (void *)(uintptr_t)jni_CallLongMethodV;
    env->fn_table[54]  = (void *)(uintptr_t)jni_CallLongMethodA;
    env->fn_table[55]  = (void *)(uintptr_t)jni_CallFloatMethod;
    env->fn_table[56]  = (void *)(uintptr_t)jni_CallFloatMethodV;
    env->fn_table[57]  = (void *)(uintptr_t)jni_CallFloatMethodA;
    env->fn_table[58]  = (void *)(uintptr_t)jni_CallDoubleMethod;
    env->fn_table[59]  = (void *)(uintptr_t)jni_CallDoubleMethodV;
    env->fn_table[60]  = (void *)(uintptr_t)jni_CallDoubleMethodA;
    env->fn_table[61]  = (void *)(uintptr_t)jni_CallVoidMethod;
    env->fn_table[62]  = (void *)(uintptr_t)jni_CallVoidMethodV;
    env->fn_table[63]  = (void *)(uintptr_t)jni_CallVoidMethodA;
    env->fn_table[94]  = (void *)(uintptr_t)jni_GetFieldID;
    env->fn_table[95]  = (void *)(uintptr_t)jni_GetObjectField;
    env->fn_table[96]  = (void *)(uintptr_t)jni_GetBooleanField;
    env->fn_table[97]  = (void *)(uintptr_t)jni_GetByteField;
    env->fn_table[98]  = (void *)(uintptr_t)jni_GetCharField;
    env->fn_table[99]  = (void *)(uintptr_t)jni_GetShortField;
    env->fn_table[100] = (void *)(uintptr_t)jni_GetIntField;
    env->fn_table[101] = (void *)(uintptr_t)jni_GetLongField;
    env->fn_table[102] = (void *)(uintptr_t)jni_GetFloatField;
    env->fn_table[103] = (void *)(uintptr_t)jni_GetDoubleField;
    env->fn_table[104] = (void *)(uintptr_t)jni_SetObjectField;
    env->fn_table[105] = (void *)(uintptr_t)jni_SetBooleanField;
    env->fn_table[106] = (void *)(uintptr_t)jni_SetByteField;
    env->fn_table[107] = (void *)(uintptr_t)jni_SetCharField;
    env->fn_table[108] = (void *)(uintptr_t)jni_SetShortField;
    env->fn_table[109] = (void *)(uintptr_t)jni_SetIntField;
    env->fn_table[110] = (void *)(uintptr_t)jni_SetLongField;
    env->fn_table[111] = (void *)(uintptr_t)jni_SetFloatField;
    env->fn_table[112] = (void *)(uintptr_t)jni_SetDoubleField;
    env->fn_table[113] = (void *)(uintptr_t)jni_GetMethodID; /* GetStaticMethodID */
    env->fn_table[114] = (void *)(uintptr_t)jni_CallStaticObjectMethod;
    env->fn_table[115] = (void *)(uintptr_t)jni_CallStaticObjectMethodV;
    env->fn_table[116] = (void *)(uintptr_t)jni_CallStaticObjectMethodA;
    env->fn_table[117] = (void *)(uintptr_t)jni_CallStaticBooleanMethod;
    env->fn_table[118] = (void *)(uintptr_t)jni_CallStaticBooleanMethodV;
    env->fn_table[119] = (void *)(uintptr_t)jni_CallStaticBooleanMethodA;
    env->fn_table[129] = (void *)(uintptr_t)jni_CallStaticIntMethod;
    env->fn_table[130] = (void *)(uintptr_t)jni_CallStaticIntMethodV;
    env->fn_table[131] = (void *)(uintptr_t)jni_CallStaticIntMethodA;
    env->fn_table[132] = (void *)(uintptr_t)jni_CallStaticLongMethod;
    env->fn_table[133] = (void *)(uintptr_t)jni_CallStaticLongMethodV;
    env->fn_table[134] = (void *)(uintptr_t)jni_CallStaticLongMethodA;
    env->fn_table[135] = (void *)(uintptr_t)jni_CallStaticFloatMethod;
    env->fn_table[136] = (void *)(uintptr_t)jni_CallStaticFloatMethodV;
    env->fn_table[137] = (void *)(uintptr_t)jni_CallStaticFloatMethodA;
    env->fn_table[138] = (void *)(uintptr_t)jni_CallStaticDoubleMethod;
    env->fn_table[139] = (void *)(uintptr_t)jni_CallStaticDoubleMethodV;
    env->fn_table[140] = (void *)(uintptr_t)jni_CallStaticDoubleMethodA;
    env->fn_table[141] = (void *)(uintptr_t)jni_CallStaticVoidMethod;
    env->fn_table[142] = (void *)(uintptr_t)jni_CallStaticVoidMethodV;
    env->fn_table[143] = (void *)(uintptr_t)jni_CallStaticVoidMethodA;
    env->fn_table[144] = (void *)(uintptr_t)jni_GetStaticFieldID;
    env->fn_table[145] = (void *)(uintptr_t)jni_GetStaticObjectField;
    env->fn_table[146] = (void *)(uintptr_t)jni_GetStaticBooleanField;
    env->fn_table[150] = (void *)(uintptr_t)jni_GetStaticIntField;
    env->fn_table[151] = (void *)(uintptr_t)jni_GetStaticLongField;
    env->fn_table[154] = (void *)(uintptr_t)jni_SetStaticObjectField;
    env->fn_table[159] = (void *)(uintptr_t)jni_SetStaticIntField;
    env->fn_table[160] = (void *)(uintptr_t)jni_SetStaticLongField;
    env->fn_table[164] = (void *)(uintptr_t)jni_GetStringLength;
    env->fn_table[167] = (void *)(uintptr_t)jni_NewStringUTF;
    env->fn_table[168] = (void *)(uintptr_t)jni_GetStringUTFLength;
    env->fn_table[169] = (void *)(uintptr_t)jni_GetStringUTFChars;
    env->fn_table[170] = (void *)(uintptr_t)jni_ReleaseStringUTFChars;
    env->fn_table[171] = (void *)(uintptr_t)jni_GetArrayLength;
    env->fn_table[172] = (void *)(uintptr_t)jni_NewObjectArray;
    env->fn_table[173] = (void *)(uintptr_t)jni_GetObjectArrayElement;
    env->fn_table[174] = (void *)(uintptr_t)jni_SetObjectArrayElement;
    env->fn_table[175] = (void *)(uintptr_t)jni_NewBooleanArray;
    env->fn_table[176] = (void *)(uintptr_t)jni_NewByteArray;
    env->fn_table[177] = (void *)(uintptr_t)jni_NewCharArray;
    env->fn_table[178] = (void *)(uintptr_t)jni_NewShortArray;
    env->fn_table[179] = (void *)(uintptr_t)jni_NewIntArray;
    env->fn_table[180] = (void *)(uintptr_t)jni_NewLongArray;
    env->fn_table[181] = (void *)(uintptr_t)jni_NewFloatArray;
    env->fn_table[182] = (void *)(uintptr_t)jni_NewDoubleArray;
    env->fn_table[183] = (void *)(uintptr_t)jni_GetBooleanArrayElements;
    env->fn_table[184] = (void *)(uintptr_t)jni_GetByteArrayElements;
    env->fn_table[185] = (void *)(uintptr_t)jni_GetCharArrayElements;
    env->fn_table[186] = (void *)(uintptr_t)jni_GetShortArrayElements;
    env->fn_table[187] = (void *)(uintptr_t)jni_GetIntArrayElements;
    env->fn_table[188] = (void *)(uintptr_t)jni_GetLongArrayElements;
    env->fn_table[189] = (void *)(uintptr_t)jni_GetFloatArrayElements;
    env->fn_table[190] = (void *)(uintptr_t)jni_GetDoubleArrayElements;
    env->fn_table[191] = (void *)(uintptr_t)jni_ReleaseBooleanArrayElements;
    env->fn_table[192] = (void *)(uintptr_t)jni_ReleaseByteArrayElements;
    env->fn_table[193] = (void *)(uintptr_t)jni_ReleaseCharArrayElements;
    env->fn_table[194] = (void *)(uintptr_t)jni_ReleaseShortArrayElements;
    env->fn_table[195] = (void *)(uintptr_t)jni_ReleaseIntArrayElements;
    env->fn_table[196] = (void *)(uintptr_t)jni_ReleaseLongArrayElements;
    env->fn_table[197] = (void *)(uintptr_t)jni_ReleaseFloatArrayElements;
    env->fn_table[198] = (void *)(uintptr_t)jni_ReleaseDoubleArrayElements;
    env->fn_table[199] = (void *)(uintptr_t)jni_GetBooleanArrayRegion;
    env->fn_table[200] = (void *)(uintptr_t)jni_GetByteArrayRegion;
    env->fn_table[201] = (void *)(uintptr_t)jni_GetCharArrayRegion;
    env->fn_table[202] = (void *)(uintptr_t)jni_GetShortArrayRegion;
    env->fn_table[203] = (void *)(uintptr_t)jni_GetIntArrayRegion;
    env->fn_table[204] = (void *)(uintptr_t)jni_GetLongArrayRegion;
    env->fn_table[205] = (void *)(uintptr_t)jni_GetFloatArrayRegion;
    env->fn_table[206] = (void *)(uintptr_t)jni_GetDoubleArrayRegion;
    env->fn_table[207] = (void *)(uintptr_t)jni_SetBooleanArrayRegion;
    env->fn_table[208] = (void *)(uintptr_t)jni_SetByteArrayRegion;
    env->fn_table[209] = (void *)(uintptr_t)jni_SetCharArrayRegion;
    env->fn_table[210] = (void *)(uintptr_t)jni_SetShortArrayRegion;
    env->fn_table[211] = (void *)(uintptr_t)jni_SetIntArrayRegion;
    env->fn_table[212] = (void *)(uintptr_t)jni_SetLongArrayRegion;
    env->fn_table[213] = (void *)(uintptr_t)jni_SetFloatArrayRegion;
    env->fn_table[214] = (void *)(uintptr_t)jni_SetDoubleArrayRegion;
    env->fn_table[215] = (void *)(uintptr_t)jni_RegisterNatives;
    env->fn_table[216] = (void *)(uintptr_t)jni_UnregisterNatives;
    env->fn_table[217] = (void *)(uintptr_t)jni_MonitorEnter;
    env->fn_table[218] = (void *)(uintptr_t)jni_MonitorExit;
    env->fn_table[219] = (void *)(uintptr_t)jni_GetJavaVM;
    env->fn_table[221] = (void *)(uintptr_t)jni_GetStringUTFRegion;
    env->fn_table[222] = (void *)(uintptr_t)jni_GetPrimitiveArrayCritical;
    env->fn_table[223] = (void *)(uintptr_t)jni_ReleasePrimitiveArrayCritical;
    env->fn_table[226] = (void *)(uintptr_t)jni_NewGlobalRef;    /* NewWeakGlobalRef */
    env->fn_table[227] = (void *)(uintptr_t)jni_DeleteGlobalRef; /* DeleteWeakGlobalRef */
    env->fn_table[228] = (void *)(uintptr_t)jni_ExceptionCheck;
    env->fn_table[229] = (void *)(uintptr_t)jni_NewDirectByteBuffer;
    env->fn_table[230] = (void *)(uintptr_t)jni_GetDirectBufferAddress;
    env->fn_table[231] = (void *)(uintptr_t)jni_GetDirectBufferCapacity;
    env->fn_table[232] = (void *)(uintptr_t)jni_GetObjectRefType;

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

static int parse_param_sig(const char *sig, const art_value_t *args, int arg_count,
                           char *out_psig, size_t max_len) {
    size_t n = 0;
    if (sig && sig[0] == '(') {
        const char *p = sig + 1;
        while (*p && *p != ')' && n + 1 < max_len) {
            char c = *p++;
            if (c == 'J' || c == 'D' || c == 'F') {
                out_psig[n++] = c;
            } else if (c == 'L') {
                while (*p && *p != ';') p++;
                if (*p == ';') p++;
                out_psig[n++] = 'L';
            } else if (c == '[') {
                while (*p == '[') p++;
                if (*p == 'L') {
                    while (*p && *p != ';') p++;
                    if (*p == ';') p++;
                } else if (*p) {
                    p++;
                }
                out_psig[n++] = 'L';
            } else {
                out_psig[n++] = 'I';
            }
        }
        out_psig[n] = '\0';
        return (int)n;
    }
    for (int i = 0; i < arg_count && n + 1 < max_len; i++) {
        if (args[i].kind == ART_VAL_LONG) out_psig[n++] = 'J';
        else if (args[i].kind == ART_VAL_DOUBLE) out_psig[n++] = 'D';
        else if (args[i].kind == ART_VAL_FLOAT) out_psig[n++] = 'F';
        else if (args[i].kind == ART_VAL_OBJECT) out_psig[n++] = 'L';
        else out_psig[n++] = 'I';
    }
    out_psig[n] = '\0';
    return (int)n;
}

#define ARG_I(idx) ((idx) < arg_count ? (jint)args[(idx)].v.i : 0)
#define ARG_J(idx) ((idx) < arg_count ? (jlong)args[(idx)].v.j : 0)
#define ARG_F(idx) ((idx) < arg_count ? (jfloat)args[(idx)].v.f : 0.0f)
#define ARG_D(idx) ((idx) < arg_count ? (jdouble)args[(idx)].v.d : 0.0)
#define ARG_L(idx) ((idx) < arg_count && args[(idx)].kind == ART_VAL_OBJECT ? args[(idx)].v.l : NULL)

#if defined(__i386__) || (defined(__arm__) && !defined(__ARM_PCS_VFP))
#define JNI32_ARGS(w) \
    (w)[0], (w)[1], (w)[2], (w)[3], (w)[4], (w)[5], (w)[6], (w)[7], \
    (w)[8], (w)[9], (w)[10], (w)[11], (w)[12], (w)[13], (w)[14], (w)[15], \
    (w)[16], (w)[17], (w)[18], (w)[19]
#define JNI32_PARAMS \
    uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, \
    uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, \
    uint32_t, uint32_t, uint32_t, uint32_t
#endif

static int jni_call_trampoline(art_vm_t *vm,
                               void *fn,
                               const char *class_desc,
                               const char *method_sig,
                               art_object_t *this_obj,
                               const art_value_t *args,
                               int arg_count,
                               art_value_t *out_ret) {
    art_jni_env_t *env = (art_jni_env_t *)vm->jni_env;
    jobject target = this_obj ? this_obj : jni_FindClass(env, class_desc);
    char rtype = sig_return_type(method_sig);
    char psig[24];
    int pcnt = parse_param_sig(method_sig, args, arg_count, psig, sizeof(psig));

#if defined(__i386__) || (defined(__arm__) && !defined(__ARM_PCS_VFP))
    /* Generic ABI-exact 32-bit JNI trampoline:
     * - i386 cdecl: every arg is 1 or 2 consecutive 32-bit stack words, caller cleans stack.
     * - ARMv7 EABI softfp (AAPCS): r0..r3 + stack words, 64-bit J/D aligned to even word index. */
    uint32_t w[20];
    memset(w, 0, sizeof(w));
    int wi = 0;
    w[wi++] = (uint32_t)(uintptr_t)env;
    w[wi++] = (uint32_t)(uintptr_t)target;
    for (int i = 0; i < pcnt && wi < 20; i++) {
        char pt = psig[i];
        if (pt == 'J' || pt == 'D') {
#if defined(__arm__)
            if (wi & 1) {
                if (wi < 20) w[wi++] = 0;
            }
#endif
            uint64_t u = 0;
            if (pt == 'J') {
                u = (uint64_t)ARG_J(i);
            } else {
                double d = ARG_D(i);
                memcpy(&u, &d, 8);
            }
            if (wi + 2 > 20) break;
            w[wi++] = (uint32_t)(u & 0xFFFFFFFFU);
            w[wi++] = (uint32_t)(u >> 32);
        } else if (pt == 'F') {
            uint32_t u = 0;
            float f = ARG_F(i);
            memcpy(&u, &f, 4);
            w[wi++] = u;
        } else if (pt == 'L') {
            w[wi++] = (uint32_t)(uintptr_t)ARG_L(i);
        } else {
            w[wi++] = (uint32_t)ARG_I(i);
        }
    }

    if (rtype == 'V') {
        ((void (*)(JNI32_PARAMS))(uintptr_t)fn)(JNI32_ARGS(w));
        if (out_ret) *out_ret = art_val_void();
        return vm->pending_exception ? -1 : 0;
    }
    if (rtype == 'Z') {
        jboolean r = ((jboolean (*)(JNI32_PARAMS))(uintptr_t)fn)(JNI32_ARGS(w));
        if (out_ret) *out_ret = art_val_int(r ? 1 : 0);
        return vm->pending_exception ? -1 : 0;
    }
    if (rtype == 'B') {
        jbyte r = ((jbyte (*)(JNI32_PARAMS))(uintptr_t)fn)(JNI32_ARGS(w));
        if (out_ret) *out_ret = art_val_int((jint)r);
        return vm->pending_exception ? -1 : 0;
    }
    if (rtype == 'C') {
        jchar r = ((jchar (*)(JNI32_PARAMS))(uintptr_t)fn)(JNI32_ARGS(w));
        if (out_ret) *out_ret = art_val_int((jint)r);
        return vm->pending_exception ? -1 : 0;
    }
    if (rtype == 'S') {
        jshort r = ((jshort (*)(JNI32_PARAMS))(uintptr_t)fn)(JNI32_ARGS(w));
        if (out_ret) *out_ret = art_val_int((jint)r);
        return vm->pending_exception ? -1 : 0;
    }
    if (rtype == 'I') {
        jint r = ((jint (*)(JNI32_PARAMS))(uintptr_t)fn)(JNI32_ARGS(w));
        if (out_ret) *out_ret = art_val_int(r);
        return vm->pending_exception ? -1 : 0;
    }
    if (rtype == 'J') {
        jlong r = ((jlong (*)(JNI32_PARAMS))(uintptr_t)fn)(JNI32_ARGS(w));
        if (out_ret) *out_ret = art_val_long(r);
        return vm->pending_exception ? -1 : 0;
    }
    if (rtype == 'F') {
        jfloat r = ((jfloat (*)(JNI32_PARAMS))(uintptr_t)fn)(JNI32_ARGS(w));
        if (out_ret) *out_ret = art_val_float(r);
        return vm->pending_exception ? -1 : 0;
    }
    if (rtype == 'D') {
        jdouble r = ((jdouble (*)(JNI32_PARAMS))(uintptr_t)fn)(JNI32_ARGS(w));
        if (out_ret) *out_ret = art_val_double(r);
        return vm->pending_exception ? -1 : 0;
    }
    if (rtype == 'L' || rtype == '[') {
        jobject r = ((jobject (*)(JNI32_PARAMS))(uintptr_t)fn)(JNI32_ARGS(w));
        if (out_ret) *out_ret = art_val_obj(r);
        return vm->pending_exception ? -1 : 0;
    }
#undef JNI32_ARGS
#undef JNI32_PARAMS
#else
    (void)pcnt;
    /* Portable signature-driven C99 JNI trampoline (64-bit host / fallback) */
    if (rtype == 'V') {
        if (psig[0] == '\0') {
            ((void (*)(void *, jobject))(uintptr_t)fn)(env, target);
        } else if (strcmp(psig, "I") == 0) {
            ((void (*)(void *, jobject, jint))(uintptr_t)fn)(env, target, ARG_I(0));
        } else if (strcmp(psig, "J") == 0) {
            ((void (*)(void *, jobject, jlong))(uintptr_t)fn)(env, target, ARG_J(0));
        } else if (strcmp(psig, "L") == 0) {
            ((void (*)(void *, jobject, jobject))(uintptr_t)fn)(env, target, ARG_L(0));
        } else if (strcmp(psig, "II") == 0) {
            ((void (*)(void *, jobject, jint, jint))(uintptr_t)fn)(env, target, ARG_I(0), ARG_I(1));
        } else if (strcmp(psig, "JJ") == 0) {
            ((void (*)(void *, jobject, jlong, jlong))(uintptr_t)fn)(env, target, ARG_J(0), ARG_J(1));
        } else if (strcmp(psig, "JL") == 0) {
            ((void (*)(void *, jobject, jlong, jobject))(uintptr_t)fn)(env, target, ARG_J(0), ARG_L(1));
        } else if (strcmp(psig, "LL") == 0) {
            ((void (*)(void *, jobject, jobject, jobject))(uintptr_t)fn)(env, target, ARG_L(0), ARG_L(1));
        } else if (strcmp(psig, "JII") == 0) {
            ((void (*)(void *, jobject, jlong, jint, jint))(uintptr_t)fn)(env, target, ARG_J(0), ARG_I(1), ARG_I(2));
        } else if (strcmp(psig, "JLI") == 0) {
            ((void (*)(void *, jobject, jlong, jobject, jint))(uintptr_t)fn)(env, target, ARG_J(0), ARG_L(1), ARG_I(2));
        } else if (strcmp(psig, "JLII") == 0) {
            ((void (*)(void *, jobject, jlong, jobject, jint, jint))(uintptr_t)fn)(
                env, target, ARG_J(0), ARG_L(1), ARG_I(2), ARG_I(3));
        } else if (strcmp(psig, "JJIII") == 0) {
            ((void (*)(void *, jobject, jlong, jlong, jint, jint, jint))(uintptr_t)fn)(
                env, target, ARG_J(0), ARG_J(1), ARG_I(2), ARG_I(3), ARG_I(4));
        } else if (strcmp(psig, "LII") == 0) {
            ((void (*)(void *, jobject, jobject, jint, jint))(uintptr_t)fn)(env, target, ARG_L(0), ARG_I(1), ARG_I(2));
        } else if (strcmp(psig, "JIILI") == 0) {
            ((void (*)(void *, jobject, jlong, jint, jint, jobject, jint))(uintptr_t)fn)(
                env, target, ARG_J(0), ARG_I(1), ARG_I(2), ARG_L(3), ARG_I(4));
        } else if (strcmp(psig, "LI") == 0) {
            ((void (*)(void *, jobject, jobject, jint))(uintptr_t)fn)(env, target, ARG_L(0), ARG_I(1));
        } else if (strcmp(psig, "LLL") == 0) {
            ((void (*)(void *, jobject, jobject, jobject, jobject))(uintptr_t)fn)(
                env, target, ARG_L(0), ARG_L(1), ARG_L(2));
        } else {
            ((void (*)(void *, jobject, jobject, jobject))(uintptr_t)fn)(env, target, ARG_L(0), ARG_L(1));
        }
        if (out_ret) *out_ret = art_val_void();
        return vm->pending_exception ? -1 : 0;
    }

    if (rtype == 'I' || rtype == 'Z' || rtype == 'B' || rtype == 'C' || rtype == 'S') {
        jint r = 0;
        if (psig[0] == '\0') {
            r = ((jint (*)(void *, jobject))(uintptr_t)fn)(env, target);
        } else if (strcmp(psig, "I") == 0) {
            r = ((jint (*)(void *, jobject, jint))(uintptr_t)fn)(env, target, ARG_I(0));
        } else if (strcmp(psig, "J") == 0) {
            r = ((jint (*)(void *, jobject, jlong))(uintptr_t)fn)(env, target, ARG_J(0));
        } else if (strcmp(psig, "L") == 0) {
            r = ((jint (*)(void *, jobject, jobject))(uintptr_t)fn)(env, target, ARG_L(0));
        } else if (strcmp(psig, "II") == 0) {
            r = ((jint (*)(void *, jobject, jint, jint))(uintptr_t)fn)(env, target, ARG_I(0), ARG_I(1));
        } else if (strcmp(psig, "JI") == 0) {
            r = ((jint (*)(void *, jobject, jlong, jint))(uintptr_t)fn)(env, target, ARG_J(0), ARG_I(1));
        } else if (strcmp(psig, "JLII") == 0) {
            r = ((jint (*)(void *, jobject, jlong, jobject, jint, jint))(uintptr_t)fn)(
                env, target, ARG_J(0), ARG_L(1), ARG_I(2), ARG_I(3));
        } else if (strcmp(psig, "III") == 0) {
            r = ((jint (*)(void *, jobject, jint, jint, jint))(uintptr_t)fn)(
                env, target, ARG_I(0), ARG_I(1), ARG_I(2));
        } else if (strcmp(psig, "LI") == 0) {
            r = ((jint (*)(void *, jobject, jobject, jint))(uintptr_t)fn)(env, target, ARG_L(0), ARG_I(1));
        } else {
            r = ((jint (*)(void *, jobject, jobject, jobject))(uintptr_t)fn)(env, target, ARG_L(0), ARG_L(1));
        }
        if (out_ret) *out_ret = art_val_int(r);
        return vm->pending_exception ? -1 : 0;
    }

    if (rtype == 'J') {
        jlong r = 0;
        if (psig[0] == '\0') {
            r = ((jlong (*)(void *, jobject))(uintptr_t)fn)(env, target);
        } else if (strcmp(psig, "I") == 0) {
            r = ((jlong (*)(void *, jobject, jint))(uintptr_t)fn)(env, target, ARG_I(0));
        } else if (strcmp(psig, "J") == 0) {
            r = ((jlong (*)(void *, jobject, jlong))(uintptr_t)fn)(env, target, ARG_J(0));
        } else if (strcmp(psig, "JJ") == 0) {
            r = ((jlong (*)(void *, jobject, jlong, jlong))(uintptr_t)fn)(env, target, ARG_J(0), ARG_J(1));
        } else if (strcmp(psig, "JI") == 0) {
            r = ((jlong (*)(void *, jobject, jlong, jint))(uintptr_t)fn)(env, target, ARG_J(0), ARG_I(1));
        } else if (strcmp(psig, "JL") == 0) {
            r = ((jlong (*)(void *, jobject, jlong, jobject))(uintptr_t)fn)(env, target, ARG_J(0), ARG_L(1));
        } else if (strcmp(psig, "LI") == 0) {
            r = ((jlong (*)(void *, jobject, jobject, jint))(uintptr_t)fn)(env, target, ARG_L(0), ARG_I(1));
        } else if (strcmp(psig, "LII") == 0) {
            r = ((jlong (*)(void *, jobject, jobject, jint, jint))(uintptr_t)fn)(
                env, target, ARG_L(0), ARG_I(1), ARG_I(2));
        } else if (strcmp(psig, "LL") == 0) {
            r = ((jlong (*)(void *, jobject, jobject, jobject))(uintptr_t)fn)(env, target, ARG_L(0), ARG_L(1));
        } else if (strcmp(psig, "LLJ") == 0) {
            r = ((jlong (*)(void *, jobject, jobject, jobject, jlong))(uintptr_t)fn)(
                env, target, ARG_L(0), ARG_L(1), ARG_J(2));
        } else if (strcmp(psig, "JJI") == 0) {
            r = ((jlong (*)(void *, jobject, jlong, jlong, jint))(uintptr_t)fn)(
                env, target, ARG_J(0), ARG_J(1), ARG_I(2));
        } else if (strcmp(psig, "IJJ") == 0) {
            r = ((jlong (*)(void *, jobject, jint, jlong, jlong))(uintptr_t)fn)(
                env, target, ARG_I(0), ARG_J(1), ARG_J(2));
        } else if (strcmp(psig, "JLII") == 0) {
            r = ((jlong (*)(void *, jobject, jlong, jobject, jint, jint))(uintptr_t)fn)(
                env, target, ARG_J(0), ARG_L(1), ARG_I(2), ARG_I(3));
        }
        if (out_ret) *out_ret = art_val_long(r);
        return vm->pending_exception ? -1 : 0;
    }

    if (rtype == 'L' || rtype == '[') {
        jobject r = NULL;
        if (psig[0] == '\0') {
            r = ((jobject (*)(void *, jobject))(uintptr_t)fn)(env, target);
        } else if (strcmp(psig, "I") == 0) {
            r = ((jobject (*)(void *, jobject, jint))(uintptr_t)fn)(env, target, ARG_I(0));
        } else if (strcmp(psig, "J") == 0) {
            r = ((jobject (*)(void *, jobject, jlong))(uintptr_t)fn)(env, target, ARG_J(0));
        } else if (strcmp(psig, "L") == 0) {
            r = ((jobject (*)(void *, jobject, jobject))(uintptr_t)fn)(env, target, ARG_L(0));
        } else if (strcmp(psig, "II") == 0) {
            r = ((jobject (*)(void *, jobject, jint, jint))(uintptr_t)fn)(env, target, ARG_I(0), ARG_I(1));
        } else if (strcmp(psig, "LI") == 0) {
            r = ((jobject (*)(void *, jobject, jobject, jint))(uintptr_t)fn)(env, target, ARG_L(0), ARG_I(1));
        } else if (strcmp(psig, "JL") == 0) {
            r = ((jobject (*)(void *, jobject, jlong, jobject))(uintptr_t)fn)(env, target, ARG_J(0), ARG_L(1));
        } else if (strcmp(psig, "JLII") == 0) {
            r = ((jobject (*)(void *, jobject, jlong, jobject, jint, jint))(uintptr_t)fn)(
                env, target, ARG_J(0), ARG_L(1), ARG_I(2), ARG_I(3));
        } else if (strcmp(psig, "LLL") == 0) {
            r = ((jobject (*)(void *, jobject, jobject, jobject, jobject))(uintptr_t)fn)(
                env, target, ARG_L(0), ARG_L(1), ARG_L(2));
        } else if (strcmp(psig, "LLLL") == 0) {
            r = ((jobject (*)(void *, jobject, jobject, jobject, jobject, jobject))(uintptr_t)fn)(
                env, target, ARG_L(0), ARG_L(1), ARG_L(2), ARG_L(3));
        } else if (strcmp(psig, "LLLII") == 0) {
            r = ((jobject (*)(void *, jobject, jobject, jobject, jobject, jint, jint))(uintptr_t)fn)(
                env, target, ARG_L(0), ARG_L(1), ARG_L(2), ARG_I(3), ARG_I(4));
        } else if (strcmp(psig, "LLLLII") == 0) {
            r = ((jobject (*)(void *, jobject, jobject, jobject, jobject, jobject, jint, jint))(uintptr_t)fn)(
                env, target, ARG_L(0), ARG_L(1), ARG_L(2), ARG_L(3), ARG_I(4), ARG_I(5));
        } else {
            r = ((jobject (*)(void *, jobject, jobject, jobject))(uintptr_t)fn)(env, target, ARG_L(0), ARG_L(1));
        }
        if (out_ret) *out_ret = art_val_obj(r);
        return vm->pending_exception ? -1 : 0;
    }
#endif

#undef ARG_I
#undef ARG_J
#undef ARG_F
#undef ARG_D
#undef ARG_L

    art_vm_throw(vm, "Ljava/lang/UnsatisfiedLinkError;", "unsupported JNI return signature");
    return -1;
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
    int trace_flex = (getenv("ART_TRACE_EXC") != NULL &&
                      strcmp(class_desc, "Lcom/facebook/flexlayout/FlexLayoutNative;") == 0);
    if (trace_flex) {
        fprintf(stderr, "[JNI] FlexLayoutNative.%s enter\n", method_name);
        fflush(stderr);
    }
    int rc = jni_call_trampoline(vm, fn, class_desc, method_sig, this_obj, args, arg_count, out_ret);
    if (trace_flex) {
        fprintf(stderr, "[JNI] FlexLayoutNative.%s exit rc=%d exc=%s\n", method_name, rc,
                vm->pending_exception ? vm->pending_exception->class_desc : "none");
        fflush(stderr);
    }
    return rc;
}
