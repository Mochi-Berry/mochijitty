/*
 * mj_cache.c - engine lifecycle and the .mbcd dictionary.
 *
 * Owns: MjEngine creation, arch resolution, dictionary load/export and the
 * in-memory block table shared with mj_engine.c. Slicing is delegated to
 * mbcd.c: loading a dictionary never compiles anything, and looking up one
 * block never touches another block's payload.
 *
 * v0 loads/stores shared-library payloads (DLL/SO/DYLIB). RAW payloads with
 * relocations are recognised by the format but not loaded yet (mj_engine.c
 * owns that step in phase 2 - see docs/DESIGN.md section 9).
 */
#include "mj_platform.h"
#include "mj_internal.h"
#include "mj_emit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  include <direct.h>
#  include <windows.h>
#  define MJ_MKDIR(p) _mkdir(p)
#else
#  include <dlfcn.h>
#  include <sys/stat.h>
#  include <sys/types.h>
#  define MJ_MKDIR(p) mkdir(p, 0755)
#endif

static int mj_mkdir_p_impl(const char *path)
{
    char tmp[MJ_PATH_MAX];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof tmp) return -1;
    memcpy(tmp, path, n + 1);
    for (size_t i = 1; i < n; i++) {
        if (tmp[i] == '/' || tmp[i] == '\\') {
            char c = tmp[i];
            tmp[i] = 0;
            (void)MJ_MKDIR(tmp);
            tmp[i] = c;
        }
    }
    (void)MJ_MKDIR(tmp);
    return 0;
}

const char *mj_arch_name(int arch)
{
    switch (arch) {
    case MBCD_ARCH_X86_64:  return "x86_64";
    case MBCD_ARCH_AARCH64: return "aarch64";
    case MBCD_ARCH_RISCV64: return "riscv64";
    case MBCD_ARCH_ARM:     return "arm";
    default:                return "unknown";
    }
}

static int mj_cache_host_arch(void)
{
#if defined(__aarch64__) || defined(_M_ARM64)
    return MBCD_ARCH_AARCH64;
#elif defined(__riscv) && (__riscv_xlen == 64)
    return MBCD_ARCH_RISCV64;
#elif defined(__arm__) || defined(_M_ARM)
    return MBCD_ARCH_ARM;
#else
    return MBCD_ARCH_X86_64;
#endif
}

int mj_engine_arch(MjEngine *e)
{
    return e->arch ? e->arch : mj_cache_host_arch();
}

MjEngine *mj_new(const MjOptions *opts)
{
    MjEngine *e = (MjEngine *)calloc(1, sizeof *e);
    if (!e) return NULL;
    e->memo_idx = -1;
    if (opts) e->opt = *opts;
    if (!e->opt.cc) e->opt.cc = mj_cc_default();
    if (!e->opt.cache_dir) e->opt.cache_dir = mj_default_cache_dir();
    snprintf(e->cache_dir, sizeof e->cache_dir, "%s", e->opt.cache_dir);
    e->arch = e->opt.arch ? e->opt.arch : mj_cache_host_arch();
    {   /* Warm start from MochiJitty-<arch>.mbcd. The pre-rename
         * mochijit-<arch>.mbcd name is read only as a legacy fallback;
         * every new export uses the canonical per-arch name. */
        char path[MJ_PATH_MAX];
        FILE *f;
        if (mj_cache_path(e, e->arch, path, sizeof path) == MJ_OK &&
            (f = fopen(path, "rb")) != NULL) {
            fclose(f);
            mj_cache_load(e, path, NULL, 0);
        } else {
            snprintf(path, sizeof path, "%s/mochijit-%s.mbcd",
                     e->cache_dir, mj_arch_name(e->arch));
            if ((f = fopen(path, "rb")) != NULL) {
                fclose(f);
                mj_cache_load(e, path, NULL, 0);
            }
        }
    }
    return e;
}

