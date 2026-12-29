/*
 * bench_1m.c - the 1,000,000-iteration budget check.
 *
 * Compiles ONE loop block of a sum function through the real slice path
 * (mj_slice -> C -> DLL -> mj_entry), runs it for 1M iterations and asserts
 * the wall time is under 1 ms. Also proves slice reuse (second compile does
 * not re-emit) and a .mbcd export/load roundtrip.
 */
#include "mj_platform.h"
#include "mochijitty.h"
#include "mj_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  include <windows.h>
static double now_ms(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER t;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1e3 / (double)freq.QuadPart;
}
#else
#  include <time.h>
static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}
#endif


/* Portable scratch dir: MJ_TEST_CACHE_DIR, else TMPDIR/TEMP, else bin/. */
static const char *mj_test_cache(const char *leaf)
{
    static char buf[1024];
    const char *base = getenv("MJ_TEST_CACHE_DIR");
    if (!base || !*base) base = getenv("TMPDIR");
    if (!base || !*base) base = getenv("TEMP");
    if (!base || !*base) base = "bin";
    snprintf(buf, sizeof buf, "%s/mochijitty-test/%s", base, leaf);
    return buf;
}

static int fails;
#define CHECK(cond, name)                                                     \
    do {                                                                      \
        if (cond) printf("PASS %s\n", name);                                   \
        else { printf("FAIL %s\n", name); fails++; }                           \
    } while (0)

static const char *SUM_SRC =
    "function sum(n) { var s = 0; for (var i = 1; i <= n; i++) { s += i; } return s; }";

static const char *AFF_SRC =
    "function aff(n) { var s = 3; for (var i = 5; i <= n; i++) { s = s * 7 + i; } return s; }";

static int meta_field(const char *json, const char *key, char *out,
                      size_t out_sz)
{
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == ':' || *p == '\t') p++;
    if (*p != '"') return -1;
    p++;
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < out_sz) out[n++] = *p++;
    out[n] = 0;
    return (int)n;
}

static int split_fields(const char *meta, char names[][64], int max)
{
    char buf[512] = {0};
    if (meta_field(meta, "fields", buf, sizeof buf) < 0) return -1;
    int n = 0;
    char *save = NULL;
    for (char *t = strtok_r(buf, ",", &save); t && n < max;
         t = strtok_r(NULL, ",", &save))
        snprintf(names[n++], 64, "%s", t);
    return n;
}

