/*
 * slice_test.c - assert-based checks for the block scanner and slice
 * extraction (no framework). Non-zero exit on any failure.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  include <process.h>
#  include <windows.h>
static int run_tool(const char *tool, const char *const argv[])
{
    char full[MAX_PATH];
    DWORD n = SearchPathA(NULL, tool, ".exe", MAX_PATH, full, NULL);
    if (n == 0 || n >= MAX_PATH) return -1;
    return _spawnv(_P_WAIT, full, argv);
}
#endif

#if defined(_WIN32)
#  define MJ_RUN_GEN(name) "bin\\" name ".exe"
#else
#  define MJ_RUN_GEN(name) "./bin/" name ".exe"
#endif
#include "mochijitty.h"
#include "mj_slice.h"

static int fails;

/* Bounded append: snprintf returns the length it WOULD have written, so
 * advancing a cursor by its return value can walk past the buffer and make
 * "cap - used" underflow to a huge size_t. This keeps the cursor honest and
 * reports the overflow instead. */
static int buf_add(char *buf, size_t cap, size_t *used, const char *fmt, ...)
{
    va_list ap;
    int r;

    if (!buf || !used || *used >= cap) return -1;
    va_start(ap, fmt);
    r = vsnprintf(buf + *used, cap - *used, fmt, ap);
    va_end(ap);
    if (r < 0) return -1;
    if ((size_t)r >= cap - *used) { *used = cap; return -1; }
    *used += (size_t)r;
    return 0;
}

/* Textual rename so several extracted blocks can share one translation unit
 * without their generated struct/function names colliding. */
static int replace_all(char *buf, size_t sz, const char *from, const char *to)
{
    static char tmp[16384];
    size_t fl = strlen(from), tl = strlen(to), i = 0, o = 0;

    if (fl == 0) return -1;
    while (buf[i] && o + 1 < sizeof tmp) {
        if (!strncmp(buf + i, from, fl)) {
            if (o + tl + 1 >= sizeof tmp) return -1;
            memcpy(tmp + o, to, tl);
            o += tl;
            i += fl;
        } else {
            tmp[o++] = buf[i++];
        }
    }
    tmp[o] = '\0';
    if (o + 1 > sz) return -1;
    memcpy(buf, tmp, o + 1);
    return 0;
}

#define CHECK(cond, name) do { \
    if (cond) { printf("PASS %s\n", name); } \
    else { printf("FAIL %s\n", name); fails++; } \
} while (0)

static const char *SUM =
    "function sum(n){ var s=0; for(var i=1;i<=n;i++){ s+=i; } return s; }";

static const char *ARR =
    "function sumarr(n,a){ var s=0; for(var i=0;i<n;i++){ s+=a[i]; } return s; }";

static const char *AFF =
    "function f(n){ var s=0; for(var i=1;i<=n;i++){ s=s*31+i; } return s; }";

static const char *AFF2 =
    "function f(n){ var s=3; for(var i=5;i<=n;i++){ s=s*7+i; } return s; }";

static const char *AFF3 =
    "function f(n){ var s=1; for(var i=0;i<n;i++){ s=s*31+i; } return s; }";

static const char *MOD =
    "function g(n){ var s=0; for(var i=1;i<=n;i++){ s=(s*31+i)%1000003; } return s; }";

