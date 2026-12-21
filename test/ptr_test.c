/*
 * ptr_test.c - end-to-end check for array/pointer fields:
 * source -> slice -> DLL -> wrapper -> call with a real buffer.
 * Non-zero exit on any failure.
 */
#include <stdio.h>
#include <string.h>

#include "mochijitty.h"

static int fails;

#define CHECK(cond, name) do { \
    if (cond) { printf("PASS %s\n", name); } \
    else { printf("FAIL %s\n", name); fails++; } \
} while (0)

int main(void)
{
    static const char *src =
        "function sumarr(n,a){ var s=0; for(var i=0;i<n;i++){ s+=a[i]; } return s; }";
    char err[256] = { 0 };
    MjOptions opt;
    MjEngine *e;
    MjBlock *b;

    memset(&opt, 0, sizeof opt);
    opt.cache_dir = "bin/ptr_cache";
    e = mj_new(&opt);
    CHECK(e != NULL, "engine");
    b = mj_compile_slice(e, src, "sumarr", 1, MJ_TIER_VECTORJET3,
                         err, sizeof err);
    CHECK(b != NULL, "compile array block");
    if (!b) {
        printf("compile error: %s\n", err);
        mj_free(e);
        printf("%d PTR TEST(S) FAILED\n", fails);
        return 1;
    }

    CHECK(strstr(b->meta, "\"fields\":\"") != NULL, "meta has fields");
    CHECK(strstr(b->meta, "\"field_types\":\"") != NULL,
          "meta has field_types");
    CHECK(strstr(b->meta, "ptr") != NULL, "meta field_types marks ptr");

    {
        long long buf[1000];
        /* field order is first-use order in the loop: i, n, s, a */
        long long args[4] = { 0, 1000, 0, 0 };
        long long (*fn)(long long *, int) =
            (long long (*)(long long *, int))mj_entry(b);
        long long r;
        int i;

        CHECK(fn != NULL, "wrapper entry");
        for (i = 0; i < 1000; i++) buf[i] = i + 1;
        args[3] = (long long)buf;
        r = fn(args, 4);
        CHECK(r == 500500, "array block sums 1..1000");
        CHECK(args[2] == 500500, "accumulator written back");
    }

    mj_block_free(b);
    {
        /* the compile above persisted the block: a fresh engine warm-starts */
        MjEngine *e2 = mj_new(&opt);
        CHECK(e2 != NULL, "second engine");
        CHECK(mj_block_count(e2) == 1, "dictionary persisted and auto-loaded");
        mj_free(e2);
    }
    mj_free(e);
    if (fails) {
        printf("%d PTR TEST(S) FAILED\n", fails);
        return 1;
    }
    printf("ALL PTR TESTS PASSED\n");
    return 0;
}
