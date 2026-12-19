#ifndef BB10_ART_INTERNAL_H
#define BB10_ART_INTERNAL_H

#include "art_vm.h"
#include "../bionic_loader/bionic_loader.h"

#include <stdint.h>
#include <stddef.h>
#include <pthread.h>

/* DEX access flags */
#define ACC_PUBLIC       0x0001U
#define ACC_PRIVATE      0x0002U
#define ACC_PROTECTED    0x0004U
#define ACC_STATIC       0x0008U
#define ACC_FINAL        0x0010U
#define ACC_SYNCHRONIZED 0x0020U
#define ACC_NATIVE       0x0100U
#define ACC_INTERFACE    0x0200U
#define ACC_ABSTRACT     0x0400U
#define ACC_CONSTRUCTOR  0x10000U

typedef struct {
    uint32_t start_addr;
    uint16_t insn_count;
    uint16_t handler_off;
} dex_try_item_t;

typedef struct {
    uint32_t type_idx;
    uint32_t addr;
} dex_catch_pair_t;

typedef struct {
    uint32_t offset; /* relative to catch handler list start */
    dex_catch_pair_t *pairs;
    size_t pair_count;
    int has_catch_all;
    uint32_t catch_all_addr;
} dex_catch_handler_t;

typedef struct {
    uint16_t registers_size;
    uint16_t ins_size;
    uint16_t outs_size;
    uint16_t tries_size;
    uint32_t insns_size;
    const uint16_t *insns;
    dex_try_item_t *tries;
    dex_catch_handler_t *handlers;
    size_t handler_count;
} dex_code_item_t;

typedef struct {
    uint32_t field_idx;
    uint32_t access_flags;
    const char *name;
    const char *type_desc;
} dex_encoded_field_t;

typedef struct {
    uint32_t method_idx;
    uint32_t access_flags;
    uint32_t code_off;
    const char *class_desc;
    const char *name;
    const char *sig;
    const char *ret_desc;
    int has_code;
    int code_loaded;
    dex_code_item_t code;
    struct dex_file *dex;
} dex_encoded_method_t;

typedef struct {
    uint32_t class_idx;
    uint32_t access_flags;
    uint32_t superclass_idx;
    uint32_t interfaces_off;
    uint32_t class_data_off;
    const char *class_desc;
    const char *super_desc;
    const char **interfaces;
    size_t interface_count;
    dex_encoded_field_t *static_fields;
    size_t static_field_count;
    dex_encoded_field_t *instance_fields;
    size_t instance_field_count;
    dex_encoded_method_t *direct_methods;
    size_t direct_method_count;
    dex_encoded_method_t *virtual_methods;
    size_t virtual_method_count;
    uint32_t static_values_off;
    struct dex_file *dex;
    int data_loaded;
    int clinit_done;
} dex_class_def_t;

typedef struct {
    const char *shorty;
    const char *ret_desc;
    uint32_t params_off;
    char *sig; /* lazily built e.g. "(ILjava/lang/String;)V" */
    uint32_t param_count;
    const char **param_descs;
} dex_proto_t;

typedef struct {
    uint16_t class_idx;
    uint16_t type_idx;
    uint32_t name_idx;
    const char *class_desc;
    const char *type_desc;
    const char *name;
} dex_field_id_t;

typedef struct {
    uint16_t class_idx;
    uint16_t proto_idx;
    uint32_t name_idx;
    const char *class_desc;
    const char *name;
    const char *sig;
    const char *ret_desc;
} dex_method_id_t;

typedef struct dex_file {
    uint8_t *raw;
    size_t raw_size;
    char version[8];

    const char **strings; /* zero-copy pointers into raw */
    uint32_t string_count;

    const char **types;
    uint32_t type_count;

    dex_proto_t *protos;
    uint32_t proto_count;

    dex_field_id_t *fields;
    uint32_t field_count;

    dex_method_id_t *methods;
    uint32_t method_count;

    dex_class_def_t *classes;
    uint32_t class_count;
    uint32_t loaded_class_count;

    uint32_t *class_hash; /* open-addressing hash table storing (class_idx + 1), 0 = empty */
    size_t class_hash_cap;
} dex_file_t;

/* --- Heap Objects & Fields --- */

typedef struct {
    char decl_cls[128];
    char name[96];
    art_value_t val;
} art_field_slot_t;

typedef enum {
    ART_OBJ_INSTANCE = 0,
    ART_OBJ_STRING,
    ART_OBJ_ARRAY,
    ART_OBJ_CLASS
} art_obj_kind_t;

struct art_object {
    art_obj_kind_t kind;
    char class_desc[192];
    void *native_peer;

    /* For ART_OBJ_STRING / StringBuilder backing buffer */
    char *str_buf;
    size_t str_len;
    size_t str_cap;

    /* For ART_OBJ_ARRAY */
    char elem_desc[64];
    int32_t array_len;
    art_value_t *array_data;

    /* Instance fields (also used by built-in collections/Bundle/Intent/Views) */
    art_field_slot_t *fields;
    size_t field_count;
    size_t field_cap;

