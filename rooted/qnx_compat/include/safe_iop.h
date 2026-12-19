#ifndef QNX_COMPAT_SAFE_IOP_H_
#define QNX_COMPAT_SAFE_IOP_H_

template <typename T>
static inline bool safe_add(T* res, T a, T b) {
    return !__builtin_add_overflow(a, b, res);
}

template <typename T>
static inline bool safe_sub(T* res, T a, T b) {
    return !__builtin_sub_overflow(a, b, res);
}

template <typename T>
static inline bool safe_mul(T* res, T a, T b) {
    return !__builtin_mul_overflow(a, b, res);
}

#endif
