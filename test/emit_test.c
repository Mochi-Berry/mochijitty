/* emit_test.c - assert-based checks for the C99 emit/load path. */
#include "mj_platform.h"
#include "mj_emit.h"
#include "mochijitty.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#  include <windows.h>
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

#define CACHE_DIR mj_test_cache("emitcache")

static const char *TEST_SRC =
    "long long mj_test(long long n){ long long s=0; "
    "for(long long i=1;i<=n;i++) s+=i; return s; }";

typedef long long (*sum_fn)(long long);

static double now_ms(void)
{
#ifdef _WIN32
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)freq.QuadPart;
#else
    return (double)clock() * 1000.0 / CLOCKS_PER_SEC;
#endif
}

static long long file_mtime(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (long long)st.st_mtime : -1;
}

int main(void)
{
    char err[512], dll[512], dll2[512], err2[512], badpath[512], baderr[512];
    void *entry = NULL, *entry2 = NULL, *bad = NULL;
    sum_fn fn, fn2;
    long long m0, m1, r;
    double t0, t1;
    int rc;

    /* 1. emit + call */
    err[0] = 0;
    rc = mj_emit_dll(TEST_SRC, "mj_test", CACHE_DIR, "emit_test_v1",
                     &entry, dll, sizeof dll, err, sizeof err);
    if (rc != MJ_OK) printf("emit error: %s\n", err);
    assert(rc == MJ_OK);
    assert(entry != NULL);
    printf("PASS emit: %s\n", dll);
    assert(mj_host_arch() >= 1 && mj_host_arch() <= 4);
    printf("PASS host arch %d, cpu flags 0x%x\n", mj_host_arch(), mj_host_cpu_flags());

    fn = (sum_fn)entry;
    assert(fn(1000) == 500500);
    printf("PASS sum(1000) = 500500\n");

    t0 = now_ms();
    r = fn(1000000);
    t1 = now_ms();
    assert(r == 500000500000LL);
    printf("PASS sum(1M) = 500000500000\n");
    printf("1M loop: %.3f ms\n", t1 - t0);

    /* 2. same tag -> cached dll reused, mtime unchanged */
    m0 = file_mtime(dll);
    assert(m0 >= 0);
    err2[0] = 0;
    rc = mj_emit_dll(TEST_SRC, "mj_test", CACHE_DIR, "emit_test_v1",
                     &entry2, dll2, sizeof dll2, err2, sizeof err2);
    if (rc != MJ_OK) printf("emit2 error: %s\n", err2);
    assert(rc == MJ_OK);
    m1 = file_mtime(dll);
    assert(m1 == m0);
    printf("PASS cached dll reused (mtime %lld unchanged)\n", m1);
    fn2 = (sum_fn)entry2;
    assert(fn2(1000) == 500500);
    assert(fn2(1000000) == 500000500000LL);
    printf("PASS cached entry returns same results\n");

    /* 3. invalid C -> MJ_ERR with a non-empty message */
    baderr[0] = 0;
    rc = mj_emit_dll("this is not C;", "nope", CACHE_DIR, "emit_test_bad",
                     &bad, badpath, sizeof badpath, baderr, sizeof baderr);
    assert(rc == MJ_ERR);
    assert(baderr[0] != 0);
    printf("PASS invalid C rejected: %.60s\n", baderr);

    mj_unload(entry);
    mj_unload(entry2);
    printf("PASS unload\n");

    printf("ALL EMIT TESTS PASSED\n");
    return 0;
}
