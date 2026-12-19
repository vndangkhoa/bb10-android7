#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "art_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define ART_MAX_CALL_DEPTH    256
#define ART_MAX_MAIN_STEPS    100000000U

static void compat_add_unique(char list[ART_COMPAT_MAX_ITEMS][192],
                              size_t *count,
                              size_t *total,
                              const char *item) {
    if (!item || !*item) return;
    if (total) (*total)++;
    for (size_t i = 0; i < *count; i++) {
        if (strcmp(list[i], item) == 0) return;
    }
    if (*count < ART_COMPAT_MAX_ITEMS) {
        snprintf(list[*count], 192, "%.191s", item);
        (*count)++;
    }
}

void art_compat_record_missing_method(art_vm_t *vm, const char *class_desc,
                                      const char *method_name, const char *method_sig) {
    if (!vm || !class_desc || !method_name) return;
    char buf[192];
    snprintf(buf, sizeof(buf), "%s.%s%s",
             class_desc, method_name, method_sig ? method_sig : "");
    compat_add_unique(vm->compat.missing_methods,
                      &vm->compat.missing_method_count,
                      &vm->compat.total_missing_methods,
                      buf);
}

void art_compat_record_missing_class(art_vm_t *vm, const char *class_desc) {
    if (!vm || !class_desc) return;
    compat_add_unique(vm->compat.missing_classes,
                      &vm->compat.missing_class_count,
                      &vm->compat.total_missing_classes,
                      class_desc);
}

void art_compat_record_missing_native(art_vm_t *vm, const char *name_or_err) {
    if (!vm || !name_or_err) return;
    compat_add_unique(vm->compat.missing_natives,
                      &vm->compat.missing_native_count,
                      &vm->compat.total_missing_natives,
                      name_or_err);
}

typedef struct {
    uint32_t u;
    art_object_t *o;
} art_reg_t;

static inline int32_t reg_i32(const art_reg_t *r) { return (int32_t)r->u; }
static inline void reg_set_i32(art_reg_t *r, int32_t v) { r->u = (uint32_t)v; r->o = NULL; }
static inline float reg_f32(const art_reg_t *r) { float f; memcpy(&f, &r->u, 4); return f; }
static inline void reg_set_f32(art_reg_t *r, float f) { memcpy(&r->u, &f, 4); r->o = NULL; }
static inline int64_t reg_i64(const art_reg_t *regs, uint32_t idx) {
    uint64_t lo = (uint64_t)regs[idx].u;
    uint64_t hi = (uint64_t)regs[idx + 1].u;
    return (int64_t)(lo | (hi << 32));
}
static inline void reg_set_i64(art_reg_t *regs, uint32_t idx, int64_t v) {
    uint64_t uv = (uint64_t)v;
    regs[idx].u = (uint32_t)(uv & 0xFFFFFFFFULL);
    regs[idx].o = NULL;
    regs[idx + 1].u = (uint32_t)(uv >> 32);
    regs[idx + 1].o = NULL;
}
static inline double reg_f64(const art_reg_t *regs, uint32_t idx) {
    uint64_t uv = (uint64_t)reg_i64(regs, idx);
    double d;
    memcpy(&d, &uv, 8);
    return d;
}
static inline void reg_set_f64(art_reg_t *regs, uint32_t idx, double d) {
    uint64_t uv;
    memcpy(&uv, &d, 8);
    reg_set_i64(regs, idx, (int64_t)uv);
}
static inline void reg_set_obj(art_reg_t *r, art_object_t *o) { r->u = 0; r->o = o; }

static inline uint16_t insn_u16(const uint16_t *insns, uint32_t idx) {
    const uint8_t *p = (const uint8_t *)(insns + idx);
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline int16_t insn_s16(const uint16_t *insns, uint32_t idx) {
    return (int16_t)insn_u16(insns, idx);
}

static inline uint32_t insn_u32(const uint16_t *insns, uint32_t idx) {
    return (uint32_t)insn_u16(insns, idx) | ((uint32_t)insn_u16(insns, idx + 1) << 16);
}

static inline int32_t insn_s32(const uint16_t *insns, uint32_t idx) {
    return (int32_t)insn_u32(insns, idx);
}

static inline uint64_t insn_u64(const uint16_t *insns, uint32_t idx) {
    return (uint64_t)insn_u32(insns, idx) | ((uint64_t)insn_u32(insns, idx + 2) << 32);
}

void art_normalize_class_desc(const char *in, char *out, size_t out_sz) {
    if (!in || !*in || out_sz < 2) {
        if (out && out_sz > 0) out[0] = '\0';
        return;
    }
    if (in[0] == '[' || (in[0] == 'L' && in[strlen(in) - 1] == ';') || strlen(in) == 1) {
        snprintf(out, out_sz, "%s", in);
        return;
    }
    size_t pos = 0;
    out[pos++] = 'L';
    for (size_t i = 0; in[i] && pos + 2 < out_sz; i++) {
        out[pos++] = (in[i] == '.') ? '/' : in[i];
    }
    out[pos++] = ';';
    out[pos] = '\0';
}

void art_vm_set_error(art_vm_t *vm, const char *fmt, ...) {
    if (!vm || !fmt) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(vm->last_error, sizeof(vm->last_error), fmt, ap);
    va_end(ap);
}

const char *art_vm_last_error(const art_vm_t *vm) {
    return vm ? vm->last_error : "";
}

art_object_t *art_vm_get_exception(const art_vm_t *vm) {
    if (!vm) return NULL;
    if (vm->pending_exception) return vm->pending_exception;
    pthread_t self = pthread_self();
    for (int i = 0; i < ART_MAX_THREADS; i++) {
        if (vm->threads[i].in_use && pthread_equal(vm->threads[i].tid, self)) {
            return vm->threads[i].pending_exception;
        }
    }
    return NULL;
}

void art_vm_clear_exception(art_vm_t *vm) {
    if (!vm) return;
    vm->pending_exception = NULL;
    art_thread_slot_t *tls = art_vm_tls(vm);
    if (tls) tls->pending_exception = NULL;
}

void art_vm_throw(art_vm_t *vm, const char *exc_class_desc, const char *msg) {
    if (!vm) return;
    const char *ec = exc_class_desc ? exc_class_desc : "Ljava/lang/RuntimeException;";
    if (getenv("ART_TRACE_EXC")) {
        fprintf(stderr, "[ART_THROW] %s: %s\n", ec, msg ? msg : "");
    }
    art_object_t *exc = art_vm_new_object(vm, ec);
    if (exc && msg) {
        art_obj_set_field(exc, "detailMessage", art_val_obj(art_vm_new_string(vm, msg)));
    }
    vm->pending_exception = exc;
    snprintf(vm->compat.last_exception, sizeof(vm->compat.last_exception),
             "%.120s: %.120s", ec, msg ? msg : "");
    art_vm_set_error(vm, "%s: %s", ec, msg ? msg : "");
}

/* --- Cooperative VM Lock, TLS, Time & Thread Management --- */

int64_t art_vm_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
    }
    return 0;
}

art_thread_slot_t *art_vm_tls(art_vm_t *vm) {
    if (!vm) return NULL;
    pthread_t self = pthread_self();
    for (int i = 0; i < ART_MAX_THREADS; i++) {
        if (vm->threads[i].in_use && pthread_equal(vm->threads[i].tid, self)) {
            return &vm->threads[i];
        }
    }
    for (int i = 0; i < ART_MAX_THREADS; i++) {
        if (!vm->threads[i].in_use) {
            memset(&vm->threads[i], 0, sizeof(vm->threads[i]));
            vm->threads[i].in_use = 1;
            vm->threads[i].tid = self;
            return &vm->threads[i];
        }
    }
    return &vm->threads[0];
}

void art_vm_lock(art_vm_t *vm) {
    if (!vm) return;
    pthread_t self = pthread_self();
    pthread_mutex_lock(&vm->raw_mutex);
    while (vm->lock_depth > 0 && !pthread_equal(vm->lock_owner, self)) {
        pthread_cond_wait(&vm->lock_cond, &vm->raw_mutex);
    }
    int fresh = (vm->lock_depth == 0);
    vm->lock_owner = self;
    vm->lock_depth++;
    if (fresh) {
        art_thread_slot_t *tls = art_vm_tls(vm);
        if (tls) {
            vm->pending_exception = tls->pending_exception;
            vm->call_depth = tls->call_depth;
        }
    }
    pthread_mutex_unlock(&vm->raw_mutex);
}

void art_vm_unlock(art_vm_t *vm) {
    if (!vm) return;
    pthread_mutex_lock(&vm->raw_mutex);
    if (vm->lock_depth > 0) {
        if (vm->lock_depth == 1) {
            art_thread_slot_t *tls = art_vm_tls(vm);
            if (tls) {
                tls->pending_exception = vm->pending_exception;
                tls->call_depth = vm->call_depth;
            }
        }
        vm->lock_depth--;
        if (vm->lock_depth == 0) {
            pthread_cond_broadcast(&vm->lock_cond);
        }
    }
    pthread_mutex_unlock(&vm->raw_mutex);
}

int art_vm_unlock_all(art_vm_t *vm) {
    if (!vm) return 0;
    pthread_mutex_lock(&vm->raw_mutex);
    int saved = vm->lock_depth;
    if (saved > 0) {
        art_thread_slot_t *tls = art_vm_tls(vm);
        if (tls) {
            tls->pending_exception = vm->pending_exception;
            tls->call_depth = vm->call_depth;
        }
        vm->lock_depth = 0;
        pthread_cond_broadcast(&vm->lock_cond);
    }
    pthread_mutex_unlock(&vm->raw_mutex);
    return saved;
}

void art_vm_relock_all(art_vm_t *vm, int saved_depth) {
    if (!vm || saved_depth <= 0) return;
    pthread_t self = pthread_self();
    pthread_mutex_lock(&vm->raw_mutex);
    while (vm->lock_depth > 0 && !pthread_equal(vm->lock_owner, self)) {
        pthread_cond_wait(&vm->lock_cond, &vm->raw_mutex);
    }
    vm->lock_owner = self;
    vm->lock_depth = saved_depth;
    art_thread_slot_t *tls = art_vm_tls(vm);
    if (tls) {
        vm->pending_exception = tls->pending_exception;
        vm->call_depth = tls->call_depth;
    }
    pthread_mutex_unlock(&vm->raw_mutex);
}

void art_vm_yield_lock(art_vm_t *vm) {
    if (!vm) return;
    art_thread_slot_t *tls = art_vm_tls(vm);
    int is_worker = (tls && tls->is_worker);
    int saved = art_vm_unlock_all(vm);
    if (is_worker) {
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = 200000L; /* 0.2 ms so UI/network threads reliably acquire the VM lock */
        (void)nanosleep(&ts, NULL);
    } else {
        sched_yield();
    }
    art_vm_relock_all(vm, saved);
}

void art_vm_wait_cond(art_vm_t *vm, int64_t timeout_ms) {
    if (!vm) return;
    pthread_t self = pthread_self();
    pthread_mutex_lock(&vm->raw_mutex);
    int saved = vm->lock_depth;
    art_thread_slot_t *tls = art_vm_tls(vm);
    if (saved > 0 && tls) {
        tls->pending_exception = vm->pending_exception;
        tls->call_depth = vm->call_depth;
        vm->lock_depth = 0;
        pthread_cond_broadcast(&vm->lock_cond);
    }
    if (!vm->shutting_down) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        int64_t wait_ms = (timeout_ms > 0) ? timeout_ms : 250;
        if (wait_ms > 500) wait_ms = 500;
        ts.tv_sec += (time_t)(wait_ms / 1000);
        ts.tv_nsec += (long)((wait_ms % 1000) * 1000000L);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        (void)pthread_cond_timedwait(&vm->wait_cond, &vm->raw_mutex, &ts);
    }
    if (saved > 0) {
        while (vm->lock_depth > 0 && !pthread_equal(vm->lock_owner, self)) {
            pthread_cond_wait(&vm->lock_cond, &vm->raw_mutex);
        }
        vm->lock_owner = self;
        vm->lock_depth = saved;
        if (tls) {
            vm->pending_exception = tls->pending_exception;
            vm->call_depth = tls->call_depth;
        }
    }
    pthread_mutex_unlock(&vm->raw_mutex);
}

void art_vm_notify_cond(art_vm_t *vm) {
    if (!vm) return;
    pthread_mutex_lock(&vm->raw_mutex);
    pthread_cond_broadcast(&vm->wait_cond);
    pthread_mutex_unlock(&vm->raw_mutex);
}

void art_vm_monitor_enter(art_vm_t *vm, art_object_t *obj) {
    if (!vm || !obj) return;
    pthread_t self = pthread_self();
    while (obj->mon_count > 0 && !pthread_equal(obj->mon_owner, self) && !vm->shutting_down) {
        art_vm_wait_cond(vm, 10);
    }
    if (!vm->shutting_down) {
        if (obj->mon_count == 0) obj->mon_owner = self;
        obj->mon_count++;
    }
}

void art_vm_monitor_exit(art_vm_t *vm, art_object_t *obj) {
    if (!vm || !obj) return;
    pthread_t self = pthread_self();
    if (obj->mon_count > 0 && pthread_equal(obj->mon_owner, self)) {
        obj->mon_count--;
        if (obj->mon_count == 0) {
            art_vm_notify_cond(vm);
        }
    }
}

void art_vm_register_fd(art_vm_t *vm, int fd) {
    if (!vm || fd < 0) return;
    for (int i = 0; i < ART_MAX_ACTIVE_FDS; i++) {
        if (vm->active_fds[i] == fd) return;
    }
    for (int i = 0; i < ART_MAX_ACTIVE_FDS; i++) {
        if (vm->active_fds[i] < 0) {
            vm->active_fds[i] = fd;
            return;
        }
    }
}

void art_vm_unregister_fd(art_vm_t *vm, int fd) {
    if (!vm || fd < 0) return;
    for (int i = 0; i < ART_MAX_ACTIVE_FDS; i++) {
        if (vm->active_fds[i] == fd) {
            vm->active_fds[i] = -1;
        }
    }
}

typedef struct {
    art_vm_t *vm;
    art_object_t *thread_obj;
    art_object_t *runnable_obj;
    int slot_idx;
} art_thread_start_arg_t;

static void *art_worker_thread_main(void *arg_ptr) {
    art_thread_start_arg_t *a = (art_thread_start_arg_t *)arg_ptr;
    art_vm_t *vm = a->vm;
    art_object_t *thread_obj = a->thread_obj;
    art_object_t *runnable_obj = a->runnable_obj;
    int slot_idx = a->slot_idx;
    free(a);

    art_vm_lock(vm);
    if (slot_idx >= 0 && slot_idx < ART_MAX_THREADS) {
        vm->threads[slot_idx].tid = pthread_self();
        vm->threads[slot_idx].thread_obj = thread_obj;
        vm->threads[slot_idx].is_worker = 1;
    }
    if (!vm->shutting_down) {
        art_object_t *target = runnable_obj ? runnable_obj : thread_obj;
        if (target) {
            art_value_t ret = art_val_void();
            (void)art_vm_invoke_resolved(vm, target->class_desc, "run", "()V",
                                         target, NULL, 0, 0, &ret);
            vm->pending_exception = NULL;
        }
    }
    if (slot_idx >= 0 && slot_idx < ART_MAX_THREADS) {
        vm->threads[slot_idx].finished = 1;
    }
    art_vm_unlock(vm);
    return NULL;
}

static void art_vm_reap_finished_threads(art_vm_t *vm) {
    if (!vm) return;
    pthread_t self = pthread_self();
    for (int i = 1; i < ART_MAX_THREADS; i++) {
        if (vm->threads[i].in_use && vm->threads[i].is_worker && vm->threads[i].finished &&
            !pthread_equal(vm->threads[i].tid, self)) {
            pthread_t dead_tid = vm->threads[i].tid;
            vm->threads[i].in_use = 0;
            vm->threads[i].finished = 0;
            vm->threads[i].thread_obj = NULL;
            (void)pthread_join(dead_tid, NULL);
        }
    }
}

int art_vm_spawn_thread(art_vm_t *vm, art_object_t *thread_obj, art_object_t *runnable_obj) {
    if (!vm || vm->shutting_down) return -1;
    art_vm_reap_finished_threads(vm);
    int slot_idx = -1;
    for (int i = 1; i < ART_MAX_THREADS; i++) {
        if (!vm->threads[i].in_use) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx < 0) return -1;

    art_thread_start_arg_t *arg = (art_thread_start_arg_t *)calloc(1, sizeof(*arg));
    if (!arg) return -1;
    arg->vm = vm;
    arg->thread_obj = thread_obj;
    arg->runnable_obj = runnable_obj;
    arg->slot_idx = slot_idx;

    memset(&vm->threads[slot_idx], 0, sizeof(vm->threads[slot_idx]));
    vm->threads[slot_idx].in_use = 1;
    vm->threads[slot_idx].is_worker = 1;
    vm->threads[slot_idx].thread_obj = thread_obj;

    pthread_t tid;
    pthread_attr_t attr;
    int have_attr = (pthread_attr_init(&attr) == 0);
    if (have_attr) {
        (void)pthread_attr_setstacksize(&attr, 4 * 1024 * 1024);
    }
    int prc = pthread_create(&tid, have_attr ? &attr : NULL, art_worker_thread_main, arg);
    if (have_attr) {
        (void)pthread_attr_destroy(&attr);
    }
    if (prc != 0) {
        vm->threads[slot_idx].in_use = 0;
        free(arg);
        return -1;
    }
    vm->threads[slot_idx].tid = tid;
    return 0;
}

/* --- Handler / Looper Message Queue & Choreographer --- */

void art_vm_post_message(art_vm_t *vm, art_object_t *handler_obj,
                         art_object_t *runnable_obj, art_object_t *message_obj,
                         int32_t what, int64_t delay_ms) {
    if (!vm) return;
    if (vm->looper_msg_count >= vm->looper_msg_cap) {
        size_t ncap = vm->looper_msg_cap ? vm->looper_msg_cap * 2 : 32;
        art_looper_msg_t *nm = (art_looper_msg_t *)realloc(
            vm->looper_msgs, ncap * sizeof(art_looper_msg_t));
        if (!nm) return;
        vm->looper_msgs = nm;
        vm->looper_msg_cap = ncap;
    }
    art_looper_msg_t *m = &vm->looper_msgs[vm->looper_msg_count++];
    m->handler_obj = handler_obj;
    m->runnable_obj = runnable_obj;
    m->message_obj = message_obj;
    m->what = what;
    m->when_ms = art_vm_now_ms() + (delay_ms > 0 ? delay_ms : 0);
    m->cancelled = 0;
}

void art_vm_remove_messages(art_vm_t *vm, art_object_t *handler_obj,
                            art_object_t *runnable_obj, int32_t what,
                            int filter_what, int remove_all) {
    if (!vm) return;
    for (size_t i = 0; i < vm->looper_msg_count; i++) {
        art_looper_msg_t *m = &vm->looper_msgs[i];
        if (m->cancelled) continue;
        if (handler_obj && m->handler_obj != handler_obj) continue;
        if (remove_all) {
            m->cancelled = 1;
        } else if (runnable_obj && m->runnable_obj == runnable_obj) {
            m->cancelled = 1;
        } else if (filter_what && m->what == what) {
            m->cancelled = 1;
        }
    }
}

int art_vm_has_messages(art_vm_t *vm, art_object_t *handler_obj, int32_t what) {
    if (!vm) return 0;
    for (size_t i = 0; i < vm->looper_msg_count; i++) {
        const art_looper_msg_t *m = &vm->looper_msgs[i];
        if (!m->cancelled && (!handler_obj || m->handler_obj == handler_obj) && m->what == what) {
            return 1;
        }
    }
    return 0;
}

void art_vm_add_frame_callback(art_vm_t *vm, art_object_t *cb_obj, int64_t delay_ms) {
    if (!vm || !cb_obj) return;
    for (size_t i = 0; i < vm->frame_cb_count; i++) {
        if (!vm->frame_cbs[i].active) {
            vm->frame_cbs[i].callback_obj = cb_obj;
            vm->frame_cbs[i].when_ms = art_vm_now_ms() + (delay_ms > 0 ? delay_ms : 0);
            vm->frame_cbs[i].active = 1;
            return;
        }
    }
    if (vm->frame_cb_count >= vm->frame_cb_cap) {
        size_t ncap = vm->frame_cb_cap ? vm->frame_cb_cap * 2 : 8;
        art_choreographer_cb_t *nc = (art_choreographer_cb_t *)realloc(
            vm->frame_cbs, ncap * sizeof(art_choreographer_cb_t));
        if (!nc) return;
        vm->frame_cbs = nc;
        vm->frame_cb_cap = ncap;
    }
    art_choreographer_cb_t *c = &vm->frame_cbs[vm->frame_cb_count++];
    c->callback_obj = cb_obj;
    c->when_ms = art_vm_now_ms() + (delay_ms > 0 ? delay_ms : 0);
    c->active = 1;
}

void art_vm_remove_frame_callback(art_vm_t *vm, art_object_t *cb_obj) {
    if (!vm || !cb_obj) return;
    for (size_t i = 0; i < vm->frame_cb_count; i++) {
        if (vm->frame_cbs[i].active && vm->frame_cbs[i].callback_obj == cb_obj) {
            vm->frame_cbs[i].active = 0;
        }
    }
}

/* --- Heap Object Management --- */

static art_object_t *vm_alloc_object(art_vm_t *vm) {
    if (!vm) return NULL;
    art_object_t *obj = (art_object_t *)calloc(1, sizeof(art_object_t));
    if (!obj) return NULL;
    if (vm->obj_count >= vm->obj_cap) {
        size_t ncap = vm->obj_cap ? vm->obj_cap * 2 : 128;
        art_object_t **no = (art_object_t **)realloc(vm->objects, ncap * sizeof(art_object_t *));
        if (!no) {
            free(obj);
            return NULL;
        }
        vm->objects = no;
        vm->obj_cap = ncap;
    }
    vm->objects[vm->obj_count++] = obj;
    return obj;
}

static void free_object(art_vm_t *vm, art_object_t *obj) {
    if (!obj) return;
    art_net_io_cleanup_object(obj);
    art_graphics_cleanup_object(vm, obj);
    free(obj->str_buf);
    free(obj->array_data);
    free(obj->fields);
    if (obj->map_keys) {
        for (size_t i = 0; i < obj->map_count; i++) {
            free(obj->map_keys[i]);
        }
        free(obj->map_keys);
    }
    free(obj->map_key_objs);
    free(obj->map_vals);
    free(obj);
}

art_object_t *art_vm_new_string(art_vm_t *vm, const char *utf8) {
    art_object_t *obj = vm_alloc_object(vm);
    if (!obj) return NULL;
    obj->kind = ART_OBJ_STRING;
    snprintf(obj->class_desc, sizeof(obj->class_desc), "Ljava/lang/String;");
    const char *s = utf8 ? utf8 : "";
    size_t len = strlen(s);
    obj->str_buf = (char *)malloc(len + 1);
    if (obj->str_buf) {
        memcpy(obj->str_buf, s, len + 1);
        obj->str_len = len;
        obj->str_cap = len + 1;
    }
    return obj;
}

const char *art_obj_get_string(const art_object_t *obj) {
    if (!obj) return NULL;
    if (obj->str_buf) return obj->str_buf;
    for (size_t i = 0; i < obj->field_count; i++) {
        if (strcmp(obj->fields[i].name, "__text") == 0 &&
            obj->fields[i].val.kind == ART_VAL_OBJECT &&
            obj->fields[i].val.v.l &&
            obj->fields[i].val.v.l->str_buf) {
            return obj->fields[i].val.v.l->str_buf;
        }
    }
    return NULL;
}

const char *art_obj_get_class_desc(const art_object_t *obj) {
    return obj ? obj->class_desc : NULL;
}

art_object_t *art_vm_new_object(art_vm_t *vm, const char *class_name) {
    art_object_t *obj = vm_alloc_object(vm);
    if (!obj) return NULL;
    obj->kind = ART_OBJ_INSTANCE;
    art_normalize_class_desc(class_name ? class_name : "Ljava/lang/Object;",
                             obj->class_desc, sizeof(obj->class_desc));
    if (strcmp(obj->class_desc, "Ljava/lang/StringBuilder;") == 0 ||
        strcmp(obj->class_desc, "Ljava/lang/StringBuffer;") == 0) {
        obj->str_cap = 64;
        obj->str_buf = (char *)calloc(1, obj->str_cap);
        obj->str_len = 0;
    }
    return obj;
}

void art_obj_set_peer(art_object_t *obj, void *peer) {
    if (obj) obj->native_peer = peer;
}

void *art_obj_get_peer(const art_object_t *obj) {
    return obj ? obj->native_peer : NULL;
}

static dex_class_def_t *find_any_class_def(art_vm_t *vm, const char *class_desc);

static const char *resolve_dex_field_owner(art_vm_t *vm, const char *ref_cls, const char *field_name) {
    if (!vm || !ref_cls || !field_name) return NULL;
    const char *cur = ref_cls;
    for (int depth = 0; depth < 16 && cur && *cur; depth++) {
        dex_class_def_t *cd = find_any_class_def(vm, cur);
        if (!cd) return NULL;
        (void)dex_ensure_class_loaded(cd);
        for (size_t i = 0; i < cd->instance_field_count; i++) {
            if (cd->instance_fields[i].name && strcmp(cd->instance_fields[i].name, field_name) == 0) {
                return cd->class_desc;
            }
        }
        cur = cd->super_desc;
    }
    return NULL;
}

static int art_obj_set_field_decl(art_object_t *obj, const char *decl_cls, const char *name, art_value_t val) {
    if (!obj || !name) return -1;
    const char *dc = decl_cls ? decl_cls : "";
    for (size_t i = 0; i < obj->field_count; i++) {
        if (strcmp(obj->fields[i].name, name) == 0 &&
            (dc[0] == '\0' || strcmp(obj->fields[i].decl_cls, dc) == 0)) {
            obj->fields[i].val = val;
            return 0;
        }
    }
    if (dc[0] != '\0') {
        for (size_t i = 0; i < obj->field_count; i++) {
            if (strcmp(obj->fields[i].name, name) == 0 && obj->fields[i].decl_cls[0] == '\0') {
                obj->fields[i].val = val;
                return 0;
            }
        }
    }
    if (obj->field_count >= obj->field_cap) {
        size_t ncap = obj->field_cap ? obj->field_cap * 2 : 8;
        art_field_slot_t *nf = (art_field_slot_t *)realloc(obj->fields, ncap * sizeof(art_field_slot_t));
        if (!nf) return -1;
        obj->fields = nf;
        obj->field_cap = ncap;
    }
    art_field_slot_t *slot = &obj->fields[obj->field_count++];
    snprintf(slot->decl_cls, sizeof(slot->decl_cls), "%.127s", dc);
    snprintf(slot->name, sizeof(slot->name), "%.95s", name);
    slot->val = val;
    return 0;
}

