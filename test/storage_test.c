/*
 * storage_test.c - internal vs external tier storage (.mbcd).
 *
 * Internal tiers (0 MochiLLI, 1 VectorJet1, 1.5 LLVM) must live only in RAM:
 * compiling one must not create a dictionary entry or a MochiJitty-*.mbcd file.
 * External tiers (2 VectorJet2, 3 VectorJet3, 4 MochiTurboJ, 5 TurboJet,
 * 6 MochiTurboJ-PGO) must be persisted into the per-arch .mbcd dictionary
 * and be visible through mj_cache_lookup().
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if defined(_WIN32)
#  include <direct.h>
#endif
#include "mochijitty.h"
#include "mj_emit.h"
#include "mj_llvm.h"

static int fails;
#define CHECK(c, n)                                                          \
    do {                                                                     \
        if (c) printf("PASS %s\n", n);                                       \
        else { printf("FAIL %s\n", n); fails++; }                            \
    } while (0)

static void mkdir_one(const char *p)
{
#if defined(_WIN32)
    _mkdir(p);
#else
    mkdir(p, 0777);
#endif
}

static const char *SRC =
    "function sum(n) { var s = 0; for (var i = 1; i <= n; i++) { s += i; } return s; }";

static int file_exists(const char *p)
{
    FILE *f = fopen(p, "rb");
    if (f) { fclose(f); return 1; }
    return 0;
}

int main(void)
{
    char dir[512], mbcd[700], err[256] = { 0 };
    const char *root = getenv("MJ_TEST_DIR");
    MjOptions opt;
    MjEngine *e;
    MjBlock *b;
    int i;

    snprintf(dir, sizeof dir, "%s/mj_storage_test",
             (root && *root) ? root : ".");
    mkdir_one(dir);
    snprintf(mbcd, sizeof mbcd, "%s/MochiJitty-x86_64.mbcd", dir);
    remove(mbcd);

    memset(&opt, 0, sizeof opt);
    opt.cache_dir = dir;
    opt.arch = 0;
    e = mj_new(&opt);
    CHECK(e != NULL, "engine");

    /* --- internal tier: VectorJet(1) = value 2 --- */
    b = mj_compile_slice(e, SRC, "sum", 1, MJ_TIER_VECTORJET1, err, sizeof err);
    CHECK(b != NULL, "tier 1 VectorJet(1) compiles in-memory");
    if (b) {
        CHECK(strstr(b->meta, "\"storage\":\"internal\"") != NULL,
              "tier 1 metadata says storage=internal");
        CHECK(strstr(b->meta, "\"persist\":false") != NULL,
              "tier 1 metadata says persist=false");
        CHECK(!file_exists(mbcd), "tier 1 wrote no mochijit .mbcd file");
        CHECK(mj_cache_lookup(e, SRC, 1, MJ_TIER_VECTORJET1) == NULL,
              "tier 1 is not in the dictionary table");
        mj_block_free(b);
    }

    /* --- internal tier: LLVM(1.5) = value 3 (if LLVM is present) --- */
    if (!mj_llvm_available()) {
        printf("skip tier 1.5 LLVM not available on this host\n");
    } else {
        static const char *AFF_SRC1 =
            "function aff(n) { var s = 3; for (var i = 5; i <= n; i++) { s = s * 7 + i; } return s; }";
        MjBlock *v1 = mj_compile_slice(e, AFF_SRC1, "aff", 1,
                                       MJ_TIER_VECTORJET1, err, sizeof err);
        CHECK(v1 != NULL, "tier 1 VectorJet(1) affine block uses in-process path");
        if (v1) {
            CHECK(strstr(v1->meta, "\"jit\":\"llvm-orc\"") != NULL,
                  "tier 1 affine uses LLVM ORC (fast internal startup)");
            CHECK(strstr(v1->meta, "\"storage\":\"internal\"") != NULL,
                  "tier 1 affine metadata says storage=internal");
            mj_block_free(v1);
        }
    }
    if (!mj_llvm_available()) {
        printf("skip tier 1.5 LLVM not available on this host\n");
    } else {
        static const char *AFF_SRC =
            "function aff(n) { var s = 3; for (var i = 5; i <= n; i++) { s = s * 7 + i; } return s; }";
        b = mj_compile_slice(e, AFF_SRC, "aff", 1, MJ_TIER_MOCHILLVM, err,
                             sizeof err);
        CHECK(b != NULL, "tier 1.5 LLVM compiles in-process");
        if (b) {
            CHECK(strstr(b->meta, "\"storage\":\"internal\"") != NULL,
                  "tier 1.5 metadata says storage=internal");
            CHECK(strstr(b->meta, "\"persist\":false") != NULL,
                  "tier 1.5 metadata says persist=false");
            CHECK(!file_exists(mbcd), "tier 1.5 wrote no mochijit .mbcd file");
            mj_block_free(b);
        }
    }

    /* --- external tiers: 2, 3, 4, 5, 6 must persist to .mbcd --- */
    {
        static const int ext[] = {
            MJ_TIER_VECTORJET2, MJ_TIER_VECTORJET3, MJ_TIER_TURBOJET4,
            MJ_TIER_TURBOJET5, MJ_TIER_MOCHITURBOJ_PGO
        };
        for (i = 0; i < (int)(sizeof ext / sizeof ext[0]); i++) {
            char what[128];
            err[0] = 0;
            b = mj_compile_slice(e, SRC, "sum", 1, (MjTier)ext[i], err,
                                 sizeof err);
            snprintf(what, sizeof what, "tier %s compiles externally",
                     mj_tier_name(ext[i]));
            CHECK(b != NULL, what);
            if (!b) { printf("  err: %s\n", err); continue; }
            CHECK(strstr(b->meta, "\"storage\":\"external\"") != NULL,
                  "external tier metadata says storage=external");
            CHECK(strstr(b->meta, "\"persist\":true") != NULL,
                  "external tier metadata says persist=true");
            CHECK(file_exists(mbcd), "external tier wrote mochijit .mbcd");
            CHECK(mj_cache_lookup(e, SRC, 1, (MjTier)ext[i]) != NULL,
                  "external tier is in the dictionary table");
            mj_block_free(b);
        }
    }

    mj_free(e);

    if (fails) { printf("%d FAILED\n", fails); return 1; }
    printf("ALL TIER STORAGE TESTS PASSED\n");
    return 0;
}
