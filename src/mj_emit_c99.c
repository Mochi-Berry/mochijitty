/*
 * mj_emit_c99.c - C99 block emitter: source -> .c -> DLL/SO -> entry.
 *
 * The tag names the payload (content hash computed by the caller), so the
 * cache is just <cache_dir>/<tag>.c and <cache_dir>/<tag>.dll: reuse the dll
 * when it is at least as new as the .c file, compile otherwise.
 */
#include "mj_platform.h"
#include "mj_emit.h"
#include "mochijitty.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>


/* platform split, implemented in mj_load.c */
void *mj_load_library(const char *path);
void *mj_load_symbol(void *lib, const char *name);
void  mj_load_error(char *err, size_t errsz);
void  mj_keep(void *entry, void *lib);
int   mj_path_join(char *out, size_t out_sz, const char *dir, const char *name);
int   mj_spawn_capture(char *const argv[], const char *logpath);
const char *mj_cc_default(void);

static const char mj_prelude[] =
    "#if defined(_WIN32)\n"
    "#define MJ_EXPORT __declspec(dllexport)\n"
    "#else\n"
    "#define MJ_EXPORT __attribute__((visibility(\"default\")))\n"
    "#endif\n"
    /* Portable C99 hot-path hints for emitted slices: restrict is C99,
     * branch hints degrade to identity without GCC/Clang. No native asm. */
    "#if defined(__GNUC__) || defined(__clang__)\n"
    "#define MJ_LIKELY(x) __builtin_expect(!!(x),1)\n"
    "#define MJ_UNLIKELY(x) __builtin_expect(!!(x),0)\n"
    "#else\n"
    "#define MJ_LIKELY(x) (x)\n"
    "#define MJ_UNLIKELY(x) (x)\n"
    "#endif\n";

static long long mj_mtime(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return (long long)st.st_mtime;
}

/* Write only when the content differs, so a cache hit keeps the .c mtime. */
static int mj_write_if_changed(const char *path, const char *data, size_t len)
{
    FILE *f = fopen(path, "rb");

    if (f) {
        int same = 0;
        long sz;
        fseek(f, 0, SEEK_END);
        sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz >= 0 && (unsigned long)sz == (unsigned long)len) {
            char *buf = (char *)malloc(len ? len : 1);
            same = buf && fread(buf, 1, len, f) == len &&
                   memcmp(buf, data, len) == 0;
            free(buf);
        }
        fclose(f);
        if (same) return 0;
    }
    f = fopen(path, "wb");
    if (!f) return -1;
    if (fwrite(data, 1, len, f) != len) { fclose(f); return -1; }
    return fclose(f) == 0 ? 0 : -1;
}

