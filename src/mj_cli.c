/*
 * mj_cli.c - the native `mochijitty` driver.
 *
 *   mochijitty_native register --src FILE
 *   mochijitty_native compile  --src FILE --block N --tier T [--cache DIR] [--mbcd OUT]
 *   mochijitty_native info     --mbcd FILE
 *   mochijitty_native bench    --src FILE --block N [--iterations N] [--repeat R]
 *                             [--set name=value ...] [--budget-ms 1.0]
 *
 * The JS face (script/cli.js) shells out to this binary for `bake`.
 */
#include "mj_platform.h"
#include "mj_internal.h"
#include "mj_emit.h"
#include "mj_slice.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  include <windows.h>
static double mj_now_ms(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER t;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1e3 / (double)freq.QuadPart;
}
#else
#  include <time.h>
static double mj_now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}
#endif

static char *mj_read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return NULL; }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = 0;
    if (len) *len = rd;
    return buf;
}

static const char *mj_arg(int argc, char **argv, const char *name)
{
    for (int i = 2; i + 1 < argc; i++)
        if (strcmp(argv[i], name) == 0) return argv[i + 1];
    return NULL;
}

static int mj_has(int argc, char **argv, const char *name)
{
    for (int i = 2; i < argc; i++)
        if (strcmp(argv[i], name) == 0) return 1;
    return 0;
}