void mj_free(MjEngine *e)
{
    if (!e) return;
    for (int i = 0; i < e->nblocks; i++) {
#if defined(_WIN32)
        if (e->blocks[i].handle) FreeLibrary((HMODULE)e->blocks[i].handle);
#else
        if (e->blocks[i].handle) dlclose(e->blocks[i].handle);
#endif
        e->blocks[i].handle = NULL;
    }
    free(e);
}

int mj_cache_path(MjEngine *e, int arch, char *out, size_t out_sz)
{
    if (!e || !out) return MJ_ERR;
    int a = arch ? arch : mj_engine_arch(e);
    int n = snprintf(out, out_sz, "%s/MochiJitty-%s.mbcd", e->cache_dir,
                     mj_arch_name(a));
    return (n > 0 && (size_t)n < out_sz) ? MJ_OK : MJ_ERR;
}

int mj_engine_find(MjEngine *e, uint64_t fn_hash, int block_id, int tier)
{
    int i = e->memo_idx;
    if (i >= 0 && i < e->nblocks && e->memo_hash == fn_hash &&
        e->memo_block == block_id && e->memo_tier == tier)
        return i;
    for (i = e->nblocks - 1; i >= 0; i--) {
        MjLoaded *b = &e->blocks[i];
        if (b->fn_hash == fn_hash && b->block_id == block_id &&
            b->tier == tier) {
            e->memo_idx = i;
            e->memo_hash = fn_hash;
            e->memo_block = block_id;
            e->memo_tier = tier;
            return i;
        }
    }
    return -1;
}

MjBlock *mj_cache_lookup(MjEngine *e, const char *src, int block_id,
                         MjTier tier)
{
    if (!e || !src) return NULL;
    /* The lookup answers "is this block in the persistent dictionary?".
     * Internal tiers (0, 1, 1.5) are in-memory only, so they never hit. */
    if (!mj_tier_external((int)tier)) return NULL;
    uint64_t h = mbcd_hash(src, strlen(src));
    int idx = mj_engine_find(e, h, block_id, (int)tier);
    if (idx < 0) return NULL;
    MjLoaded *b = &e->blocks[idx];
    MjBlock *out = (MjBlock *)calloc(1, sizeof *out);
    if (!out) return NULL;
    out->fn_hash = b->fn_hash;
    out->block_id = b->block_id;
    out->tier = b->tier;
    out->kind = b->kind;
    out->entry = b->entry;
    snprintf(out->symbol, sizeof out->symbol, "%s", b->symbol);
    snprintf(out->meta, sizeof out->meta, "%s", b->meta);
    return out;
}

int mj_block_count(const MjEngine *e)
{
    return e ? e->nblocks : 0;
}

int mj_block_info(const MjEngine *e, int idx, uint64_t *fn_hash,
                  int *block_id, int *tier, int *kind)
{
    if (!e || idx < 0 || idx >= e->nblocks) return MJ_ERR;
    const MjLoaded *b = &e->blocks[idx];
    if (fn_hash) *fn_hash = b->fn_hash;
    if (block_id) *block_id = b->block_id;
    if (tier) *tier = b->tier;
    if (kind) *kind = b->kind;
    return MJ_OK;
}

/* Minimal JSON string field reader for the metadata we write ourselves. */
static int mj_meta_str(const char *json, const char *key, char *out,
                       size_t out_sz)
{
    if (!json || !key || !out || out_sz == 0) return MJ_ERR;
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return MJ_ERR;
    p += strlen(pat);
    while (*p == ' ' || *p == ':' || *p == '\t') p++;
    if (*p != '"') return MJ_ERR;
    p++;
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < out_sz) out[n++] = *p++;
    out[n] = 0;
    return n ? MJ_OK : MJ_ERR;
}

