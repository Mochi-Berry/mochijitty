/*
 * cache_test.c - .mbcd as a dictionary of shared libraries.
 *
 * Builds a real DLL/SO from one C function, stores its bytes in a .mbcd
 * entry (kind DLL/SO/DYLIB), then loads the dictionary through the engine,
 * looks the block up, and calls it. Proves the "hot dictionary of shared
 * libs" path end to end: bytes in -> LoadLibrary/dlopen -> callable.
 */
#include "mochijitty.h"
#include "mbcd.h"
#include "mj_emit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks;

#define CHECK(c)                                                         \
    do {                                                                 \
        g_checks++;                                                      \
        if (!(c)) {                                                      \
            fprintf(stderr, "cache_test: FAIL %s:%d: %s\n", __FILE__,     \
                    __LINE__, #c);                                       \
            return 1;                                                    \
        }                                                                \
    } while (0)

#if defined(_WIN32)
#  define TEST_EXT ".dll"
#  define TEST_KIND MBCD_KIND_DLL
#  define TEST_CC "gcc"
#else
#  if defined(__APPLE__)
#    define TEST_EXT ".dylib"
#    define TEST_KIND MBCD_KIND_DYLIB
#  else
#    define TEST_EXT ".so"
#    define TEST_KIND MBCD_KIND_SO
#  endif
#  define TEST_CC "cc"
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
#  define TEST_ARCH MBCD_ARCH_AARCH64
#elif defined(__x86_64__) || defined(_M_X64)
#  define TEST_ARCH MBCD_ARCH_X86_64
#else
#  define TEST_ARCH MBCD_ARCH_NONE
#endif

static long long call_add2(void *entry)
{
    long long (*fn)(long long, long long) = (long long (*)(long long, long long))entry;
    return fn(20, 22);
}

/*
 * Hot test: consume a dictionary baked by mochibake (JS), not by this file:
 *
 *   node script/cli.js bake --src test/hot_loop.js --tier 3 --block 1 \
 *        --shared --out bin/MochiJitty-x86_64.mbcd
 *   bin/cache_test.exe bin/MochiJitty-x86_64.mbcd
 *
 * Proves the JS writer and the C reader agree: the baked DLL/SO is loaded
 * through the engine and its mj_b1 symbol is called.
 */
static int hot_test(const char *mbcd_path)
{
    struct { long long i, n, s; } st = { 0, 1000, 0 };
    long long expected = 0;
    char src[512];
    size_t srclen = 0;
    FILE *sf;
    MjOptions opt;
    MjEngine *e;
    MjBlock *b;
    char err[256] = { 0 };
    long long (*fn)(void *);

    sf = fopen("test/hot_loop.js", "rb");
    CHECK(sf != NULL);
    srclen = fread(src, 1, sizeof src - 1, sf);
    fclose(sf);
    CHECK(srclen > 0);
    src[srclen] = 0;

    for (long long i = 1; i <= st.n; i++) expected += i;

    memset(&opt, 0, sizeof opt);
    opt.cache_dir = ".";
    opt.arch = TEST_ARCH;
    e = mj_new(&opt);
    CHECK(e != NULL);
    CHECK(mj_cache_load(e, mbcd_path, err, sizeof err) == MJ_OK);
    CHECK(mj_block_count(e) == 1);
    b = mj_cache_lookup(e, src, 1, MJ_TIER_VECTORJET3);
    CHECK(b != NULL);
    fn = (long long (*)(void *))mj_entry(b);
    CHECK(fn != NULL);
    CHECK(fn(&st) == expected);
    CHECK(st.s == expected);
    mj_free(e);
    printf("HOT TEST PASSED: mj_b1(1000)=%lld from %s\n", expected, mbcd_path);
    return 0;
}

int main(int argc, char **argv)
{
    static const char src[] = "long long add2(long long a,long long b){return a+b;}";
    char work[512], cpath[600], libpath[600], cachepath[600], outpath[600];
    char logpath[600], err[256] = {0};
    const char *root = getenv("MJ_TEST_DIR");
    FILE *f;
    Mbcd *m;
    MbcdEntry ent;
    MjOptions opt;
    MjEngine *e;
    MjBlock *b;

    if (argc > 1) return hot_test(argv[1]);

    snprintf(work, sizeof work, "%s/mj_cache_test", (root && *root) ? root : ".");
    CHECK(mj_mkdir_p(work) == 0);
    snprintf(cpath, sizeof cpath, "%s/add2.c", work);
    snprintf(libpath, sizeof libpath, "%s/add2%s", work, TEST_EXT);
    snprintf(cachepath, sizeof cachepath, "%s/shared.mbcd", work);
    snprintf(outpath, sizeof outpath, "%s/shared_out.mbcd", work);
    snprintf(logpath, sizeof logpath, "%s/cc.log", work);

    f = fopen(cpath, "wb");
    CHECK(f != NULL);
    CHECK(fwrite(src, 1, strlen(src), f) == strlen(src));
    fclose(f);

    /* 1. compile the shared library with the host toolchain */
    {
        char *const argv[] = {
#if defined(_WIN32)
            (char *)TEST_CC, (char *)"-O2", (char *)"-shared",
            (char *)"-Wl,--export-all-symbols", cpath, (char *)"-o", libpath, NULL
#else
            (char *)TEST_CC, (char *)"-O2", (char *)"-shared", (char *)"-fPIC",
            cpath, (char *)"-o", libpath, NULL
#endif
        };
        CHECK(mj_spawn_capture(argv, logpath) == 0);
    }

    /* 2. store the library bytes in the .mbcd dictionary */
    {
        FILE *lf = fopen(libpath, "rb");
        long sz;
        void *buf;
        CHECK(lf != NULL);
        fseek(lf, 0, SEEK_END);
        sz = ftell(lf);
        fseek(lf, 0, SEEK_SET);
        CHECK(sz > 0);
        buf = malloc((size_t)sz);
        CHECK(buf != NULL);
        CHECK(fread(buf, 1, (size_t)sz, lf) == (size_t)sz);
        fclose(lf);

        m = mbcd_create(cachepath, TEST_ARCH, err, sizeof err);
        if (!m) fprintf(stderr, "mbcd_create(%s): %s\n", cachepath, err);
        CHECK(m != NULL);
        /* A writer must stamp the schema id: the loader refuses a dictionary
         * whose field meanings differ (see the tier renumbering notes). This
         * test writes the file by hand, so it has to do what
         * mj_cache_export() does. */
        CHECK(mbcd_set_build_id(m, MJ_DICT_SCHEMA_ID) == 0);
        memset(&ent, 0, sizeof ent);
        ent.fn_hash = mbcd_hash(src, strlen(src));
        ent.block_id = 1;
        ent.tier = MJ_TIER_VECTORJET3;
        ent.kind = TEST_KIND;
        CHECK(mbcd_put(m, &ent, buf, (size_t)sz, NULL, 0,
                       "{\"name\":\"cache-test\",\"entry\":\"add2\"}") == 0);
        CHECK(mbcd_close(m) == 0);
        free(buf);
    }

    /* 3. load the dictionary through the engine and call the block */
    memset(&opt, 0, sizeof opt);
    opt.cache_dir = work;
    opt.arch = TEST_ARCH;
    e = mj_new(&opt);
    CHECK(e != NULL);
    CHECK(mj_cache_load(e, cachepath, err, sizeof err) == MJ_OK);
    CHECK(mj_block_count(e) == 1);
    {
        uint64_t h = 0;
        int bid = -1, tier = -1, kind = -1;
        CHECK(mj_block_info(e, 0, &h, &bid, &tier, &kind) == MJ_OK);
        CHECK(h == mbcd_hash(src, strlen(src)));
        CHECK(bid == 1);
        CHECK(tier == MJ_TIER_VECTORJET3);
        CHECK(kind == TEST_KIND);
    }
    b = mj_cache_lookup(e, src, 1, MJ_TIER_VECTORJET3);
    CHECK(b != NULL);
    CHECK((void *)call_add2(mj_entry(b)) == NULL || call_add2(mj_entry(b)) == 42);
    CHECK(call_add2(mj_entry(b)) == 42);

    /* 4. export the in-memory table back to a dictionary and verify it */
    CHECK(mj_cache_path(e, TEST_ARCH, outpath, sizeof outpath) == MJ_OK);
    CHECK(mj_cache_export(e, TEST_ARCH, err, sizeof err) == MJ_OK);
    m = mbcd_open(outpath, err, sizeof err);
    CHECK(m != NULL);
    CHECK(mbcd_verify(m, err, sizeof err) == 0);
    CHECK(mbcd_count(m) == 1);
    mbcd_close(m);
    mj_free(e);

    /*
     * 5. Schema guard. The tier numbers were renumbered (MochiLLI=0,
     *    VectorJet 1..3, MochiLLVM 1.5, TurboJet 4..5). An old dictionary
     *    stores "tier 3" meaning VectorJet while tier 3 now means MochiLLVM,
     *    so its entries must be refused rather than reinterpreted.
     *
     *    The bad file is built through the API, not by poking bytes: a raw
     *    patched header would fail the CRC check instead, which would test
     *    the wrong thing.
     */
    {
        const char *badpath = "bin/cache_bad_schema.mbcd";
        Mbcd *bm;
        remove(badpath);
        bm = mbcd_create(badpath, TEST_ARCH, err, sizeof err);
        CHECK(bm != NULL);
        CHECK(mbcd_set_build_id(bm, MJ_DICT_SCHEMA_ID ^ 0xFFFFULL) == 0);
        CHECK(mbcd_close(bm) == 0);

        bm = mbcd_open(badpath, err, sizeof err);
        CHECK(bm != NULL);
        CHECK(mbcd_verify(bm, err, sizeof err) == 0);   /* CRC is valid */
        CHECK(mbcd_build_id(bm) != MJ_DICT_SCHEMA_ID);
        mbcd_close(bm);

        {
            MjOptions o2 = {0};
            MjEngine *e2 = mj_new(&o2);
            CHECK(e2 != NULL);
            CHECK(mj_cache_load(e2, badpath, err, sizeof err) == MJ_NO_CACHE);
            mj_free(e2);
        }
        remove(badpath);
    }

    remove(cpath);
    remove(libpath);
    remove(cachepath);
    remove(outpath);
    remove(logpath);

    printf("ALL CACHE (shared-lib dictionary) TESTS PASSED (%d checks)\n",
           g_checks);
    return 0;
}