static int mj_meta_field(const char *json, const char *key, char *out,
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

static void mj_usage(void)
{
    fprintf(stderr,
            "usage: mochijitty_native <command> [options]\n"
            "  register --src FILE\n"
            "  compile  --src FILE --block N --tier T [--cache DIR] [--mbcd OUT]\n"
            "  slice    --src FILE --block N   (print the block C99 source)\n"
            "  info     --mbcd FILE\n"
            "  dump     --mbcd FILE   (full entry detail)\n"
            "  bench    --src FILE --block N [--iterations N]\n"
            "           [--set name=value ...] [--budget-ms 1.0]\n"
            );
}

static int cmd_register(int argc, char **argv)
{
    const char *srcp = mj_arg(argc, argv, "--src");
    if (!srcp) { mj_usage(); return 2; }
    size_t len = 0;
    char *src = mj_read_file(srcp, &len);
    if (!src) { fprintf(stderr, "cannot read %s\n", srcp); return 2; }
    char table[4096];
    char err[256] = {0};
    MjOptions opt = {0};
    MjEngine *e = mj_new(&opt);
    int n = mj_register(e, src, srcp, table, sizeof table, err, sizeof err);
    mj_free(e);
    free(src);
    if (n < 0) { fprintf(stderr, "register failed: %s\n", err); return 1; }
    printf("%s\n", table);
    return 0;
}

static int cmd_compile(int argc, char **argv)
{
    const char *srcp = mj_arg(argc, argv, "--src");
    const char *cache = mj_arg(argc, argv, "--cache");
    const char *mbcd_out = mj_arg(argc, argv, "--mbcd");
    const char *block_s = mj_arg(argc, argv, "--block");
    const char *tier_s = mj_arg(argc, argv, "--tier");
    if (!srcp || !block_s) { mj_usage(); return 2; }
    int block = atoi(block_s);
    int tier = tier_s ? atoi(tier_s) : MJ_TIER_VECTORJET3;
    size_t len = 0;
    char *src = mj_read_file(srcp, &len);
    if (!src) { fprintf(stderr, "cannot read %s\n", srcp); return 2; }
    MjOptions opt = {0};
    opt.cache_dir = cache; /* NULL = portable default cache dir */
    MjEngine *e = mj_new(&opt);
    char err[256] = {0};
    MjBlock *b = mj_compile_slice(e, src, srcp, block, (MjTier)tier, err,
                                  sizeof err);
    if (!b) {
        fprintf(stderr, "compile failed: %s\n", err);
        mj_free(e);
        free(src);
        return 1;
    }
    printf("{\"fn_hash\":\"%016llx\",\"block\":%d,\"tier\":%d,"
           "\"tier_name\":\"%s\",\"entry\":\"%s\",\"meta\":%s}\n",
           (unsigned long long)b->fn_hash, b->block_id, b->tier,
           mj_tier_name(b->tier), b->symbol, b->meta);
    int rc = 0;
    if (mbcd_out) {
        char e2[256] = {0};
        if (mj_cache_export(e, mj_engine_arch(e), e2, sizeof e2) != MJ_OK) {
            fprintf(stderr, "export failed: %s\n", e2);
            rc = 1;
        } else {
            char generated[MJ_PATH_MAX];
            mj_cache_path(e, mj_engine_arch(e), generated, sizeof generated);
            if (strcmp(generated, mbcd_out) != 0 &&
                rename(generated, mbcd_out) != 0) {
                fprintf(stderr, "cannot move %s to %s\n", generated, mbcd_out);
                rc = 1;
            } else {
                printf("wrote %s\n", mbcd_out);
            }
        }
    }
    mj_block_free(b);
    mj_free(e);
    free(src);
    return rc;
}

static int mj_cli_info_cb(const MbcdEntry *e, void *ud)
{
    int *idx = (int *)ud;
    printf("[%d] fn=%016llx block=%u tier=%u kind=%u code=%uB meta=%uB\n",
           (*idx)++, (unsigned long long)e->fn_hash, e->block_id, e->tier,
           e->kind, e->code_len, e->meta_len);
    return 0;
}


static const char *mj_kind_name(uint8_t kind)
{
    switch (kind) {
    case MBCD_KIND_RAW:   return "raw";
    case MBCD_KIND_DLL:   return "dll";
    case MBCD_KIND_SO:    return "so";
    case MBCD_KIND_DYLIB: return "dylib";
    default:              return "?";
    }
}

struct DumpCtx { Mbcd *m; int idx; };

static int mj_cli_dump_cb(const MbcdEntry *e, void *ud)
{
    struct DumpCtx *s = (struct DumpCtx *)ud;
    const char *meta = NULL;
    size_t n = 0;
    if (mbcd_meta(s->m, e, &meta) != 0)
        return -1;
    printf("[%d] fn=%016llx block=%u tier=%d(%s) kind=%s flags=0x%04x cpu=0x%08x\n",
           s->idx, (unsigned long long)e->fn_hash, e->block_id, e->tier,
           mj_tier_name(e->tier), mj_kind_name(e->kind),
           (unsigned int)e->flags, e->cpu_features);
    printf("    code=%uB @%u reloc=%uB meta=%uB crc=%08x\n",
           e->code_len, e->code_off, e->reloc_len, e->meta_len, e->crc32);
    if (meta && *meta) {
        n = strlen(meta);
        if (n > 160) {
            printf("    meta: %.*s ...(%zuB total)\n", 160, meta, n);
        } else {
            printf("    meta: %s\n", meta);
        }
    }
    s->idx++;
    return 0;
}

static int cmd_dump(int argc, char **argv)
{
    const char *path = mj_arg(argc, argv, "--mbcd");
    if (!path) { mj_usage(); return 2; }
    char err[256] = {0};
    Mbcd *m = mbcd_open(path, err, sizeof err);
    if (!m) { fprintf(stderr, "open failed: %s\n", err); return 1; }
    if (mbcd_verify(m, err, sizeof err) != 0) {
        fprintf(stderr, "verify failed: %s\n", err);
        mbcd_close(m);
        return 1;
    }
    printf("file     %s\n", path);
    printf("arch     %s (%d)\n", mj_arch_name((int)mbcd_arch(m)), (int)mbcd_arch(m));
    printf("entries  %u\n", mbcd_count(m));
    printf("build_id 0x%016llx\n", (unsigned long long)mbcd_build_id(m));
    struct DumpCtx ctx = { m, 0 };
    if (mbcd_iterate(m, mj_cli_dump_cb, &ctx) != 0) {
        fprintf(stderr, "dump failed\n");
        mbcd_close(m);
        return 1;
    }
    mbcd_close(m);
    return 0;
}

static int cmd_slice(int argc, char **argv)
{
    const char *srcp = mj_arg(argc, argv, "--src");
    const char *block_s = mj_arg(argc, argv, "--block");
    if (!srcp || !block_s) { mj_usage(); return 2; }
    size_t len = 0;
    char *src = mj_read_file(srcp, &len);
    if (!src) { fprintf(stderr, "cannot read %s\n", srcp); return 2; }
    char out[65536];
    char err[256] = {0};
    int n = mj_extract_slice(src, atoi(block_s), out, sizeof out, err, sizeof err);
    free(src);
    if (n < 0) { fprintf(stderr, "slice failed: %s\n", err); return 1; }
    fputs(out, stdout);
    return 0;
}

static int cmd_info(int argc, char **argv)
{
    const char *path = mj_arg(argc, argv, "--mbcd");
    if (!path) { mj_usage(); return 2; }
    char err[256] = {0};
    Mbcd *m = mbcd_open(path, err, sizeof err);
    if (!m) { fprintf(stderr, "open failed: %s\n", err); return 1; }
    if (mbcd_verify(m, err, sizeof err) != 0) {
        fprintf(stderr, "verify failed: %s\n", err);
        mbcd_close(m);
        return 1;
    }
    printf("arch=%s entries=%u\n", mj_arch_name((int)mbcd_arch(m)), mbcd_count(m));
    int idx = 0;
    mbcd_iterate(m, mj_cli_info_cb, &idx);
    mbcd_close(m);
    return 0;
}

static int cmd_bench(int argc, char **argv)
{
    const char *srcp = mj_arg(argc, argv, "--src");
    const char *block_s = mj_arg(argc, argv, "--block");
    const char *iter_s = mj_arg(argc, argv, "--iterations");
    const char *budget_s = mj_arg(argc, argv, "--budget-ms");
    const char *repeat_s = mj_arg(argc, argv, "--repeat");
    const char *cache = mj_arg(argc, argv, "--cache");
    const char *tier_s = mj_arg(argc, argv, "--tier");
    if (!srcp || !block_s) { mj_usage(); return 2; }
    /* The tier was hardcoded here, so `bench --tier N` silently ran tier 3 and
     * tier 0 could never be measured. */
    int bench_tier = tier_s ? atoi(tier_s) : MJ_TIER_VECTORJET3;
    long long iters = iter_s ? atoll(iter_s) : 1000000;
    long long reps = repeat_s ? atoll(repeat_s) : 5;
    double budget = budget_s ? atof(budget_s) : 1.0;
    size_t len = 0;
    char *src = mj_read_file(srcp, &len);
    if (!src) { fprintf(stderr, "cannot read %s\n", srcp); return 2; }
    double t_start = mj_now_ms();
    MjOptions opt = {0};
    opt.cache_dir = cache; /* NULL = portable default cache dir */
    MjEngine *e = mj_new(&opt);
    char err[256] = {0};
    MjBlock *b = mj_compile_slice(e, src, srcp, atoi(block_s),
                                  (MjTier)bench_tier, err, sizeof err);
    if (!b) {
        fprintf(stderr, "compile failed: %s\n", err);
        mj_free(e);
        free(src);
        return 1;
    }
    char fields[512] = {0};
    mj_meta_field(b->meta, "fields", fields, sizeof fields);
    char names[64][64];
    int nf = 0;
    char *save = NULL;
    for (char *t = strtok_r(fields, ",", &save); t && nf < 64;
         t = strtok_r(NULL, ",", &save))
        snprintf(names[nf++], 64, "%s", t);
    long long args[64] = {0};
    for (int i = 0; i < 64; i++) args[i] = 0;
    /* default: every field 0; --set name=value fills by name */
    for (int ai = 2; ai + 1 < argc; ai++) {
        if (strcmp(argv[ai], "--set") != 0) continue;
        char key[64] = {0};
        long long val = 0;
        if (sscanf(argv[ai + 1], "%63[^=]=%lld", key, &val) == 2) {
            for (int i = 0; i < nf; i++)
                if (strcmp(names[i], key) == 0) args[i] = val;
        }
    }
    /* convenience: a field named n defaults to the trip count */
    for (int i = 0; i < nf; i++)
        if (strcmp(names[i], "n") == 0 && args[i] == 0) args[i] = iters;

    long long (*fn)(long long *, int) =
        (long long (*)(long long *, int))mj_entry(b);
    double t_ready = mj_now_ms();
    long long base[64];
    memcpy(base, args, sizeof base);
    double lat_min = 1e300, lat_max = 0.0, lat_sum = 0.0;
    long long r = 0;
    for (long long k = 0; k < reps; k++) {
        memcpy(args, base, sizeof args);
        double a = mj_now_ms();
        r = fn(args, nf);
        double d = mj_now_ms() - a;
        lat_sum += d;
        if (d < lat_min) lat_min = d;
        if (d > lat_max) lat_max = d;
    }
    double lat_avg = reps > 0 ? lat_sum / (double)reps : 0.0;
    printf("block=%d tier=%d (%s) fields=%d iterations=%lld result=%lld "
           "startup=%.3f ms latency avg=%.3f ms min=%.3f ms max=%.3f ms "
           "budget=%.3f ms %s\n",
           b->block_id, b->tier, mj_tier_name(b->tier), nf, iters, r,
           t_ready - t_start, lat_avg, lat_min, lat_max, budget,
           lat_avg <= budget ? "PASS" : "FAIL");
    for (int i = 0; i < nf; i++) printf("  %s=%lld\n", names[i], args[i]);
    mj_block_free(b);
    mj_free(e);
    free(src);
    return lat_avg <= budget ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc < 2) { mj_usage(); return 2; }
    if (strcmp(argv[1], "register") == 0) return cmd_register(argc, argv);
    if (strcmp(argv[1], "compile") == 0) return cmd_compile(argc, argv);
    if (strcmp(argv[1], "slice") == 0) return cmd_slice(argc, argv);
    if (strcmp(argv[1], "info") == 0) return cmd_info(argc, argv);
    if (strcmp(argv[1], "dump") == 0) return cmd_dump(argc, argv);
    if (strcmp(argv[1], "bench") == 0) return cmd_bench(argc, argv);
    if (mj_has(argc, argv, "--help")) { mj_usage(); return 0; }
    mj_usage();
    return 2;
}
