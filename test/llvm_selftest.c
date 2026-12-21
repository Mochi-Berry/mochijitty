/*
 * llvm_selftest.c - verify the MochiLLVM tier 1.5 module end to end.
 *
 * Builds the affine block s = s*31 + i, i = 1..n as LLVM IR, JITs it, and
 * compares the result against a plain C reference loop for a sweep of n.
 * A wrapped value (n = 1000000 overflows long long) is included on purpose:
 * that is where two implementations most easily diverge.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mj_llvm.h"

static long long ref_affine(long long n)
{
    long long s = 0;
    for (long long i = 1; i <= n; i++) s = s * 31 + i;
    return s;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    char err[512] = { 0 };
    long long ns[] = { 0, 1, 2, 7, 8, 9, 1000, 1000000 };
    int nn = (int)(sizeof ns / sizeof ns[0]);
    int fails = 0;

    if (!mj_llvm_available()) {
        printf("SKIP: LLVM ORC LLJIT is not available on this host\n");
        return 0;                     /* not a failure: portable fallback */
    }

    /* fields: 0 = i, 1 = n, 2 = s (as in the mochijitty block ABI) */
    void *fn = mj_llvm_compile_affine(1ULL, 31ULL, 0 /* <= */,
                                      0 /* idx */, 2 /* acc */,
                                      1 /* bound */, 3, err, sizeof err);
    if (!fn) {
        printf("FAIL compile: %s\n", err);
        return 1;
    }
    printf("PASS compile\n");

    for (int t = 0; t < nn; t++) {
        long long args[3] = { 0, ns[t], 0 };
        long long (*f)(long long *, int) = (long long (*)(long long *, int))fn;
        long long got = f(args, 3);
        long long want = ref_affine(ns[t]);
        int ok = (got == want) && args[2] == want && args[0] == ns[t] + 1;
        printf("  n=%-8lld jit=%-22lld ref=%-22lld %s\n",
               ns[t], got, want, ok ? "OK" : "MISMATCH");
        if (!ok) fails++;
    }

    printf("%s\n", fails ? "LLVM SELFTEST FAILED" : "ALL LLVM SELFTESTS PASSED");
    return fails ? 1 : 0;
}
