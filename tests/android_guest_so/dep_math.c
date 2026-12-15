#include <stdint.h>

static volatile int g_dep_ctor_flag = 0;

__attribute__((constructor, used))
static void dep_math_init(void) {
    g_dep_ctor_flag = 7;
}

__attribute__((visibility("default")))
int dep_compute(int a, int b) {
    return (a * 3) + (b * 5) + g_dep_ctor_flag;
}