int main(void)
{
    const char *cache = mj_test_cache("benchcache");
    MjOptions opt = {0};
    opt.cache_dir = cache;
    MjEngine *e = mj_new(&opt);
    char err[256] = {0};
    MjBlock *b = mj_compile_slice(e, SUM_SRC, "sum", 1, MJ_TIER_VECTORJET3, err,
                                  sizeof err);
    CHECK(b != NULL, "slice block 1 compiles");
    if (!b) { fprintf(stderr, "compile error: %s\n", err); return 1; }

    char names[64][64];
    int nf = split_fields(b->meta, names, 64);
    CHECK(nf >= 3, "metadata carries the state fields");
    long long args[64] = {0};
    int n_idx = -1, s_idx = -1;
    for (int i = 0; i < nf; i++) {
        if (strcmp(names[i], "n") == 0) n_idx = i;
        if (strcmp(names[i], "s") == 0) s_idx = i;
    }
    CHECK(n_idx >= 0 && s_idx >= 0, "loop bound and accumulator are fields");
    if (n_idx < 0 || s_idx < 0) return 1;

    long long (*fn)(long long *, int) =
        (long long (*)(long long *, int))mj_entry(b);
    args[n_idx] = 1000000;
    double best = 1e9;
    long long r = 0;
    for (int k = 0; k < 5; k++) {
        memset(args, 0, sizeof args);
        args[n_idx] = 1000000;
        double t0 = now_ms();
        r = fn(args, nf);
        double t1 = now_ms();
        if (t1 - t0 < best) best = t1 - t0;
    }
    CHECK(r == 500000500000LL, "sum(1..1e6) == 500000500000");
    printf("1M loop: %.3f ms (best of 5, budget 1.000 ms)\n", best);
    CHECK(best < 1.0, "1M-iteration loop under 1 ms");

    void *entry0 = mj_entry(b);
    MjBlock *b2 = mj_compile_slice(e, SUM_SRC, "sum", 1, MJ_TIER_VECTORJET3,
                                   err, sizeof err);
    CHECK(b2 != NULL && mj_entry(b2) == entry0, "second slice reuses the artifact");
    if (b2) mj_block_free(b2);

    CHECK(mj_cache_export(e, mj_engine_arch(e), err, sizeof err) == MJ_OK,
          "dictionary exported");
    char path[MJ_PATH_MAX];
    CHECK(mj_cache_path(e, mj_engine_arch(e), path, sizeof path) == MJ_OK,
          "dictionary path is MochiJitty-<arch>.mbcd");
    printf("dictionary: %s\n", path);
    mj_block_free(b);
    mj_free(e);

    /* Fresh engine: load the dictionary and run the stored block again. */
    MjEngine *e2 = mj_new(&opt);
    CHECK(mj_cache_load(e2, path, err, sizeof err) == MJ_OK,
          "dictionary reloads in a fresh engine");
    MjBlock *b3 = mj_cache_lookup(e2, SUM_SRC, 1, MJ_TIER_VECTORJET3);
    CHECK(b3 != NULL, "slice lookup hits without compiling");
    if (b3) {
        long long (*fn2)(long long *, int) =
            (long long (*)(long long *, int))mj_entry(b3);
        memset(args, 0, sizeof args);
        args[n_idx] = 1000000;
        long long r2 = fn2(args, nf);
        CHECK(r2 == 500000500000LL, "reloaded block computes the same result");
        mj_block_free(b3);
    }
    mj_free(e2);

    /* End-to-end peephole check: the affine shape goes through the real
     * engine path (slice -> C99 -> DLL -> mj_entry), not just slice_test's
     * hand-compiled output. Results must match the reference recurrence. */
    {
        MjOptions opt2 = {0};
        opt2.cache_dir = cache;
        MjEngine *e3 = mj_new(&opt2);
        MjBlock *ba = mj_compile_slice(e3, AFF_SRC, "aff", 1, MJ_TIER_VECTORJET3,
                                       err, sizeof err);
        CHECK(ba != NULL, "affine slice compiles through the engine");
        if (ba) {
            char an[64][64];
            int anf = split_fields(ba->meta, an, 64);
            int a_idx = -1, an_idx = -1, as_idx = -1;
            long long aargs[64];
            for (int i = 0; i < anf; i++) {
                if (strcmp(an[i], "i") == 0) a_idx = i;
                if (strcmp(an[i], "n") == 0) an_idx = i;
                if (strcmp(an[i], "s") == 0) as_idx = i;
            }
            CHECK(a_idx >= 0 && an_idx >= 0 && as_idx >= 0,
                  "affine block exposes i/n/s fields");
            if (a_idx >= 0 && an_idx >= 0 && as_idx >= 0) {
                long long (*afn)(long long *, int) =
                    (long long (*)(long long *, int))mj_entry(ba);
                long long ns[6] = {0, 4, 5, 12, 999, 100000};
                int ok = 1;
                for (int t = 0; t < 6; t++) {
                    unsigned long long ref = 3, u;
                    memset(aargs, 0, sizeof aargs);
                    aargs[an_idx] = ns[t];
                    aargs[as_idx] = 3;
                    long long got = afn(aargs, anf);
                    for (u = 5; u <= (unsigned long long)ns[t]; u++)
                        ref = ref * 7 + u;
                    if ((unsigned long long)got != ref) ok = 0;
                }
                CHECK(ok, "engine-run affine block matches reference loop");
            }
            mj_block_free(ba);
        }
        mj_free(e3);
    }

    if (fails) { printf("%d CHECK(S) FAILED\n", fails); return 1; }
    printf("ALL BENCH CHECKS PASSED\n");
    return 0;
}