static void *mj_load_artifact(MjLoaded *b)
{
#if defined(_WIN32)
    HMODULE h = LoadLibraryA(b->artifact);
    if (!h) return NULL;
    b->handle = (void *)h;
    return (void *)GetProcAddress(h, b->symbol);
#else
    void *h = dlopen(b->artifact, RTLD_NOW | RTLD_LOCAL);
    if (!h) return NULL;
    b->handle = h;
    return dlsym(h, b->symbol);
#endif
}

typedef struct MjLoadCtx {
    MjEngine *e;
    const Mbcd *m;
    int loaded;
    int present; /* entries already in the engine before this load */
    char err[256];
} MjLoadCtx;

static int mj_extract_payload(const Mbcd *m, const MbcdEntry *ent,
                              const char *dir, MjLoaded *b)
{
    const void *code = NULL;
    size_t code_len = 0;
    const char *meta = NULL;
    if (mbcd_slice(m, ent->fn_hash, ent->block_id, ent->tier, &code,
                   &code_len, &meta) != 0)
        return MJ_ERR;
    if (!code || code_len == 0) return MJ_ERR;
    snprintf(b->meta, sizeof b->meta, "%s", meta ? meta : "{}");
    if (mj_meta_str(b->meta, "entry", b->symbol, sizeof b->symbol) != MJ_OK)
        return MJ_ERR;
    b->fn_hash = ent->fn_hash;
    b->block_id = (int32_t)ent->block_id;
    b->tier = ent->tier;
    b->kind = ent->kind;
    b->flags = ent->flags;
    b->cpu_features = ent->cpu_features;

    char name[128];
    snprintf(name, sizeof name, "%016llx-%u-t%u",
             (unsigned long long)ent->fn_hash, ent->block_id, ent->tier);
    int n = snprintf(b->artifact, sizeof b->artifact, "%s/%s%s", dir, name,
                     MJ_SHLIB_EXT);
    if (n <= 0 || (size_t)n >= sizeof b->artifact) return MJ_ERR;

    /* Windows locks a mapped DLL against writes: when the artifact already
     * exists (this or another engine in the process loaded it), reuse it. The
     * key (fn_hash, block, tier) plus the cc check make that safe. */
    FILE *f = fopen(b->artifact, "rb");
    if (f) { fclose(f); return MJ_OK; }
    f = fopen(b->artifact, "wb");
    if (!f) return MJ_ERR;
    size_t wrote = fwrite(code, 1, code_len, f);
    fclose(f);
    return wrote == code_len ? MJ_OK : MJ_ERR;
}


static const char *mj_host_os(void)
{
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "darwin";
#elif defined(__linux__)
    return "linux";
#else
    return "posix";
#endif
}
static int mj_host_kind(void)
{
#if defined(_WIN32)
    return MBCD_KIND_DLL;
#elif defined(__APPLE__)
    return MBCD_KIND_DYLIB;
#else
    return MBCD_KIND_SO;
#endif
}
/* Compiler identity matters only through the ABI it emitted. cc/gcc/clang
 * (and tcc on POSIX) produce interchangeable ELF/Mach-O payloads; on
 * Windows the mingw family is interchangeable but MSVC is not. */