static int art_obj_get_field_decl(const art_object_t *obj, const char *decl_cls, const char *name, art_value_t *out_val) {
    if (!obj || !name || !out_val) return -1;
    const char *dc = decl_cls ? decl_cls : "";
    for (size_t i = 0; i < obj->field_count; i++) {
        if (strcmp(obj->fields[i].name, name) == 0 &&
            (dc[0] == '\0' || strcmp(obj->fields[i].decl_cls, dc) == 0)) {
            *out_val = obj->fields[i].val;
            return 0;
        }
    }
    if (dc[0] != '\0') {
        for (size_t i = 0; i < obj->field_count; i++) {
            if (strcmp(obj->fields[i].name, name) == 0 && obj->fields[i].decl_cls[0] == '\0') {
                *out_val = obj->fields[i].val;
                return 0;
            }
        }
    }
    *out_val = art_val_int(0);
    return -1;
}

int art_obj_set_field(art_object_t *obj, const char *name, art_value_t val) {
    return art_obj_set_field_decl(obj, NULL, name, val);
}

int art_obj_get_field(const art_object_t *obj, const char *name, art_value_t *out_val) {
    return art_obj_get_field_decl(obj, NULL, name, out_val);
}

art_object_t *art_vm_new_array(art_vm_t *vm, const char *elem_desc, int32_t length) {
    if (!vm || length < 0) return NULL;
    art_object_t *arr = vm_alloc_object(vm);
    if (!arr) return NULL;
    arr->kind = ART_OBJ_ARRAY;
    if (elem_desc && elem_desc[0] == '[') {
        snprintf(arr->class_desc, sizeof(arr->class_desc), "%s", elem_desc);
        snprintf(arr->elem_desc, sizeof(arr->elem_desc), "%s", elem_desc + 1);
    } else {
        const char *ed = elem_desc ? elem_desc : "I";
        snprintf(arr->class_desc, sizeof(arr->class_desc), "[%s", ed);
        snprintf(arr->elem_desc, sizeof(arr->elem_desc), "%s", ed);
    }
    arr->array_len = length;
    arr->array_data = (art_value_t *)calloc((size_t)(length > 0 ? length : 1), sizeof(art_value_t));
    if (!arr->array_data) return NULL;
    char et = arr->elem_desc[0];
    art_value_t def = art_val_int(0);
    if (et == 'J') def = art_val_long(0);
    else if (et == 'F') def = art_val_float(0.0f);
    else if (et == 'D') def = art_val_double(0.0);
    else if (et == 'L' || et == '[') def = art_val_obj(NULL);
    for (int32_t i = 0; i < length; i++) {
        arr->array_data[i] = def;
    }
    return arr;
}

int32_t art_array_length(const art_object_t *arr) {
    if (!arr || arr->kind != ART_OBJ_ARRAY) return -1;
    return arr->array_len;
}

int art_array_get(const art_object_t *arr, int32_t idx, art_value_t *out_val) {
    if (!arr || arr->kind != ART_OBJ_ARRAY || !out_val || idx < 0 || idx >= arr->array_len) {
        return -1;
    }
    *out_val = arr->array_data[idx];
    return 0;
}

int art_array_set(art_object_t *arr, int32_t idx, art_value_t val) {
    if (!arr || arr->kind != ART_OBJ_ARRAY || idx < 0 || idx >= arr->array_len) {
        return -1;
    }
    arr->array_data[idx] = val;
    return 0;
}

/* --- VM Lifecycle --- */

art_vm_t *art_vm_create(void) {
    art_vm_t *vm = (art_vm_t *)calloc(1, sizeof(art_vm_t));
    if (!vm) return NULL;
    pthread_mutex_init(&vm->raw_mutex, NULL);
    pthread_cond_init(&vm->lock_cond, NULL);
    pthread_cond_init(&vm->wait_cond, NULL);
    for (int i = 0; i < ART_MAX_ACTIVE_FDS; i++) {
        vm->active_fds[i] = -1;
    }
    vm->threads[0].in_use = 1;
    vm->threads[0].tid = pthread_self();
    vm->threads[0].is_worker = 0;
    art_libcore_init(vm);
    art_jni_init(vm);
    return vm;
}

static art_vm_t *g_active_asset_vm = NULL;

typedef struct {
    char path[1024];
    size_t size;
} art_ndk_asset_t;

static void asset_ensure_dir(const char *dir) {
    if (!dir || !*dir) return;
    char tmp[640];
    snprintf(tmp, sizeof(tmp), "%s", dir);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0755);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0755);
}

static void *bridge_AAssetManager_fromJava(void *env, void *assetManager) {
    (void)env;
    (void)assetManager;
    static int g_amgr_fallback = 1;
    return g_active_asset_vm ? (void *)g_active_asset_vm : (void *)&g_amgr_fallback;
}

static void *bridge_AAssetManager_open(void *mgr, const char *filename, int mode) {
    (void)mode;
    art_vm_t *vm = g_active_asset_vm;
    if (!vm && mgr) {
        /* mgr could be fallback tag when vm active check not needed */
        return NULL;
    }
    if (!vm || !vm->owned_apk || !filename || !*filename) return NULL;

    char entry[512];
    if (strncmp(filename, "assets/", 7) == 0) {
        snprintf(entry, sizeof(entry), "%s", filename);
    } else {
        snprintf(entry, sizeof(entry), "assets/%s", filename);
    }
    const apk_entry_t *e = apk_find_entry(vm->owned_apk, entry);
    if (!e) return NULL;

    char safe[256];
    size_t j = 0;
    for (size_t i = 0; filename[i] && j + 1 < sizeof(safe); i++) {
        char c = filename[i];
        safe[j++] = (c == '/' || c == '\\' || c == ':') ? '_' : c;
    }
    safe[j] = '\0';

    const char *base_dir = vm->native_lib_dir[0] ? vm->native_lib_dir : "/tmp";
    char out_dir[640];
    snprintf(out_dir, sizeof(out_dir), "%.511s/assets_cache", base_dir);
    asset_ensure_dir(out_dir);

    art_ndk_asset_t *a = (art_ndk_asset_t *)calloc(1, sizeof(art_ndk_asset_t));
    if (!a) return NULL;
    snprintf(a->path, sizeof(a->path), "%.639s/%.255s", out_dir, safe);
    struct stat st;
    if (stat(a->path, &st) != 0 || (uint32_t)st.st_size != e->uncompressed_size) {
        if (apk_extract_entry(vm->owned_apk, entry, a->path) != 0) {
            free(a);
            return NULL;
        }
    }
    a->size = e->uncompressed_size;
    return a;
}

static int bridge_AAsset_openFileDescriptor(void *asset, off_t *outStart, off_t *outLength) {
    art_ndk_asset_t *a = (art_ndk_asset_t *)asset;
    if (!a || !a->path[0]) {
        errno = ENOENT;
        return -1;
    }
    int fd = open(a->path, O_RDONLY);
    if (fd < 0) return -1;
    if (outStart) *outStart = 0;
    if (outLength) *outLength = (off_t)a->size;
    return fd;
}

static void bridge_AAsset_close(void *asset) {
    free(asset);
}

static void art_vm_bind_asset_bridge(art_vm_t *vm) {
    g_active_asset_vm = vm;
    (void)bionic_register_symbol("AAssetManager_fromJava",
                                 (void *)(uintptr_t)bridge_AAssetManager_fromJava);
    (void)bionic_register_symbol("AAssetManager_open",
                                 (void *)(uintptr_t)bridge_AAssetManager_open);
    (void)bionic_register_symbol("AAsset_openFileDescriptor",
                                 (void *)(uintptr_t)bridge_AAsset_openFileDescriptor);
    (void)bionic_register_symbol("AAsset_close",
                                 (void *)(uintptr_t)bridge_AAsset_close);
}

static int ends_with_ext_ci(const char *s, const char *ext) {
    if (!s || !ext) return 0;
    size_t sl = strlen(s), el = strlen(ext);
    if (sl < el) return 0;
    const char *p = s + (sl - el);
    for (size_t i = 0; i < el; i++) {
        char a = p[i], b = ext[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = (char)(b + ('a' - 'A'));
        if (a != b) return 0;
    }
    return 1;
}

static int load_cached_superpack_dex_dir(art_vm_t *vm, const char *dex_dir, int *out_loaded) {
    if (out_loaded) *out_loaded = 0;
    DIR *d = opendir(dex_dir);
    if (!d) return 0;
    char names[32][256];
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < 32) {
        if (ent->d_name[0] == '.') continue;
        if (!ends_with_ext_ci(ent->d_name, ".dex")) continue;
        snprintf(names[count], sizeof(names[count]), "%s", ent->d_name);
        count++;
    }
    closedir(d);
    if (count == 0) return 0;

    /* Simple bubble sort by filename (secondary-1.dex, secondary-2.dex, ...) */
    for (int i = 0; i < count; i++) {
        for (int j = i + 1; j < count; j++) {
            if (strcmp(names[i], names[j]) > 0) {
                char tmp[256];
                memcpy(tmp, names[i], sizeof(tmp));
                memcpy(names[i], names[j], sizeof(tmp));
                memcpy(names[j], tmp, sizeof(tmp));
            }
        }
    }

    int loaded = 0;
    for (int i = 0; i < count; i++) {
        char p[1024];
        snprintf(p, sizeof(p), "%.639s/%.255s", dex_dir, names[i]);
        FILE *fp = fopen(p, "rb");
        if (!fp) continue;
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (sz > 112 && sz < 64L * 1024L * 1024L) {
            uint8_t *buf = (uint8_t *)malloc((size_t)sz);
            if (buf && fread(buf, 1, (size_t)sz, fp) == (size_t)sz) {
                char lerr[128] = {0};
                if (art_vm_load_dex(vm, buf, (size_t)sz, lerr, sizeof(lerr)) == 0) {
                    loaded++;
                }
            }
            free(buf);
        }
        fclose(fp);
    }
    if (out_loaded) *out_loaded = loaded;
    return loaded > 0 ? 0 : -1;
}

#if !(defined(__LP64__) || defined(_LP64) || defined(__x86_64__) || defined(__aarch64__))
static int superpack_extract_archive_file(art_vm_t *vm,
                                          const char *archive_path,
                                          const char *fmt,
                                          const char *out_dir,
                                          int load_dex,
                                          int *out_files) {
    art_value_t opts_ret = art_val_long(0);
    if (fmt && strcmp(fmt, "spo") == 0) {
        art_value_t thr_arg = art_val_int(1);
        (void)art_vm_call_static(vm, "Lcom/facebook/superpack/SuperpackArchive;",
                                 "getThreadNumOption", "(I)J", &thr_arg, 1, &opts_ret);
        art_vm_clear_exception(vm);
    }

    art_value_t rargs[3] = {
        art_val_obj(art_vm_new_string(vm, archive_path)),
        art_val_obj(art_vm_new_string(vm, fmt)),
        art_val_long(opts_ret.v.j)
    };
    art_value_t arc_ret = art_val_long(0);
    if (art_vm_call_static(vm, "Lcom/facebook/superpack/SuperpackArchive;",
                           "readNative", "(Ljava/lang/String;Ljava/lang/String;J)J",
                           rargs, 3, &arc_ret) != 0 || arc_ret.v.j == 0) {
        art_vm_clear_exception(vm);
        rargs[2] = art_val_long(0);
        if (art_vm_call_static(vm, "Lcom/facebook/superpack/SuperpackArchive;",
                               "readNative", "(Ljava/lang/String;Ljava/lang/String;J)J",
                               rargs, 3, &arc_ret) != 0 || arc_ret.v.j == 0) {
            art_vm_clear_exception(vm);
            return -1;
        }
    }

    int64_t arc = arc_ret.v.j;
    const int32_t k_chunk = 131072;
    art_object_t *chunk_arr = art_vm_new_array(vm, "[B", k_chunk);
    uint8_t *raw_chunk = (uint8_t *)malloc((size_t)k_chunk);
    if (!chunk_arr || !raw_chunk) {
        free(raw_chunk);
        art_value_t carg = art_val_long(arc);
        art_value_t vret = art_val_void();
        (void)art_vm_call_static(vm, "Lcom/facebook/superpack/SuperpackArchive;",
                                 "closeNative", "(J)V", &carg, 1, &vret);
        return -1;
    }

    int count = 0;
    for (;;) {
        art_value_t narg = art_val_long(arc);
        art_value_t fptr_ret = art_val_long(0);
        if (art_vm_call_static(vm, "Lcom/facebook/superpack/SuperpackArchive;",
                               "nextNative", "(J)J", &narg, 1, &fptr_ret) != 0 ||
            fptr_ret.v.j == 0) {
            art_vm_clear_exception(vm);
            break;
        }
        int64_t fptr = fptr_ret.v.j;

        art_value_t farg = art_val_long(fptr);
        art_value_t name_ret = art_val_obj(NULL);
        art_value_t len_ret = art_val_int(0);
        (void)art_vm_call_static(vm, "Lcom/facebook/superpack/SuperpackFile;",
                                 "getNameNative", "(J)Ljava/lang/String;", &farg, 1, &name_ret);
        (void)art_vm_call_static(vm, "Lcom/facebook/superpack/SuperpackFile;",
                                 "getLengthNative", "(J)I", &farg, 1, &len_ret);
        art_vm_clear_exception(vm);

        const char *ename = name_ret.v.l ? art_obj_get_string(name_ret.v.l) : NULL;
        int32_t elen = len_ret.v.i;
        if (ename && *ename && elen > 0 && elen < 64 * 1024 * 1024) {
            const char *slash = strrchr(ename, '/');
            const char *base = slash ? (slash + 1) : ename;
            char out_path[1024];
            snprintf(out_path, sizeof(out_path), "%.639s/%.255s", out_dir, base);

            FILE *fp = fopen(out_path, "wb");
            uint8_t *full_buf = load_dex && ends_with_ext_ci(base, ".dex")
                                ? (uint8_t *)malloc((size_t)elen) : NULL;
            int32_t off = 0;
            int ok = (fp != NULL);
            while (ok && off < elen) {
                int32_t n = elen - off;
                if (n > k_chunk) n = k_chunk;
                art_value_t rb_args[5] = {
                    art_val_long(fptr),
                    art_val_int(off),
                    art_val_int(n),
                    art_val_obj(chunk_arr),
                    art_val_int(0)
                };
                art_value_t vret = art_val_void();
                if (art_vm_call_static(vm, "Lcom/facebook/superpack/SuperpackFile;",
                                       "readBytesNative", "(JII[BI)V",
                                       rb_args, 5, &vret) != 0) {
                    art_vm_clear_exception(vm);
                    ok = 0;
                    break;
                }
                for (int32_t i = 0; i < n; i++) {
                    raw_chunk[i] = (uint8_t)(chunk_arr->array_data[i].v.i & 0xFF);
                }
                if (fwrite(raw_chunk, 1, (size_t)n, fp) != (size_t)n) {
                    ok = 0;
                    break;
                }
                if (full_buf) memcpy(full_buf + off, raw_chunk, (size_t)n);
                off += n;
            }
            if (fp) fclose(fp);
            if (ok) {
                count++;
                if (full_buf) {
                    char lerr[128] = {0};
                    (void)art_vm_load_dex(vm, full_buf, (size_t)elen, lerr, sizeof(lerr));
                }
            }
            free(full_buf);
        }

        art_value_t vret = art_val_void();
        (void)art_vm_call_static(vm, "Lcom/facebook/superpack/SuperpackFile;",
                                 "closeNative", "(J)V", &farg, 1, &vret);
        art_vm_clear_exception(vm);
    }

    free(raw_chunk);
    art_value_t carg = art_val_long(arc);
    art_value_t vret = art_val_void();
    (void)art_vm_call_static(vm, "Lcom/facebook/superpack/SuperpackArchive;",
                             "closeNative", "(J)V", &carg, 1, &vret);
    art_vm_clear_exception(vm);

    if (out_files) *out_files += count;
    return count > 0 ? 0 : -1;
}
#endif

static __attribute__((noinline)) int mirror_so_dir_to_native_cache(const char *src_dir,
                                                                   const char *dst_dir) {
    if (!src_dir || !*src_dir || !dst_dir || !*dst_dir) return 0;
    DIR *d = opendir(src_dir);
    if (!d) return 0;
    int copied = 0;
    uint8_t *buf = NULL;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (!ends_with_ext_ci(de->d_name, ".so")) continue;
        char spath[1024], dpath[1024];
        snprintf(spath, sizeof(spath), "%.639s/%.255s", src_dir, de->d_name);
        snprintf(dpath, sizeof(dpath), "%.639s/%.255s", dst_dir, de->d_name);
        struct stat sst, dst;
        if (stat(spath, &sst) != 0 || !S_ISREG(sst.st_mode) || sst.st_size <= 0) continue;
        if (stat(dpath, &dst) == 0 && dst.st_size == sst.st_size) continue;
        (void)unlink(dpath);
        if (link(spath, dpath) == 0) {
            copied++;
            continue;
        }
        if (!buf) buf = (uint8_t *)malloc(32768);
        FILE *in = buf ? fopen(spath, "rb") : NULL;
        FILE *out = in ? fopen(dpath, "wb") : NULL;
        if (in && out) {
            size_t n;
            int ok = 1;
            while ((n = fread(buf, 1, 32768, in)) > 0) {
                if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
            }
            fclose(out);
            fclose(in);
            if (ok) copied++;
            else (void)unlink(dpath);
        } else {
            if (in) fclose(in);
            if (out) fclose(out);
        }
    }
    free(buf);
    closedir(d);
    return copied;
}

static __attribute__((noinline)) void art_vm_unpack_superpack_assets(art_vm_t *vm,
                                                                     const apk_archive_t *apk,
                                                                     const char *native_cache_dir) {
    if (!vm || !apk || !native_cache_dir || !*native_cache_dir) return;

    char so_dir[640];
    snprintf(so_dir, sizeof(so_dir), "%.511s/superpack_so", native_cache_dir);
    bionic_add_search_path(native_cache_dir);
    bionic_add_search_path(so_dir);
    int mirrored_so = mirror_so_dir_to_native_cache(so_dir, native_cache_dir);

    int has_spo = (apk_find_entry(apk, "assets/secondary-program-dex-jars/store-0.dex.spo") != NULL);
    int has_spk = (apk_find_entry(apk, "assets/lib/libs.spk.xz") != NULL);
    if (!has_spo && !has_spk && !vm->compat.has_secondary_dex_assets) return;

    char dex_dir[640];
    snprintf(dex_dir, sizeof(dex_dir), "%.511s/superpack_dex", native_cache_dir);
    asset_ensure_dir(dex_dir);

    int cached_dex = 0;
    int unpacked_dex = 0;
    int unpacked_so = mirrored_so;
    (void)load_cached_superpack_dex_dir(vm, dex_dir, &cached_dex);

#if !(defined(__LP64__) || defined(_LP64) || defined(__x86_64__) || defined(__aarch64__))
    int need_so = 0;
    if (has_spk) {
        char probe_so[640];
        snprintf(probe_so, sizeof(probe_so), "%.511s/libeverythingmerged.so", native_cache_dir);
        struct stat st;
        if (stat(probe_so, &st) != 0 || st.st_size <= 0) need_so = 1;
    }

    if ((has_spo && cached_dex == 0) || need_so) {
        if (art_vm_load_native_library(vm, "superpack-jni") == 0) {
            if (has_spo && cached_dex == 0) {
                for (int idx = 0; idx < 8; idx++) {
                    char entry[128], tmp_spo[640];
                    snprintf(entry, sizeof(entry),
                             "assets/secondary-program-dex-jars/store-%d.dex.spo", idx);
                    if (!apk_find_entry(apk, entry)) break;
                    snprintf(tmp_spo, sizeof(tmp_spo), "%.511s/store-%d.dex.spo",
                             native_cache_dir, idx);
                    if (apk_extract_entry(apk, entry, tmp_spo) == 0) {
                        (void)superpack_extract_archive_file(vm, tmp_spo, "spo",
                                                             dex_dir, 1, &unpacked_dex);
                    }
                }
            }
            if (need_so) {
                char tmp_spk[640];
                snprintf(tmp_spk, sizeof(tmp_spk), "%.511s/libs.spk.xz", native_cache_dir);
                if (apk_extract_entry(apk, "assets/lib/libs.spk.xz", tmp_spk) == 0) {
                    if (superpack_extract_archive_file(vm, tmp_spk, "xz",
                                                       native_cache_dir, 0, &unpacked_so) != 0) {
                        (void)superpack_extract_archive_file(vm, tmp_spk, "spk",
                                                             native_cache_dir, 0, &unpacked_so);
                    }
                }
            }
        }
    }
#endif
    if (vm->bridge.log_print && (cached_dex > 0 || unpacked_dex > 0 || unpacked_so > 0)) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "Superpack: cached=%d unpacked_dex=%d unpacked_so=%d total_dex=%zu total_classes=%zu",
                 cached_dex, unpacked_dex, unpacked_so,
                 art_vm_dex_count(vm), art_vm_class_count(vm));
        vm->bridge.log_print(vm->bridge.user_data, 4, "Superpack", msg);
    }
}

void art_vm_destroy(art_vm_t *vm) {
    if (!vm) return;
    if (g_active_asset_vm == vm) {
        g_active_asset_vm = NULL;
    }

    /* Signal shutdown & unblock any worker threads waiting on condvars or sockets */
    pthread_mutex_lock(&vm->raw_mutex);
    vm->shutting_down = 1;
    for (int i = 0; i < ART_MAX_ACTIVE_FDS; i++) {
        if (vm->active_fds[i] >= 0) {
            (void)shutdown(vm->active_fds[i], SHUT_RDWR);
        }
    }
    pthread_cond_broadcast(&vm->wait_cond);
    pthread_cond_broadcast(&vm->lock_cond);
    pthread_mutex_unlock(&vm->raw_mutex);

    /* Join all spawned POSIX worker threads cleanly before freeing heap */
    for (int i = 1; i < ART_MAX_THREADS; i++) {
        if (vm->threads[i].in_use && vm->threads[i].is_worker) {
            (void)pthread_join(vm->threads[i].tid, NULL);
            vm->threads[i].in_use = 0;
        }
    }

    art_jni_destroy(vm);
    if (vm->owned_res) {
        apk_resources_free(vm->owned_res);
        vm->owned_res = NULL;
    }
    if (vm->owned_apk) {
        apk_close(vm->owned_apk);
        vm->owned_apk = NULL;
    }
    free(vm->looper_msgs);
    free(vm->frame_cbs);
    for (size_t i = 0; i < vm->dex_count; i++) {
        dex_file_free(vm->dex_files[i]);
    }
    free(vm->dex_files);
    for (size_t i = 0; i < vm->boot_dex_count; i++) {
        dex_file_free(vm->boot_dex_files[i]);
    }
    free(vm->boot_dex_files);
    for (size_t i = 0; i < vm->obj_count; i++) {
        free_object(vm, vm->objects[i]);
    }
    free(vm->objects);
    free(vm->statics);
    free(vm->native_fns);
    pthread_cond_destroy(&vm->wait_cond);
    pthread_cond_destroy(&vm->lock_cond);
    pthread_mutex_destroy(&vm->raw_mutex);
    free(vm);
}

void art_vm_set_bridge(art_vm_t *vm, const art_framework_bridge_t *bridge) {
    if (!vm) return;
    if (bridge) {
        vm->bridge = *bridge;
        vm->has_bridge = 1;
    } else {
        memset(&vm->bridge, 0, sizeof(vm->bridge));
        vm->has_bridge = 0;
    }
}

void art_vm_set_native_lib_dir(art_vm_t *vm, const char *dir) {
    if (!vm) return;
    snprintf(vm->native_lib_dir, sizeof(vm->native_lib_dir), "%s", dir ? dir : "");
    if (dir && *dir) {
        bionic_add_search_path(dir);
    }
}

int art_vm_load_dex(art_vm_t *vm, const uint8_t *dex_data, size_t dex_size,
                    char *errbuf, size_t errbuf_sz) {
    if (!vm) return -1;
    dex_file_t *dex = dex_parse_buffer(dex_data, dex_size, errbuf, errbuf_sz);
    if (!dex) return -1;
    if (vm->dex_count >= vm->dex_cap) {
        size_t ncap = vm->dex_cap ? vm->dex_cap * 2 : 4;
        dex_file_t **nd = (dex_file_t **)realloc(vm->dex_files, ncap * sizeof(dex_file_t *));
        if (!nd) {
            dex_file_free(dex);
            return -1;
        }
        vm->dex_files = nd;
        vm->dex_cap = ncap;
    }
    vm->dex_files[vm->dex_count++] = dex;
    return 0;
}

static int art_vm_add_boot_dex(art_vm_t *vm, const uint8_t *dex_data, size_t dex_size,
                               char *errbuf, size_t errbuf_sz) {
    if (!vm) return -1;
    dex_file_t *dex = dex_parse_buffer(dex_data, dex_size, errbuf, errbuf_sz);
    if (!dex) return -1;
    if (vm->boot_dex_count >= vm->boot_dex_cap) {
        size_t ncap = vm->boot_dex_cap ? vm->boot_dex_cap * 2 : 8;
        dex_file_t **nd = (dex_file_t **)realloc(vm->boot_dex_files, ncap * sizeof(dex_file_t *));
        if (!nd) {
            dex_file_free(dex);
            return -1;
        }
        vm->boot_dex_files = nd;
        vm->boot_dex_cap = ncap;
    }
    vm->boot_dex_files[vm->boot_dex_count++] = dex;
    return 0;
}

