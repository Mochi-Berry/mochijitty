/*
 * share_test.c - consume a shared MochiJitty-<arch>.mbcd in a fresh engine.
 * Usage: share_test FILE.mbcd SOURCE.js CACHE_DIR
 * The dictionary must contain block 1 at external tiers 2,3,4,5
 * (stored values 4,6,8,10); each entry is looked up and called.
 */
#include "mochijitty.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    static const int tiers[] = {
        MJ_TIER_VECTORJET2, MJ_TIER_VECTORJET3,
        MJ_TIER_TURBOJET4, MJ_TIER_TURBOJET5
    };
    char src[4096], err[256] = {0};
    size_t n;
    FILE *f;
    MjOptions opt;
    MjEngine *e;
    int i;

    if (argc != 4) {
        fprintf(stderr, "usage: share_test FILE.mbcd SOURCE.js CACHE_DIR\n");
        return 2;
    }
    f = fopen(argv[2], "rb");
    if (!f) { perror(argv[2]); return 1; }
    n = fread(src, 1, sizeof src - 1, f);
    fclose(f);
    src[n] = 0;

    memset(&opt, 0, sizeof opt);
    opt.cache_dir = argv[3];
    e = mj_new(&opt);
    if (!e) return 1;
    if (mj_cache_load(e, argv[1], err, sizeof err) != MJ_OK) {
        fprintf(stderr, "share_test: load %s failed: %s\n", argv[1], err);
        mj_free(e);
        return 1;
    }
    for (i = 0; i < 4; i++) {
        struct { long long i, n, s; } st = {0, 1000, 0};
        MjBlock *b = mj_cache_lookup(e, src, 1, (MjTier)tiers[i]);
        long long (*fn)(void *);
        if (!b || !mj_entry(b)) {
            fprintf(stderr, "share_test: tier value %d missing\n", tiers[i]);
            mj_free(e);
            return 1;
        }
        fn = (long long (*)(void *))mj_entry(b);
        if (fn(&st) != 500500 || st.s != 500500) {
            fprintf(stderr, "share_test: tier value %d wrong result %lld\n",
                    tiers[i], st.s);
            mj_free(e);
            return 1;
        }
        printf("PASS shared %s result=500500\n", mj_tier_name(tiers[i]));
        mj_block_free(b);
    }
    mj_free(e);
    printf("ALL SHARED TIER 2-5 TESTS PASSED\n");
    return 0;
}