static const char *mj_cc_abi(const char *cc)
{
    if (!cc || !*cc) return "";
    if (strstr(cc, "cl.exe") || strcmp(cc, "cl") == 0 ||
        strstr(cc, "msvc")) return "msvc";
#if defined(_WIN32)
    return "mingw";
#else
    return "posix-cc";
#endif
}
static int mj_entry_compatible(MjEngine *e, const MbcdEntry *ent,
                               const char *meta, char *why, size_t whysz)
{
    char v[128] = {0};
    if (ent->kind != mj_host_kind()) {
        snprintf(why, whysz, "payload kind %u is not for %s", ent->kind,
                 mj_host_os());
        return 0;
    }
    if ((ent->cpu_features & ~(uint32_t)mj_host_cpu_flags()) != 0) {
        snprintf(why, whysz, "cpu features 0x%x not on this host",
                 ent->cpu_features);
        return 0;
    }
    if (mj_meta_str(meta, "arch", v, sizeof v) == MJ_OK && v[0] &&
        strcmp(v, mj_arch_name(mj_engine_arch(e))) != 0) {
        snprintf(why, whysz, "meta arch %s mismatch", v); return 0;
    }
    if (mj_meta_str(meta, "os", v, sizeof v) == MJ_OK && v[0] &&
        strcmp(v, mj_host_os()) != 0 &&
        !(strcmp(v, "posix") == 0 && strcmp(mj_host_os(), "linux") == 0)) {
        snprintf(why, whysz, "meta os %s mismatch", v); return 0;
    }
    if (mj_meta_str(meta, "abi", v, sizeof v) == MJ_OK && v[0]) {
        const char *want = mj_cc_abi(mj_cc_default());
        if (strcmp(v, want) != 0) {
            snprintf(why, whysz, "compiler abi %s mismatch (want %s)", v, want);
            return 0;
        }
    } else if (mj_meta_str(meta, "cc", v, sizeof v) == MJ_OK && v[0]) {
        if (strcmp(mj_cc_abi(v), mj_cc_abi(mj_cc_default())) != 0) {
            snprintf(why, whysz, "compiler %s abi mismatch", v); return 0;
        }
    }
    return 1;
}

static int mj_cache_load_cb(const MbcdEntry *ent, void *ud)
{
    MjLoadCtx *ctx = (MjLoadCtx *)ud;
    MjEngine *e = ctx->e;
    if (ent->kind != MBCD_KIND_DLL && ent->kind != MBCD_KIND_SO &&
        ent->kind != MBCD_KIND_DYLIB)
        return 0; /* RAW is phase 2 */
    /* Only external tiers belong in the .mbcd dictionary; internal tiers
     * (0 = MochiLLI, 1 = VectorJet 1, 1.5 = LLVM) live in RAM only. */
    if (!mj_tier_external(ent->tier))
        return 0;
    if (mj_engine_find(e, ent->fn_hash, (int)ent->block_id, ent->tier) >= 0)
        return 0; /* already loaded */
    if (e->nblocks >= MJ_MAX_BLOCKS) return 1;
    MjLoaded *b = &e->blocks[e->nblocks];
    memset(b, 0, sizeof *b);
    if (mj_extract_payload(ctx->m, ent, e->cache_dir, b) != MJ_OK) {
        snprintf(ctx->err, sizeof ctx->err, "extract %016llx/%u/t%u failed",
                 (unsigned long long)ent->fn_hash, ent->block_id, ent->tier);
        return 0;
    }
    {
        char why[160] = {0};
        if (!mj_entry_compatible(e, ent, b->meta, why, sizeof why)) {
            snprintf(ctx->err, sizeof ctx->err, "skip %016llx/%u/t%u: %s",
                     (unsigned long long)ent->fn_hash, ent->block_id,
                     ent->tier, why);
            remove(b->artifact);
            return 0;
        }
    }
    void *entry = mj_load_artifact(b);
    if (!entry) {
        snprintf(ctx->err, sizeof ctx->err, "load %s failed", b->artifact);
        return 0;
    }
    b->entry = entry;
    e->nblocks++;
    ctx->loaded++;
    return 0;
}