int art_vm_load_boot_classpath(art_vm_t *vm, const char *jar_path) {
    if (!vm || !jar_path || !*jar_path) return -1;
    apk_archive_t *boot = apk_open(jar_path, NULL, 0);
    if (!boot) return -1;
    int dex_cnt = apk_count_dex_files(boot);
    if (dex_cnt <= 0) {
        apk_close(boot);
        return -1;
    }
    int loaded = 0;
    for (int i = 0; i < dex_cnt; i++) {
        uint8_t *buf = NULL;
        size_t sz = 0;
        if (apk_read_dex_index(boot, i, &buf, &sz) == 0 && buf && sz > 0) {
            if (art_vm_add_boot_dex(vm, buf, sz, NULL, 0) == 0) loaded++;
            free(buf);
        }
    }
    apk_close(boot);
    if (loaded > 0 && vm->has_bridge && vm->bridge.log_print) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Loaded %d AOSP boot DEXes (%zu classes)",
                 loaded, art_vm_boot_class_count(vm));
        vm->bridge.log_print(vm->bridge.user_data, 4, "BootCP", msg);
    }
    return loaded > 0 ? 0 : -1;
}

size_t art_vm_boot_class_count(const art_vm_t *vm) {
    if (!vm) return 0;
    size_t total = 0;
    for (size_t i = 0; i < vm->boot_dex_count; i++) {
        total += vm->boot_dex_files[i]->class_count;
    }
    return total;
}

static void maybe_load_default_boot_classpath(art_vm_t *vm) {
    if (!vm || vm->boot_dex_attempted || vm->boot_dex_count > 0 || getenv("BB10_NO_BOOT_CP")) {
        return;
    }
    vm->boot_dex_attempted = 1;
    const char *cands[4];
    cands[0] = getenv("BB10_AOSP_BOOT_JAR");
    cands[1] = "data/aosp30/aosp30-boot.jar";
    cands[2] = "app/native/assets/aosp30-boot.jar";
    cands[3] = "simulator/aosp30/aosp30-boot.jar";
    for (int i = 0; i < 4; i++) {
        if (cands[i] && cands[i][0] && access(cands[i], R_OK) == 0) {
            if (art_vm_load_boot_classpath(vm, cands[i]) == 0) return;
        }
    }
}

int art_vm_load_apk(art_vm_t *vm, const apk_archive_t *apk,
                    const char *native_cache_dir,
                    char *errbuf, size_t errbuf_sz) {
    if (!vm || !apk) return -1;

    /* Populate APK-level compatibility metadata */
    snprintf(vm->compat.host_abi, sizeof(vm->compat.host_abi), "%s", apk_host_abi());
    vm->compat.apk_abi_count = 0;
    (void)apk_list_native_abis(apk, vm->compat.apk_abis, ART_COMPAT_MAX_ABIS,
                               &vm->compat.apk_abi_count);
    vm->compat.host_abi_lib_count = apk_count_native_libs(apk, vm->compat.host_abi);
    vm->compat.total_native_lib_count = apk_count_native_libs(apk, NULL);
    vm->compat.abi_compatible = (vm->compat.total_native_lib_count == 0 ||
                                 vm->compat.host_abi_lib_count > 0) ? 1 : 0;
    vm->compat.has_secondary_dex_assets = apk_has_secondary_dex_assets(apk);

    apk_manifest_t *man = (apk_manifest_t *)calloc(1, sizeof(*man));
    if (man) {
        if (apk_parse_manifest(apk, man, NULL, 0) == 0) {
            snprintf(vm->compat.package_name, sizeof(vm->compat.package_name), "%s", man->package_name);
            snprintf(vm->compat.app_label, sizeof(vm->compat.app_label), "%s", man->app_label);
            snprintf(vm->compat.version_name, sizeof(vm->compat.version_name), "%s", man->version_name);
            vm->compat.version_code = man->version_code;
            vm->compat.min_sdk_version = man->min_sdk_version;
            vm->compat.target_sdk_version = man->target_sdk_version;
            snprintf(vm->compat.application_class, sizeof(vm->compat.application_class), "%s", man->application_class);
            snprintf(vm->compat.main_activity, sizeof(vm->compat.main_activity), "%s", man->main_activity);
            snprintf(vm->compat.main_activity_alias, sizeof(vm->compat.main_activity_alias), "%s", man->main_activity_alias);
            vm->compat.total_activities = man->total_activity_count ? man->total_activity_count : man->activity_count;
            vm->compat.total_permissions = man->total_permission_count ? man->total_permission_count : man->permission_count;
        }
        free(man);
    }

    int dex_cnt = apk_count_dex_files(apk);
    if (dex_cnt <= 0) {
        if (errbuf && errbuf_sz > 0) snprintf(errbuf, errbuf_sz, "apk has no classes.dex");
        return -1;
    }
    for (int i = 0; i < dex_cnt; i++) {
        uint8_t *buf = NULL;
        size_t sz = 0;
        if (apk_read_dex_index(apk, i, &buf, &sz) != 0) {
            if (errbuf && errbuf_sz > 0) snprintf(errbuf, errbuf_sz, "failed to read dex #%d", i);
            return -1;
        }
        int rc = art_vm_load_dex(vm, buf, sz, errbuf, errbuf_sz);
        free(buf);
        if (rc != 0) return -1;
    }
    vm->compat.dex_count = art_vm_dex_count(vm);
    vm->compat.total_classes = art_vm_class_count(vm);

    if (vm->compat.application_class[0] != '\0') {
        vm->compat.app_class_found = art_vm_has_class(vm, vm->compat.application_class);
    }
    if (vm->compat.main_activity[0] != '\0') {
        vm->compat.main_activity_found = art_vm_has_class(vm, vm->compat.main_activity);
    }

    if (native_cache_dir && *native_cache_dir) {
        size_t extracted = 0;
        if (apk_extract_native_libs(apk, NULL, native_cache_dir, NULL, 0, &extracted) == 0) {
            art_vm_set_native_lib_dir(vm, native_cache_dir);
        }
    }

    /* Keep an owned APK + resources.arsc handle for Resources.openRawResource / getIdentifier */
    const char *ap = apk_get_path(apk);
    if (ap && *ap) {
        if (vm->owned_res) { apk_resources_free(vm->owned_res); vm->owned_res = NULL; }
        if (vm->owned_apk) { apk_close(vm->owned_apk); vm->owned_apk = NULL; }
        vm->owned_apk = apk_open(ap, NULL, 0);
        if (vm->owned_apk) {
            vm->owned_res = apk_open_resources(vm->owned_apk);
            art_vm_bind_asset_bridge(vm);
        }
    }

    art_vm_unpack_superpack_assets(vm, apk, native_cache_dir);
    maybe_load_default_boot_classpath(vm);
    vm->compat.dex_count = art_vm_dex_count(vm);
    vm->compat.total_classes = art_vm_class_count(vm);
    if (vm->compat.application_class[0] != '\0') {
        vm->compat.app_class_found = art_vm_has_class(vm, vm->compat.application_class);
    }
    if (vm->compat.main_activity[0] != '\0') {
        vm->compat.main_activity_found = art_vm_has_class(vm, vm->compat.main_activity);
    }
    return 0;
}

size_t art_vm_dex_count(const art_vm_t *vm) {
    return vm ? vm->dex_count : 0;
}

size_t art_vm_class_count(const art_vm_t *vm) {
    if (!vm) return 0;
    size_t total = 0;
    for (size_t i = 0; i < vm->dex_count; i++) {
        total += vm->dex_files[i]->class_count;
    }
    return total;
}

dex_class_def_t *art_vm_find_boot_class_def(art_vm_t *vm, const char *class_desc) {
    if (!vm || !class_desc || vm->boot_dex_count == 0) return NULL;
    char norm[192];
    art_normalize_class_desc(class_desc, norm, sizeof(norm));
    for (size_t d = 0; d < vm->boot_dex_count; d++) {
        dex_class_def_t *cd = dex_find_class(vm->boot_dex_files[d], norm);
        if (cd) return cd;
    }
    return NULL;
}

static dex_class_def_t *find_any_class_def(art_vm_t *vm, const char *class_desc) {
    dex_class_def_t *cd = art_vm_find_class_def(vm, class_desc);
    if (cd) return cd;
    return art_vm_find_boot_class_def(vm, class_desc);
}

dex_class_def_t *art_vm_find_class_def(art_vm_t *vm, const char *class_desc) {
    if (!vm || !class_desc) return NULL;
    char norm[192];
    art_normalize_class_desc(class_desc, norm, sizeof(norm));
    for (size_t d = 0; d < vm->dex_count; d++) {
        dex_class_def_t *cd = dex_find_class(vm->dex_files[d], norm);
        if (cd) return cd;
    }
    return NULL;
}

int art_vm_has_class(const art_vm_t *vm, const char *class_name) {
    return art_vm_find_class_def((art_vm_t *)vm, class_name) != NULL ? 1 : 0;
}

static const char *builtin_superclass(const char *desc) {
    if (strcmp(desc, "Ldalvik/system/PathClassLoader;") == 0) return "Ldalvik/system/BaseDexClassLoader;";
    if (strcmp(desc, "Ldalvik/system/BaseDexClassLoader;") == 0 ||
        strcmp(desc, "Ljava/lang/BootClassLoader;") == 0) return "Ljava/lang/ClassLoader;";
    if (strcmp(desc, "Ljava/lang/Object;") == 0) return NULL;
    if (strcmp(desc, "Landroid/widget/AutoCompleteTextView;") == 0 ||
        strcmp(desc, "Landroidx/appcompat/widget/AppCompatEditText;") == 0 ||
        strcmp(desc, "Landroidx/appcompat/widget/AppCompatAutoCompleteTextView;") == 0 ||
        strcmp(desc, "Landroid/support/v7/widget/AppCompatEditText;") == 0 ||
        strcmp(desc, "Lcom/google/android/material/textfield/TextInputEditText;") == 0) {
        return "Landroid/widget/EditText;";
    }
    if (strcmp(desc, "Landroid/widget/RadioButton;") == 0 ||
        strcmp(desc, "Landroid/widget/CheckBox;") == 0 ||
        strcmp(desc, "Landroid/widget/Switch;") == 0 ||
        strcmp(desc, "Landroid/widget/ToggleButton;") == 0 ||
        strcmp(desc, "Landroidx/appcompat/widget/AppCompatRadioButton;") == 0 ||
        strcmp(desc, "Landroidx/appcompat/widget/AppCompatCheckBox;") == 0 ||
        strcmp(desc, "Landroidx/appcompat/widget/SwitchCompat;") == 0) {
        return "Landroid/widget/CompoundButton;";
    }
    if (strcmp(desc, "Landroid/widget/CompoundButton;") == 0 ||
        strcmp(desc, "Landroidx/appcompat/widget/AppCompatButton;") == 0 ||
        strcmp(desc, "Landroid/support/v7/widget/AppCompatButton;") == 0 ||
        strcmp(desc, "Lcom/google/android/material/button/MaterialButton;") == 0) {
        return "Landroid/widget/Button;";
    }
    if (strcmp(desc, "Landroid/widget/Button;") == 0 ||
        strcmp(desc, "Landroid/widget/EditText;") == 0 ||
        strcmp(desc, "Landroidx/appcompat/widget/AppCompatTextView;") == 0 ||
        strcmp(desc, "Landroid/support/v7/widget/AppCompatTextView;") == 0) {
        return "Landroid/widget/TextView;";
    }
    if (strcmp(desc, "Landroid/widget/RadioGroup;") == 0 ||
        strcmp(desc, "Landroid/widget/TableLayout;") == 0 ||
        strcmp(desc, "Landroid/widget/TableRow;") == 0 ||
        strcmp(desc, "Lcom/google/android/material/textfield/TextInputLayout;") == 0) {
        return "Landroid/widget/LinearLayout;";
    }
    if (strcmp(desc, "Landroid/widget/ImageButton;") == 0 ||
        strcmp(desc, "Landroidx/appcompat/widget/AppCompatImageView;") == 0 ||
        strcmp(desc, "Landroidx/appcompat/widget/AppCompatImageButton;") == 0) {
        return "Landroid/widget/ImageView;";
    }
    if (strcmp(desc, "Landroid/widget/ListView;") == 0 ||
        strcmp(desc, "Landroid/widget/GridView;") == 0 ||
        strcmp(desc, "Landroid/widget/AbsListView;") == 0 ||
        strcmp(desc, "Landroid/widget/AdapterView;") == 0) {
        return "Landroid/view/ViewGroup;";
    }
    if (strcmp(desc, "Landroid/widget/LinearLayout;") == 0 ||
        strcmp(desc, "Landroid/widget/FrameLayout;") == 0 ||
        strcmp(desc, "Landroid/widget/RelativeLayout;") == 0 ||
        strcmp(desc, "Landroid/widget/GridLayout;") == 0 ||
        strcmp(desc, "Landroid/widget/ScrollView;") == 0 ||
        strcmp(desc, "Landroidx/core/widget/NestedScrollView;") == 0 ||
        strcmp(desc, "Landroidx/constraintlayout/widget/ConstraintLayout;") == 0 ||
        strcmp(desc, "Landroid/support/constraint/ConstraintLayout;") == 0 ||
        strcmp(desc, "Landroidx/coordinatorlayout/widget/CoordinatorLayout;") == 0 ||
        strcmp(desc, "Landroid/webkit/WebView;") == 0) {
        return "Landroid/view/ViewGroup;";
    }
    if (strcmp(desc, "Landroid/widget/TextView;") == 0 ||
        strcmp(desc, "Landroid/widget/ImageView;") == 0 ||
        strcmp(desc, "Landroid/widget/ProgressBar;") == 0 ||
        strcmp(desc, "Landroid/widget/Space;") == 0 ||
        strcmp(desc, "Landroid/view/SurfaceView;") == 0 ||
        strcmp(desc, "Landroid/view/ViewStub;") == 0 ||
        strcmp(desc, "Landroid/view/ViewGroup;") == 0) {
        return "Landroid/view/View;";
    }
    if (strcmp(desc, "Landroid/widget/FrameLayout$LayoutParams;") == 0 ||
        strcmp(desc, "Landroid/widget/LinearLayout$LayoutParams;") == 0 ||
        strcmp(desc, "Landroid/widget/RelativeLayout$LayoutParams;") == 0) {
        return "Landroid/view/ViewGroup$MarginLayoutParams;";
    }
    if (strcmp(desc, "Landroid/view/ViewGroup$MarginLayoutParams;") == 0) {
        return "Landroid/view/ViewGroup$LayoutParams;";
    }
    if (strcmp(desc, "Ljava/lang/reflect/Method;") == 0 ||
        strcmp(desc, "Ljava/lang/reflect/Field;") == 0 ||
        strcmp(desc, "Ljava/lang/reflect/Constructor;") == 0) {
        return "Ljava/lang/reflect/AccessibleObject;";
    }
    if (strcmp(desc, "Landroidx/appcompat/app/AppCompatActivity;") == 0) {
        return "Landroidx/fragment/app/FragmentActivity;";
    }
    if (strcmp(desc, "Landroid/support/v7/app/AppCompatActivity;") == 0) {
        return "Landroid/support/v4/app/FragmentActivity;";
    }
    if (strcmp(desc, "Landroidx/fragment/app/FragmentActivity;") == 0 ||
        strcmp(desc, "Landroid/support/v4/app/FragmentActivity;") == 0 ||
        strcmp(desc, "Landroidx/activity/ComponentActivity;") == 0 ||
        strcmp(desc, "Landroidx/core/app/ComponentActivity;") == 0 ||
        strcmp(desc, "Landroid/app/ListActivity;") == 0 ||
        strcmp(desc, "Landroid/app/ActivityGroup;") == 0) {
        return "Landroid/app/Activity;";
    }
    if (strcmp(desc, "Landroid/app/Activity;") == 0) {
        return "Landroid/view/ContextThemeWrapper;";
    }
    if (strcmp(desc, "Landroid/view/ContextThemeWrapper;") == 0 ||
        strcmp(desc, "Landroid/app/Application;") == 0 ||
        strcmp(desc, "Landroid/app/Service;") == 0) {
        return "Landroid/content/ContextWrapper;";
    }
    if (strcmp(desc, "Landroid/content/ContextWrapper;") == 0) return "Landroid/content/Context;";
    if (strcmp(desc, "Landroid/util/SparseLongArray;") == 0 ||
        strcmp(desc, "Landroid/util/SparseArray;") == 0 ||
        strcmp(desc, "Landroid/util/SparseIntArray;") == 0 ||
        strcmp(desc, "Landroid/util/SparseBooleanArray;") == 0 ||
        strcmp(desc, "Landroid/util/LongSparseArray;") == 0 ||
        strcmp(desc, "Landroidx/collection/LongSparseArray;") == 0) {
        return "Ljava/lang/Object;";
    }
    if (strcmp(desc, "Lorg/json/JSONException;") == 0 ||
        strcmp(desc, "Landroid/util/AndroidException;") == 0) return "Ljava/lang/Exception;";
    if (strcmp(desc, "Landroid/content/pm/PackageManager$NameNotFoundException;") == 0) {
        return "Landroid/util/AndroidException;";
    }
    if (strcmp(desc, "Ljava/lang/UnsatisfiedLinkError;") == 0) return "Ljava/lang/LinkageError;";
    if (strcmp(desc, "Ljava/lang/LinkageError;") == 0) return "Ljava/lang/Error;";
    if (strcmp(desc, "Ljava/lang/Error;") == 0 ||
        strcmp(desc, "Ljava/lang/Exception;") == 0) return "Ljava/lang/Throwable;";
    if (strcmp(desc, "Landroid/opengl/GLSurfaceView;") == 0) {
        return "Landroid/view/SurfaceView;";
    }
    if (strcmp(desc, "Landroid/os/HandlerThread;") == 0) {
        return "Ljava/lang/Thread;";
    }
    if (strcmp(desc, "Ljavax/net/ssl/SSLSocket;") == 0) {
        return "Ljava/net/Socket;";
    }
    if (strcmp(desc, "Ljavax/net/ssl/SSLSocketFactory;") == 0 ||
        strcmp(desc, "Landroid/net/SSLCertificateSocketFactory;") == 0) {
        return "Ljavax/net/SocketFactory;";
    }
    if (strcmp(desc, "Ljavax/net/ssl/HttpsURLConnection;") == 0) {
        return "Ljava/net/HttpURLConnection;";
    }
    if (strcmp(desc, "Ljava/net/HttpURLConnection;") == 0) {
        return "Ljava/net/URLConnection;";
    }
    if (strcmp(desc, "Ljava/net/InetSocketAddress;") == 0) {
        return "Ljava/net/SocketAddress;";
    }
    if (strcmp(desc, "Ljava/io/ByteArrayInputStream;") == 0 ||
        strcmp(desc, "Ljava/io/FileInputStream;") == 0 ||
        strcmp(desc, "Ljava/io/BufferedInputStream;") == 0 ||
        strcmp(desc, "Ljava/io/DataInputStream;") == 0 ||
        strcmp(desc, "Ljava/io/FilterInputStream;") == 0 ||
        strcmp(desc, "Ljava/util/zip/InflaterInputStream;") == 0 ||
        strcmp(desc, "Ljava/util/zip/GZIPInputStream;") == 0) {
        return "Ljava/io/InputStream;";
    }
    if (strcmp(desc, "Ljava/io/ByteArrayOutputStream;") == 0 ||
        strcmp(desc, "Ljava/io/FileOutputStream;") == 0 ||
        strcmp(desc, "Ljava/io/BufferedOutputStream;") == 0 ||
        strcmp(desc, "Ljava/io/DataOutputStream;") == 0 ||
        strcmp(desc, "Ljava/io/FilterOutputStream;") == 0 ||
        strcmp(desc, "Ljava/util/zip/DeflaterOutputStream;") == 0 ||
        strcmp(desc, "Ljava/util/zip/GZIPOutputStream;") == 0) {
        return "Ljava/io/OutputStream;";
    }
    if (strcmp(desc, "Landroid/graphics/drawable/BitmapDrawable;") == 0 ||
        strcmp(desc, "Landroid/graphics/drawable/ShapeDrawable;") == 0 ||
        strcmp(desc, "Landroid/graphics/drawable/ColorDrawable;") == 0 ||
        strcmp(desc, "Landroid/graphics/drawable/GradientDrawable;") == 0 ||
        strcmp(desc, "Landroid/graphics/drawable/NinePatchDrawable;") == 0 ||
        strcmp(desc, "Landroid/graphics/drawable/LayerDrawable;") == 0 ||
        strcmp(desc, "Landroid/graphics/drawable/InsetDrawable;") == 0 ||
        strcmp(desc, "Landroid/graphics/drawable/DrawableContainer;") == 0 ||
        strcmp(desc, "Landroid/graphics/drawable/ClipDrawable;") == 0 ||
        strcmp(desc, "Landroid/graphics/drawable/ScaleDrawable;") == 0) {
        return "Landroid/graphics/drawable/Drawable;";
    }
    if (strcmp(desc, "Landroid/graphics/drawable/PaintDrawable;") == 0) {
        return "Landroid/graphics/drawable/ShapeDrawable;";
    }
    if (strcmp(desc, "Landroid/graphics/drawable/RippleDrawable;") == 0) {
        return "Landroid/graphics/drawable/LayerDrawable;";
    }
    if (strcmp(desc, "Landroid/graphics/drawable/StateListDrawable;") == 0) {
        return "Landroid/graphics/drawable/DrawableContainer;";
    }
    if (strcmp(desc, "Landroid/graphics/drawable/shapes/OvalShape;") == 0 ||
        strcmp(desc, "Landroid/graphics/drawable/shapes/RoundRectShape;") == 0) {
        return "Landroid/graphics/drawable/shapes/RectShape;";
    }
    if (strcmp(desc, "Landroid/graphics/drawable/shapes/RectShape;") == 0) {
        return "Landroid/graphics/drawable/shapes/Shape;";
    }
    if (strcmp(desc, "Landroid/graphics/drawable/shapes/Shape;") == 0) {
        return "Ljava/lang/Object;";
    }
    if (strcmp(desc, "Ljava/lang/ref/WeakReference;") == 0 ||
        strcmp(desc, "Ljava/lang/ref/SoftReference;") == 0 ||
        strcmp(desc, "Ljava/lang/ref/PhantomReference;") == 0) {
        return "Ljava/lang/ref/Reference;";
    }
    if (strcmp(desc, "Ljava/lang/Thread$State;") == 0 ||
        strcmp(desc, "Landroid/graphics/Bitmap$Config;") == 0 ||
        strcmp(desc, "Landroid/graphics/Paint$Style;") == 0 ||
        strcmp(desc, "Landroid/graphics/Paint$Align;") == 0 ||
        strcmp(desc, "Landroid/graphics/Bitmap$CompressFormat;") == 0 ||
        strcmp(desc, "Landroid/graphics/Matrix$ScaleToFit;") == 0 ||
        strcmp(desc, "Landroid/graphics/drawable/GradientDrawable$Orientation;") == 0) {
        return "Ljava/lang/Enum;";
    }
    if (strcmp(desc, "Ljava/nio/MappedByteBuffer;") == 0) {
        return "Ljava/nio/ByteBuffer;";
    }
    if (strcmp(desc, "Ljava/nio/channels/FileChannel;") == 0) {
        return "Ljava/nio/channels/spi/AbstractInterruptibleChannel;";
    }
    if (strcmp(desc, "Landroid/text/TextPaint;") == 0) {
        return "Landroid/graphics/Paint;";
    }
    if (strcmp(desc, "Ljava/io/FileNotFoundException;") == 0 ||
        strcmp(desc, "Ljava/io/EOFException;") == 0 ||
        strcmp(desc, "Ljava/net/SocketTimeoutException;") == 0 ||
        strcmp(desc, "Ljava/net/UnknownHostException;") == 0 ||
        strcmp(desc, "Ljava/net/ConnectException;") == 0 ||
        strcmp(desc, "Ljava/net/SocketException;") == 0 ||
        strcmp(desc, "Ljavax/net/ssl/SSLException;") == 0) {
        return "Ljava/io/IOException;";
    }
    if (strcmp(desc, "Ljava/lang/OutOfMemoryError;") == 0 ||
        strcmp(desc, "Ljava/lang/AssertionError;") == 0) {
        return "Ljava/lang/Error;";
    }
    if (strcmp(desc, "Ljava/lang/Byte;") == 0 ||
        strcmp(desc, "Ljava/lang/Short;") == 0 ||
        strcmp(desc, "Ljava/lang/Integer;") == 0 ||
        strcmp(desc, "Ljava/lang/Long;") == 0 ||
        strcmp(desc, "Ljava/lang/Float;") == 0 ||
        strcmp(desc, "Ljava/lang/Double;") == 0 ||
        strcmp(desc, "Ljava/util/concurrent/atomic/AtomicInteger;") == 0 ||
        strcmp(desc, "Ljava/util/concurrent/atomic/AtomicLong;") == 0) {
        return "Ljava/lang/Number;";
    }
    if (strcmp(desc, "Ljava/util/concurrent/ScheduledThreadPoolExecutor;") == 0 ||
        strcmp(desc, "Ljava/util/concurrent/ThreadPoolExecutor;") == 0 ||
        strcmp(desc, "Ljava/util/concurrent/ForkJoinPool;") == 0) {
        return "Ljava/util/concurrent/AbstractExecutorService;";
    }
    if (strcmp(desc, "Ljava/util/concurrent/AbstractExecutorService;") == 0) {
        return "Ljava/util/concurrent/ExecutorService;";
    }
    if (strcmp(desc, "Ljava/util/concurrent/ScheduledExecutorService;") == 0) {
        return "Ljava/util/concurrent/ExecutorService;";
    }
    if (strcmp(desc, "Ljava/util/concurrent/ExecutorService;") == 0) {
        return "Ljava/util/concurrent/Executor;";
    }
    if (strcmp(desc, "Ljava/util/Properties;") == 0) {
        return "Ljava/util/Hashtable;";
    }
    if (strcmp(desc, "Ljava/util/GregorianCalendar;") == 0) {
        return "Ljava/util/Calendar;";
    }
    if (strcmp(desc, "Ljava/util/Stack;") == 0) {
        return "Ljava/util/Vector;";
    }
    if (strcmp(desc, "Ljava/util/Vector;") == 0 ||
        strcmp(desc, "Ljava/util/ArrayList;") == 0 ||
        strcmp(desc, "Ljava/util/LinkedList;") == 0 ||
        strcmp(desc, "Ljava/util/concurrent/CopyOnWriteArrayList;") == 0 ||
        strcmp(desc, "Ljava/util/Arrays$ArrayList;") == 0 ||
        strcmp(desc, "Ljava/util/Collections$EmptyList;") == 0 ||
        strcmp(desc, "Ljava/util/Collections$SingletonList;") == 0 ||
        strcmp(desc, "Ljava/util/Collections$UnmodifiableList;") == 0 ||
        strcmp(desc, "Ljava/util/Collections$SynchronizedList;") == 0) {
        return "Ljava/util/AbstractList;";
    }
    if (strcmp(desc, "Ljava/util/HashSet;") == 0 ||
        strcmp(desc, "Ljava/util/LinkedHashSet;") == 0 ||
        strcmp(desc, "Ljava/util/TreeSet;") == 0 ||
        strcmp(desc, "Ljava/util/concurrent/CopyOnWriteArraySet;") == 0 ||
        strcmp(desc, "Ljava/util/Collections$EmptySet;") == 0 ||
        strcmp(desc, "Ljava/util/Collections$SingletonSet;") == 0 ||
        strcmp(desc, "Ljava/util/Collections$UnmodifiableSet;") == 0 ||
        strcmp(desc, "Ljava/util/Collections$SynchronizedSet;") == 0) {
        return "Ljava/util/AbstractSet;";
    }
    if (strcmp(desc, "Ljava/util/ArrayDeque;") == 0 ||
        strcmp(desc, "Ljava/util/PriorityQueue;") == 0 ||
        strcmp(desc, "Ljava/util/concurrent/ConcurrentLinkedQueue;") == 0 ||
        strcmp(desc, "Ljava/util/concurrent/LinkedBlockingQueue;") == 0 ||
        strcmp(desc, "Ljava/util/concurrent/ArrayBlockingQueue;") == 0) {
        return "Ljava/util/AbstractQueue;";
    }
    if (strcmp(desc, "Ljava/util/AbstractList;") == 0 ||
        strcmp(desc, "Ljava/util/AbstractSet;") == 0 ||
        strcmp(desc, "Ljava/util/AbstractQueue;") == 0) {
        return "Ljava/util/AbstractCollection;";
    }
    if (strcmp(desc, "Ljava/util/HashMap;") == 0 ||
        strcmp(desc, "Ljava/util/LinkedHashMap;") == 0 ||
        strcmp(desc, "Ljava/util/TreeMap;") == 0 ||
        strcmp(desc, "Ljava/util/IdentityHashMap;") == 0 ||
        strcmp(desc, "Ljava/util/WeakHashMap;") == 0 ||
        strcmp(desc, "Ljava/util/concurrent/ConcurrentHashMap;") == 0) {
        return "Ljava/util/AbstractMap;";
    }
    if (strcmp(desc, "Landroid/database/sqlite/SQLiteDiskIOException;") == 0) {
        return "Landroid/database/sqlite/SQLiteException;";
    }
    if (strcmp(desc, "Ljava/lang/SecurityException;") == 0 ||
        strcmp(desc, "Landroid/database/sqlite/SQLiteException;") == 0) {
        return "Ljava/lang/RuntimeException;";
    }
    if (strcmp(desc, "Ljava/text/DecimalFormat;") == 0) return "Ljava/text/NumberFormat;";
    if (strcmp(desc, "Ljava/text/SimpleDateFormat;") == 0) return "Ljava/text/DateFormat;";
    if (strcmp(desc, "Ljava/text/NumberFormat;") == 0 ||
        strcmp(desc, "Ljava/text/DateFormat;") == 0) return "Ljava/text/Format;";
    if (strcmp(desc, "Ljava/text/ParseException;") == 0) return "Ljava/lang/Exception;";
    if (strcmp(desc, "Ljava/lang/RuntimeException;") == 0 ||
        strcmp(desc, "Ljava/lang/ReflectiveOperationException;") == 0 ||
        strcmp(desc, "Ljava/io/IOException;") == 0) return "Ljava/lang/Exception;";
    if (strcmp(desc, "Ljava/lang/ClassNotFoundException;") == 0 ||
        strcmp(desc, "Ljava/lang/NoSuchMethodException;") == 0 ||
        strcmp(desc, "Ljava/lang/NoSuchFieldException;") == 0) {
        return "Ljava/lang/ReflectiveOperationException;";
    }
    if (strcmp(desc, "Ljava/lang/NumberFormatException;") == 0) return "Ljava/lang/IllegalArgumentException;";
    if (strcmp(desc, "Ljava/lang/ArrayIndexOutOfBoundsException;") == 0) return "Ljava/lang/IndexOutOfBoundsException;";
    if (strcmp(desc, "Ljava/lang/NullPointerException;") == 0 ||
        strcmp(desc, "Ljava/lang/ArithmeticException;") == 0 ||
        strcmp(desc, "Ljava/lang/IndexOutOfBoundsException;") == 0 ||
        strcmp(desc, "Ljava/lang/ClassCastException;") == 0 ||
        strcmp(desc, "Ljava/lang/IllegalArgumentException;") == 0 ||
        strcmp(desc, "Ljava/lang/IllegalStateException;") == 0 ||
        strcmp(desc, "Ljava/lang/UnsupportedOperationException;") == 0 ||
        strcmp(desc, "Ljava/util/EmptyStackException;") == 0 ||
        strcmp(desc, "Ljava/util/NoSuchElementException;") == 0) return "Ljava/lang/RuntimeException;";
    return "Ljava/lang/Object;";
}

