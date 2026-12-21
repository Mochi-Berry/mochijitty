/*
 * gen_bench.c - emit a benchmark harness from the REAL slice emitter.
 *
 * The "plain" function is the source loop copied verbatim (that is exactly
 * what the emitter emits when the peephole does not match - proven by the
 * "non-affine loop keeps verbatim body" test). The "aff" function is the
 * literal mj_extract_slice output. Both land in one TU so a single compiler
 * and a single set of flags produce both, and the harness self-checks that
 * the two agree before timing.
 */
#include "mochijitty.h"
#include "mj_slice.h"

#include <stdio.h>
#include <string.h>

static const char *SRC =
    "function f(n){ var s=11; for(var i=0;i<=n;i++){ s=s*31+i; } return s; }";

int main(int argc, char **argv)
{
    char out[8192], err[256] = {0};
    const char *path = (argc > 1) ? argv[1] : "bin/gen_bench_out.c";
    int rc;
    FILE *f;

    rc = mj_extract_slice(SRC, 1, out, sizeof out, err, sizeof err);
    if (rc != MJ_OK) {
        fprintf(stderr, "extract failed: %s\n", err);
        return 1;
    }
    if (!strstr(out, "mjt_s")) {
        fprintf(stderr, "emitter did not reassociate - refusing to benchmark\n");
        return 1;
    }

    f = fopen(path, "wb");
    if (!f) { perror(path); return 1; }

    fprintf(f, "#include <stdio.h>\n#include <time.h>\n");
    fprintf(f, "#if defined(_WIN32)\n#  include <windows.h>\n"
               "static double now_ms(void){static LARGE_INTEGER f;LARGE_INTEGER t;"
               "if(!f.QuadPart)QueryPerformanceFrequency(&f);"
               "QueryPerformanceCounter(&t);"
               "return (double)t.QuadPart*1e3/(double)f.QuadPart;}\n"
               "#else\n"
               "static double now_ms(void){struct timespec t;"
               "clock_gettime(CLOCK_MONOTONIC,&t);"
               "return t.tv_sec*1e3+t.tv_nsec/1e6;}\n#endif\n");

    /* emitted block, renamed so the verbatim baseline can coexist */
    fprintf(f, "%s\n", out);

    /* verbatim baseline: original JS loop, same struct */
    fprintf(f,
        "long long plain(struct mj_st_1 *st){\n"
        "  long long i = st->i, n = st->n, s = st->s;\n"
        "  for (i = 0; i <= n; i++) { s = s * 31 + i; }\n"
        "  st->i = i; st->n = n; st->s = s;\n"
        "  return s;\n}\n");

    fprintf(f,
        "int main(void){\n"
        "  const long long N = 1000000; int t; long long ref = 11, u;\n"
        "  for (u = 0; u <= N; u++) ref = ref * 31 + u;\n"
        "  double bp = 1e9, ba = 1e9; long long rp = 0, ra = 0;\n"
        "  for (t = 0; t < 7; t++) {\n"
        "    struct mj_st_1 a = {0}; a.n = N; a.s = 11;\n"
        "    double t0 = now_ms(); rp = plain(&a); double t1 = now_ms();\n"
        "    if (t1 - t0 < bp) bp = t1 - t0;\n"
        "    struct mj_st_1 b = {0}; b.n = N; b.s = 11;\n"
        "    t0 = now_ms(); ra = mj_b1(&b); t1 = now_ms();\n"
        "    if (t1 - t0 < ba) ba = t1 - t0;\n"
        "  }\n"
        "  printf(\"correct=%%d plain=%%.3fms aff=%%.3fms speedup=%%.2fx\\n\",\n"
        "         (rp == ref && ra == ref), bp, ba, bp / ba);\n"
        "  return (rp == ref && ra == ref) ? 0 : 1;\n}\n");
    fclose(f);
    printf("wrote %s\n", path);
    return 0;
}