    /* Generic key/value or list backing for HashMap/ArrayList/Bundle/Intent */
    char **map_keys;
    art_value_t *map_key_objs;
    art_value_t *map_vals;
    size_t map_count;
    size_t map_cap;

    /* Cooperative Java monitor ownership (protected by vm->lock) */
    pthread_t mon_owner;
    int mon_count;
};

typedef struct {
    char key[256]; /* "Lclass/Desc;->fieldName" */
    art_value_t val;
} art_static_field_t;

typedef struct {
    char class_desc[192];
    char method_name[128];
    char method_sig[256];
    void *fn_ptr;
} art_native_binding_t;

typedef struct {
    char name[128];
    bionic_handle_t *handle;
} art_native_lib_t;

#define ART_MAX_THREADS    32
#define ART_MAX_ACTIVE_FDS 64

typedef struct {
    int in_use;
    pthread_t tid;
    art_object_t *thread_obj;
    art_object_t *looper_obj;
    art_object_t *pending_exception;
    int call_depth;
    int is_worker;
    int finished;
} art_thread_slot_t;

typedef struct {
    art_object_t *handler_obj;
    art_object_t *runnable_obj;
    art_object_t *message_obj;
    int32_t what;
    int64_t when_ms;
    int cancelled;
} art_looper_msg_t;

typedef struct {
    art_object_t *callback_obj;
    int64_t when_ms;
    int active;
} art_choreographer_cb_t;

struct art_vm {
    /* Cooperative VM lock + wait/notify condition variables (pure POSIX) */
    pthread_mutex_t raw_mutex;
    pthread_cond_t lock_cond;
    pthread_cond_t wait_cond;
    pthread_t lock_owner;
    int lock_depth;
    int shutting_down;

    dex_file_t **dex_files;
    size_t dex_count;
    size_t dex_cap;

    dex_file_t **boot_dex_files;
    size_t boot_dex_count;
    size_t boot_dex_cap;
    int boot_dex_attempted;

    art_object_t *boot_loader;
    art_object_t *system_loader;
    art_object_t *app_loader;
    art_object_t **objects;
    size_t obj_count;
    size_t obj_cap;

    art_static_field_t *statics;
    size_t static_count;
    size_t static_cap;

    art_framework_bridge_t bridge;
    int has_bridge;

    char native_lib_dir[512];
    art_native_lib_t *native_libs;
    size_t native_lib_count;
    size_t native_lib_cap;

    art_native_binding_t *native_fns;
    size_t native_fn_count;
    size_t native_fn_cap;

    void *jni_env;
    void *java_vm;

    /* Owned APK archive & resources for Resources.openRawResource/getIdentifier/getDrawable */
    apk_archive_t *owned_apk;
    apk_resources_t *owned_res;

    /* Per-thread execution slots */
    art_thread_slot_t threads[ART_MAX_THREADS];

    /* Handler / Looper message queue */
    art_looper_msg_t *looper_msgs;
    size_t looper_msg_count;
    size_t looper_msg_cap;

    /* Choreographer FrameCallbacks */
    art_choreographer_cb_t *frame_cbs;
    size_t frame_cb_count;
    size_t frame_cb_cap;

    /* Tracked active POSIX socket FDs for clean shutdown unblocking */
    int active_fds[ART_MAX_ACTIVE_FDS];

    art_object_t *pending_exception;
    art_object_t *application_obj;
    art_object_t *main_looper_obj;
    art_object_t *main_thread_obj;
    art_object_t *main_activity_obj;
    char last_error[512];
    int call_depth;
    uint32_t total_steps;

    art_compat_report_t compat;
};

/* --- Internal DEX Parser API (dex_parser.c) --- */

dex_file_t *dex_parse_buffer(const uint8_t *data, size_t size, char *errbuf, size_t errbuf_sz);
void dex_file_free(dex_file_t *dex);
const char *dex_proto_get_sig(dex_file_t *dex, uint32_t proto_idx);
const char *dex_method_get_sig(dex_file_t *dex, uint32_t method_idx);
dex_class_def_t *dex_find_class(dex_file_t *dex, const char *class_desc);
int dex_ensure_class_loaded(dex_class_def_t *cls);
int dex_ensure_method_code(dex_encoded_method_t *em);
void dex_init_static_values(art_vm_t *vm, dex_class_def_t *cls);

/* --- Internal VM Helpers (art_vm.c) --- */

void art_vm_lock(art_vm_t *vm);
void art_vm_unlock(art_vm_t *vm);
int art_vm_unlock_all(art_vm_t *vm);
void art_vm_relock_all(art_vm_t *vm, int saved_depth);
void art_vm_yield_lock(art_vm_t *vm);
void art_vm_wait_cond(art_vm_t *vm, int64_t timeout_ms);
void art_vm_notify_cond(art_vm_t *vm);
void art_vm_monitor_enter(art_vm_t *vm, art_object_t *obj);
void art_vm_monitor_exit(art_vm_t *vm, art_object_t *obj);
int64_t art_vm_now_ms(void);
art_thread_slot_t *art_vm_tls(art_vm_t *vm);
void art_vm_register_fd(art_vm_t *vm, int fd);
void art_vm_unregister_fd(art_vm_t *vm, int fd);
int art_vm_spawn_thread(art_vm_t *vm, art_object_t *thread_obj, art_object_t *runnable_obj);