static int desc_implements_interface(art_vm_t *vm, const char *desc, const char *target, int depth) {
    if (!desc || !target || depth > 16) return 0;
    if (strcmp(desc, target) == 0) return 1;
    dex_class_def_t *cd = find_any_class_def(vm, desc);
    if (!cd) return 0;
    (void)dex_ensure_class_loaded(cd);
    for (size_t i = 0; i < cd->interface_count; i++) {
        const char *iface = cd->interfaces[i];
        if (!iface || !*iface) continue;
        if (strcmp(iface, target) == 0) return 1;
        if (desc_implements_interface(vm, iface, target, depth + 1)) return 1;
    }
    return 0;
}

static int builtin_implements_interface(const char *cls, const char *target) {
    if (!cls || !target) return 0;
    if (strcmp(cls, "Ljava/util/HashSet;") == 0 ||
        strcmp(cls, "Ljava/util/LinkedHashSet;") == 0 ||
        strcmp(cls, "Ljava/util/TreeSet;") == 0 ||
        strcmp(cls, "Ljava/util/AbstractSet;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/CopyOnWriteArraySet;") == 0 ||
        strcmp(cls, "Ljava/util/Set;") == 0) {
        return strcmp(target, "Ljava/util/Set;") == 0 ||
               strcmp(target, "Ljava/util/Collection;") == 0 ||
               strcmp(target, "Ljava/lang/Iterable;") == 0 ||
               strcmp(target, "Ljava/io/Serializable;") == 0 ||
               strcmp(target, "Ljava/lang/Cloneable;") == 0;
    }
    if (strcmp(cls, "Ljava/util/ArrayList;") == 0 ||
        strcmp(cls, "Ljava/util/LinkedList;") == 0 ||
        strcmp(cls, "Ljava/util/Vector;") == 0 ||
        strcmp(cls, "Ljava/util/Stack;") == 0 ||
        strcmp(cls, "Ljava/util/AbstractList;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/CopyOnWriteArrayList;") == 0 ||
        strcmp(cls, "Ljava/util/List;") == 0) {
        return strcmp(target, "Ljava/util/List;") == 0 ||
               strcmp(target, "Ljava/util/Collection;") == 0 ||
               strcmp(target, "Ljava/lang/Iterable;") == 0 ||
               strcmp(target, "Ljava/util/RandomAccess;") == 0 ||
               strcmp(target, "Ljava/io/Serializable;") == 0 ||
               strcmp(target, "Ljava/lang/Cloneable;") == 0;
    }
    if (strcmp(cls, "Ljava/util/ArrayDeque;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/ConcurrentLinkedQueue;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/LinkedBlockingQueue;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/ArrayBlockingQueue;") == 0 ||
        strcmp(cls, "Ljava/util/PriorityQueue;") == 0 ||
        strcmp(cls, "Ljava/util/Queue;") == 0) {
        return strcmp(target, "Ljava/util/Queue;") == 0 ||
               strcmp(target, "Ljava/util/Deque;") == 0 ||
               strcmp(target, "Ljava/util/Collection;") == 0 ||
               strcmp(target, "Ljava/lang/Iterable;") == 0;
    }
    if (strcmp(cls, "Ljava/util/AbstractCollection;") == 0 ||
        strcmp(cls, "Ljava/util/Collection;") == 0) {
        return strcmp(target, "Ljava/util/Collection;") == 0 ||
               strcmp(target, "Ljava/lang/Iterable;") == 0;
    }
    if (strcmp(cls, "Ljava/util/TreeMap;") == 0 ||
        strcmp(cls, "Ljava/util/NavigableMap;") == 0 ||
        strcmp(cls, "Ljava/util/SortedMap;") == 0) {
        return strcmp(target, "Ljava/util/Map;") == 0 ||
               strcmp(target, "Ljava/util/SortedMap;") == 0 ||
               strcmp(target, "Ljava/util/NavigableMap;") == 0 ||
               strcmp(target, "Ljava/io/Serializable;") == 0 ||
               strcmp(target, "Ljava/lang/Cloneable;") == 0;
    }
    if (strcmp(cls, "Ljava/util/HashMap;") == 0 ||
        strcmp(cls, "Ljava/util/LinkedHashMap;") == 0 ||
        strcmp(cls, "Ljava/util/EnumMap;") == 0 ||
        strcmp(cls, "Ljava/util/Hashtable;") == 0 ||
        strcmp(cls, "Ljava/util/Properties;") == 0 ||
        strcmp(cls, "Ljava/util/WeakHashMap;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/ConcurrentHashMap;") == 0 ||
        strcmp(cls, "Ljava/util/AbstractMap;") == 0 ||
        strcmp(cls, "Ljava/util/Map;") == 0) {
        return strcmp(target, "Ljava/util/Map;") == 0 ||
               strcmp(target, "Ljava/util/concurrent/ConcurrentMap;") == 0 ||
               strcmp(target, "Ljava/io/Serializable;") == 0 ||
               strcmp(target, "Ljava/lang/Cloneable;") == 0;
    }
    if (strcmp(cls, "Ljava/util/concurrent/ExecutorService;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/ScheduledExecutorService;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/AbstractExecutorService;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/ThreadPoolExecutor;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/ScheduledThreadPoolExecutor;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/ForkJoinPool;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/Executors$DelegatedExecutorService;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/Executors$FinalizableDelegatedExecutorService;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/Executors$DelegatedScheduledExecutorService;") == 0) {
        return strcmp(target, "Ljava/util/concurrent/Executor;") == 0 ||
               strcmp(target, "Ljava/util/concurrent/ExecutorService;") == 0 ||
               strcmp(target, "Ljava/util/concurrent/ScheduledExecutorService;") == 0;
    }
    if (strcmp(cls, "Ljava/util/concurrent/FutureTask;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/ScheduledFuture;") == 0 ||
        strcmp(cls, "Ljava/util/concurrent/Future;") == 0) {
        return strcmp(target, "Ljava/util/concurrent/Future;") == 0 ||
               strcmp(target, "Ljava/util/concurrent/ScheduledFuture;") == 0 ||
               strcmp(target, "Ljava/lang/Runnable;") == 0;
    }
    if (strcmp(cls, "Ljava/lang/String;") == 0 ||
        strcmp(cls, "Ljava/lang/StringBuilder;") == 0 ||
        strcmp(cls, "Ljava/lang/StringBuffer;") == 0) {
        return strcmp(target, "Ljava/lang/CharSequence;") == 0 ||
               strcmp(target, "Ljava/lang/Comparable;") == 0 ||
               strcmp(target, "Ljava/io/Serializable;") == 0;
    }
    if (strcmp(cls, "Ljava/lang/Byte;") == 0 ||
        strcmp(cls, "Ljava/lang/Short;") == 0 ||
        strcmp(cls, "Ljava/lang/Integer;") == 0 ||
        strcmp(cls, "Ljava/lang/Long;") == 0 ||
        strcmp(cls, "Ljava/lang/Float;") == 0 ||
        strcmp(cls, "Ljava/lang/Double;") == 0 ||
        strcmp(cls, "Ljava/lang/Boolean;") == 0 ||
        strcmp(cls, "Ljava/lang/Character;") == 0 ||
        strcmp(cls, "Ljava/io/File;") == 0) {
        return strcmp(target, "Ljava/lang/Comparable;") == 0 ||
               strcmp(target, "Ljava/io/Serializable;") == 0;
    }
    if (strcmp(cls, "Ljava/io/InputStream;") == 0 ||
        strcmp(cls, "Ljava/io/OutputStream;") == 0 ||
        strcmp(cls, "Ljava/io/Reader;") == 0 ||
        strcmp(cls, "Ljava/io/Writer;") == 0 ||
        strcmp(cls, "Ljava/io/RandomAccessFile;") == 0 ||
        strcmp(cls, "Ljava/nio/channels/FileChannel;") == 0 ||
        strcmp(cls, "Ljava/util/zip/ZipFile;") == 0 ||
        strcmp(cls, "Ljava/nio/channels/FileLock;") == 0) {
        return strcmp(target, "Ljava/io/Closeable;") == 0 ||
               strcmp(target, "Ljava/lang/AutoCloseable;") == 0;
    }
    if (strcmp(cls, "Landroid/content/Intent;") == 0 ||
        strcmp(cls, "Landroid/os/Bundle;") == 0 ||
        strcmp(cls, "Landroid/net/Uri;") == 0 ||
        strcmp(cls, "Landroid/content/ComponentName;") == 0 ||
        strcmp(cls, "Landroid/graphics/Rect;") == 0 ||
        strcmp(cls, "Landroid/content/ClipData;") == 0 ||
        strcmp(cls, "Landroid/app/PendingIntent;") == 0 ||
        strcmp(cls, "Landroid/app/job/JobInfo;") == 0 ||
        strcmp(cls, "Landroid/accounts/Account;") == 0) {
        return strcmp(target, "Landroid/os/Parcelable;") == 0;
    }
    if (strcmp(cls, "Ljava/util/BitSet;") == 0) {
        return strcmp(target, "Ljava/lang/Cloneable;") == 0 ||
               strcmp(target, "Ljava/io/Serializable;") == 0;
    }
    if (strcmp(cls, "Ljava/util/ListIterator;") == 0) {
        return strcmp(target, "Ljava/util/ListIterator;") == 0 ||
               strcmp(target, "Ljava/util/Iterator;") == 0;
    }
    if (strcmp(cls, "Ljavax/crypto/spec/SecretKeySpec;") == 0) {
        return strcmp(target, "Ljavax/crypto/SecretKey;") == 0 ||
               strcmp(target, "Ljava/security/Key;") == 0 ||
               strcmp(target, "Ljava/security/spec/KeySpec;") == 0 ||
               strcmp(target, "Ljava/io/Serializable;") == 0;
    }
    return 0;
}

static int desc_is_assignable_to(art_vm_t *vm, const char *src_desc, const char *target, int depth) {
    if (!src_desc || !target || depth > 8) return 0;
    if (strcmp(src_desc, target) == 0) return 1;
    if (strcmp(target, "Ljava/lang/Object;") == 0) return 1;
    if (strcmp(target, "Ljava/lang/CharSequence;") == 0 &&
        (strcmp(src_desc, "Ljava/lang/String;") == 0 ||
         strcmp(src_desc, "Ljava/lang/StringBuilder;") == 0 ||
         strcmp(src_desc, "Ljava/lang/StringBuffer;") == 0)) return 1;

    /* Array covariance & array interfaces (Cloneable, Serializable) */
    if (src_desc[0] == '[') {
        if (strcmp(target, "Ljava/lang/Cloneable;") == 0 ||
            strcmp(target, "Ljava/io/Serializable;") == 0) {
            return 1;
        }
        if (target[0] == '[') {
            const char *sc = src_desc;
            const char *tc = target;
            while (*sc == '[' && *tc == '[') {
                sc++;
                tc++;
            }
            if (strcmp(sc, tc) == 0) return 1;
            if (*tc == 'L' && strcmp(tc, "Ljava/lang/Object;") == 0 &&
                (*sc == 'L' || *sc == '[')) {
                return 1;
            }
            if (*sc == 'L' && *tc == 'L') {
                return desc_is_assignable_to(vm, sc, tc, depth + 1);
            }
        }
        return 0;
    }

    const char *cur = src_desc;
    for (int i = 0; i < 32 && cur; i++) {
        if (strcmp(cur, target) == 0) return 1;
        if (builtin_implements_interface(cur, target)) return 1;
        dex_class_def_t *cd = find_any_class_def(vm, cur);
        if (cd) {
            if (desc_implements_interface(vm, cur, target, 0)) return 1;
            if (strcmp(cd->super_desc, cur) == 0) break;
            cur = cd->super_desc;
        } else {
            cur = builtin_superclass(cur);
        }
    }
    return 0;
}

int art_obj_is_instance_of(art_vm_t *vm, const art_object_t *obj, const char *class_name) {
    if (!obj || !class_name) return 0;
    char target[192];
    art_normalize_class_desc(class_name, target, sizeof(target));
    return desc_is_assignable_to(vm, obj->class_desc, target, 0);
}

/* --- Static Fields --- */

static int is_c_peer_owned_class(const char *desc) {
    static const char *const k_owned[] = {
        "Ljava/lang/Object;",
        "Ljava/lang/Boolean;",
        "Ljava/lang/Byte;",
        "Ljava/lang/Short;",
        "Ljava/lang/Integer;",
        "Ljava/lang/Long;",
        "Ljava/lang/Float;",
        "Ljava/lang/Double;",
        "Ljava/lang/Character;",
        "Ljava/lang/Class;",
        "Ljava/lang/Throwable;",
        "Ljava/lang/String;",
        "Ljava/lang/StringBuilder;",
        "Ljava/lang/StringBuffer;",
        "Ljava/lang/Thread;",
        "Ljava/lang/System;",
        "Ljava/lang/Runtime;",
        "Ljava/util/ArrayList;",
        "Ljava/util/LinkedList;",
        "Ljava/util/HashMap;",
        "Ljava/util/LinkedHashMap;",
        "Ljava/util/HashSet;",
        "Ljava/util/TreeMap;",
        "Ljava/util/concurrent/ConcurrentHashMap;",
        "Ljava/io/File;",
        "Ljava/io/InputStream;",
        "Ljava/io/OutputStream;",
        "Ljava/io/ByteArrayInputStream;",
        "Ljava/io/ByteArrayOutputStream;",
        "Ljava/io/BufferedInputStream;",
        "Ljava/io/BufferedOutputStream;",
        "Ljava/io/DataInputStream;",
        "Ljava/io/DataOutputStream;",
        "Ljava/io/FilterInputStream;",
        "Ljava/io/FilterOutputStream;",
        "Ljava/io/FileInputStream;",
        "Ljava/io/FileOutputStream;",
        "Ljava/io/RandomAccessFile;",
        "Ljava/net/Socket;",
        "Ljavax/net/ssl/SSLSocket;",
        "Ljavax/net/ssl/SSLParameters;",
        "Ljavax/net/ssl/SNIHostName;",
        "Ljava/net/HttpURLConnection;",
        "Ljavax/net/ssl/HttpsURLConnection;",
        "Landroid/graphics/Bitmap;",
        "Landroid/graphics/Canvas;",
        "Landroid/graphics/Paint;",
        "Landroid/graphics/Path;",
        "Landroid/graphics/Matrix;",
        "Landroid/graphics/Typeface;",
        "Landroid/graphics/Typeface$Builder;",
        "Landroid/graphics/fonts/Font$Builder;",
        "Landroid/view/Display;",
        "Landroid/view/View;",
        "Landroid/view/ViewGroup;",
        "Landroid/view/FrameLayout;",
        "Landroid/widget/FrameLayout;",
        "Landroid/widget/LinearLayout;",
        "Landroid/widget/TextView;",
        "Landroid/widget/Button;",
        "Landroid/widget/EditText;",
        "Landroid/widget/ImageView;",
        "Landroid/widget/ScrollView;",
        "Landroid/webkit/WebView;",
        "Landroid/view/SurfaceView;",
        "Landroid/app/Activity;",
        "Landroid/view/ContextThemeWrapper;",
        "Landroid/content/Context;",
        "Landroid/content/ContextWrapper;",
        "Landroid/content/res/Resources;",
        "Landroid/app/Application;",
        "Landroid/os/Build;",
        "Landroid/os/Build$VERSION;",
        "Landroid/os/Handler;",
        "Landroid/os/Looper;",
        "Landroid/os/LocaleList;",
        "Landroid/os/Binder;",
        "Landroid/os/BinderProxy;",
        "Landroid/system/Os;",
        "Landroid/system/OsConstants;",
        "Llibcore/io/Linux;",
        "Landroid/view/WindowMetrics;",
        "Ldalvik/system/BlockGuard;",
        "Landroid/os/Bundle;",
        "Landroid/content/Intent;",
        "Landroid/os/Parcel;",
        "Lorg/json/JSONObject;",
        "Lorg/json/JSONArray;",
        "Landroid/util/JsonReader;",
        "Landroid/util/SparseArray;",
        "Landroid/util/SparseIntArray;",
        "Landroid/util/SparseLongArray;",
        "Landroid/util/LongSparseArray;",
        "Ljava/util/concurrent/ThreadLocalRandom;",
        "Ljava/text/DecimalFormat;",
        "Ljava/text/NumberFormat;",
        "Ljava/text/DecimalFormatSymbols;"
    };
    if (!desc) return 0;
    for (size_t i = 0; i < sizeof(k_owned) / sizeof(k_owned[0]); i++) {
        if (strcmp(desc, k_owned[i]) == 0) return 1;
    }
    return 0;
}

static const char *resolve_dex_static_field_owner(art_vm_t *vm, const char *ref_cls, const char *field_name) {
    if (!vm || !ref_cls || !field_name) return ref_cls;
    const char *cur = ref_cls;
    for (int depth = 0; depth < 16 && cur && *cur; depth++) {
        dex_class_def_t *cd = find_any_class_def(vm, cur);
        if (!cd) break;
        (void)dex_ensure_class_loaded(cd);
        for (size_t i = 0; i < cd->static_field_count; i++) {
            if (cd->static_fields[i].name && strcmp(cd->static_fields[i].name, field_name) == 0) {
                return cd->class_desc;
            }
        }
        /* Check implemented interfaces for interface constants */
        for (size_t i = 0; i < cd->interface_count; i++) {
            dex_class_def_t *icd = find_any_class_def(vm, cd->interfaces[i]);
            if (!icd) continue;
            (void)dex_ensure_class_loaded(icd);
            for (size_t j = 0; j < icd->static_field_count; j++) {
                if (icd->static_fields[j].name && strcmp(icd->static_fields[j].name, field_name) == 0) {
                    return icd->class_desc;
                }
            }
        }
        if (!cd->super_desc || strcmp(cd->super_desc, cur) == 0) break;
        cur = cd->super_desc;
    }
    return ref_cls;
}

int art_vm_get_static_field(art_vm_t *vm, const char *class_desc, const char *name, art_value_t *out) {
    if (!vm || !class_desc || !name || !out) return -1;
    char norm[192];
    art_normalize_class_desc(class_desc, norm, sizeof(norm));

    /* Check pre-seeded C statics / built-in hooks first when class is NOT in app DEX */
    if (!art_vm_find_class_def(vm, norm)) {
        char pre_key[256];
        snprintf(pre_key, sizeof(pre_key), "%s->%s", norm, name);
        for (size_t i = 0; i < vm->static_count; i++) {
            if (strcmp(vm->statics[i].key, pre_key) == 0) {
                if (vm->statics[i].val.kind == ART_VAL_OBJECT && vm->statics[i].val.v.l == NULL &&
                    (art_graphics_get_static_field(vm, norm, name, out) == 1 ||
                     art_libcore_get_static_field(vm, norm, name, out) == 1)) {
                    return 0;
                }
                *out = vm->statics[i].val;
                return 0;
            }
        }
        if (art_graphics_get_static_field(vm, norm, name, out) == 1) {
            return 0;
        }
        if (art_libcore_get_static_field(vm, norm, name, out) == 1) {
            return 0;
        }
    }

    const char *owner = resolve_dex_static_field_owner(vm, norm, name);
    art_vm_ensure_clinit(vm, owner);
    if (strcmp(owner, norm) != 0) art_vm_ensure_clinit(vm, norm);

    char key[256];
    snprintf(key, sizeof(key), "%s->%s", owner, name);
    for (size_t i = 0; i < vm->static_count; i++) {
        if (strcmp(vm->statics[i].key, key) == 0) {
            if (vm->statics[i].val.kind == ART_VAL_OBJECT && vm->statics[i].val.v.l == NULL &&
                (art_graphics_get_static_field(vm, norm, name, out) == 1 ||
                 art_libcore_get_static_field(vm, norm, name, out) == 1)) {
                return 0;
            }
            *out = vm->statics[i].val;
            return 0;
        }
    }
    if (strcmp(owner, norm) != 0) {
        snprintf(key, sizeof(key), "%s->%s", norm, name);
        for (size_t i = 0; i < vm->static_count; i++) {
            if (strcmp(vm->statics[i].key, key) == 0) {
                if (vm->statics[i].val.kind == ART_VAL_OBJECT && vm->statics[i].val.v.l == NULL &&
                    (art_graphics_get_static_field(vm, norm, name, out) == 1 ||
                     art_libcore_get_static_field(vm, norm, name, out) == 1)) {
                    return 0;
                }
                *out = vm->statics[i].val;
                return 0;
            }
        }
    }
    if (art_graphics_get_static_field(vm, norm, name, out) == 1) {
        return 0;
    }
    if (art_libcore_get_static_field(vm, norm, name, out) == 1) {
        return 0;
    }
    *out = art_val_int(0);
    return -1;
}

