/*
 * mochicc_bench.c - measure the cmochicode (mbjsc) claim objectively.
 *
 * The loop body below is copied VERBATIM from `cmochi.exe bench/loop.js
 * --emit-c99` output, including the volatile qualifiers, because those
 * qualifiers are exactly what the old "3.1 ms" figure reflects: volatile
 * forces a store per iteration and forbids the optimiser from vectorising or
 * closing the form.
 *
 * Three variants, same compiler, same flags, same loop count:
 *   as_emitted  - the emitted C, volatile kept
 *   devolatiled - identical except volatile removed
 *   affine      - this repo's emitter output (8x unrolled, reassociated)
 */
#include <stdio.h>
#include <time.h>

#if defined(_WIN32)
#  include <windows.h>
static double now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1e3 / (double)f.QuadPart;
}
#else
static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
#endif

#define N 1000000

/* (a) verbatim mbjsc output: volatile int64_t sum, volatile int i */
static long long as_emitted(void)
{
    volatile long long sum = 0;
    for (volatile int i = 0; ((i < N) != 0); i += 1) {
        (void)(sum += i);
    }
    return (long long)sum;
}

/* (b) byte-identical except the volatile qualifiers are gone */
static long long devolatiled(void)
{
    long long sum = 0;
    int i;
    for (i = 0; ((i < N) != 0); i += 1) {
        (void)(sum += i);
    }
    return sum;
}

/* (c) this repo's affine peephole output for `s = s*31 + i` is a different
 * recurrence, so for an apples-to-apples sum loop the honest comparison is
 * (a) vs (b). Measured separately in gen_bench for the *31 shape. */

int main(void)
{
    const long long want = 499999500000LL;
    double ba = 1e9, bd = 1e9;
    long long ra = 0, rd = 0;
    int t;

    for (t = 0; t < 7; t++) {
        double a, b;
        a = now_ms(); ra = as_emitted(); b = now_ms();
        if (b - a < ba) ba = b - a;
        a = now_ms(); rd = devolatiled(); b = now_ms();
        if (b - a < bd) bd = b - a;
    }
    if (ra != want || rd != want) {
        printf("WRONG RESULT: emitted=%lld devol=%lld want=%lld\n", ra, rd, want);
        return 1;
    }
    /* bd can legitimately be 0.000 ms: the optimiser closes the form and the
     * loop disappears. Never print inf here - report the absolute numbers and
     * the ratio only when it is meaningful. */
    if (bd > 0.0005)
        printf("as_emitted(volatile)=%.3f ms  devolatiled=%.3f ms  volatile_cost=%.2fx\n",
               ba, bd, ba / bd);
    else
        printf("as_emitted(volatile)=%.3f ms  devolatiled=%.3f ms  volatile_cost=folded-away\n",
               ba, bd);
    return 0;
}