int mj_cache_load(MjEngine *e, const char *mbcd_path, char *err, size_t errsz)
{
    if (err && errsz) err[0] = 0;
    if (!e || !mbcd_path) return MJ_ERR;
    char e2[256] = {0};
    Mbcd *m = mbcd_open(mbcd_path, e2, sizeof e2);
    if (!m) {
        if (err && errsz) snprintf(err, errsz, "open %s: %s", mbcd_path, e2);
        return MJ_ERR;
    }
    if ((int)mbcd_arch(m) != mj_engine_arch(e)) {
        mbcd_close(m);
        if (err && errsz) snprintf(err, errsz, "arch mismatch in %s", mbcd_path);
        return MJ_ERR;
    }
    if (mbcd_verify(m, e2, sizeof e2) != 0) {
        mbcd_close(m);
        if (err && errsz) snprintf(err, errsz, "verify %s: %s", mbcd_path, e2);
        return MJ_ERR;
    }
    /* Refuse a dictionary written under a different field schema. The tier
     * numbers were renumbered (MochiLLI=0, VectorJet 1..3, MochiLLVM 1.5,
     * TurboJet 4..5); an old file's "tier 3" means VectorJet, while tier 3
     * now means MochiLLVM, so reusing it would run the wrong artifact. */
    if (mbcd_build_id(m) != MJ_DICT_SCHEMA_ID) {
        mbcd_close(m);
        if (err && errsz)
            snprintf(err, errsz,
                     "dictionary schema mismatch in %s (have %llu, want %llu)",
                     mbcd_path, (unsigned long long)mbcd_build_id(m),
                     (unsigned long long)MJ_DICT_SCHEMA_ID);
        return MJ_NO_CACHE;
    }
    mj_mkdir_p_impl(e->cache_dir);
    MjLoadCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.e = e;
    ctx.m = m;
    /* The engine may already hold these blocks (warm start in mj_new, or a
     * prior explicit load). "Reload" still succeeds: the dictionary does
     * describe what the engine now has. */
    ctx.present = e->nblocks;
    mbcd_iterate(m, mj_cache_load_cb, &ctx);
    mbcd_close(m);
    if (err && errsz) snprintf(err, errsz, "%s", ctx.err);
    return (ctx.loaded > 0 || ctx.present > 0) ? MJ_OK : MJ_NO_CACHE;
}

int mj_cache_export(MjEngine *e, int arch, char *err, size_t errsz)
{
    if (err && errsz) err[0] = 0;
    if (!e) return MJ_ERR;
    if (arch && arch != mj_engine_arch(e)) {
        if (err && errsz)
            snprintf(err, errsz,
                     "refusing to export host payloads as %s dictionary",
                     mj_arch_name(arch));
        return MJ_ERR;
    }
    char path[MJ_PATH_MAX];
    if (mj_cache_path(e, arch, path, sizeof path) != MJ_OK) return MJ_ERR;
    mj_mkdir_p_impl(e->cache_dir);
    remove(path); /* v0: rewrite the dictionary from the in-memory table */
    Mbcd *m = mbcd_create(path, (MbcdArch)(arch ? arch : mj_engine_arch(e)), err,
                          errsz);
    if (!m) return MJ_ERR;
    /* Stamp the schema this file's field meanings belong to; mj_cache_load()
     * refuses anything else rather than misreading the tier numbers. */
    mbcd_set_build_id(m, MJ_DICT_SCHEMA_ID);
    int stored = 0;
    for (int i = 0; i < e->nblocks; i++) {
        MjLoaded *b = &e->blocks[i];
        if (!b->artifact[0]) continue;
        /* Internal tiers are in-memory only: never write them to .mbcd. */
        if (!mj_tier_external(b->tier)) continue;
        FILE *f = fopen(b->artifact, "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz <= 0) { fclose(f); continue; }
        void *buf = malloc((size_t)sz);
        if (!buf) { fclose(f); continue; }
        size_t rd = fread(buf, 1, (size_t)sz, f);
        fclose(f);
        if (rd != (size_t)sz) { free(buf); continue; }
        MbcdEntry ent;
        memset(&ent, 0, sizeof ent);
        ent.fn_hash = b->fn_hash;
        ent.block_id = (uint32_t)b->block_id;
        ent.tier = b->tier;
        ent.kind = b->kind;
        ent.flags = b->flags;
        ent.cpu_features = b->cpu_features;
        if (mbcd_put(m, &ent, buf, rd, NULL, 0, b->meta) == 0) stored++;
        free(buf);
    }
    mbcd_close(m);
    return stored > 0 ? MJ_OK : MJ_NO_CACHE;
}