int art_vm_set_static_field(art_vm_t *vm, const char *class_desc, const char *name, art_value_t val) {
    if (!vm || !class_desc || !name) return -1;
    char norm[192];
    art_normalize_class_desc(class_desc, norm, sizeof(norm));
    const char *owner = resolve_dex_static_field_owner(vm, norm, name);
    char key[256];
    snprintf(key, sizeof(key), "%s->%s", owner, name);

    for (size_t i = 0; i < vm->static_count; i++) {
        if (strcmp(vm->statics[i].key, key) == 0) {
            vm->statics[i].val = val;
            return 0;
        }
    }
    if (vm->static_count >= vm->static_cap) {
        size_t ncap = vm->static_cap ? vm->static_cap * 2 : 32;
        art_static_field_t *ns = (art_static_field_t *)realloc(vm->statics, ncap * sizeof(art_static_field_t));
        if (!ns) return -1;
        vm->statics = ns;
        vm->static_cap = ncap;
    }
    snprintf(vm->statics[vm->static_count].key, sizeof(vm->statics[vm->static_count].key), "%s", key);
    vm->statics[vm->static_count].val = val;
    vm->static_count++;
    return 0;
}

/* --- Method Lookup --- */

static dex_encoded_method_t *find_method_in_class(dex_class_def_t *cls,
                                                  const char *name,
                                                  const char *sig) {
    if (!cls || !name) return NULL;
    (void)dex_ensure_class_loaded(cls);
    for (size_t i = 0; i < cls->direct_method_count; i++) {
        dex_encoded_method_t *m = &cls->direct_methods[i];
        if (m->name && strcmp(m->name, name) == 0 &&
            (!sig || (m->sig && strcmp(m->sig, sig) == 0))) {
            return m;
        }
    }
    for (size_t i = 0; i < cls->virtual_method_count; i++) {
        dex_encoded_method_t *m = &cls->virtual_methods[i];
        if (m->name && strcmp(m->name, name) == 0 &&
            (!sig || (m->sig && strcmp(m->sig, sig) == 0))) {
            return m;
        }
    }
    return NULL;
}

dex_encoded_method_t *art_vm_find_dex_method(art_vm_t *vm, const char *class_desc,
                                             const char *method_name, const char *method_sig,
                                             int walk_super) {
    char cur[192];
    art_normalize_class_desc(class_desc, cur, sizeof(cur));
    for (int depth = 0; depth < 32; depth++) {
        dex_class_def_t *cls = art_vm_find_class_def(vm, cur);
        if (!cls) return NULL;
        dex_encoded_method_t *m = find_method_in_class(cls, method_name, method_sig);
        if (m) return m;
        if (!walk_super || !cls->super_desc || strcmp(cls->super_desc, cur) == 0) break;
        snprintf(cur, sizeof(cur), "%s", cls->super_desc);
    }
    return NULL;
}

dex_encoded_method_t *art_vm_find_boot_dex_method(art_vm_t *vm, const char *class_desc,
                                                  const char *method_name, const char *method_sig,
                                                  int walk_super) {
    if (!vm || vm->boot_dex_count == 0) return NULL;
    char cur[192];
    art_normalize_class_desc(class_desc, cur, sizeof(cur));
    for (int depth = 0; depth < 32; depth++) {
        dex_class_def_t *bcls = art_vm_find_boot_class_def(vm, cur);
        if (bcls) {
            dex_encoded_method_t *m = find_method_in_class(bcls, method_name, method_sig);
            if (m) return m;
        }
        if (!walk_super) break;
        dex_class_def_t *any = bcls ? bcls : art_vm_find_class_def(vm, cur);
        const char *sup = (any && any->super_desc && any->super_desc[0]) ? any->super_desc : builtin_superclass(cur);
        if (!sup || strcmp(sup, cur) == 0) break;
        snprintf(cur, sizeof(cur), "%s", sup);
    }
    return NULL;
}

int art_vm_has_non_peer_boot_override(art_vm_t *vm, const char *class_desc,
                                      const char *method_name, const char *method_sig) {
    if (!vm || vm->boot_dex_count == 0 || !class_desc || !method_name) return 0;
    dex_encoded_method_t *bm = art_vm_find_boot_dex_method(vm, class_desc, method_name, method_sig, 1);
    if (!bm || !bm->class_desc) return 0;
    if (strcmp(bm->class_desc, "Ljava/lang/Object;") == 0 ||
        strcmp(bm->class_desc, "Ljava/lang/Throwable;") == 0) {
        return 0;
    }
    if (is_c_peer_owned_class(bm->class_desc)) return 0;
    return ((bm->access_flags & ACC_STATIC) != 0 || bm->has_code) ? 1 : 0;
}

static __attribute__((noinline)) int exec_dex_method(art_vm_t *vm,
                                                   dex_encoded_method_t *method,
                                                   art_object_t *this_obj,
                                                   const art_value_t *args,
                                                   int arg_count,
                                                   art_value_t *out_ret);

static int ensure_boot_clinit(art_vm_t *vm, dex_class_def_t *bcls) {
    if (!vm || !bcls || bcls->clinit_done || is_c_peer_owned_class(bcls->class_desc)) return 0;
    bcls->clinit_done = 1;
    if (bcls->super_desc && bcls->super_desc[0] && strcmp(bcls->super_desc, bcls->class_desc) != 0) {
        art_vm_ensure_clinit(vm, bcls->super_desc);
    }
    dex_init_static_values(vm, bcls);
    dex_encoded_method_t *clinit = find_method_in_class(bcls, "<clinit>", "()V");
    if (clinit && clinit->has_code) {
        art_object_t *saved_exc = vm->pending_exception;
        art_value_t dummy = art_val_void();
        if (exec_dex_method(vm, clinit, NULL, NULL, 0, &dummy) != 0) {
            if (getenv("ART_TRACE_EXC")) {
                fprintf(stderr, "[ART_BOOT] clinit failed for %s (%s)\n",
                        bcls->class_desc, vm->pending_exception ? vm->pending_exception->class_desc : "err");
            }
            vm->pending_exception = saved_exc;
        }
    }
    return 0;
}

int art_vm_ensure_clinit(art_vm_t *vm, const char *class_desc) {
    dex_class_def_t *cls = art_vm_find_class_def(vm, class_desc);
    if (cls) {
        if (cls->clinit_done) return 0;
        cls->clinit_done = 1;
        if (cls->super_desc && cls->super_desc[0] != '\0' && strcmp(cls->super_desc, cls->class_desc) != 0) {
            art_vm_ensure_clinit(vm, cls->super_desc);
        }
        dex_init_static_values(vm, cls);
        dex_encoded_method_t *clinit = find_method_in_class(cls, "<clinit>", "()V");
        if (clinit) {
            art_value_t dummy = art_val_void();
            art_vm_invoke_resolved(vm, cls->class_desc, "<clinit>", "()V", NULL, NULL, 0, 0, &dummy);
        }
        return 0;
    }
    dex_class_def_t *bcls = art_vm_find_boot_class_def(vm, class_desc);
    if (bcls) {
        return ensure_boot_clinit(vm, bcls);
    }
    return 0;
}

/* --- Signature Parameter Unpacking --- */

static int unpack_invoke_args(const char *sig,
                              const art_reg_t *regs,
                              const uint16_t *reg_indices,
                              int reg_word_count,
                              int is_static,
                              art_object_t **out_this,
                              art_value_t *out_args,
                              int max_args) {
    int pos = 0;
    if (!is_static) {
        if (reg_word_count < 1) return -1;
        *out_this = regs[reg_indices[0]].o;
        pos = 1;
    } else {
        *out_this = NULL;
    }

    int argc = 0;
    if (!sig || sig[0] != '(') return 0;
    const char *p = sig + 1;
    while (*p && *p != ')' && argc < max_args) {
        char c = *p++;
        if (c == 'J') {
            if (pos + 1 >= reg_word_count) break;
            uint64_t lo = (uint64_t)regs[reg_indices[pos]].u;
            uint64_t hi = (uint64_t)regs[reg_indices[pos + 1]].u;
            out_args[argc++] = art_val_long((int64_t)(lo | (hi << 32)));
            pos += 2;
        } else if (c == 'D') {
            if (pos + 1 >= reg_word_count) break;
            uint64_t lo = (uint64_t)regs[reg_indices[pos]].u;
            uint64_t hi = (uint64_t)regs[reg_indices[pos + 1]].u;
            uint64_t uv = lo | (hi << 32);
            double d;
            memcpy(&d, &uv, 8);
            out_args[argc++] = art_val_double(d);
            pos += 2;
        } else if (c == 'F') {
            if (pos >= reg_word_count) break;
            out_args[argc++] = art_val_float(reg_f32(&regs[reg_indices[pos]]));
            pos += 1;
        } else if (c == 'L') {
            while (*p && *p != ';') p++;
            if (*p == ';') p++;
            if (pos >= reg_word_count) break;
            out_args[argc++] = art_val_obj(regs[reg_indices[pos]].o);
            pos += 1;
        } else if (c == '[') {
            while (*p == '[') p++;
            if (*p == 'L') {
                while (*p && *p != ';') p++;
                if (*p == ';') p++;
            } else if (*p) {
                p++;
            }
            if (pos >= reg_word_count) break;
            out_args[argc++] = art_val_obj(regs[reg_indices[pos]].o);
            pos += 1;
        } else {
            /* Z, B, S, C, I */
            if (pos >= reg_word_count) break;
            out_args[argc++] = art_val_int(reg_i32(&regs[reg_indices[pos]]));
            pos += 1;
        }
    }
    return argc;
}

/* --- Dalvik Bytecode Interpreter --- */

static int find_exception_handler(art_vm_t *vm, dex_file_t *dex, const dex_code_item_t *code,
                                  uint32_t fault_pc, const art_object_t *exc, uint32_t *out_pc) {
    if (!code || code->tries_size == 0 || !code->tries || !code->handlers) return 0;
    for (uint16_t i = 0; i < code->tries_size; i++) {
        uint32_t start = code->tries[i].start_addr;
        uint32_t end = start + code->tries[i].insn_count;
        if (fault_pc >= start && fault_pc < end) {
            uint16_t hoff = code->tries[i].handler_off;
            for (size_t h = 0; h < code->handler_count; h++) {
                if (code->handlers[h].offset == hoff) {
                    const dex_catch_handler_t *ch = &code->handlers[h];
                    for (size_t k = 0; k < ch->pair_count; k++) {
                        uint32_t tidx = ch->pairs[k].type_idx;
                        const char *td = (tidx < dex->type_count) ? dex->types[tidx] : "Ljava/lang/Throwable;";
                        if (art_obj_is_instance_of(vm, exc, td)) {
                            *out_pc = ch->pairs[k].addr;
                            return 1;
                        }
                    }
                    if (ch->has_catch_all) {
                        *out_pc = ch->catch_all_addr;
                        return 1;
                    }
                }
            }
        }
    }
    return 0;
}

