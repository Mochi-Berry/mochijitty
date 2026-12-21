/*
 * mbjs_external_test.c - phase-2 migration check.
 *
 * Proves that libmochiberry hands JIT ownership to mochijitty through the
 * external-provider hook: mbjs_jit_set_external() installs a provider that
 * slice-compiles one loop block with mochijitty; mbjs_jit_compile() must ask
 * the provider before its embedded Tier 0/1 emitter and the returned shim
 * must compute the real JS result.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mbjs.h"
#include "mbjs-jit.h"
#include "mochijitty.h"

static MjEngine *g_engine;
static long long (*g_block)(long long *, int);
static int g_fields;
static int g_n_idx = -1;
static int g_calls;

static int meta_fields(const char *meta, char names[][64], int max)
{
    const char *p = strstr(meta, "\"fields\":\"");
    if (!p) return -1;
    p += 10;
    int n = 0, k = 0;
    for (; *p && *p != '"' && n < max; p++) {
        if (*p == ',') { names[n][k] = 0; n++; k = 0; }
        else if (k < 63) names[n][k++] = *p;
    }
    if (k) { names[n][k] = 0; n++; }
    return n;
}

/* The engine calls this with the JS source; we compile exactly block 1. */
static MBJSValue shim(MBJSContext *ctx, MBJSValue this_val, int argc,
                      MBJSValue *argv)
{
    (void)this_val;
    int32_t n = 0;
    if (argc > 0) MBJS_ToInt32(ctx, &n, argv[0]);
    long long args[64];
    memset(args, 0, sizeof args);
    if (g_n_idx >= 0 && g_n_idx < 64) args[g_n_idx] = n;
    long long r = g_block(args, g_fields);
    return MBJS_NewInt32(ctx, (int32_t)r);
}

static MBJSJitFn provider(MBJSContext *ctx, const char *source,
                          const char *name, char *err, size_t errsz)
{
    (void)ctx;
    char e[256] = {0};
    MjBlock *b = mj_compile_slice(g_engine, source, name ? name : "<ext>", 1,
                                  MJ_TIER_VECTORJET3, e, sizeof e);
    if (!b) {
        snprintf(err, errsz, "mochijitty: %s", e);
        return NULL;
    }
    g_block = (long long (*)(long long *, int))mj_entry(b);
    char names[64][64];
    g_fields = meta_fields(b->meta, names, 64);
    if (g_fields <= 0) {
        snprintf(err, errsz, "mochijitty: no fields in metadata");
        return NULL;
    }
    g_n_idx = -1;
    for (int i = 0; i < g_fields; i++)
        if (strcmp(names[i], "n") == 0) g_n_idx = i;
    g_calls++;
    return shim;
}

int main(void)
{
    int fails = 0;
    MjOptions opt = {0};
    opt.cache_dir = "C:/Users/ADMINI~1/AppData/Local/Temp/opencode/mjit/extcache";
    g_engine = mj_new(&opt);

    MBJSRuntime *rt = MBJS_NewRuntime();
    MBJSContext *ctx = MBJS_NewContext(rt);
    mbjs_jit_set_external(provider);
    MBJSJit *jit = mbjs_jit_new(MBJS_JIT_BACKEND_AUTO, NULL);

    const char *src =
        "(function (n) { var s = 0; for (var i = 1; i <= n; i++) { s += i; } return s; })";
    MBJSJitFn fn = mbjs_jit_compile(jit, ctx, src, "sum");
    if (fn != NULL && g_calls == 1) printf("PASS external provider was asked first\n");
    else { printf("FAIL external provider was asked first (fn=%p calls=%d)\n", (void *)fn, g_calls); fails++; }

    if (fn) {
        MBJSValue arg = MBJS_NewInt32(ctx, 1000);
        MBJSValue r = fn(ctx, MBJS_UNDEFINED, 1, &arg);
        int32_t out = -1;
        MBJS_ToInt32(ctx, &out, r);
        if (out == 500500) printf("PASS external block computes sum(1000)=500500\n");
        else { printf("FAIL external block computes sum(1000): got %d\n", out); fails++; }
    } else {
        printf("FAIL compile through the external hook\n");
        fails++;
    }

    mbjs_jit_free(jit);
    MBJS_FreeContext(ctx);
    MBJS_FreeRuntime(rt);
    mj_free(g_engine);
    if (fails) { printf("%d CHECK(S) FAILED\n", fails); return 1; }
    printf("ALL EXTERNAL-HOOK CHECKS PASSED\n");
    return 0;
}
