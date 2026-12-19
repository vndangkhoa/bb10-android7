#include "bb_safe_printf.h"

#include <assert.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void check_same(const char *fmt, ...) {
    char a[512], b[512];
    va_list ap1, ap2;
    va_start(ap1, fmt);
    va_copy(ap2, ap1);
    int r1 = vsnprintf(a, sizeof(a), fmt, ap1);
    int r2 = bb_safe_vsnprintf(b, sizeof(b), fmt, ap2);
    va_end(ap1);
    va_end(ap2);
    if (r1 != r2 || strcmp(a, b) != 0) {
        fprintf(stderr, "MISMATCH fmt=%s: glibc=(%d,'%s') safe=(%d,'%s')\n", fmt, r1, a, r2, b);
    }
    assert(r1 == r2);
    assert(strcmp(a, b) == 0);
}

int main(void) {
    int dummy = 42;
    check_same("%d %i %5d %-5d| %lld %u %x %08X %p %c %%",
               -12, 34, 7, 7, 1234567890123LL, 99U, 0xbeefU, 0xCAFEU, (void *)&dummy, 'Z');
    check_same("%*d|%.*s|%5.2s|%s", 6, 42, 3, "abcdef", "hello", "world");
    check_same("%f %.3e %g", 3.14159, 0.00125, 42.5);
    check_same("%zu %ju", (size_t)1234567, (uintmax_t)9876543210ULL);

    /* Truncation (n=5) */
    char t1[16], t2[16];
    memset(t1, 'X', sizeof(t1));
    memset(t2, 'X', sizeof(t2));
    int rt1 = snprintf(t1, 5, "abcdefghij-%d", 99);
    int rt2 = bb_safe_snprintf(t2, 5, "abcdefghij-%d", 99);
    assert(rt1 == rt2);
    assert(strcmp(t1, t2) == 0);
    assert(t2[5] == 'X');

    /* n=0 / buf=NULL return full length */
    int rn1 = snprintf(NULL, 0, "len=%d str=%s", 123, "abc");
    int rn2 = bb_safe_snprintf(NULL, 0, "len=%d str=%s", 123, "abc");
    assert(rn1 == rn2);

    /* NULL %s handling */
    char b[128];
    const char *null_s = NULL;
    int r = bb_safe_snprintf(b, sizeof(b), "%s", null_s);
    assert(r == 6 && strcmp(b, "(null)") == 0);

    r = bb_safe_snprintf(b, sizeof(b), "[%10s][%-8s][%.3s]", null_s, null_s, null_s);
    assert(strcmp(b, "[    (null)][(null)  ][(nu]") == 0);
    assert(r == (int)strlen(b));

    /* NULL fmt handling */
    r = bb_safe_snprintf(b, sizeof(b), NULL);
    assert(r == 0 && strcmp(b, "") == 0);

    printf("test_bb_safe_printf: ALL PASSED\n");
    return 0;
}