static __attribute__((noinline)) int exec_dex_method(art_vm_t *vm,
                           dex_encoded_method_t *method,
                           art_object_t *this_obj,
                           const art_value_t *args,
                           int arg_count,
                           art_value_t *out_ret) {
    if (!method || !method->dex || dex_ensure_method_code(method) != 0 || !method->has_code) {
        art_vm_set_error(vm, "method %s.%s has no bytecode",
                         method ? method->class_desc : "?",
                         method ? method->name : "?");
        return -1;
    }

    if (vm->call_depth >= ART_MAX_CALL_DEPTH) {
        art_vm_throw(vm, "Ljava/lang/StackOverflowError;", "max ART call depth exceeded");
        return -1;
    }
    if (vm->call_depth == 0) {
        vm->total_steps = 0;
    }

    dex_file_t *dex = method->dex;
    const dex_code_item_t *code = &method->code;
    const uint16_t *insns = code->insns;
    uint32_t insns_size = code->insns_size;
    uint16_t reg_count = code->registers_size > 0 ? code->registers_size : 1;

    /* Allocate +2 guard slots so wide register reads on corrupt/edge indices cannot OOB */
    art_reg_t stack_regs[66];
    art_reg_t *regs = stack_regs;
    if (reg_count > 64) {
        regs = (art_reg_t *)calloc((size_t)reg_count + 2, sizeof(art_reg_t));
        if (!regs) return -1;
    } else {
        memset(stack_regs, 0, ((size_t)reg_count + 2) * sizeof(art_reg_t));
    }

    /* Populate incoming arguments into last ins_size registers */
    int rpos = (int)code->registers_size - (int)code->ins_size;
    if (rpos < 0) rpos = 0;
    if ((method->access_flags & ACC_STATIC) == 0 && rpos < reg_count) {
        reg_set_obj(&regs[rpos++], this_obj);
    }
    for (int i = 0; i < arg_count && rpos < reg_count; i++) {
        switch (args[i].kind) {
            case ART_VAL_INT:
                reg_set_i32(&regs[rpos++], args[i].v.i);
                break;
            case ART_VAL_FLOAT:
                reg_set_f32(&regs[rpos++], args[i].v.f);
                break;
            case ART_VAL_LONG:
                if (rpos + 1 < reg_count) reg_set_i64(regs, (uint32_t)rpos, args[i].v.j);
                rpos += 2;
                break;
            case ART_VAL_DOUBLE:
                if (rpos + 1 < reg_count) reg_set_f64(regs, (uint32_t)rpos, args[i].v.d);
                rpos += 2;
                break;
            case ART_VAL_OBJECT:
                reg_set_obj(&regs[rpos++], args[i].v.l);
                break;
            default:
                rpos++;
                break;
        }
    }

    vm->call_depth++;
    art_object_t *held_mons[16];
    int held_mon_count = 0;
    if (this_obj && (method->access_flags & (0x0020U | 0x20000U)) != 0) {
        art_vm_monitor_enter(vm, this_obj);
        held_mons[held_mon_count++] = this_obj;
    }
    art_value_t last_result = art_val_void();
    art_object_t *caught_exc = NULL;
    uint32_t pc = 0;
    int rc = 0;
    uint32_t step_guard = 0;
    uint32_t last_pc = 0;
    art_thread_slot_t *tls = art_vm_tls(vm);
    int is_worker = tls ? tls->is_worker : 0;

    while (pc < insns_size) {
        if (vm->shutting_down) {
            rc = -1;
            break;
        }
        ++step_guard;
        if ((step_guard & 0x7FFFU) == 0U) {
            art_vm_yield_lock(vm);
            if (vm->shutting_down) {
                rc = -1;
                break;
            }
        }
        if (!is_worker && ++vm->total_steps > ART_MAX_MAIN_STEPS) {
            art_vm_set_error(vm, "ART interpreter step limit (%u) exceeded in %s.%s",
                             vm->total_steps, method->class_desc, method->name);
            rc = -1;
            break;
        }
        vm->compat.instructions_executed++;

        uint32_t prev_pc = last_pc;
        last_pc = pc;
        uint32_t fault_pc = pc;
        uint16_t inst = insn_u16(insns, pc);
        uint8_t op = (uint8_t)(inst & 0xFFU);

        switch (op) {
            case 0x00: /* nop */
                pc += 1;
                break;

            /* --- Moves --- */
            case 0x01: /* move vA, vB */
            case 0x07: /* move-object vA, vB */ {
                uint8_t a = (inst >> 8) & 0xFU;
                uint8_t b = (inst >> 12) & 0xFU;
                regs[a] = regs[b];
                pc += 1;
                break;
            }
            case 0x02: /* move/from16 vAA, vBBBB */
            case 0x08: /* move-object/from16 */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                uint16_t b = insn_u16(insns, pc + 1);
                regs[a] = regs[b];
                pc += 2;
                break;
            }
            case 0x03: /* move/16 vAAAA, vBBBB */
            case 0x09: /* move-object/16 */ {
                uint16_t a = insn_u16(insns, pc + 1);
                uint16_t b = insn_u16(insns, pc + 2);
                regs[a] = regs[b];
                pc += 3;
                break;
            }
            case 0x04: /* move-wide vA, vB */ {
                uint8_t a = (inst >> 8) & 0xFU;
                uint8_t b = (inst >> 12) & 0xFU;
                regs[a] = regs[b];
                regs[a + 1] = regs[b + 1];
                pc += 1;
                break;
            }
            case 0x05: /* move-wide/from16 */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                uint16_t b = insn_u16(insns, pc + 1);
                regs[a] = regs[b];
                regs[a + 1] = regs[b + 1];
                pc += 2;
                break;
            }
            case 0x06: /* move-wide/16 */ {
                uint16_t a = insn_u16(insns, pc + 1);
                uint16_t b = insn_u16(insns, pc + 2);
                regs[a] = regs[b];
                regs[a + 1] = regs[b + 1];
                pc += 3;
                break;
            }
            case 0x0a: /* move-result vAA */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                if (last_result.kind == ART_VAL_FLOAT) reg_set_f32(&regs[a], last_result.v.f);
                else reg_set_i32(&regs[a], last_result.v.i);
                pc += 1;
                break;
            }
            case 0x0b: /* move-result-wide vAA */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                if (last_result.kind == ART_VAL_DOUBLE) reg_set_f64(regs, a, last_result.v.d);
                else reg_set_i64(regs, a, last_result.v.j);
                pc += 1;
                break;
            }
            case 0x0c: /* move-result-object vAA */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                reg_set_obj(&regs[a], last_result.v.l);
                pc += 1;
                break;
            }
            case 0x0d: /* move-exception vAA */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                reg_set_obj(&regs[a], caught_exc);
                caught_exc = NULL;
                pc += 1;
                break;
            }

            /* --- Returns --- */
            case 0x0e: /* return-void */
                if (out_ret) *out_ret = art_val_void();
                goto done_method;
            case 0x0f: /* return vAA */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                if (out_ret) {
                    if (method->ret_desc && method->ret_desc[0] == 'F') {
                        *out_ret = art_val_float(reg_f32(&regs[a]));
                    } else {
                        *out_ret = art_val_int(reg_i32(&regs[a]));
                    }
                }
                goto done_method;
            }
            case 0x10: /* return-wide vAA */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                if (out_ret) {
                    if (method->ret_desc && method->ret_desc[0] == 'D') {
                        *out_ret = art_val_double(reg_f64(regs, a));
                    } else {
                        *out_ret = art_val_long(reg_i64(regs, a));
                    }
                }
                goto done_method;
            }
            case 0x11: /* return-object vAA */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                if (out_ret) *out_ret = art_val_obj(regs[a].o);
                goto done_method;
            }

            /* --- Constants --- */
            case 0x12: /* const/4 vA, #+B */ {
                uint8_t a = (inst >> 8) & 0xFU;
                int32_t b = (int32_t)((int16_t)inst >> 12);
                reg_set_i32(&regs[a], b);
                pc += 1;
                break;
            }
            case 0x13: /* const/16 vAA, #+BBBB */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                reg_set_i32(&regs[a], (int32_t)insn_s16(insns, pc + 1));
                pc += 2;
                break;
            }
            case 0x14: /* const vAA, #+BBBBBBBB */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                reg_set_i32(&regs[a], insn_s32(insns, pc + 1));
                pc += 3;
                break;
            }
            case 0x15: /* const/high16 vAA, #+BBBB0000 */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                reg_set_i32(&regs[a], (int32_t)((uint32_t)insn_u16(insns, pc + 1) << 16));
                pc += 2;
                break;
            }
            case 0x16: /* const-wide/16 */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                reg_set_i64(regs, a, (int64_t)insn_s16(insns, pc + 1));
                pc += 2;
                break;
            }
            case 0x17: /* const-wide/32 */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                reg_set_i64(regs, a, (int64_t)insn_s32(insns, pc + 1));
                pc += 3;
                break;
            }
            case 0x18: /* const-wide */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                reg_set_i64(regs, a, (int64_t)insn_u64(insns, pc + 1));
                pc += 5;
                break;
            }
            case 0x19: /* const-wide/high16 */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                reg_set_i64(regs, a, (int64_t)((uint64_t)insn_u16(insns, pc + 1) << 48));
                pc += 2;
                break;
            }
            case 0x1a: /* const-string vAA, string@BBBB */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                uint16_t sidx = insn_u16(insns, pc + 1);
                const char *s = (sidx < dex->string_count) ? dex->strings[sidx] : "";
                reg_set_obj(&regs[a], art_vm_new_string(vm, s));
                pc += 2;
                break;
            }
            case 0x1b: /* const-string/jumbo */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                uint32_t sidx = insn_u32(insns, pc + 1);
                const char *s = (sidx < dex->string_count) ? dex->strings[sidx] : "";
                reg_set_obj(&regs[a], art_vm_new_string(vm, s));
                pc += 3;
                break;
            }
            case 0x1c: /* const-class vAA, type@BBBB */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                uint16_t tidx = insn_u16(insns, pc + 1);
                const char *td = (tidx < dex->type_count) ? dex->types[tidx] : "Ljava/lang/Object;";
                art_object_t *cls_obj = art_vm_new_object(vm, "Ljava/lang/Class;");
                if (cls_obj) {
                    cls_obj->kind = ART_OBJ_CLASS;
                    art_obj_set_field(cls_obj, "name", art_val_obj(art_vm_new_string(vm, td)));
                }
                reg_set_obj(&regs[a], cls_obj);
                pc += 2;
                break;
            }

            /* --- Monitors --- */
            case 0x1d: /* monitor-enter vAA */ {
                art_object_t *mo = regs[(inst >> 8) & 0xFFU].o;
                if (mo) {
                    art_vm_monitor_enter(vm, mo);
                    if (held_mon_count < 16) held_mons[held_mon_count++] = mo;
                }
                pc += 1;
                break;
            }
            case 0x1e: /* monitor-exit vAA */ {
                art_object_t *mo = regs[(inst >> 8) & 0xFFU].o;
                if (mo) {
                    art_vm_monitor_exit(vm, mo);
                    for (int mi = held_mon_count - 1; mi >= 0; mi--) {
                        if (held_mons[mi] == mo) {
                            for (int mj = mi + 1; mj < held_mon_count; mj++) {
                                held_mons[mj - 1] = held_mons[mj];
                            }
                            held_mon_count--;
                            break;
                        }
                    }
                }
                pc += 1;
                break;
            }

            /* --- Type Checks & Allocations --- */
            case 0x1f: /* check-cast vAA, type@BBBB */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                uint16_t tidx = insn_u16(insns, pc + 1);
                const char *td = (tidx < dex->type_count) ? dex->types[tidx] : "Ljava/lang/Object;";
                if (regs[a].o != NULL && !art_obj_is_instance_of(vm, regs[a].o, td)) {
                    art_vm_throw(vm, "Ljava/lang/ClassCastException;", td);
                }
                pc += 2;
                break;
            }
            case 0x20: /* instance-of vA, vB, type@CCCC */ {
                uint8_t a = (inst >> 8) & 0xFU;
                uint8_t b = (inst >> 12) & 0xFU;
                uint16_t tidx = insn_u16(insns, pc + 1);
                const char *td = (tidx < dex->type_count) ? dex->types[tidx] : "Ljava/lang/Object;";
                int is_inst = (regs[b].o != NULL) && art_obj_is_instance_of(vm, regs[b].o, td);
                reg_set_i32(&regs[a], is_inst ? 1 : 0);
                pc += 2;
                break;
            }
            case 0x21: /* array-length vA, vB */ {
                uint8_t a = (inst >> 8) & 0xFU;
                uint8_t b = (inst >> 12) & 0xFU;
                if (!regs[b].o || regs[b].o->kind != ART_OBJ_ARRAY) {
                    art_vm_throw(vm, "Ljava/lang/NullPointerException;", "array-length on null");
                } else {
                    reg_set_i32(&regs[a], regs[b].o->array_len);
                }
                pc += 1;
                break;
            }
            case 0x22: /* new-instance vAA, type@BBBB */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                uint16_t tidx = insn_u16(insns, pc + 1);
                const char *td = (tidx < dex->type_count) ? dex->types[tidx] : "Ljava/lang/Object;";
                art_vm_ensure_clinit(vm, td);
                reg_set_obj(&regs[a], art_vm_new_object(vm, td));
                pc += 2;
                break;
            }
            case 0x23: /* new-array vA, vB, type@CCCC */ {
                uint8_t a = (inst >> 8) & 0xFU;
                uint8_t b = (inst >> 12) & 0xFU;
                uint16_t tidx = insn_u16(insns, pc + 1);
                const char *td = (tidx < dex->type_count) ? dex->types[tidx] : "[I";
                int32_t len = reg_i32(&regs[b]);
                if (len < 0) {
                    art_vm_throw(vm, "Ljava/lang/NegativeArraySizeException;", "negative array size");
                } else {
                    reg_set_obj(&regs[a], art_vm_new_array(vm, td, len));
                }
                pc += 2;
                break;
            }
            case 0x24: /* filled-new-array */
            case 0x25: /* filled-new-array/range */ {
                uint16_t tidx = insn_u16(insns, pc + 1);
                const char *td = (tidx < dex->type_count) ? dex->types[tidx] : "[I";
                uint16_t rlist[256];
                int cnt = 0;
                if (op == 0x24) {
                    cnt = (inst >> 12) & 0xFU;
                    uint16_t w2 = insn_u16(insns, pc + 2);
                    rlist[0] = w2 & 0xFU;
                    rlist[1] = (w2 >> 4) & 0xFU;
                    rlist[2] = (w2 >> 8) & 0xFU;
                    rlist[3] = (w2 >> 12) & 0xFU;
                    rlist[4] = (inst >> 8) & 0xFU;
                } else {
                    cnt = (inst >> 8) & 0xFFU;
                    uint16_t base = insn_u16(insns, pc + 2);
                    for (int k = 0; k < cnt; k++) rlist[k] = (uint16_t)(base + k);
                }
                art_object_t *arr = art_vm_new_array(vm, td, cnt);
                if (arr) {
                    int is_obj = (arr->elem_desc[0] == 'L' || arr->elem_desc[0] == '[');
                    for (int k = 0; k < cnt; k++) {
                        arr->array_data[k] = is_obj ? art_val_obj(regs[rlist[k]].o)
                                                    : art_val_int(reg_i32(&regs[rlist[k]]));
                    }
                }
                last_result = art_val_obj(arr);
                pc += 3;
                break;
            }
            case 0x26: /* fill-array-data vAA, +BBBBBBBB */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                int32_t off = insn_s32(insns, pc + 1);
                art_object_t *arr = regs[a].o;
                uint32_t payload = (uint32_t)((int32_t)pc + off);
                if (arr && arr->kind == ART_OBJ_ARRAY && payload + 4 <= insns_size &&
                    insn_u16(insns, payload) == 0x0300U) {
                    uint16_t elem_w = insn_u16(insns, payload + 1);
                    uint32_t elem_cnt = insn_u32(insns, payload + 2);
                    const uint8_t *dp = (const uint8_t *)(insns + payload + 4);
                    for (uint32_t k = 0; k < elem_cnt && (int32_t)k < arr->array_len; k++) {
                        if (elem_w == 1) {
                            arr->array_data[k] = art_val_int((int8_t)dp[k]);
                        } else if (elem_w == 2) {
                            int16_t v = (int16_t)((uint16_t)dp[k * 2] | ((uint16_t)dp[k * 2 + 1] << 8));
                            arr->array_data[k] = art_val_int(v);
                        } else if (elem_w == 4) {
                            uint32_t v = (uint32_t)dp[k*4] | ((uint32_t)dp[k*4+1] << 8) |
                                         ((uint32_t)dp[k*4+2] << 16) | ((uint32_t)dp[k*4+3] << 24);
                            if (arr->elem_desc[0] == 'F') {
                                float f; memcpy(&f, &v, 4);
                                arr->array_data[k] = art_val_float(f);
                            } else {
                                arr->array_data[k] = art_val_int((int32_t)v);
                            }
                        } else if (elem_w == 8) {
                            uint64_t v = 0;
                            for (int b = 0; b < 8; b++) v |= (uint64_t)dp[k*8 + b] << (b * 8);
                            if (arr->elem_desc[0] == 'D') {
                                double d; memcpy(&d, &v, 8);
                                arr->array_data[k] = art_val_double(d);
                            } else {
                                arr->array_data[k] = art_val_long((int64_t)v);
                            }
                        }
                    }
                }
                pc += 3;
                break;
            }

            /* --- Throw & Branches --- */
            case 0x27: /* throw vAA */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                if (regs[a].o) {
                    art_object_t *exc = regs[a].o;
                    vm->pending_exception = exc;
                    /* A DEX throw or rethrow supersedes earlier caught errors. */
                    art_value_t detail = art_val_obj(NULL);
                    art_obj_get_field(exc, "detailMessage", &detail);
                    const char *msg = detail.kind == ART_VAL_OBJECT ? art_obj_get_string(detail.v.l) : NULL;
                    snprintf(vm->compat.last_exception, sizeof(vm->compat.last_exception),
                             "%.120s: %.120s", exc->class_desc, msg ? msg : "");
                    art_vm_set_error(vm, "%s: %s", exc->class_desc, msg ? msg : "");
                } else {
                    art_vm_throw(vm, "Ljava/lang/NullPointerException;", "throw null");
                }
                pc += 1;
                break;
            }
            case 0x28: /* goto +AA */
                pc = (uint32_t)((int32_t)pc + (int8_t)((inst >> 8) & 0xFFU));
                break;
            case 0x29: /* goto/16 +AAAA */
                pc = (uint32_t)((int32_t)pc + (int32_t)insn_s16(insns, pc + 1));
                break;
            case 0x2a: /* goto/32 +AAAAAAAA */
                pc = (uint32_t)((int32_t)pc + insn_s32(insns, pc + 1));
                break;
            case 0x2b: /* packed-switch vAA, +BBBBBBBB */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                int32_t val = reg_i32(&regs[a]);
                uint32_t pay = (uint32_t)((int32_t)pc + insn_s32(insns, pc + 1));
                int matched = 0;
                if (pay + 4 <= insns_size && insn_u16(insns, pay) == 0x0100U) {
                    uint16_t sz = insn_u16(insns, pay + 1);
                    int32_t first_key = insn_s32(insns, pay + 2);
                    if (val >= first_key && val < first_key + (int32_t)sz) {
                        int32_t rel = insn_s32(insns, pay + 4 + (uint32_t)(val - first_key) * 2);
                        pc = (uint32_t)((int32_t)pc + rel);
                        matched = 1;
                    }
                }
                if (!matched) pc += 3;
                break;
            }
            case 0x2c: /* sparse-switch vAA, +BBBBBBBB */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                int32_t val = reg_i32(&regs[a]);
                uint32_t pay = (uint32_t)((int32_t)pc + insn_s32(insns, pc + 1));
                int matched = 0;
                if (pay + 2 <= insns_size && insn_u16(insns, pay) == 0x0200U) {
                    uint16_t sz = insn_u16(insns, pay + 1);
                    for (uint16_t k = 0; k < sz; k++) {
                        int32_t key = insn_s32(insns, pay + 2 + k * 2);
                        if (key == val) {
                            int32_t rel = insn_s32(insns, pay + 2 + sz * 2 + k * 2);
                            pc = (uint32_t)((int32_t)pc + rel);
                            matched = 1;
                            break;
                        }
                    }
                }
                if (!matched) pc += 3;
                break;
            }

            /* --- Comparisons --- */
            case 0x2d: /* cmpl-float */
            case 0x2e: /* cmpg-float */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                uint16_t w1 = insn_u16(insns, pc + 1);
                float fb = reg_f32(&regs[w1 & 0xFFU]);
                float fc = reg_f32(&regs[(w1 >> 8) & 0xFFU]);
                int32_t r = (fb == fc) ? 0 : (fb > fc ? 1 : (fb < fc ? -1 : (op == 0x2e ? 1 : -1)));
                reg_set_i32(&regs[a], r);
                pc += 2;
                break;
            }
            case 0x2f: /* cmpl-double */
            case 0x30: /* cmpg-double */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                uint16_t w1 = insn_u16(insns, pc + 1);
                double db = reg_f64(regs, w1 & 0xFFU);
                double dc = reg_f64(regs, (w1 >> 8) & 0xFFU);
                int32_t r = (db == dc) ? 0 : (db > dc ? 1 : (db < dc ? -1 : (op == 0x30 ? 1 : -1)));
                reg_set_i32(&regs[a], r);
                pc += 2;
                break;
            }
            case 0x31: /* cmp-long */ {
                uint8_t a = (inst >> 8) & 0xFFU;
                uint16_t w1 = insn_u16(insns, pc + 1);
                int64_t jb = reg_i64(regs, w1 & 0xFFU);
                int64_t jc = reg_i64(regs, (w1 >> 8) & 0xFFU);
                reg_set_i32(&regs[a], jb < jc ? -1 : (jb > jc ? 1 : 0));
                pc += 2;
                break;
            }

            /* --- Conditional Branches --- */
            case 0x32: case 0x33: case 0x34: case 0x35: case 0x36: case 0x37: {
                uint8_t a = (inst >> 8) & 0xFU;
                uint8_t b = (inst >> 12) & 0xFU;
                int16_t off = insn_s16(insns, pc + 1);
                int cond = 0;
                if (op == 0x32) cond = (regs[a].o || regs[b].o) ? (regs[a].o == regs[b].o) : (reg_i32(&regs[a]) == reg_i32(&regs[b]));
                else if (op == 0x33) cond = (regs[a].o || regs[b].o) ? (regs[a].o != regs[b].o) : (reg_i32(&regs[a]) != reg_i32(&regs[b]));
                else if (op == 0x34) cond = (reg_i32(&regs[a]) < reg_i32(&regs[b]));
                else if (op == 0x35) cond = (reg_i32(&regs[a]) >= reg_i32(&regs[b]));
                else if (op == 0x36) cond = (reg_i32(&regs[a]) > reg_i32(&regs[b]));
                else cond = (reg_i32(&regs[a]) <= reg_i32(&regs[b]));
                pc = cond ? (uint32_t)((int32_t)pc + off) : (pc + 2);
                break;
            }
            case 0x38: case 0x39: case 0x3a: case 0x3b: case 0x3c: case 0x3d: {
                uint8_t a = (inst >> 8) & 0xFFU;
                int16_t off = insn_s16(insns, pc + 1);
                int cond = 0;
                if (op == 0x38) cond = (regs[a].o == NULL && reg_i32(&regs[a]) == 0);
                else if (op == 0x39) cond = (regs[a].o != NULL || reg_i32(&regs[a]) != 0);
                else if (op == 0x3a) cond = (reg_i32(&regs[a]) < 0);
                else if (op == 0x3b) cond = (reg_i32(&regs[a]) >= 0);
                else if (op == 0x3c) cond = (reg_i32(&regs[a]) > 0);
                else cond = (reg_i32(&regs[a]) <= 0);
                pc = cond ? (uint32_t)((int32_t)pc + off) : (pc + 2);
                break;
            }

            /* --- Array Get/Put --- */
            case 0x44: case 0x45: case 0x46: case 0x47: case 0x48: case 0x49: case 0x4a: {
                uint8_t a = (inst >> 8) & 0xFFU;
                uint16_t w1 = insn_u16(insns, pc + 1);
                art_object_t *arr = regs[w1 & 0xFFU].o;
                int32_t idx = reg_i32(&regs[(w1 >> 8) & 0xFFU]);
                if (!arr || arr->kind != ART_OBJ_ARRAY) {
                    art_vm_throw(vm, "Ljava/lang/NullPointerException;", "aget on null");
                } else if (idx < 0 || idx >= arr->array_len) {
                    art_vm_throw(vm, "Ljava/lang/ArrayIndexOutOfBoundsException;", "aget OOB");
                } else {
                    art_value_t v = arr->array_data[idx];
                    if (op == 0x45) {
                        if (v.kind == ART_VAL_DOUBLE) reg_set_f64(regs, a, v.v.d);
                        else reg_set_i64(regs, a, v.v.j);
                    } else if (op == 0x46) {
                        reg_set_obj(&regs[a], v.v.l);
                    } else if (v.kind == ART_VAL_FLOAT) {
                        reg_set_f32(&regs[a], v.v.f);
                    } else {
                        reg_set_i32(&regs[a], v.v.i);
                    }
                }
                pc += 2;
                break;
            }
            case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f: case 0x50: case 0x51: {
                uint8_t a = (inst >> 8) & 0xFFU;
                uint16_t w1 = insn_u16(insns, pc + 1);
                art_object_t *arr = regs[w1 & 0xFFU].o;
                int32_t idx = reg_i32(&regs[(w1 >> 8) & 0xFFU]);
                if (!arr || arr->kind != ART_OBJ_ARRAY) {
                    art_vm_throw(vm, "Ljava/lang/NullPointerException;", "aput on null");
                } else if (idx < 0 || idx >= arr->array_len) {
                    art_vm_throw(vm, "Ljava/lang/ArrayIndexOutOfBoundsException;", "aput OOB");
                } else {
                    if (op == 0x4c) {
                        arr->array_data[idx] = (arr->elem_desc[0] == 'D')
                            ? art_val_double(reg_f64(regs, a))
                            : art_val_long(reg_i64(regs, a));
                    } else if (op == 0x4d) {
                        arr->array_data[idx] = art_val_obj(regs[a].o);
                    } else if (arr->elem_desc[0] == 'F') {
                        arr->array_data[idx] = art_val_float(reg_f32(&regs[a]));
                    } else {
                        int32_t sv = reg_i32(&regs[a]);
                        if (op == 0x4e) sv &= 1;
                        else if (op == 0x4f) sv = (int32_t)(int8_t)sv;
                        else if (op == 0x50) sv = (int32_t)(uint16_t)sv;
                        else if (op == 0x51) sv = (int32_t)(int16_t)sv;
                        arr->array_data[idx] = art_val_int(sv);
                    }
                }
                pc += 2;
                break;
            }

            /* --- Instance Field Get/Put --- */
            case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57: case 0x58: {
                uint8_t a = (inst >> 8) & 0xFU;
                uint8_t b = (inst >> 12) & 0xFU;
                uint16_t fidx = insn_u16(insns, pc + 1);
                art_object_t *obj = regs[b].o;
                if (!obj) {
                    art_vm_throw(vm, "Ljava/lang/NullPointerException;", "iget on null");
                } else if (fidx < dex->field_count) {
                    const char *owner = resolve_dex_field_owner(vm, dex->fields[fidx].class_desc,
                                                                dex->fields[fidx].name);
                    art_value_t v = art_val_int(0);
                    art_obj_get_field_decl(obj, owner, dex->fields[fidx].name, &v);
                    if (op == 0x53) {
                        if (dex->fields[fidx].type_desc[0] == 'D') reg_set_f64(regs, a, v.v.d);
                        else reg_set_i64(regs, a, v.v.j);
                    } else if (op == 0x54) {
                        reg_set_obj(&regs[a], v.kind == ART_VAL_OBJECT ? v.v.l : NULL);
                    } else if (dex->fields[fidx].type_desc[0] == 'F') {
                        reg_set_f32(&regs[a], v.v.f);
                    } else {
                        reg_set_i32(&regs[a], v.v.i);
                    }
                }
                pc += 2;
                break;
            }
            case 0x59: case 0x5a: case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f: {
                uint8_t a = (inst >> 8) & 0xFU;
                uint8_t b = (inst >> 12) & 0xFU;
                uint16_t fidx = insn_u16(insns, pc + 1);
                art_object_t *obj = regs[b].o;
                if (!obj) {
                    art_vm_throw(vm, "Ljava/lang/NullPointerException;", "iput on null");
                } else if (fidx < dex->field_count) {
                    art_value_t v;
                    if (op == 0x5a) {
                        v = (dex->fields[fidx].type_desc[0] == 'D')
                            ? art_val_double(reg_f64(regs, a))
                            : art_val_long(reg_i64(regs, a));
                    } else if (op == 0x5b) {
                        v = art_val_obj(regs[a].o);
                    } else if (dex->fields[fidx].type_desc[0] == 'F') {
                        v = art_val_float(reg_f32(&regs[a]));
                    } else {
                        int32_t sv = reg_i32(&regs[a]);
                        if (op == 0x5c) sv &= 1;
                        else if (op == 0x5d) sv = (int32_t)(int8_t)sv;
                        else if (op == 0x5e) sv = (int32_t)(uint16_t)sv;
                        else if (op == 0x5f) sv = (int32_t)(int16_t)sv;
                        v = art_val_int(sv);
                    }
                    const char *owner = resolve_dex_field_owner(vm, dex->fields[fidx].class_desc,
                                                                dex->fields[fidx].name);
                    art_obj_set_field_decl(obj, owner, dex->fields[fidx].name, v);
                }
                pc += 2;
                break;
            }

            /* --- Static Field Get/Put --- */
            case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: {
                uint8_t a = (inst >> 8) & 0xFFU;
                uint16_t fidx = insn_u16(insns, pc + 1);
                if (fidx < dex->field_count) {
                    art_value_t v = art_val_int(0);
                    art_vm_get_static_field(vm, dex->fields[fidx].class_desc, dex->fields[fidx].name, &v);
                    if (op == 0x61) {
                        if (dex->fields[fidx].type_desc[0] == 'D') reg_set_f64(regs, a, v.v.d);
                        else reg_set_i64(regs, a, v.v.j);
                    } else if (op == 0x62) {
                        reg_set_obj(&regs[a], v.kind == ART_VAL_OBJECT ? v.v.l : NULL);
                    } else if (dex->fields[fidx].type_desc[0] == 'F') {
                        reg_set_f32(&regs[a], v.v.f);
                    } else {
                        reg_set_i32(&regs[a], v.v.i);
                    }
                }
                pc += 2;
                break;
            }
            case 0x67: case 0x68: case 0x69: case 0x6a: case 0x6b: case 0x6c: case 0x6d: {
                uint8_t a = (inst >> 8) & 0xFFU;
                uint16_t fidx = insn_u16(insns, pc + 1);
                if (fidx < dex->field_count) {
                    art_value_t v;
                    if (op == 0x68) {
                        v = (dex->fields[fidx].type_desc[0] == 'D')
                            ? art_val_double(reg_f64(regs, a))
                            : art_val_long(reg_i64(regs, a));
                    } else if (op == 0x69) {
                        v = art_val_obj(regs[a].o);
                    } else if (dex->fields[fidx].type_desc[0] == 'F') {
                        v = art_val_float(reg_f32(&regs[a]));
                    } else {
                        int32_t sv = reg_i32(&regs[a]);
                        if (op == 0x6a) sv &= 1;
                        else if (op == 0x6b) sv = (int32_t)(int8_t)sv;
                        else if (op == 0x6c) sv = (int32_t)(uint16_t)sv;
                        else if (op == 0x6d) sv = (int32_t)(int16_t)sv;
                        v = art_val_int(sv);
                    }
                    art_vm_set_static_field(vm, dex->fields[fidx].class_desc, dex->fields[fidx].name, v);
                }
                pc += 2;
                break;
            }

            /* --- Method Invocations (35c and 3rc) --- */
            case 0x6e: case 0x6f: case 0x70: case 0x71: case 0x72:
            case 0x74: case 0x75: case 0x76: case 0x77: case 0x78: {
                int is_range = (op >= 0x74);
                uint8_t base_op = is_range ? (uint8_t)(op - 6) : op;
                int is_static = (base_op == 0x71);
                int is_super = (base_op == 0x6f);
                uint16_t midx = insn_u16(insns, pc + 1);
                uint16_t rlist[256];
                int wcnt = 0;

                if (!is_range) {
                    wcnt = (inst >> 12) & 0xFU;
                    uint16_t w2 = insn_u16(insns, pc + 2);
                    rlist[0] = w2 & 0xFU;
                    rlist[1] = (w2 >> 4) & 0xFU;
                    rlist[2] = (w2 >> 8) & 0xFU;
                    rlist[3] = (w2 >> 12) & 0xFU;
                    rlist[4] = (inst >> 8) & 0xFU;
                } else {
                    wcnt = (inst >> 8) & 0xFFU;
                    uint16_t first = insn_u16(insns, pc + 2);
                    for (int k = 0; k < wcnt; k++) rlist[k] = (uint16_t)(first + k);
                }

                if (midx < dex->method_count) {
                    const dex_method_id_t *mid = &dex->methods[midx];
                    const char *msig = dex_method_get_sig(dex, midx);
                    int valid_regs = 1;
                    for (int k = 0; k < wcnt; k++) {
                        if (rlist[k] >= reg_count) { valid_regs = 0; break; }
                    }
                    if (!valid_regs) {
                        art_vm_set_error(vm, "register OOB in invoke at pc=%u in %s.%s",
                                         pc, method->class_desc, method->name);
                        rc = -1;
                        goto done_method;
                    }
                    art_object_t *callee_this = NULL;
                    art_value_t call_args[32];
                    int argc = unpack_invoke_args(msig, regs, rlist, wcnt, is_static,
                                                  &callee_this, call_args, 32);
                    /* A null constructor argument can surface only inside the
                     * callee. Record the source field, never its contents. */
                    if (prev_pc + 2 == pc && !is_static && wcnt > 1 &&
                        strcmp(method->name, "<clinit>") == 0 && strcmp(mid->name, "<init>") == 0 &&
                        getenv("ART_TRACE_EXC")) {
                        uint16_t prev = insn_u16(insns, prev_pc);
                        uint16_t f = insn_u16(insns, prev_pc + 1);
                        if ((prev & 0xff) == 0x62 && f < dex->field_count) {
                            for (int k = 1; k < wcnt; k++) {
                                if (rlist[k] == (prev >> 8) && !regs[rlist[k]].o)
                                    fprintf(stderr, "[ART_NULL] %s.<clinit> passes null %s.%s to %s%s\n",
                                            method->class_desc, dex->fields[f].class_desc,
                                            dex->fields[f].name, mid->class_desc, msig ? msig : "");
                            }
                        }
                    }
                    if (!is_static && !callee_this) {
                        if (getenv("ART_TRACE_EXC") && wcnt > 0) {
                            fprintf(stderr, "[ART_NULL] %s.%s pc=%u v%u calling %s.%s%s\n",
                                    method->class_desc, method->name, pc, (unsigned)rlist[0],
                                    mid->class_desc, mid->name, msig ? msig : "");
                            /* Only attribute a null receiver to a field when the
                             * preceding instruction loaded that exact register. */
                            uint16_t prev = insn_u16(insns, prev_pc);
                            if (prev_pc + 2 == pc &&
                                (((prev & 0xff) == 0x62 && (prev >> 8) == rlist[0]) ||
                                 ((prev & 0xff) == 0x54 && ((prev >> 8) & 15) == rlist[0]))) {
                                uint16_t field = insn_u16(insns, prev_pc + 1);
                                if (field < dex->field_count)
                                    fprintf(stderr, "[ART_NULL] field %s.%s %s\n",
                                            dex->fields[field].class_desc, dex->fields[field].name,
                                            dex->fields[field].type_desc);
                            }
                        }
                        art_vm_throw(vm, "Ljava/lang/NullPointerException;", mid->name);
                    } else {
                        const char *target_cls = mid->class_desc;
                        if (is_super && method->class_desc && method->class_desc[0] != '\0') {
                            /* Dalvik invoke-super resolves starting in caller's superclass */
                            target_cls = method->class_desc;
                        } else if (!is_static && !is_super && base_op != 0x70 && callee_this) {
                            /* Virtual & interface dispatch use runtime class of receiver */
                            target_cls = callee_this->class_desc;
                        }
                        last_result = art_val_void();
                        art_vm_invoke_resolved(vm, target_cls, mid->name, msig,
                                               callee_this, call_args, argc,
                                               is_super, &last_result);
                    }
                }
                pc += 3;
                break;
            }

            /* --- Unary Ops & Type Conversions (0x7b..0x8f) --- */
            case 0x7b: /* neg-int */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_i32(&regs[a], -reg_i32(&regs[b])); pc += 1; break;
            }
            case 0x7c: /* not-int */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_i32(&regs[a], ~reg_i32(&regs[b])); pc += 1; break;
            }
            case 0x7d: /* neg-long */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_i64(regs, a, -reg_i64(regs, b)); pc += 1; break;
            }
            case 0x7e: /* not-long */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_i64(regs, a, ~reg_i64(regs, b)); pc += 1; break;
            }
            case 0x7f: /* neg-float */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_f32(&regs[a], -reg_f32(&regs[b])); pc += 1; break;
            }
            case 0x80: /* neg-double */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_f64(regs, a, -reg_f64(regs, b)); pc += 1; break;
            }
            case 0x81: /* int-to-long */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_i64(regs, a, (int64_t)reg_i32(&regs[b])); pc += 1; break;
            }
            case 0x82: /* int-to-float */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_f32(&regs[a], (float)reg_i32(&regs[b])); pc += 1; break;
            }
            case 0x83: /* int-to-double */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_f64(regs, a, (double)reg_i32(&regs[b])); pc += 1; break;
            }
            case 0x84: /* long-to-int */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_i32(&regs[a], (int32_t)reg_i64(regs, b)); pc += 1; break;
            }
            case 0x85: /* long-to-float */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_f32(&regs[a], (float)reg_i64(regs, b)); pc += 1; break;
            }
            case 0x86: /* long-to-double */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_f64(regs, a, (double)reg_i64(regs, b)); pc += 1; break;
            }
            case 0x87: /* float-to-int */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_i32(&regs[a], (int32_t)reg_f32(&regs[b])); pc += 1; break;
            }
            case 0x88: /* float-to-long */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_i64(regs, a, (int64_t)reg_f32(&regs[b])); pc += 1; break;
            }
            case 0x89: /* float-to-double */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_f64(regs, a, (double)reg_f32(&regs[b])); pc += 1; break;
            }
            case 0x8a: /* double-to-int */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_i32(&regs[a], (int32_t)reg_f64(regs, b)); pc += 1; break;
            }
            case 0x8b: /* double-to-long */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_i64(regs, a, (int64_t)reg_f64(regs, b)); pc += 1; break;
            }
            case 0x8c: /* double-to-float */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_f32(&regs[a], (float)reg_f64(regs, b)); pc += 1; break;
            }
            case 0x8d: /* int-to-byte */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_i32(&regs[a], (int32_t)(int8_t)reg_i32(&regs[b])); pc += 1; break;
            }
            case 0x8e: /* int-to-char */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_i32(&regs[a], (int32_t)(uint16_t)reg_i32(&regs[b])); pc += 1; break;
            }
            case 0x8f: /* int-to-short */ {
                uint8_t a = (inst >> 8) & 0xFU, b = (inst >> 12) & 0xFU;
                reg_set_i32(&regs[a], (int32_t)(int16_t)reg_i32(&regs[b])); pc += 1; break;
            }

            /* --- Binary Ops (0x90..0xaf) and /2addr (0xb0..0xcf) --- */
            case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
            case 0x98: case 0x99: case 0x9a: case 0x9b: case 0x9c: case 0x9d: case 0x9e: case 0x9f:
            case 0xa0: case 0xa1: case 0xa2: case 0xa3: case 0xa4: case 0xa5: case 0xa6: case 0xa7:
            case 0xa8: case 0xa9: case 0xaa: case 0xab: case 0xac: case 0xad: case 0xae: case 0xaf:
            case 0xb0: case 0xb1: case 0xb2: case 0xb3: case 0xb4: case 0xb5: case 0xb6: case 0xb7:
            case 0xb8: case 0xb9: case 0xba: case 0xbb: case 0xbc: case 0xbd: case 0xbe: case 0xbf:
            case 0xc0: case 0xc1: case 0xc2: case 0xc3: case 0xc4: case 0xc5: case 0xc6: case 0xc7:
            case 0xc8: case 0xc9: case 0xca: case 0xcb: case 0xcc: case 0xcd: case 0xce: case 0xcf: {
                int is_2addr = (op >= 0xb0);
                uint8_t bop = is_2addr ? (uint8_t)(op - 0x20) : op;
                uint8_t dst, src1, src2;
                if (is_2addr) {
                    dst = (inst >> 8) & 0xFU;
                    src1 = dst;
                    src2 = (inst >> 12) & 0xFU;
                    pc += 1;
                } else {
                    dst = (inst >> 8) & 0xFFU;
                    uint16_t w1 = insn_u16(insns, pc + 1);
                    src1 = w1 & 0xFFU;
                    src2 = (w1 >> 8) & 0xFFU;
                    pc += 2;
                }
                if (bop <= 0x9a) {
                    int32_t x = reg_i32(&regs[src1]), y = reg_i32(&regs[src2]);
                    if ((bop == 0x93 || bop == 0x94) && y == 0) {
                        art_vm_throw(vm, "Ljava/lang/ArithmeticException;", "divide by zero");
                    } else {
                        int32_t r = 0;
                        switch (bop) {
                            case 0x90: r = x + y; break;
                            case 0x91: r = x - y; break;
                            case 0x92: r = x * y; break;
                            case 0x93: r = (x == INT32_MIN && y == -1) ? INT32_MIN : (x / y); break;
                            case 0x94: r = (x == INT32_MIN && y == -1) ? 0 : (x % y); break;
                            case 0x95: r = x & y; break;
                            case 0x96: r = x | y; break;
                            case 0x97: r = x ^ y; break;
                            case 0x98: r = (int32_t)((uint32_t)x << (y & 31)); break;
                            case 0x99: r = x >> (y & 31); break;
                            case 0x9a: r = (int32_t)((uint32_t)x >> (y & 31)); break;
                            default: break;
                        }
                        reg_set_i32(&regs[dst], r);
                    }
                } else if (bop <= 0xa5) {
                    int64_t x = reg_i64(regs, src1);
                    int64_t y = (bop >= 0xa3) ? (int64_t)reg_i32(&regs[src2]) : reg_i64(regs, src2);
                    if ((bop == 0x9e || bop == 0x9f) && y == 0) {
                        art_vm_throw(vm, "Ljava/lang/ArithmeticException;", "long divide by zero");
                    } else {
                        int64_t r = 0;
                        switch (bop) {
                            case 0x9b: r = x + y; break;
                            case 0x9c: r = x - y; break;
                            case 0x9d: r = x * y; break;
                            case 0x9e: r = (x == INT64_MIN && y == -1) ? INT64_MIN : (x / y); break;
                            case 0x9f: r = (x == INT64_MIN && y == -1) ? 0 : (x % y); break;
                            case 0xa0: r = x & y; break;
                            case 0xa1: r = x | y; break;
                            case 0xa2: r = x ^ y; break;
                            case 0xa3: r = (int64_t)((uint64_t)x << (y & 63)); break;
                            case 0xa4: r = x >> (y & 63); break;
                            case 0xa5: r = (int64_t)((uint64_t)x >> (y & 63)); break;
                            default: break;
                        }
                        reg_set_i64(regs, dst, r);
                    }
                } else if (bop <= 0xaa) {
                    float x = reg_f32(&regs[src1]), y = reg_f32(&regs[src2]), r = 0.0f;
                    switch (bop) {
                        case 0xa6: r = x + y; break;
                        case 0xa7: r = x - y; break;
                        case 0xa8: r = x * y; break;
                        case 0xa9: r = x / y; break;
                        case 0xaa: r = fmodf(x, y); break;
                        default: break;
                    }
                    reg_set_f32(&regs[dst], r);
                } else {
                    double x = reg_f64(regs, src1), y = reg_f64(regs, src2), r = 0.0;
                    switch (bop) {
                        case 0xab: r = x + y; break;
                        case 0xac: r = x - y; break;
                        case 0xad: r = x * y; break;
                        case 0xae: r = x / y; break;
                        case 0xaf: r = fmod(x, y); break;
                        default: break;
                    }
                    reg_set_f64(regs, dst, r);
                }
                break;
            }

            /* --- Binary int/lit16 (0xd0..0xd7) --- */
            case 0xd0: case 0xd1: case 0xd2: case 0xd3:
            case 0xd4: case 0xd5: case 0xd6: case 0xd7: {
                uint8_t a = (inst >> 8) & 0xFU;
                uint8_t b = (inst >> 12) & 0xFU;
                int32_t lit = (int32_t)insn_s16(insns, pc + 1);
                int32_t x = reg_i32(&regs[b]);
                if ((op == 0xd3 || op == 0xd4) && lit == 0) {
                    art_vm_throw(vm, "Ljava/lang/ArithmeticException;", "lit16 div by zero");
                } else {
                    int32_t r = 0;
                    switch (op) {
                        case 0xd0: r = x + lit; break;
                        case 0xd1: r = lit - x; break; /* rsub-int */
                        case 0xd2: r = x * lit; break;
                        case 0xd3: r = (x == INT32_MIN && lit == -1) ? INT32_MIN : (x / lit); break;
                        case 0xd4: r = (x == INT32_MIN && lit == -1) ? 0 : (x % lit); break;
                        case 0xd5: r = x & lit; break;
                        case 0xd6: r = x | lit; break;
                        case 0xd7: r = x ^ lit; break;
                        default: break;
                    }
                    reg_set_i32(&regs[a], r);
                }
                pc += 2;
                break;
            }

            /* --- Binary int/lit8 (0xd8..0xe2) --- */
            case 0xd8: case 0xd9: case 0xda: case 0xdb: case 0xdc:
            case 0xdd: case 0xde: case 0xdf: case 0xe0: case 0xe1: case 0xe2: {
                uint8_t a = (inst >> 8) & 0xFFU;
                uint16_t w1 = insn_u16(insns, pc + 1);
                uint8_t b = w1 & 0xFFU;
                int32_t lit = (int32_t)(int8_t)((w1 >> 8) & 0xFFU);
                int32_t x = reg_i32(&regs[b]);
                if ((op == 0xdb || op == 0xdc) && lit == 0) {
                    art_vm_throw(vm, "Ljava/lang/ArithmeticException;", "lit8 div by zero");
                } else {
                    int32_t r = 0;
                    switch (op) {
                        case 0xd8: r = x + lit; break;
                        case 0xd9: r = lit - x; break; /* rsub-int/lit8 */
                        case 0xda: r = x * lit; break;
                        case 0xdb: r = (x == INT32_MIN && lit == -1) ? INT32_MIN : (x / lit); break;
                        case 0xdc: r = (x == INT32_MIN && lit == -1) ? 0 : (x % lit); break;
                        case 0xdd: r = x & lit; break;
                        case 0xde: r = x | lit; break;
                        case 0xdf: r = x ^ lit; break;
                        case 0xe0: r = (int32_t)((uint32_t)x << (lit & 31)); break;
                        case 0xe1: r = x >> (lit & 31); break;
                        case 0xe2: r = (int32_t)((uint32_t)x >> (lit & 31)); break;
                        default: break;
                    }
                    reg_set_i32(&regs[a], r);
                }
                pc += 2;
                break;
            }

            /* --- DEX v038+ MethodHandle / InvokePolymorphic / InvokeCustom --- */
            case 0xfa: /* invoke-polymorphic */
            case 0xfb: /* invoke-polymorphic/range */
                art_compat_record_missing_method(vm, method->class_desc, "invoke-polymorphic", "");
                art_vm_throw(vm, "Ljava/lang/UnsupportedOperationException;", "invoke-polymorphic");
                pc += 4;
                break;
            case 0xfc: /* invoke-custom */
            case 0xfd: /* invoke-custom/range */
                art_compat_record_missing_method(vm, method->class_desc, "invoke-custom", "");
                art_vm_throw(vm, "Ljava/lang/UnsupportedOperationException;", "invoke-custom");
                pc += 3;
                break;
            case 0xfe: /* const-method-handle */
            case 0xff: /* const-method-type */
                art_vm_throw(vm, "Ljava/lang/UnsupportedOperationException;", "method-handle/type");
                pc += 2;
                break;

            default:
                art_vm_set_error(vm, "unimplemented Dalvik opcode 0x%02x at pc=%u in %s.%s",
                                 op, pc, method->class_desc, method->name);
                rc = -1;
                goto done_method;
        }

        /* Exception check & try-catch dispatch */
        if (vm->pending_exception != NULL) {
            uint32_t catch_pc = 0;
            if (find_exception_handler(vm, dex, code, fault_pc, vm->pending_exception, &catch_pc)) {
                caught_exc = vm->pending_exception;
                vm->pending_exception = NULL;
                pc = catch_pc;
            } else {
                if (getenv("ART_TRACE_EXC")) {
                    fprintf(stderr, "  [UNCAUGHT] %s in %s.%s (pc=%u)\n",
                            vm->pending_exception->class_desc, method->class_desc, method->name, fault_pc);
                }
                rc = -1;
                break;
            }
        }
    }