static int mj_run_cc(const char *cpath, const char *dllpath,
                     const char *logpath, const MjEmitPolicy *pol,
                     char *err, size_t errsz)
{
    /* clang on Windows defaults to the MSVC target: -fPIC is rejected and
     * linking needs a toolchain. Ask for the mingw target instead; gcc keeps
     * the plain -fPIC path. */
    char *argv[24];
    const char *cc = mj_cc_default();
    const char *base = strrchr(cc, '/');
    const char *bs = strrchr(cc, '\\');
    int is_clang = strstr(cc, "clang") != NULL;
    int is_mcc;
    int n = 0;
    int i;

    if (bs && (!base || bs > base)) base = bs;
    base = base ? base + 1 : cc;
    is_mcc = (strncmp(base, "mcc", 3) == 0);
    if (is_mcc) {
        /* mochicc's mcc driver: fast single-shot native backend (TCC core).
         * It compiles a slice in ~100-150 ms instead of gcc's ~400-650 ms,
         * which is the cold-start budget for the external tiers. Its flags
         * are its own (-target/-ofmt/-O), not gcc's -shared/-fPIC. */
        argv[n++] = (char *)cc;
#if defined(_WIN32)
        argv[n++] = "-target"; argv[n++] = "x86_64-windows";
        argv[n++] = "-ofmt"; argv[n++] = "dll";
#elif defined(__APPLE__)
#  if defined(__aarch64__)
        argv[n++] = "-target"; argv[n++] = "aarch64-apple-darwin";
#  else
        argv[n++] = "-target"; argv[n++] = "x86_64-apple-darwin";
#  endif
        argv[n++] = "-ofmt"; argv[n++] = "dylib";
#elif defined(__aarch64__)
        argv[n++] = "-target"; argv[n++] = "aarch64-linux";
        argv[n++] = "-ofmt"; argv[n++] = "so";
#else
        argv[n++] = "-target"; argv[n++] = "x86_64-linux";
        argv[n++] = "-ofmt"; argv[n++] = "so";
#endif
        argv[n++] = "-O2";
        argv[n++] = "-o";
        argv[n++] = (char *)dllpath;
        argv[n++] = (char *)cpath;
        argv[n] = NULL;
    } else {
    argv[n++] = (char *)cc;
    argv[n++] = (char *)(pol && pol->opt ? pol->opt : "-O3");
    for (i = 0; pol && i < pol->n_extra && i < 5; i++) {
        const char *fl = pol->extra[i];
        /* ISA flags are x86-only and need runtime CPU support: passing
         * -mavx2 on Apple Silicon/BSD-arm is a compile error, and on an
         * x86 host without AVX2 it is an illegal instruction in the
         * emitted slice. Drop it in both cases; the vectorizer flags
         * that remain are arch-neutral. */
        if (strcmp(fl, "-mavx2") == 0 &&
            !(mj_host_cpu_flags() & 1))
            continue;
        argv[n++] = (char *)fl;
    }
    if (pol && pol->opt && strcmp(pol->opt, "-O3") == 0)
        argv[n++] = "-fno-math-errno"; /* slices: no errno contract */
#if defined(_WIN32)
    if (is_clang) argv[n++] = "--target=x86_64-w64-windows-gnu";
#else
    (void)is_clang;
#endif
    argv[n++] = "-shared";
#if defined(_WIN32)
    if (!is_clang) argv[n++] = "-fPIC";
#else
    (void)is_clang;
    argv[n++] = "-fPIC";
#endif
    argv[n++] = "-o";
    argv[n++] = (char *)dllpath;
    argv[n++] = (char *)cpath;
    argv[n] = NULL;
    }

    if (mj_spawn_capture(argv, logpath) == 0) {
        remove(logpath);
        return 0;
    }
    if (err && errsz) {
        FILE *f = fopen(logpath, "rb");
        err[0] = 0;
        if (f) {
            size_t got = fread(err, 1, errsz - 1, f);
            err[got] = 0;
            fclose(f);
        }
        if (!err[0]) snprintf(err, errsz, "C compiler failed");
    }
    remove(logpath);
    return -1;
}

/* ------------------------------------------------------------------ */
/* per-tier compilation policy                                        */
/* ------------------------------------------------------------------ */

/*
 * The tiers are NOT labels: each one maps to a different compiler
 * invocation, and the policy id is mixed into the artifact tag so two tiers
 * can never share a DLL. The mapping follows the tier table in
 * mochijitty.h (values are tier*2):
 *
 *   0    MochiLLI          -O0  no ISA flags      portable baseline (INTERNAL)
 *   2    VectorJet(1)      -O3  -mavx2 -ftree-vectorize            (INTERNAL)
 *   3    LLVM(1.5)         -O3  (LLVM ORC path owns its lowering)   (INTERNAL)
 *   4    VectorJet(2)      -O3  -mavx2 -ftree-vectorize -funroll--slp  (EXTERNAL)
 *   6    VectorJet(3)      -O3  -mavx2 -ftree-vectorize -funroll -slp (EXTERNAL)
 *   8    MochiTurboJ(4)    -O3  -mavx2                              (EXTERNAL)
 *   10   TurboJet(5)       -O3  -mavx2 -funroll-loops               (EXTERNAL)
 *   12   MochiTurboJ-PGO(6)-O3  + -funroll-loops -fpeel-loops -fomit-frame-pointer
 *   14   MochiAuto(7)      -O3  (policy tier: resolved before codegen)
 */