int main(void)
{
    char err[256];
    char out[8192];
    int ids[64];
    int rc;

    err[0] = '\0';

    rc = mj_scan_blocks(SUM, ids, 64, err, sizeof err);
    CHECK(rc == 2, "scan sum = entry + 1 loop");
    CHECK(ids[0] == 0 && ids[1] == 1, "scan ids are 0,1");

    rc = mj_scan_blocks(
        "function f(a){ for(var i=0;i<a;i++){ while(i>0){ i--; } } }",
        ids, 64, err, sizeof err);
    CHECK(rc == 3, "scan nested for/while = entry + 2 loops");

    rc = mj_scan_blocks(
        "function g(){ var s=\"for(\"; // while\n while(s){ s=\"\"; } }",
        ids, 64, err, sizeof err);
    CHECK(rc == 2, "strings and comments do not add blocks");

    err[0] = '\0';
    rc = mj_extract_slice(SUM, 1, out, sizeof out, err, sizeof err);
    CHECK(rc == MJ_OK, "extract block 1 ok");
    CHECK(strstr(out, "struct mj_st_1") != NULL, "emit state struct");
    CHECK(strstr(out, "long long mj_b1(struct mj_st_1 *restrict st)") != NULL,
          "emit ABI function");
    CHECK(strstr(out, "for") != NULL, "emit loop text verbatim");
    CHECK(strstr(out, "long long i;") != NULL, "field i");
    CHECK(strstr(out, "long long n;") != NULL, "field n");
    CHECK(strstr(out, "long long s;") != NULL, "field s");

    /* compile + run the emitted slice with st.n = 1000; expect st.s == 500500 */
    if (rc == MJ_OK) {
        const char *cc = "gcc";
#ifdef MJ_CC
        cc = MJ_CC;
#endif

#if !defined(_WIN32)
        char cmd[512];
#endif
        FILE *f = fopen("bin/slice_gen.c", "wb");
        int wrote = 0;
        if (f) {
            fprintf(f, "%s", out);
            fprintf(f,
                "int main(void){ struct mj_st_1 st = {0}; st.n = 1000;"
                " mj_b1(&st); return st.s == 500500 ? 0 : 1; }\n");
            fclose(f);
            wrote = 1;
        }
        CHECK(wrote, "write generated slice");
        if (wrote) {
            int sys;
#if defined(_WIN32)
            {
                const char *argv[] = { cc, "-O2", "-o", "bin/slice_gen.exe",
                                       "bin/slice_gen.c", NULL };
                sys = run_tool(cc, argv);
            }
#else
            snprintf(cmd, sizeof cmd,
                     "%s -O2 -o bin/slice_gen.exe bin/slice_gen.c", cc);
            sys = system(cmd);
#endif
            CHECK(sys == 0, "compile generated slice");
            if (sys == 0) {
                sys = system(MJ_RUN_GEN("slice_gen"));
                CHECK(sys == 0, "run generated slice: st.s == 500500");
            }
        }
    } else {
        printf("FAIL compile generated slice (extract failed)\n");
        fails++;
    }

    /* array field: read-only subscript becomes a pointer with a null guard */
    err[0] = '\0';
    rc = mj_extract_slice(ARR, 1, out, sizeof out, err, sizeof err);
    CHECK(rc == MJ_OK, "extract array block ok");
    CHECK(strstr(out, "long long *a;") != NULL, "array field is a pointer");
    CHECK(strstr(out, "if (!a) return 0;") != NULL, "null entry guard");
    CHECK(strstr(out, "st->a = a;") != NULL, "pointer written back");
    if (rc == MJ_OK) {
        const char *cc = "gcc";
        int wrote = 0;
        FILE *f;
#ifdef MJ_CC
        cc = MJ_CC;
#endif
        f = fopen("bin/arr_gen.c", "wb");
        if (f) {
            fprintf(f, "%s", out);
            fprintf(f,
                "int main(void){ long long buf[1000]; struct mj_st_1 st = {0};"
                " int i; for (i = 0; i < 1000; i++) buf[i] = i + 1;"
                " st.a = (long long *)buf; st.n = 1000;"
                " mj_b1(&st); return st.s == 500500 ? 0 : 1; }\n");
            fclose(f);
            wrote = 1;
        }
        CHECK(wrote, "write generated array slice");
        if (wrote) {
            int sys;
#if defined(_WIN32)
            const char *argv[] = { cc, "-O2", "-o", "bin/arr_gen.exe",
                                   "bin/arr_gen.c", NULL };
            sys = run_tool(cc, argv);
#else
            char cmd[512];
            snprintf(cmd, sizeof cmd,
                     "%s -O2 -o bin/arr_gen.exe bin/arr_gen.c", cc);
            sys = system(cmd);
#endif
            CHECK(sys == 0, "compile generated array slice");
            if (sys == 0) {
                sys = system(MJ_RUN_GEN("arr_gen"));
                CHECK(sys == 0,
                      "run generated array slice: sum 1..1000 == 500500");
            }
        }
    } else {
        printf("FAIL array slice (extract failed)\n");
        fails++;
    }

    /* affine peephole: unroll + reassociate, numerically identical */
    err[0] = '\0';
    rc = mj_extract_slice(AFF, 1, out, sizeof out, err, sizeof err);
    CHECK(rc == MJ_OK, "extract affine block ok");
    CHECK(strstr(out, "mjt_s") != NULL, "affine loop is reassociated");
    CHECK(strstr(out, "852891037441ULL") != NULL, "affine K^8 constant");
    if (rc == MJ_OK) {
        const char *cc = "gcc";
        int wrote = 0;
        FILE *f;
#ifdef MJ_CC
        cc = MJ_CC;
#endif
        f = fopen("bin/aff_gen.c", "wb");
        if (f) {
            fprintf(f, "%s", out);
            fprintf(f,
                "int main(void){ long long ns[7] = {0,1,7,8,9,1000,12345};"
                " int t; for (t = 0; t < 7; t++) {"
                " struct mj_st_1 st = {0}; unsigned long long ref = 0, i;"
                " st.n = ns[t]; mj_b1(&st);"
                " for (i = 1; i <= (unsigned long long)ns[t]; i++)"
                " ref = ref * 31 + i;"
                " if ((unsigned long long)st.s != ref || st.i != ns[t] + 1)"
                " return 1; }"
                " return 0; }\n");
            fclose(f);
            wrote = 1;
        }
        CHECK(wrote, "write generated affine slice");
        if (wrote) {
            int sys;
#if defined(_WIN32)
            const char *argv[] = { cc, "-O2", "-o", "bin/aff_gen.exe",
                                   "bin/aff_gen.c", NULL };
            sys = run_tool(cc, argv);
#else
            char cmd[512];
            snprintf(cmd, sizeof cmd,
                     "%s -O2 -o bin/aff_gen.exe bin/aff_gen.c", cc);
            sys = system(cmd);
#endif
            CHECK(sys == 0, "compile generated affine slice");
            if (sys == 0) {
                sys = system(MJ_RUN_GEN("aff_gen"));
                CHECK(sys == 0,
                      "run generated affine slice: matches reference loop");
            }
        }
    } else {
        printf("FAIL affine slice (extract failed)\n");
        fails++;
    }
    /* Non-default start and multiplier: the emitted block must honour the
     * literal start value and K, not the canned 1/31 of the first case. */
    err[0] = '\0';
    rc = mj_extract_slice(AFF2, 1, out, sizeof out, err, sizeof err);
    CHECK(rc == MJ_OK && strstr(out, "mjt_s") != NULL,
          "affine with start 5 / K 7 is reassociated");
    CHECK(strstr(out, "5764801ULL") != NULL, "K^8 constant follows K = 7");
    if (rc == MJ_OK) {
        const char *cc = "gcc";
        int wrote = 0;
        FILE *f;
#ifdef MJ_CC
        cc = MJ_CC;
#endif
        f = fopen("bin/aff2_gen.c", "wb");
        if (f) {
            fprintf(f, "%s", out);
            fprintf(f,
                "int main(void){ long long ns[6] = {0,1,4,5,12,999};"
                " int t; for (t = 0; t < 6; t++) {"
                " struct mj_st_1 st = {0}; unsigned long long ref = 3, i;"
                " st.n = ns[t]; st.s = 3; mj_b1(&st);"
                " for (i = 5; i <= (unsigned long long)ns[t]; i++)"
                " ref = ref * 7 + i;"
                " if ((unsigned long long)st.s != ref) return 1; }"
                " return 0; }\n");
            fclose(f);
            wrote = 1;
        }
        CHECK(wrote, "write generated affine start-5 slice");
        if (wrote) {
            int sys;
#if defined(_WIN32)
            const char *argv[] = { cc, "-O2", "-o", "bin/aff2_gen.exe",
                                   "bin/aff2_gen.c", NULL };
            sys = run_tool(cc, argv);
#else
            char cmd[512];
            snprintf(cmd, sizeof cmd,
                     "%s -O2 -o bin/aff2_gen.exe bin/aff2_gen.c", cc);
            sys = system(cmd);
#endif
            CHECK(sys == 0, "compile generated affine start-5 slice");
            if (sys == 0) {
                sys = system(MJ_RUN_GEN("aff2_gen"));
                CHECK(sys == 0,
                      "start-5 block matches reference loop (n < start too)");
            }
        }
    } else {
        printf("FAIL affine start-5 slice (extract failed)\n");
        fails++;
    }

    /* Exclusive bound: `for (i = 0; i < n; i++)` must not run one extra
     * iteration, including at n == 0 and n == 1 where the unrolled group
     * never fires and only the tail loop runs. */
    err[0] = '\0';
    rc = mj_extract_slice(AFF3, 1, out, sizeof out, err, sizeof err);
    CHECK(rc == MJ_OK && strstr(out, "mjt_s") != NULL,
          "affine exclusive bound is reassociated");
    CHECK(strstr(out, "mjt_i + 8 <= mjt_n") != NULL,
          "exclusive bound groups 8 full iterations");
    if (rc == MJ_OK) {
        const char *cc = "gcc";
        int wrote = 0;
        FILE *f;
#ifdef MJ_CC
        cc = MJ_CC;
#endif
        f = fopen("bin/aff3_gen.c", "wb");
        if (f) {
            fprintf(f, "%s", out);
            fprintf(f,
                "int main(void){ long long ns[8] = {0,1,2,7,8,9,15,100000};"
                " int t; for (t = 0; t < 8; t++) {"
                " struct mj_st_1 st = {0}; unsigned long long ref = 1, i;"
                " st.n = ns[t]; st.s = 1; mj_b1(&st);"
                " for (i = 0; i < (unsigned long long)ns[t]; i++)"
                " ref = ref * 31 + i;"
                " if ((unsigned long long)st.s != ref || st.i != ns[t])"
                " return 1; }"
                " return 0; }\n");
            fclose(f);
            wrote = 1;
        }
        CHECK(wrote, "write generated exclusive-bound slice");
        if (wrote) {
            int sys;
#if defined(_WIN32)
            const char *argv[] = { cc, "-O2", "-o", "bin/aff3_gen.exe",
                                   "bin/aff3_gen.c", NULL };
            sys = run_tool(cc, argv);
#else
            char cmd[512];
            snprintf(cmd, sizeof cmd,
                     "%s -O2 -o bin/aff3_gen.exe bin/aff3_gen.c", cc);
            sys = system(cmd);
#endif
            CHECK(sys == 0, "compile generated exclusive-bound slice");
            if (sys == 0) {
                sys = system(MJ_RUN_GEN("aff3_gen"));
                CHECK(sys == 0,
                      "exclusive-bound block matches reference (n = 0,1,8,1e5)");
            }
        }
    } else {
        printf("FAIL affine exclusive-bound slice (extract failed)\n");
        fails++;
    }

    err[0] = '\0';
    rc = mj_extract_slice(MOD, 1, out, sizeof out, err, sizeof err);
    CHECK(rc == MJ_OK && strstr(out, "mjt_s") == NULL,
          "non-affine loop keeps verbatim body");

    err[0] = '\0';
    rc = mj_extract_slice(SUM, 99, out, sizeof out, err, sizeof err);
    CHECK(rc == MJ_UNSUPPORTED, "block 99 is MJ_UNSUPPORTED");
    CHECK(err[0] != '\0', "unsupported fills err");

    /* Differential fuzz over the closed-form constants. Each case is its own
     * extracted block, renamed, and all of them share one translation unit so
     * the check is one compile instead of twelve. Ka/Kb/K8 are derived
     * analytically in mj_emit_affine, so a single wrong offset would show up
     * as a value mismatch here rather than in a hand-picked case. */
    {
        static const struct { unsigned long long start, k; int strict; } FUZZ[] = {
            {0, 2, 1}, {1, 2, 0}, {0, 3, 1}, {5, 7, 0},
            {2, 9, 1}, {7, 11, 0}, {0, 1, 1}, {3, 31, 0},
            {13, 5, 1}, {1, 1000003ULL, 0}, {0, 97, 1}, {4, 65521, 0}
        };
        const int NF = (int)(sizeof FUZZ / sizeof FUZZ[0]);
        char big[65536];
        size_t bp = 0;
        int built = 1, cases = 0;

        if (buf_add(big, sizeof big, &bp, "static int fails;\n") < 0) built = 0;
        for (int t = 0; t < NF && built; t++) {
            char src[512], one[8192];
            snprintf(src, sizeof src,
                     "function f(n){ var s=11; for(var i=%llu;i%s n;i++)"
                     "{ s=s*%llu+i; } return s; }",
                     FUZZ[t].start, FUZZ[t].strict ? "<" : "<=", FUZZ[t].k);
            err[0] = '\0';
            rc = mj_extract_slice(src, 1, one, sizeof one, err, sizeof err);
            if (rc != MJ_OK || !strstr(one, "mjt_s")) { built = 0; break; }
            {   /* suffix, not replace: main below refers to mj_st_1_<t> and
                 * mj_b1_<t>, so the base names must survive the rename */
                char st_tag[32], fn_tag[32];
                snprintf(st_tag, sizeof st_tag, "mj_st_1_%d", t);
                snprintf(fn_tag, sizeof fn_tag, "mj_b1_%d", t);
                if (replace_all(one, sizeof one, "mj_st_1", st_tag) < 0)
                    { built = 0; break; }
                if (replace_all(one, sizeof one, "mj_b1", fn_tag) < 0)
                    { built = 0; break; }
            }
            if (buf_add(big, sizeof big, &bp, "%s", one) < 0) { built = 0; break; }
            cases++;
        }

        CHECK(built && cases == NF, "fuzz: all 12 affine shapes extract");

        if (built && cases == NF) {
            int gen_ok =
                buf_add(big, sizeof big, &bp,
                    "int main(void){ int t, bad = 0; long long ns[13] ="
                    "{0,1,2,3,4,5,7,8,9,15,16,999,100000};\n") == 0;
            for (int t = 0; t < NF && gen_ok; t++) {
                gen_ok = buf_add(big, sizeof big, &bp,
                    "  for (t = 0; t < 13; t++) {"
                    " struct mj_st_1_%d st = {0}; unsigned long long ref = 11, u;"
                    " st.n = ns[t]; st.s = 11; mj_b1_%d(&st);"
                    " for (u = %llu; u %s (unsigned long long)ns[t]; u++)"
                    " ref = ref * %llu + u;"
                    " if ((unsigned long long)st.s != ref) bad++; }\n",
                    t, t, FUZZ[t].start, FUZZ[t].strict ? "<" : "<=", FUZZ[t].k) == 0;
            }
            gen_ok = gen_ok &&
                buf_add(big, sizeof big, &bp, "  return bad ? 1 : 0; }\n") == 0;
            CHECK(gen_ok, "fuzz unit assembly fits the buffer");
            if (!gen_ok) built = 0;

            {
                const char *cc = "gcc";
                int wrote = 0;
                FILE *f;
#ifdef MJ_CC
                cc = MJ_CC;
#endif
                f = fopen("bin/aff_fuzz.c", "wb");
                if (f) { fprintf(f, "%s", big); fclose(f); wrote = 1; }
                CHECK(wrote, "write generated affine fuzz unit");
                if (wrote) {
                    int sys;
#if defined(_WIN32)
                    const char *argv[] = { cc, "-O2", "-o", "bin/aff_fuzz.exe",
                                           "bin/aff_fuzz.c", NULL };
                    sys = run_tool(cc, argv);
#else
                    char cmd[512];
                    snprintf(cmd, sizeof cmd,
                             "%s -O2 -o bin/aff_fuzz.exe bin/aff_fuzz.c", cc);
                    sys = system(cmd);
#endif
                    CHECK(sys == 0, "compile affine fuzz unit");
                    if (sys == 0) {
                        sys = system(MJ_RUN_GEN("aff_fuzz"));
                        CHECK(sys == 0,
                              "fuzz: 12 shapes x 13 bounds match reference");
                    }
                }
            }
        }
    }

    if (fails) {
        printf("%d SLICE TEST(S) FAILED\n", fails);
        return 1;
    }
    printf("ALL SLICE TESTS PASSED\n");
    return 0;
}