done_method:
    while (held_mon_count > 0) {
        art_vm_monitor_exit(vm, held_mons[--held_mon_count]);
    }
    vm->call_depth--;
    if (regs != stack_regs) free(regs);
    return rc;
}

/* --- Unified Method Dispatch --- */

/* Framework-level AndroidX / Support Library classes whose methods should route
 * directly to our native Activity / LayoutInflater / View framework bridge rather
 * than executing heavyweight support-library delegate bytecode bundled in APKs. */
static int is_intercepted_support_class(const char *desc) {
    if (!desc) return 0;
    return strcmp(desc, "Landroidx/appcompat/app/AppCompatActivity;") == 0 ||
           strcmp(desc, "Landroid/support/v7/app/AppCompatActivity;") == 0 ||
           strcmp(desc, "Landroidx/fragment/app/FragmentActivity;") == 0 ||
           strcmp(desc, "Landroid/support/v4/app/FragmentActivity;") == 0 ||
           strcmp(desc, "Landroidx/activity/ComponentActivity;") == 0 ||
           strcmp(desc, "Landroidx/core/app/ComponentActivity;") == 0 ||
           strcmp(desc, "Lcom/google/android/material/textfield/TextInputLayout;") == 0 ||
           strcmp(desc, "Landroidx/appcompat/widget/AppCompatButton;") == 0 ||
           strcmp(desc, "Landroid/support/v7/widget/AppCompatButton;") == 0 ||
           strcmp(desc, "Landroidx/appcompat/widget/AppCompatTextView;") == 0 ||
           strcmp(desc, "Landroid/support/v7/widget/AppCompatTextView;") == 0 ||
           strcmp(desc, "Landroidx/appcompat/widget/AppCompatEditText;") == 0 ||
           strcmp(desc, "Landroidx/appcompat/widget/AppCompatAutoCompleteTextView;") == 0 ||
           strcmp(desc, "Landroidx/appcompat/widget/AppCompatRadioButton;") == 0 ||
           strcmp(desc, "Landroidx/appcompat/widget/AppCompatCheckBox;") == 0 ||
           strcmp(desc, "Landroidx/appcompat/widget/AppCompatImageView;") == 0;
}

int art_vm_invoke_resolved(art_vm_t *vm,
                           const char *class_desc,
                           const char *method_name,
                           const char *method_sig,
                           art_object_t *this_obj,
                           const art_value_t *args,
                           int arg_count,
                           int is_super,
                           art_value_t *out_ret) {
    if (!vm || !class_desc || !method_name) return -1;
    char norm[192];
    art_normalize_class_desc(class_desc, norm, sizeof(norm));

    if (out_ret) *out_ret = art_val_void();

    /* 1. Resolve in loaded DEX files first (unless invoke-super targets a built-in framework class) */
    const char *lookup_cls = norm;
    char super_buf[192];
    if (is_super) {
        dex_class_def_t *cd = find_any_class_def(vm, norm);
        if (cd && cd->super_desc) {
            snprintf(super_buf, sizeof(super_buf), "%s", cd->super_desc);
            lookup_cls = super_buf;
        }
    }

    dex_encoded_method_t *dm = art_vm_find_dex_method(vm, lookup_cls, method_name, method_sig, 1);
    if (dm && is_intercepted_support_class(dm->class_desc)) {
        /* Route inherited Support/AndroidX Activity & widget methods to native framework */
        dm = NULL;
    }
    if (dm) {
        if ((dm->access_flags & ACC_STATIC) != 0) {
            art_vm_ensure_clinit(vm, dm->class_desc);
        }
        if ((dm->access_flags & ACC_NATIVE) != 0) {
            art_object_t *prev_exc = vm->pending_exception;
            if (art_jni_invoke_native(vm, dm->class_desc, dm->name, dm->sig,
                                      this_obj, args, arg_count, out_ret) == 0) {
                return 0;
            }
            if (!prev_exc && vm->pending_exception &&
                strcmp(vm->pending_exception->class_desc, "Ljava/lang/UnsatisfiedLinkError;") == 0) {
                art_object_t *ule = vm->pending_exception;
                vm->pending_exception = NULL;
                if (art_libcore_invoke(vm, dm->class_desc, dm->name, dm->sig ? dm->sig : "",
                                       this_obj, args, arg_count, out_ret) == 1) {
                    return vm->pending_exception ? -1 : 0;
                }
                vm->pending_exception = ule;
            }
            return -1;
        }
        if (dm->has_code) {
            return exec_dex_method(vm, dm, this_obj, args, arg_count, out_ret);
        }
    }

    /* 2. Check optional framework bridge catch-all hook */
    if (vm->has_bridge && vm->bridge.invoke_method) {
        if (vm->bridge.invoke_method(vm->bridge.user_data, vm, lookup_cls, method_name,
                                     method_sig ? method_sig : "",
                                     this_obj, args, arg_count, out_ret) == 1) {
            return 0;
        }
    }

    /* 3. Built-in Graphics, Net/IO, and Libcore + Android framework hooks.
     * Walk DEX + built-in superclass chain so DEX subclasses of ThreadPoolExecutor,
     * HandlerThread, OrientationEventListener, WebView, Application, etc. inherit
     * all built-in methods cleanly. */
    {
        const char *cur_cls = lookup_cls;
        for (int depth = 0; depth < 16 && cur_cls && *cur_cls; depth++) {
            if (art_graphics_invoke(vm, cur_cls, method_name, method_sig ? method_sig : "",
                                    this_obj, args, arg_count, out_ret) == 1) {
                return vm->pending_exception ? -1 : 0;
            }
            if (art_net_io_invoke(vm, cur_cls, method_name, method_sig ? method_sig : "",
                                  this_obj, args, arg_count, out_ret) == 1) {
                return vm->pending_exception ? -1 : 0;
            }
            if (art_libcore_invoke(vm, cur_cls, method_name, method_sig ? method_sig : "",
                                   this_obj, args, arg_count, out_ret) == 1) {
                return vm->pending_exception ? -1 : 0;
            }
            /* Check real AOSP 11 boot DEX class at each hierarchy level before walking to super */
            if (vm->boot_dex_count > 0) {
                dex_encoded_method_t *bm = art_vm_find_boot_dex_method(vm, cur_cls, method_name, method_sig, 0);
                if (bm && ((bm->access_flags & ACC_STATIC) != 0 || !is_c_peer_owned_class(bm->class_desc))) {
                    static int s_boot_trace_cnt = 0;
                    if (getenv("ART_TRACE_EXC") && s_boot_trace_cnt < 200) {
                        s_boot_trace_cnt++;
                        fprintf(stderr, "[ART_BOOT] %s.%s%s\n", bm->class_desc, bm->name,
                                bm->sig ? bm->sig : "");
                    }
                    if ((bm->access_flags & ACC_STATIC) != 0) {
                        dex_class_def_t *bcls = art_vm_find_boot_class_def(vm, bm->class_desc);
                        if (bcls) (void)ensure_boot_clinit(vm, bcls);
                    }
                    if ((bm->access_flags & ACC_NATIVE) != 0) {
                        if (art_jni_invoke_native(vm, bm->class_desc, bm->name, bm->sig,
                                                  this_obj, args, arg_count, out_ret) == 0) {
                            return 0;
                        }
                    } else if (bm->has_code) {
                        return exec_dex_method(vm, bm, this_obj, args, arg_count, out_ret);
                    }
                }
            }
            if (strcmp(cur_cls, "Ljava/lang/Object;") == 0) break;
            dex_class_def_t *cd = find_any_class_def(vm, cur_cls);
            if (cd && cd->super_desc && cd->super_desc[0] != '\0') {
                cur_cls = cd->super_desc;
            } else {
                const char *bs = builtin_superclass(cur_cls);
                if (!bs || strcmp(bs, cur_cls) == 0) break;
                cur_cls = bs;
            }
        }
    }

    /* 4. Tolerate base constructors / Object.<init> / Activity lifecycle super calls */
    if (strcmp(method_name, "<init>") == 0 ||
        strcmp(method_name, "onCreate") == 0 ||
        strcmp(method_name, "onStart") == 0 ||
        strcmp(method_name, "onResume") == 0 ||
        strcmp(method_name, "onPause") == 0 ||
        strcmp(method_name, "onStop") == 0 ||
        strcmp(method_name, "onDestroy") == 0 ||
        strcmp(method_name, "onSaveInstanceState") == 0 ||
        strcmp(method_name, "attachBaseContext") == 0) {
        return 0;
    }

    art_compat_record_missing_method(vm, lookup_cls, method_name, method_sig);
    if (getenv("ART_TRACE_EXC")) {
        fprintf(stderr, "[ART_MISSING] %s.%s%s\n", lookup_cls, method_name, method_sig ? method_sig : "");
    }
    art_vm_set_error(vm, "unresolved method %s.%s%s",
                     lookup_cls, method_name, method_sig ? method_sig : "");
    return -1;
}

/* --- Public Invocation & Activity Lifecycle Helpers --- */

int art_vm_call_static(art_vm_t *vm,
                       const char *class_name,
                       const char *method_name,
                       const char *method_sig,
                       const art_value_t *args,
                       int arg_count,
                       art_value_t *out_ret) {
    if (!vm || !class_name || !method_name) return -1;
    art_vm_lock(vm);
    int rc = art_vm_invoke_resolved(vm, class_name, method_name, method_sig,
                                    NULL, args, arg_count, 0, out_ret);
    art_vm_unlock(vm);
    return rc;
}

int art_vm_call_method(art_vm_t *vm,
                       art_object_t *this_obj,
                       const char *method_name,
                       const char *method_sig,
                       const art_value_t *args,
                       int arg_count,
                       art_value_t *out_ret) {
    if (!vm || !this_obj || !method_name) return -1;
    art_vm_lock(vm);
    int rc = art_vm_invoke_resolved(vm, this_obj->class_desc, method_name, method_sig,
                                    this_obj, args, arg_count, 0, out_ret);
    art_vm_unlock(vm);
    return rc;
}

int art_vm_init_application(art_vm_t *vm, const char *app_class_name) {
    if (!vm || !app_class_name || !*app_class_name) return 0;
    art_vm_lock(vm);
    char norm[192];
    art_normalize_class_desc(app_class_name, norm, sizeof(norm));
    if (!art_vm_find_class_def(vm, norm)) {
        vm->compat.app_class_found = 0;
        art_compat_record_missing_class(vm, norm);
        vm->compat.app_on_create_rc = -1;
        art_vm_unlock(vm);
        return -1;
    }
    vm->compat.app_class_found = 1;
    art_vm_ensure_clinit(vm, norm);
    art_object_t *app = art_vm_new_object(vm, norm);
    if (!app) {
        vm->compat.app_on_create_rc = -1;
        art_vm_unlock(vm);
        return -1;
    }
    vm->application_obj = app;
    art_value_t dummy = art_val_void();
    (void)art_vm_invoke_resolved(vm, app->class_desc, "<init>", "()V", app, NULL, 0, 0, &dummy);
    art_vm_clear_exception(vm);
    if (art_vm_find_dex_method(vm, app->class_desc, "attachBaseContext",
                               "(Landroid/content/Context;)V", 1) != NULL) {
        art_object_t *base_ctx = art_vm_new_object(vm, "Landroid/content/Context;");
        art_value_t ctx_arg = art_val_obj(base_ctx ? base_ctx : app);
        (void)art_vm_invoke_resolved(vm, app->class_desc, "attachBaseContext",
                                     "(Landroid/content/Context;)V",
                                     app, &ctx_arg, 1, 0, &dummy);
        art_vm_clear_exception(vm);
    }
    int rc = art_vm_invoke_resolved(vm, app->class_desc, "onCreate", "()V", app, NULL, 0, 0, &dummy);
    vm->compat.app_on_create_rc = rc;
    art_vm_clear_exception(vm);
    art_vm_unlock(vm);
    return rc;
}

art_object_t *art_vm_create_activity(art_vm_t *vm, const char *activity_class_name) {
    if (!vm || !activity_class_name) return NULL;
    art_vm_lock(vm);
    char norm[192];
    art_normalize_class_desc(activity_class_name, norm, sizeof(norm));
    int found = (art_vm_find_class_def(vm, norm) != NULL);
    vm->compat.main_activity_found = found;
    if (!found) {
        art_compat_record_missing_class(vm, norm);
        if (vm->compat.has_secondary_dex_assets) {
            art_vm_set_error(vm,
                             "class %s not in primary DEX (APK packs compressed secondary DEX assets)",
                             activity_class_name);
        } else {
            art_vm_set_error(vm, "activity class %s not found in loaded DEX", activity_class_name);
        }
    } else {
        art_vm_ensure_clinit(vm, norm);
    }
    art_object_t *act = art_vm_new_object(vm, norm);
    if (!act) {
        art_vm_unlock(vm);
        return NULL;
    }
    vm->main_activity_obj = act;
    if (found) {
        art_value_t dummy = art_val_void();
        (void)art_vm_invoke_resolved(vm, act->class_desc, "<init>", "()V", act, NULL, 0, 0, &dummy);
    }
    art_vm_unlock(vm);
    return act;
}

int art_vm_activity_on_create(art_vm_t *vm, art_object_t *activity_obj, art_object_t *bundle_obj) {
    if (!vm || !activity_obj) return -1;
    art_vm_lock(vm);
    vm->main_activity_obj = activity_obj;
    if (!art_vm_find_class_def(vm, activity_obj->class_desc)) {
        vm->compat.main_activity_found = 0;
        vm->compat.activity_on_create_rc = -1;
        art_compat_record_missing_class(vm, activity_obj->class_desc);
        if (vm->compat.has_secondary_dex_assets) {
            art_vm_set_error(vm,
                             "activity %s missing from primary DEX (uses Superpack/XZ secondary DEX)",
                             activity_obj->class_desc);
        } else {
            art_vm_set_error(vm, "activity %s not found in loaded DEX", activity_obj->class_desc);
        }
        art_vm_unlock(vm);
        return -1;
    }
    vm->compat.main_activity_found = 1;
    art_value_t arg = art_val_obj(bundle_obj);
    art_value_t ret = art_val_void();
    int rc = art_vm_invoke_resolved(vm, activity_obj->class_desc, "onCreate", "(Landroid/os/Bundle;)V",
                                    activity_obj, &arg, 1, 0, &ret);
    vm->compat.activity_on_create_rc = rc;
    art_vm_unlock(vm);
    return rc;
}

int art_vm_get_compat_report(const art_vm_t *vm,
                             const apk_archive_t *apk,
                             const apk_manifest_t *manifest,
                             art_compat_report_t *out_report) {
    if (!out_report) return -1;
    memset(out_report, 0, sizeof(*out_report));

    if (vm) {
        *out_report = vm->compat;
        out_report->dex_count = art_vm_dex_count(vm);
        out_report->total_classes = art_vm_class_count(vm);
        size_t loaded = 0;
        for (size_t i = 0; i < vm->dex_count; i++) {
            loaded += vm->dex_files[i]->loaded_class_count;
        }
        out_report->loaded_classes = loaded;
        snprintf(out_report->last_error, sizeof(out_report->last_error), "%s", vm->last_error);
    }

    if (out_report->host_abi[0] == '\0') {
        snprintf(out_report->host_abi, sizeof(out_report->host_abi), "%s", apk_host_abi());
    }

    if (apk) {
        out_report->apk_abi_count = 0;
        (void)apk_list_native_abis(apk, out_report->apk_abis, ART_COMPAT_MAX_ABIS,
                                   &out_report->apk_abi_count);
        out_report->host_abi_lib_count = apk_count_native_libs(apk, out_report->host_abi);
        out_report->total_native_lib_count = apk_count_native_libs(apk, NULL);
        out_report->abi_compatible = (out_report->total_native_lib_count == 0 ||
                                      out_report->host_abi_lib_count > 0) ? 1 : 0;
        out_report->has_secondary_dex_assets = apk_has_secondary_dex_assets(apk);
        size_t apk_dex = (size_t)apk_count_dex_files(apk);
        if (out_report->dex_count < apk_dex) {
            out_report->dex_count = apk_dex;
        }
    }

    if (manifest) {
        snprintf(out_report->package_name, sizeof(out_report->package_name), "%s", manifest->package_name);
        snprintf(out_report->app_label, sizeof(out_report->app_label), "%s", manifest->app_label);
        snprintf(out_report->version_name, sizeof(out_report->version_name), "%s", manifest->version_name);
        out_report->version_code = manifest->version_code;
        out_report->min_sdk_version = manifest->min_sdk_version;
        out_report->target_sdk_version = manifest->target_sdk_version;
        snprintf(out_report->application_class, sizeof(out_report->application_class), "%s", manifest->application_class);
        snprintf(out_report->main_activity, sizeof(out_report->main_activity), "%s", manifest->main_activity);
        snprintf(out_report->main_activity_alias, sizeof(out_report->main_activity_alias), "%s", manifest->main_activity_alias);
        out_report->total_activities = manifest->total_activity_count ? manifest->total_activity_count : manifest->activity_count;
        out_report->total_permissions = manifest->total_permission_count ? manifest->total_permission_count : manifest->permission_count;
    }

    /* Build human-readable one-line compatibility summary for BB10 Inspector */
    if (out_report->created_views > 0 && out_report->activity_on_create_rc == 0) {
        snprintf(out_report->summary, sizeof(out_report->summary),
                 "Running (%d views, %zu DEX, %zu classes)",
                 out_report->created_views, out_report->dex_count, out_report->total_classes);
    } else if (!out_report->main_activity_found && out_report->has_secondary_dex_assets) {
        snprintf(out_report->summary, sizeof(out_report->summary),
                 "Uses compressed secondary DEX (Superpack/XZ); main Activity not in primary classes.dex");
    } else if (!out_report->abi_compatible && out_report->apk_abi_count > 0) {
        snprintf(out_report->summary, sizeof(out_report->summary),
                 "ABI mismatch (host=%s, APK=%s) + %zu unimplemented AOSP methods",
                 out_report->host_abi, out_report->apk_abis[0],
                 out_report->total_missing_methods);
    } else if (out_report->last_exception[0] != '\0') {
        snprintf(out_report->summary, sizeof(out_report->summary),
                 "Stopped on %.200s (%zu missing AOSP methods)",
                 out_report->last_exception, out_report->total_missing_methods);
    } else if (out_report->last_error[0] != '\0') {
        snprintf(out_report->summary, sizeof(out_report->summary), "%.500s", out_report->last_error);
    } else {
        snprintf(out_report->summary, sizeof(out_report->summary),
                 "Parsed (%zu DEX, %zu classes, %zu missing methods)",
                 out_report->dex_count, out_report->total_classes,
                 out_report->total_missing_methods);
    }

    return 0;
}

