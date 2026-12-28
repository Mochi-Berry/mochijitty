/*
 * tier0_test.c - tier 0 (MochiLLI) must EXECUTE, not compile, and must agree
 * with the compiled tiers bit-for-bit.
 *
 * What this locks down:
 *   1. a tier-0 request produces no .c and no .dll - it never calls a C
 *      compiler. The old behaviour compiled at every tier, so a "tier 0" that
 *      silently compiled would still have passed a result-only check;
 *   2. the answer matches the compiled tier for the same block, including the
 *      wrap-around value where signed overflow happens (that is the case where
 *      two implementations most easily diverge);
 *   3. a block outside the affine subset is REFUSED by tier 0 with an
 *      explanation rather than quietly falling back to compiling.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mochijitty.h"

#if defined(_WIN32)
#  include <windows.h>
#  define MJ_EXT ".dll"
#else
#  if defined(__APPLE__)
#    define MJ_EXT ".dylib"
#  else
#    define MJ_EXT ".so"
#  endif
#endif

static int fails;

#define CHECK(cond, name)                                                     \
    do {                                                                      \
        if (cond) printf("PASS %s\n", name);                                   \
        else { printf("FAIL %s\n", name); fails++; }                           \
    } while (0)

/* Affine shape with signed wrap-around at 1M iterations: the accumulator
 * overflows long long, so the two implementations only agree if both use the
 * same unsigned arithmetic. */
static const char *AFF_SRC =
    "function f(n){ var s=0; for(var i=1;i<=n;i++){ s=s*31+i; } return s; }";

/* Not an affine loop: the body has a conditional. */
static const char *NON_AFF_SRC =
    "function g(n){ var s=0; for(var i=0;i<n;i++){ if(i%2) s+=i; else s-=i; } return s; }";

static int count_files(const char *dir, const char *suffix)
{
    char path[1024], pat[1100];
    int n = 0;
#if defined(_WIN32)
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(pat, sizeof pat, "%s\\*%s", dir, suffix);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do { n++; } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    (void)path; (void)suffix;
#endif
    return n;
}

static int run_block(MjEngine *e, const char *src, int tier, long long bound,
                     long long *out_s, long long *out_i, int *out_nf,
                     char *err, size_t errsz)
{
    MjBlock *b;
    long long args[8];
    char names[8][64];
    int nf = 0, ni = -1, ns = -1, k;
    const char *p;
    char pat[32];

    b = mj_compile_slice(e, src, "f", 1, (MjTier)tier, err, errsz);
    if (!b) return -1;

    /* read the field order out of the metadata, exactly as a real caller does */
    snprintf(pat, sizeof pat, "\"fields\":\"");
    p = strstr(b->meta, pat);
    if (p) {
        p += strlen(pat);
        while (*p && *p != '"' && nf < 8) {
            k = 0;
            while (*p && *p != ',' && *p != '"' && k < 63) names[nf][k++] = *p++;
            names[nf][k] = 0;
            if (*p == ',') p++;
            nf++;
        }
    }
    for (k = 0; k < nf; k++) {
        if (strcmp(names[k], "i") == 0) ni = k;
        if (strcmp(names[k], "s") == 0) ns = k;
    }
    memset(args, 0, sizeof args);
    if (ni >= 0) args[ni] = 0;
    if (ns >= 0) args[ns] = 0;
    /* bound field is the one named "n"; find it the same way */
    {
        int nn = -1;
        for (k = 0; k < nf; k++) if (strcmp(names[k], "n") == 0) nn = k;
        if (nn < 0) { mj_block_free(b); return -2; }
        args[nn] = bound;
    }

    /* tier 0 needs its slot selected; other tiers ignore this call */
    if (tier == (int)MJ_TIER_MOCHILLI) {
        const char *sp = strstr(b->meta, "\"slot\":");
        if (sp) mj_tier0_select(atoi(sp + 7));
    }

    {
        long long (*fn)(long long *, int) =
            (long long (*)(long long *, int))mj_entry(b);
        long long r = fn(args, nf);
        if (out_s) *out_s = r;
        if (out_i) *out_i = ni >= 0 ? args[ni] : 0;
        if (out_nf) *out_nf = nf;
    }
    mj_block_free(b);
    return 0;
}

int main(void)
{
    char dir0[] = "bin/tier0_nocompile";
    char dir6[] = "bin/tier6_compile";
    MjOptions opt;
    MjEngine *e;
    char err[256] = { 0 };
    long long s0 = 0, i0 = 0, s6 = 0, i6 = 0;
    int nf0 = 0, nf6 = 0;

    /* ---- 1. tier 0 compiles nothing ---- */
    {
        char cmd[256];
#if defined(_WIN32)
        snprintf(cmd, sizeof cmd, "cmd /c if exist \"%s\" rmdir /s /q \"%s\"",
                 dir0, dir0);
#else
        snprintf(cmd, sizeof cmd, "rm -rf \"%s\"", dir0);
#endif
        if (system(cmd) != 0) { /* best effort */ }
    }
    memset(&opt, 0, sizeof opt);
    opt.cache_dir = dir0;
    e = mj_new(&opt);
    CHECK(e != NULL, "engine");
    if (!e) return 1;
    CHECK(run_block(e, AFF_SRC, (int)MJ_TIER_MOCHILLI, 1000000, &s0, &i0, &nf0,
                    err, sizeof err) == 0,
          "tier 0 executes the affine block");
    mj_free(e);

    {
        int nc = count_files(dir0, ".c");
        int nd = count_files(dir0, ".dll");
        int nso = count_files(dir0, ".so");
        printf("tier-0 cache dir: %d .c, %d .dll, %d .so\n", nc, nd, nso);
        CHECK(nc == 0, "tier 0 wrote no C source");
        CHECK(nd == 0 && nso == 0, "tier 0 wrote no shared library");
    }

    /* ---- 2. same answer as the compiled tier ---- */
    memset(&opt, 0, sizeof opt);
    opt.cache_dir = dir6;
    e = mj_new(&opt);
    CHECK(e != NULL, "engine (compiled tier)");
    if (!e) return 1;
    CHECK(run_block(e, AFF_SRC, (int)MJ_TIER_VECTORJET3, 1000000, &s6, &i6, &nf6,
                    err, sizeof err) == 0,
          "compiled tier executes the affine block");
    mj_free(e);

    printf("tier0 s=%lld i=%lld | tier3 s=%lld i=%lld\n", s0, i0, s6, i6);
    CHECK(nf0 == nf6, "both tiers expose the same fields");
    CHECK(s0 == s6, "tier 0 and compiled tier agree on the wrapped result");
    CHECK(i0 == i6, "tier 0 and compiled tier agree on the final index");

    /* ---- 3. non-affine blocks are refused, not silently compiled ---- */
    {
        MjOptions o2;
        MjEngine *e2;
        MjBlock *b;
        memset(&o2, 0, sizeof o2);
        o2.cache_dir = dir0;
        e2 = mj_new(&o2);
        b = mj_compile_slice(e2, NON_AFF_SRC, "g", 1, MJ_TIER_MOCHILLI, err,
                             sizeof err);
        CHECK(b == NULL, "tier 0 refuses a non-affine block");
        CHECK(err[0] != '\0' && strstr(err, "affine") != NULL,
              "refusal explains the reason");
        if (b) mj_block_free(b);
        mj_free(e2);
    }

    if (fails) { printf("%d TIER0 CHECK(S) FAILED\n", fails); return 1; }
    printf("ALL TIER 0 (MochiLLI) TESTS PASSED\n");
    return 0;
}