void art_vm_post_message(art_vm_t *vm, art_object_t *handler_obj,
                         art_object_t *runnable_obj, art_object_t *message_obj,
                         int32_t what, int64_t delay_ms);
void art_vm_remove_messages(art_vm_t *vm, art_object_t *handler_obj,
                            art_object_t *runnable_obj, int32_t what,
                            int filter_what, int remove_all);
int art_vm_has_messages(art_vm_t *vm, art_object_t *handler_obj, int32_t what);
void art_vm_add_frame_callback(art_vm_t *vm, art_object_t *cb_obj, int64_t delay_ms);
void art_vm_remove_frame_callback(art_vm_t *vm, art_object_t *cb_obj);

void art_normalize_class_desc(const char *in, char *out, size_t out_sz);
void art_vm_set_error(art_vm_t *vm, const char *fmt, ...);
void art_vm_throw(art_vm_t *vm, const char *exc_class_desc, const char *msg);
void art_compat_record_missing_method(art_vm_t *vm, const char *class_desc,
                                      const char *method_name, const char *method_sig);
void art_compat_record_missing_class(art_vm_t *vm, const char *class_desc);
void art_compat_record_missing_native(art_vm_t *vm, const char *name_or_err);

dex_class_def_t *art_vm_find_class_def(art_vm_t *vm, const char *class_desc);
dex_class_def_t *art_vm_find_boot_class_def(art_vm_t *vm, const char *class_desc);
dex_encoded_method_t *art_vm_find_dex_method(art_vm_t *vm, const char *class_desc,
                                             const char *method_name, const char *method_sig,
                                             int walk_super);
dex_encoded_method_t *art_vm_find_boot_dex_method(art_vm_t *vm, const char *class_desc,
                                                  const char *method_name, const char *method_sig,
                                                  int walk_super);
int art_vm_has_non_peer_boot_override(art_vm_t *vm, const char *class_desc,
                                      const char *method_name, const char *method_sig);
int art_vm_ensure_clinit(art_vm_t *vm, const char *class_desc);

int art_vm_get_static_field(art_vm_t *vm, const char *class_desc, const char *name, art_value_t *out);
int art_vm_set_static_field(art_vm_t *vm, const char *class_desc, const char *name, art_value_t val);

int art_vm_invoke_resolved(art_vm_t *vm,
                           const char *class_desc,
                           const char *method_name,
                           const char *method_sig,
                           art_object_t *this_obj,
                           const art_value_t *args,
                           int arg_count,
                           int is_super,
                           art_value_t *out_ret);

/* --- Internal Libcore / Android Framework Hooks (art_libcore.c, art_net_io.c, art_graphics.c) --- */

void art_libcore_init(art_vm_t *vm);
int art_libcore_get_static_field(art_vm_t *vm, const char *class_desc,
                                 const char *field_name, art_value_t *out);
int art_libcore_invoke(art_vm_t *vm,
                       const char *class_desc,
                       const char *method_name,
                       const char *method_sig,
                       art_object_t *this_obj,
                       const art_value_t *args,
                       int arg_count,
                       art_value_t *out_ret);

int art_net_io_invoke(art_vm_t *vm,
                      const char *class_desc,
                      const char *method_name,
                      const char *method_sig,
                      art_object_t *this_obj,
                      const art_value_t *args,
                      int arg_count,
                      art_value_t *out_ret);
void art_net_io_cleanup_object(art_object_t *obj);
art_object_t *art_vm_new_byte_array_input_stream(art_vm_t *vm, const uint8_t *data, size_t len);
uint8_t *art_stream_read_all(art_vm_t *vm, art_object_t *stream_obj, size_t *out_len);

int art_graphics_get_static_field(art_vm_t *vm, const char *class_desc,
                                  const char *field_name, art_value_t *out);
int art_graphics_invoke(art_vm_t *vm,
                        const char *class_desc,
                        const char *method_name,
                        const char *method_sig,
                        art_object_t *this_obj,
                        const art_value_t *args,
                        int arg_count,
                        art_value_t *out_ret);
void art_graphics_cleanup_object(art_vm_t *vm, art_object_t *obj);

/* --- Internal JNI 1.6 Subsystem (art_jni.c) --- */

void art_jni_init(art_vm_t *vm);
void art_jni_destroy(art_vm_t *vm);
int art_jni_invoke_native(art_vm_t *vm,
                          const char *class_desc,
                          const char *method_name,
                          const char *method_sig,
                          art_object_t *this_obj,
                          const art_value_t *args,
                          int arg_count,
                          art_value_t *out_ret);

#endif /* BB10_ART_INTERNAL_H */
