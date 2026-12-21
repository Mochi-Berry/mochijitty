/*
 * arm_runner.c - freestanding aarch64 runner for one RAW .mbcd block.
 *
 * Built by script/arm_device_test.js, which generates block_bytes.h from
 * mochijit-aarch64.mbcd. It maps executable memory with raw syscalls, runs
 * the slice with n = 1000 and prints the result, so the host can compare it
 * with the x86_64 result. No libc: linked with ld.lld, entry _start.
 */
#include "block_bytes.h"

typedef long long i64;

struct mj_st { i64 i; i64 n; i64 s; };

/* aarch64 Linux syscall: args in x0..x5, number in x8. */
static long sc6(long n, long a, long b, long c, long d, long e, long f)
{
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    register long x8 __asm__("x8") = n;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8)
                     : "memory");
    return x0;
}

struct mj_ts { long sec; long nsec; };

/* clock_gettime(CLOCK_MONOTONIC) through the raw syscall (113 on aarch64). */
static long now_ns(void)
{
    struct mj_ts t;
    sc6(113, 1, (long)&t, 0, 0, 0, 0);
    return t.sec * 1000000000L + t.nsec;
}

static void copy_bytes(unsigned char *d, const unsigned char *s, unsigned long n)
{
    while (n--) *d++ = *s++;
}

static void put_num(long long v)
{
    char buf[24];
    int i = 0;
    unsigned long long u = v < 0 ? (unsigned long long)(-v) : (unsigned long long)v;
    do { buf[i++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0) buf[i++] = '-';
    buf[i++] = '\n';
    for (int a = 0, b = i - 1; a < b; a++, b--) { char t = buf[a]; buf[a] = buf[b]; buf[b] = t; }
    sc6(64, 1, (long)buf, i, 0, 0, 0);   /* write(1, buf, i) */
}

void _start(void)
{
    struct mj_st st = { 0, 1000, 0 };
    long mem = sc6(222, 0, 4096, 3, 0x22, -1, 0);   /* mmap RW|ANON */
    if (mem < 0) { put_num(-1); sc6(93, 1, 0, 0, 0, 0, 0); }
    copy_bytes((unsigned char *)mem, code, sizeof code);
    sc6(226, mem, 4096, 5, 0, 0, 0);                /* mprotect RX */
    {
        i64 (*fn)(struct mj_st *) = (i64 (*)(struct mj_st *))mem;
        put_num(fn(&st));
    }
    {
        /* timed 1M-iteration block: the second line is ns per call */
        i64 (*fn)(struct mj_st *) = (i64 (*)(struct mj_st *))mem;
        struct mj_st big = { 0, 1000000, 0 };
        long t0, t1;
        int k;
        for (k = 0; k < 10; k++) { big.i = 0; big.s = 0; fn(&big); }
        t0 = now_ns();
        for (k = 0; k < 1000; k++) { big.i = 0; big.s = 0; fn(&big); }
        t1 = now_ns();
        put_num((t1 - t0) / 1000);
    }
    sc6(93, 0, 0, 0, 0, 0, 0);                      /* exit(0) */
}