static void vm_attach_and_layout_view_tree(art_vm_t *vm, art_object_t *view,
                                           int dw, int dh, int depth) {
    if (!vm || !view || depth > 24) return;
    art_value_t wv = art_val_int(0), hv = art_val_int(0);
    if (art_obj_get_field(view, "__width", &wv) != 0 || wv.v.i <= 0) {
        art_obj_set_field(view, "__width", art_val_int(dw));
        art_obj_set_field(view, "__measuredWidth", art_val_int(dw));
    }
    if (art_obj_get_field(view, "__height", &hv) != 0 || hv.v.i <= 0) {
        art_obj_set_field(view, "__height", art_val_int(dh));
        art_obj_set_field(view, "__measuredHeight", art_val_int(dh));
    }

    art_value_t att = art_val_int(0);
    int newly_attached = 0;
    if (art_obj_get_field(view, "__attached", &att) != 0 || !att.v.i) {
        art_obj_set_field(view, "__attached", art_val_int(1));
        newly_attached = 1;
        if (art_vm_find_dex_method(vm, view->class_desc, "onAttachedToWindow", "()V", 1) != NULL) {
            art_value_t r = art_val_void();
            (void)art_vm_invoke_resolved(vm, view->class_desc, "onAttachedToWindow", "()V",
                                         view, NULL, 0, 0, &r);
            vm->pending_exception = NULL;
        }
    }

    art_value_t laid = art_val_int(0), dirty = art_val_int(0);
    int need_layout = (art_obj_get_field(view, "__laidOut", &laid) != 0 || !laid.v.i) ||
                      (art_obj_get_field(view, "__needsLayout", &dirty) == 0 && dirty.v.i);
    if (need_layout) {
        art_obj_set_field(view, "__laidOut", art_val_int(1));
        art_obj_set_field(view, "__needsLayout", art_val_int(0));
        int32_t spec_w = (int32_t)(0x40000000U | ((uint32_t)dw & 0x3FFFFFFFU));
        int32_t spec_h = (int32_t)(0x40000000U | ((uint32_t)dh & 0x3FFFFFFFU));
        if (art_vm_find_dex_method(vm, view->class_desc, "onMeasure", "(II)V", 1) != NULL) {
            art_value_t margs[2] = { art_val_int(spec_w), art_val_int(spec_h) };
            art_value_t r = art_val_void();
            (void)art_vm_invoke_resolved(vm, view->class_desc, "onMeasure", "(II)V",
                                         view, margs, 2, 0, &r);
            vm->pending_exception = NULL;
        }
        if (newly_attached &&
            art_vm_find_dex_method(vm, view->class_desc, "onSizeChanged", "(IIII)V", 1) != NULL) {
            art_value_t sargs[4] = { art_val_int(dw), art_val_int(dh), art_val_int(0), art_val_int(0) };
            art_value_t r = art_val_void();
            (void)art_vm_invoke_resolved(vm, view->class_desc, "onSizeChanged", "(IIII)V",
                                         view, sargs, 4, 0, &r);
            vm->pending_exception = NULL;
        }
        if (art_vm_find_dex_method(vm, view->class_desc, "onLayout", "(ZIIII)V", 1) != NULL) {
            art_value_t largs[5] = {
                art_val_int(1), art_val_int(0), art_val_int(0), art_val_int(dw), art_val_int(dh)
            };
            art_value_t r = art_val_void();
            (void)art_vm_invoke_resolved(vm, view->class_desc, "onLayout", "(ZIIII)V",
                                         view, largs, 5, 0, &r);
            vm->pending_exception = NULL;
        }
        if (view->native_peer && vm->has_bridge && vm->bridge.view_set_weight) {
            art_value_t lpv = art_val_obj(NULL);
            if (art_obj_get_field(view, "__layoutParams", &lpv) == 0 &&
                lpv.kind == ART_VAL_OBJECT && lpv.v.l) {
                art_value_t wv = art_val_float(0.0f);
                if (art_obj_get_field(lpv.v.l, "weight", &wv) == 0 && wv.v.f > 0.0f) {
                    vm->bridge.view_set_weight(vm->bridge.user_data, view->native_peer, wv.v.f);
                } else {
                    art_value_t hv = art_val_int(0), pv = art_val_obj(NULL);
                    if (art_obj_get_field(lpv.v.l, "height", &hv) == 0 && hv.v.i == -1 &&
                        art_obj_get_field(view, "__parent", &pv) == 0 &&
                        pv.kind == ART_VAL_OBJECT && pv.v.l &&
                        art_obj_is_instance_of(vm, pv.v.l, "Landroid/widget/LinearLayout;")) {
                        art_value_t ori = art_val_int(1);
                        (void)art_obj_get_field(pv.v.l, "__orientation", &ori);
                        if (ori.v.i != 0) {
                            vm->bridge.view_set_weight(vm->bridge.user_data, view->native_peer, 1.0f);
                        }
                    }
                }
            }
        }
        if (view->native_peer && vm->has_bridge && vm->bridge.view_invalidate &&
            (art_vm_find_dex_method(vm, view->class_desc, "onDraw", "(Landroid/graphics/Canvas;)V", 1) != NULL ||
             art_vm_find_dex_method(vm, view->class_desc, "dispatchDraw", "(Landroid/graphics/Canvas;)V", 1) != NULL ||
             art_vm_find_dex_method(vm, view->class_desc, "draw", "(Landroid/graphics/Canvas;)V", 1) != NULL)) {
            vm->bridge.view_invalidate(vm->bridge.user_data, view->native_peer);
        }
    }

    for (size_t i = 0; i < view->map_count; i++) {
        if (view->map_vals && view->map_vals[i].kind == ART_VAL_OBJECT && view->map_vals[i].v.l) {
            vm_attach_and_layout_view_tree(vm, view->map_vals[i].v.l, dw, dh, depth + 1);
        }
    }
}

static void vm_sync_activity_window(art_vm_t *vm, art_object_t *activity_obj) {
    if (!vm || !activity_obj) return;
    int dw = 720, dh = 720;
    float dens = 2.0f;
    if (vm->has_bridge && vm->bridge.activity_get_display_size) {
        vm->bridge.activity_get_display_size(vm->bridge.user_data, &dw, &dh, &dens);
    }
    if (dw <= 0) dw = 720;
    if (dh <= 0) dh = 720;

    art_value_t watt = art_val_int(0);
    if (art_obj_get_field(activity_obj, "__windowAttached", &watt) != 0 || !watt.v.i) {
        art_obj_set_field(activity_obj, "__windowAttached", art_val_int(1));
        if (art_vm_find_dex_method(vm, activity_obj->class_desc, "onAttachedToWindow", "()V", 1) != NULL) {
            art_value_t r = art_val_void();
            (void)art_vm_invoke_resolved(vm, activity_obj->class_desc, "onAttachedToWindow", "()V",
                                         activity_obj, NULL, 0, 0, &r);
            vm->pending_exception = NULL;
        }
        if (art_vm_find_dex_method(vm, activity_obj->class_desc, "onWindowFocusChanged", "(Z)V", 1) != NULL) {
            art_value_t farg = art_val_int(1);
            art_value_t r = art_val_void();
            (void)art_vm_invoke_resolved(vm, activity_obj->class_desc, "onWindowFocusChanged", "(Z)V",
                                         activity_obj, &farg, 1, 0, &r);
            vm->pending_exception = NULL;
        }
    }

    art_value_t cv = art_val_obj(NULL);
    if (art_obj_get_field(activity_obj, "__contentView", &cv) == 0 &&
        cv.kind == ART_VAL_OBJECT && cv.v.l) {
        vm_attach_and_layout_view_tree(vm, cv.v.l, dw, dh, 0);
    }
}

int art_vm_activity_on_resume(art_vm_t *vm, art_object_t *activity_obj) {
    if (!vm || !activity_obj) return -1;
    art_vm_lock(vm);
    vm->main_activity_obj = activity_obj;
    art_value_t started = art_val_int(0);
    if (art_obj_get_field(activity_obj, "__started", &started) != 0 || !started.v.i) {
        art_obj_set_field(activity_obj, "__started", art_val_int(1));
        art_value_t sret = art_val_void();
        (void)art_vm_invoke_resolved(vm, activity_obj->class_desc, "onStart", "()V",
                                     activity_obj, NULL, 0, 0, &sret);
        vm->pending_exception = NULL;
    }
    art_value_t ret = art_val_void();
    int rc = art_vm_invoke_resolved(vm, activity_obj->class_desc, "onResume", "()V",
                                    activity_obj, NULL, 0, 0, &ret);
    if (rc == 0 && !vm->pending_exception) {
        vm_sync_activity_window(vm, activity_obj);
    }
    art_vm_unlock(vm);
    return rc;
}

int art_vm_activity_on_pause(art_vm_t *vm, art_object_t *activity_obj) {
    if (!vm || !activity_obj) return -1;
    art_value_t ret = art_val_void();
    return art_vm_call_method(vm, activity_obj, "onPause", "()V", NULL, 0, &ret);
}

int art_vm_activity_on_destroy(art_vm_t *vm, art_object_t *activity_obj) {
    if (!vm || !activity_obj) return -1;
    /* Mark shutting_down and wake waiters so onDestroy cannot stall in Condition.await / Unsafe.park */
    pthread_mutex_lock(&vm->raw_mutex);
    vm->shutting_down = 1;
    pthread_cond_broadcast(&vm->wait_cond);
    pthread_mutex_unlock(&vm->raw_mutex);
    art_value_t ret = art_val_void();
    return art_vm_call_method(vm, activity_obj, "onDestroy", "()V", NULL, 0, &ret);
}

int art_vm_invoke_click_listener(art_vm_t *vm, art_object_t *listener_obj, art_object_t *view_obj) {
    if (!vm || !listener_obj) return -1;
    art_value_t arg = art_val_obj(view_obj);
    art_value_t ret = art_val_void();
    return art_vm_call_method(vm, listener_obj, "onClick", "(Landroid/view/View;)V",
                              &arg, 1, &ret);
}

/* --- SurfaceHolder, View Draw, Input & Looper Dispatch --- */

int art_vm_dispatch_surface_created(art_vm_t *vm, art_object_t *holder_obj, art_object_t *cb_obj) {
    if (!vm || !holder_obj) return -1;
    art_vm_lock(vm);
    art_value_t arg = art_val_obj(holder_obj);
    art_value_t ret = art_val_void();
    int rc = 0;
    if (cb_obj) {
        rc = art_vm_invoke_resolved(vm, cb_obj->class_desc, "surfaceCreated",
                                    "(Landroid/view/SurfaceHolder;)V",
                                    cb_obj, &arg, 1, 0, &ret);
    } else if (holder_obj->map_count > 0) {
        for (size_t i = 0; i < holder_obj->map_count; i++) {
            art_object_t *cb = holder_obj->map_vals[i].v.l;
            if (!cb) continue;
            int r = art_vm_invoke_resolved(vm, cb->class_desc, "surfaceCreated",
                                           "(Landroid/view/SurfaceHolder;)V",
                                           cb, &arg, 1, 0, &ret);
            if (r != 0) rc = r;
            vm->pending_exception = NULL;
        }
    }
    art_vm_unlock(vm);
    return rc;
}

int art_vm_dispatch_surface_changed(art_vm_t *vm, art_object_t *holder_obj, art_object_t *cb_obj,
                                    int fmt, int w, int h) {
    if (!vm || !holder_obj) return -1;
    art_vm_lock(vm);
    art_obj_set_field(holder_obj, "__width", art_val_int(w));
    art_obj_set_field(holder_obj, "__height", art_val_int(h));
    art_value_t vview = art_val_obj(NULL);
    if (art_obj_get_field(holder_obj, "__view", &vview) == 0 && vview.v.l) {
        art_obj_set_field(vview.v.l, "__width", art_val_int(w));
        art_obj_set_field(vview.v.l, "__height", art_val_int(h));
    }
    art_value_t args[4];
    args[0] = art_val_obj(holder_obj);
    args[1] = art_val_int(fmt);
    args[2] = art_val_int(w);
    args[3] = art_val_int(h);
    art_value_t ret = art_val_void();
    int rc = 0;
    if (cb_obj) {
        rc = art_vm_invoke_resolved(vm, cb_obj->class_desc, "surfaceChanged",
                                    "(Landroid/view/SurfaceHolder;III)V",
                                    cb_obj, args, 4, 0, &ret);
    } else if (holder_obj->map_count > 0) {
        for (size_t i = 0; i < holder_obj->map_count; i++) {
            art_object_t *cb = holder_obj->map_vals[i].v.l;
            if (!cb) continue;
            int r = art_vm_invoke_resolved(vm, cb->class_desc, "surfaceChanged",
                                           "(Landroid/view/SurfaceHolder;III)V",
                                           cb, args, 4, 0, &ret);
            if (r != 0) rc = r;
            vm->pending_exception = NULL;
        }
    }
    art_vm_unlock(vm);
    return rc;
}

int art_vm_dispatch_surface_destroyed(art_vm_t *vm, art_object_t *holder_obj, art_object_t *cb_obj) {
    if (!vm || !holder_obj) return -1;
    art_vm_lock(vm);
    art_value_t arg = art_val_obj(holder_obj);
    art_value_t ret = art_val_void();
    int rc = 0;
    if (cb_obj) {
        rc = art_vm_invoke_resolved(vm, cb_obj->class_desc, "surfaceDestroyed",
                                    "(Landroid/view/SurfaceHolder;)V",
                                    cb_obj, &arg, 1, 0, &ret);
    } else if (holder_obj->map_count > 0) {
        for (size_t i = 0; i < holder_obj->map_count; i++) {
            art_object_t *cb = holder_obj->map_vals[i].v.l;
            if (!cb) continue;
            int r = art_vm_invoke_resolved(vm, cb->class_desc, "surfaceDestroyed",
                                           "(Landroid/view/SurfaceHolder;)V",
                                           cb, &arg, 1, 0, &ret);
            if (r != 0) rc = r;
            vm->pending_exception = NULL;
        }
    }
    art_vm_unlock(vm);
    return rc;
}

int art_vm_dispatch_view_draw(art_vm_t *vm, art_object_t *view_obj, void *canvas_peer) {
    if (!vm || !view_obj || !canvas_peer) return -1;
    art_vm_lock(vm);
    art_object_t *cnv = art_vm_new_object(vm, "Landroid/graphics/Canvas;");
    if (!cnv) {
        art_vm_unlock(vm);
        return -1;
    }
    cnv->native_peer = canvas_peer;
    art_obj_set_field(cnv, "__borrowed", art_val_int(1));
    int cw = (vm->has_bridge && vm->bridge.canvas_get_width)
             ? vm->bridge.canvas_get_width(vm->bridge.user_data, canvas_peer) : 0;
    int ch = (vm->has_bridge && vm->bridge.canvas_get_height)
             ? vm->bridge.canvas_get_height(vm->bridge.user_data, canvas_peer) : 0;
    if (cw > 0) art_obj_set_field(cnv, "__width", art_val_int(cw));
    if (ch > 0) art_obj_set_field(cnv, "__height", art_val_int(ch));
    {
        static int s_draw_trace_count = 0;
        if (getenv("ART_TRACE_EXC") && s_draw_trace_count < 25) {
            s_draw_trace_count++;
            fprintf(stderr, "[ART_DRAW] cls=%s w=%d h=%d\n", view_obj->class_desc, cw, ch);
        }
    }
    art_value_t arg = art_val_obj(cnv);
    art_value_t ret = art_val_void();
    /* Follow Android View.draw(Canvas) entry point:
     * - If view overrides draw(Canvas) (e.g. Litho ComponentHost LX/0m2;, RCTextView),
     *   its draw() runs and calls super.draw() -> View.draw -> background + onDraw + dispatchDraw.
     * - Otherwise walks directly to View.draw(Canvas) in art_libcore.c which draws background,
     *   calls DEX onDraw(), and calls DEX/ViewGroup dispatchDraw(). */
    int rc = art_vm_invoke_resolved(vm, view_obj->class_desc, "draw",
                                    "(Landroid/graphics/Canvas;)V",
                                    view_obj, &arg, 1, 0, &ret);
    if (vm->pending_exception && getenv("ART_TRACE_EXC")) {
        fprintf(stderr, "[ART_DRAW_EXC] cls=%s exc=%s\n",
                view_obj->class_desc, vm->pending_exception->class_desc);
    }
    vm->pending_exception = NULL;
    art_vm_unlock(vm);
    return rc;
}

int art_vm_dispatch_touch(art_vm_t *vm, art_object_t *view_obj, art_object_t *listener_obj,
                          int action, float x, float y, int64_t time_ms) {
    if (!vm || (!view_obj && !listener_obj)) return 0;
    art_vm_lock(vm);
    art_object_t *ev = art_vm_new_object(vm, "Landroid/view/MotionEvent;");
    if (!ev) {
        art_vm_unlock(vm);
        return 0;
    }
    art_obj_set_field(ev, "__action", art_val_int(action));
    art_obj_set_field(ev, "__x", art_val_float(x));
    art_obj_set_field(ev, "__y", art_val_float(y));
    art_obj_set_field(ev, "__time", art_val_long(time_ms));
    int handled = 0;
    if (listener_obj) {
        art_value_t args[2] = { art_val_obj(view_obj), art_val_obj(ev) };
        art_value_t ret = art_val_int(0);
        if (art_vm_invoke_resolved(vm, listener_obj->class_desc, "onTouch",
                                   "(Landroid/view/View;Landroid/view/MotionEvent;)Z",
                                   listener_obj, args, 2, 0, &ret) == 0 && ret.v.i) {
            handled = 1;
        }
        vm->pending_exception = NULL;
    }
    if (!handled && view_obj) {
        art_value_t arg = art_val_obj(ev);
        art_value_t ret = art_val_int(0);
        if (art_vm_find_dex_method(vm, view_obj->class_desc, "onTouchEvent",
                                   "(Landroid/view/MotionEvent;)Z", 1) != NULL) {
            if (art_vm_invoke_resolved(vm, view_obj->class_desc, "onTouchEvent",
                                       "(Landroid/view/MotionEvent;)Z",
                                       view_obj, &arg, 1, 0, &ret) == 0 && ret.v.i) {
                handled = 1;
            }
            vm->pending_exception = NULL;
        }
    }
    art_vm_unlock(vm);
    return handled;
}

int art_vm_dispatch_key(art_vm_t *vm, art_object_t *activity_obj, art_object_t *view_obj,
                        art_object_t *listener_obj, int action, int keycode, int unicode_char) {
    if (!vm) return 0;
    art_vm_lock(vm);
    art_object_t *ev = art_vm_new_object(vm, "Landroid/view/KeyEvent;");
    if (!ev) {
        art_vm_unlock(vm);
        return 0;
    }
    art_obj_set_field(ev, "__action", art_val_int(action));
    art_obj_set_field(ev, "__keyCode", art_val_int(keycode));
    art_obj_set_field(ev, "__unicodeChar", art_val_int(unicode_char));
    art_obj_set_field(ev, "__repeatCount", art_val_int(0));
    {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        int64_t ms = (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
        art_obj_set_field(ev, "__eventTime", art_val_long(ms));
        art_obj_set_field(ev, "__downTime", art_val_long(ms));
    }

    int handled = 0;
    if (listener_obj) {
        art_value_t args[3] = { art_val_obj(view_obj), art_val_int(keycode), art_val_obj(ev) };
        art_value_t ret = art_val_int(0);
        if (art_vm_invoke_resolved(vm, listener_obj->class_desc, "onKey",
                                   "(Landroid/view/View;ILandroid/view/KeyEvent;)Z",
                                   listener_obj, args, 3, 0, &ret) == 0 && ret.v.i) {
            handled = 1;
        }
        vm->pending_exception = NULL;
    }
    const char *mname = (action == 1) ? "onKeyUp" : "onKeyDown";
    art_value_t kargs[2] = { art_val_int(keycode), art_val_obj(ev) };
    if (!handled && view_obj &&
        art_vm_find_dex_method(vm, view_obj->class_desc, mname, "(ILandroid/view/KeyEvent;)Z", 1) != NULL) {
        art_value_t ret = art_val_int(0);
        if (art_vm_invoke_resolved(vm, view_obj->class_desc, mname, "(ILandroid/view/KeyEvent;)Z",
                                   view_obj, kargs, 2, 0, &ret) == 0 && ret.v.i) {
            handled = 1;
        }
        vm->pending_exception = NULL;
    }
    if (!handled && activity_obj &&
        art_vm_find_dex_method(vm, activity_obj->class_desc, mname, "(ILandroid/view/KeyEvent;)Z", 1) != NULL) {
        art_value_t ret = art_val_int(0);
        if (art_vm_invoke_resolved(vm, activity_obj->class_desc, mname, "(ILandroid/view/KeyEvent;)Z",
                                   activity_obj, kargs, 2, 0, &ret) == 0 && ret.v.i) {
            handled = 1;
        }
        vm->pending_exception = NULL;
    }
    art_vm_unlock(vm);
    return handled;
}

static void vm_dispatch_handler_message(art_vm_t *vm, art_object_t *handler_obj,
                                        art_object_t *msg_obj, int32_t what) {
    if (!vm || !handler_obj) return;
    if (!msg_obj) {
        msg_obj = art_vm_new_object(vm, "Landroid/os/Message;");
        if (msg_obj) {
            art_obj_set_field(msg_obj, "what", art_val_int(what));
            art_obj_set_field(msg_obj, "__target", art_val_obj(handler_obj));
        }
    }
    art_value_t ret = art_val_void();
    /* Follow Android Handler.dispatchMessage(Message) contract:
     * 1. If msg.callback != null -> msg.callback.run()
     * 2. Else if handler.__callback != null -> if (cb.handleMessage(msg)) return
     * 3. Else -> handler.handleMessage(msg) */
    if (msg_obj) {
        art_value_t mcb = art_val_obj(NULL);
        if (art_obj_get_field(msg_obj, "callback", &mcb) == 0 &&
            mcb.kind == ART_VAL_OBJECT && mcb.v.l) {
            (void)art_vm_invoke_resolved(vm, mcb.v.l->class_desc, "run", "()V",
                                         mcb.v.l, NULL, 0, 0, &ret);
            return;
        }
    }
    {
        art_value_t hcb = art_val_obj(NULL);
        if (art_obj_get_field(handler_obj, "__callback", &hcb) == 0 &&
            hcb.kind == ART_VAL_OBJECT && hcb.v.l) {
            art_value_t arg = art_val_obj(msg_obj);
            art_value_t cb_ret = art_val_int(0);
            (void)art_vm_invoke_resolved(vm, hcb.v.l->class_desc, "handleMessage",
                                         "(Landroid/os/Message;)Z",
                                         hcb.v.l, &arg, 1, 0, &cb_ret);
            if (cb_ret.v.i != 0) return;
        }
    }
    {
        art_value_t arg = art_val_obj(msg_obj);
        (void)art_vm_invoke_resolved(vm, handler_obj->class_desc, "handleMessage",
                                     "(Landroid/os/Message;)V",
                                     handler_obj, &arg, 1, 0, &ret);
    }
}

int art_vm_tick(art_vm_t *vm) {
    if (!vm || vm->shutting_down) return 0;
    art_vm_lock(vm);
    art_vm_reap_finished_threads(vm);
    int executed = 0;
    int64_t now = art_vm_now_ms();

    /* 1. Dispatch due Choreographer FrameCallbacks (snapshot count so re-posts wait for next tick) */
    size_t cb_n = vm->frame_cb_count;
    for (size_t i = 0; i < cb_n; i++) {
        if (vm->frame_cbs[i].active && vm->frame_cbs[i].when_ms <= now) {
            art_object_t *cb = vm->frame_cbs[i].callback_obj;
            vm->frame_cbs[i].active = 0;
            art_value_t arg = art_val_long(now * 1000000LL);
            art_value_t ret = art_val_void();
            (void)art_vm_invoke_resolved(vm, cb->class_desc, "doFrame", "(J)V",
                                         cb, &arg, 1, 0, &ret);
            vm->pending_exception = NULL;
            executed++;
        }
    }

    /* 2. Dispatch due Handler/Looper messages up to budget per tick */
    int budget = 128;
    size_t msg_n = vm->looper_msg_count;
    for (size_t i = 0; i < msg_n && executed < budget; i++) {
        if (vm->looper_msgs[i].cancelled || vm->looper_msgs[i].when_ms > now) {
            continue;
        }
        art_looper_msg_t m = vm->looper_msgs[i];
        vm->looper_msgs[i].cancelled = 1;
        art_value_t ret = art_val_void();
        art_thread_slot_t *swap_tls = NULL;
        art_object_t *prev_thread = NULL;
        if (m.handler_obj) {
            art_value_t lv = art_val_obj(NULL);
            if (art_obj_get_field(m.handler_obj, "__looper", &lv) == 0 &&
                lv.kind == ART_VAL_OBJECT && lv.v.l) {
                art_value_t tv = art_val_obj(NULL);
                if (art_obj_get_field(lv.v.l, "__thread", &tv) == 0 &&
                    tv.kind == ART_VAL_OBJECT && tv.v.l) {
                    swap_tls = art_vm_tls(vm);
                    if (swap_tls) {
                        prev_thread = swap_tls->thread_obj;
                        swap_tls->thread_obj = tv.v.l;
                    }
                }
            }
        }
        if (getenv("ART_TRACE_EXC")) {
            static int s_tick_log = 0;
            if (s_tick_log < 40) {
                s_tick_log++;
                fprintf(stderr, "[ART_TICK] #%d run=%s h=%s what=%d\n",
                        s_tick_log,
                        m.runnable_obj ? m.runnable_obj->class_desc : "-",
                        m.handler_obj ? m.handler_obj->class_desc : "-",
                        m.what);
                fflush(stderr);
            }
        }
        if (m.runnable_obj) {
            (void)art_vm_invoke_resolved(vm, m.runnable_obj->class_desc, "run", "()V",
                                         m.runnable_obj, NULL, 0, 0, &ret);
        } else if (m.handler_obj) {
            vm_dispatch_handler_message(vm, m.handler_obj, m.message_obj, m.what);
        }
        if (swap_tls) {
            swap_tls->thread_obj = prev_thread;
        }
        vm->pending_exception = NULL;
        executed++;
    }

    /* Compact cancelled messages when queue gets large */
    if (vm->looper_msg_count > 128) {
        size_t w = 0;
        for (size_t i = 0; i < vm->looper_msg_count; i++) {
            if (!vm->looper_msgs[i].cancelled) {
                vm->looper_msgs[w++] = vm->looper_msgs[i];
            }
        }
        vm->looper_msg_count = w;
    }

    /* 3. Sync newly attached or invalidated Java views (X2C / Litho / custom ViewGroups) */
    if (vm->main_activity_obj) {
        vm_sync_activity_window(vm, vm->main_activity_obj);
    }

    art_vm_unlock(vm);
    return executed;
}