static const MjEmitPolicy mj_pol_mochilli   = { "-O0", { NULL }, 0, "mochilli" };
static const MjEmitPolicy mj_pol_vj1        = { "-O3", { "-mavx2", "-ftree-vectorize" }, 2, "vectorjet1" };
static const MjEmitPolicy mj_pol_llvm1      = { "-O3", { NULL }, 0, "llvm1" };
static const MjEmitPolicy mj_pol_vj2        = { "-O3", { "-mavx2", "-ftree-vectorize", "-funroll-loops",
                                                          "-ftree-slp-vectorize" }, 4, "vectorjet2-vec" };
static const MjEmitPolicy mj_pol_vj3        = { "-O3", { "-mavx2", "-ftree-vectorize", "-funroll-loops",
                                                          "-ftree-slp-vectorize", "-fpeel-loops" }, 5, "vectorjet3" };
static const MjEmitPolicy mj_pol_tj4        = { "-O3", { "-mavx2" }, 1, "mochiturboj4" };
static const MjEmitPolicy mj_pol_tj5        = { "-O3", { "-mavx2", "-funroll-loops" }, 2, "turbojet5" };
static const MjEmitPolicy mj_pol_mtj_pgo    = { "-O3", { "-mavx2", "-funroll-loops", "-fpeel-loops",
                                                          "-fomit-frame-pointer" }, 4, "mochiturboj-pgo" };
static const MjEmitPolicy mj_pol_auto       = { "-O3", { "-mavx2" }, 1, "mochiauto" };
static const MjEmitPolicy mj_pol_default    = { "-O3", { "-mavx2" }, 1, "default" };

const MjEmitPolicy *mj_emit_policy_for_tier(int tier)
{
    switch (tier) {
    case MJ_TIER_MOCHILLI:     return &mj_pol_mochilli;
    case MJ_TIER_VECTORJET1:   return &mj_pol_vj1;
    case MJ_TIER_MOCHILLVM:    return &mj_pol_llvm1;
    case MJ_TIER_VECTORJET2:   return &mj_pol_vj2;
    case MJ_TIER_VECTORJET3:   return &mj_pol_vj3;
    case MJ_TIER_TURBOJET4:    return &mj_pol_tj4;
    case MJ_TIER_TURBOJET5:    return &mj_pol_tj5;
    case MJ_TIER_MOCHITURBOJ_PGO: return &mj_pol_mtj_pgo;
    case MJ_TIER_AUTO:         return &mj_pol_auto;
    default:                   return &mj_pol_default;
    }
}

uint64_t mj_emit_policy_tag(const MjEmitPolicy *pol)
{
    const char *n = (pol && pol->name) ? pol->name : "default";
    uint64_t h = 1469598103934665603ULL;      /* FNV-1a 64 */
    const unsigned char *p = (const unsigned char *)n;

    while (*p) { h ^= *p++; h *= 1099511628211ULL; }
    return h;
}

int mj_emit_dll_ex(const char *c_source, const char *entry_symbol,
                   const char *cache_dir, const char *tag,
                   const MjEmitPolicy *pol,
                   void **entry_out, char *dll_path, size_t dll_path_sz,
                   char *err, size_t errsz);

int mj_emit_dll(const char *c_source, const char *entry_symbol,
                const char *cache_dir, const char *tag,
                void **entry_out, char *dll_path, size_t dll_path_sz,
                char *err, size_t errsz)
{
    return mj_emit_dll_ex(c_source, entry_symbol, cache_dir, tag,
                          &mj_pol_default, entry_out, dll_path, dll_path_sz,
                          err, errsz);
}

int mj_emit_dll_ex(const char *c_source, const char *entry_symbol,
                   const char *cache_dir, const char *tag,
                   const MjEmitPolicy *pol,
                   void **entry_out, char *dll_path, size_t dll_path_sz,
                   char *err, size_t errsz)
{
    char cpath[1024], dllpath[1024], logpath[1024], stem[512];
    char *src;
    size_t pre = sizeof mj_prelude - 1, slen, total;
    void *lib, *sym;
    long long cm, dm;
    int n;

    if (err && errsz) err[0] = 0;
    if (!c_source || !entry_symbol || !cache_dir || !tag || !entry_out ||
        !dll_path || dll_path_sz == 0) {
        if (err && errsz) snprintf(err, errsz, "mj_emit_dll: bad argument");
        return MJ_ERR;
    }
    if (mj_mkdir_p(cache_dir) != 0) {
        if (err && errsz)
            snprintf(err, errsz, "cannot create \"%s\"", cache_dir);
        return MJ_ERR;
    }
    n = snprintf(stem, sizeof stem, "%s.c", tag);
    if (n < 0 || (size_t)n >= sizeof stem ||
        mj_path_join(cpath, sizeof cpath, cache_dir, stem) != 0) {
        if (err && errsz) snprintf(err, errsz, "cache path too long");
        return MJ_ERR;
    }
    n = snprintf(stem, sizeof stem, "%s%s", tag, MJ_SHLIB_EXT);
    if (n < 0 || (size_t)n >= sizeof stem ||
        mj_path_join(dllpath, sizeof dllpath, cache_dir, stem) != 0) {
        if (err && errsz) snprintf(err, errsz, "cache path too long");
        return MJ_ERR;
    }
    n = snprintf(stem, sizeof stem, "%s.log", tag);
    if (n < 0 || (size_t)n >= sizeof stem ||
        mj_path_join(logpath, sizeof logpath, cache_dir, stem) != 0) {
        if (err && errsz) snprintf(err, errsz, "cache path too long");
        return MJ_ERR;
    }
    if (strlen(dllpath) >= dll_path_sz) {
        if (err && errsz) snprintf(err, errsz, "dll_path buffer too small");
        return MJ_ERR;
    }

    slen = strlen(c_source);
    total = pre + slen;
    src = (char *)malloc(total + 1);
    if (!src) {
        if (err && errsz) snprintf(err, errsz, "out of memory");
        return MJ_ERR;
    }
    memcpy(src, mj_prelude, pre);
    memcpy(src + pre, c_source, slen + 1);
    if (mj_write_if_changed(cpath, src, total) != 0) {
        free(src);
        if (err && errsz) snprintf(err, errsz, "cannot write \"%s\"", cpath);
        return MJ_ERR;
    }
    free(src);

    cm = mj_mtime(cpath);
    dm = mj_mtime(dllpath);
    if (!(cm >= 0 && dm >= 0 && dm >= cm)) {
        if (mj_run_cc(cpath, dllpath, logpath, pol, err, errsz) != 0)
            return MJ_ERR;
    }

    lib = mj_load_library(dllpath);
    if (!lib) {
        mj_load_error(err, errsz);
        return MJ_ERR;
    }
    sym = mj_load_symbol(lib, entry_symbol);
    if (!sym) {
        char msg[256];
        mj_load_error(msg, sizeof msg);
        if (err && errsz)
            snprintf(err, errsz, "symbol \"%s\": %s", entry_symbol, msg);
        mj_unload(lib);
        return MJ_ERR;
    }
    mj_keep(sym, lib);
    *entry_out = sym;
    memcpy(dll_path, dllpath, strlen(dllpath) + 1);
    return MJ_OK;
}

int mj_host_arch(void)
{
#if defined(__x86_64__) || defined(_M_X64)
    return 1;               /* x86_64 */
#else
    return 0;
#endif
}

int mj_host_cpu_flags(void)
{
    int flags = 0;
#if (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__)
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx2")) flags |= 1;   /* bit0: AVX2 */
#endif
    return flags;
}
