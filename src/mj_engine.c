/*
 * mj_engine.c - slice orchestration: source -> block -> C -> DLL -> entry.
 *
 * This is the only place that ties the three pieces together:
 *   mj_slice.c  extracts one loop block as a self-contained C function
 *   mj_emit_c99 compile it to a shared library and load it
 *   mj_cache.c  remembers/loads it in the .mbcd dictionary
 *
 * Nothing here recompiles a function as a whole: a request names one block
 * and one tier, and only that block is emitted.
 */
#include "mj_internal.h"
#include "mj_slice.h"
#include "mj_emit.h"
#include "mj_llvm.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MJ_FIELDS_MAX 64
#define MJ_FIELD_NAME 64

/*
 * Tier values are tier*2 (see mochijitty.h): MochiLLVM = 3 means tier 1.5,
 * which an integer scale could not otherwise express without colliding with
 * VectorJet at 1 or 2.
 */
const char *mj_tier_name(int tier)
{
    switch (tier) {
    case MJ_TIER_MOCHILLI:     return "MochiLLI(0)";
    case MJ_TIER_VECTORJET1:   return "VectorJet(1)";
    case MJ_TIER_MOCHILLVM:    return "LLVM(1.5)";
    case MJ_TIER_VECTORJET2:   return "VectorJet(2)";
    case MJ_TIER_VECTORJET3:   return "VectorJet(3)";
    case MJ_TIER_TURBOJET4:    return "MochiTurboJ(4)";
    case MJ_TIER_TURBOJET5:    return "TurboJet(5)";
    case MJ_TIER_MOCHITURBOJ_PGO: return "MochiTurboJ-PGO(6)";
    case MJ_TIER_AUTO:         return "MochiAuto(7)";
    default:                   return "unknown";
    }
}

int mj_tier_valid(int tier)
{
    switch (tier) {
    case MJ_TIER_MOCHILLI:
    case MJ_TIER_VECTORJET1:
    case MJ_TIER_MOCHILLVM:
    case MJ_TIER_VECTORJET2:
    case MJ_TIER_VECTORJET3:
    case MJ_TIER_TURBOJET4:
    case MJ_TIER_TURBOJET5:
    case MJ_TIER_MOCHITURBOJ_PGO:
    case MJ_TIER_AUTO:
        return 1;
    default:
        return 0;
    }
}

/* Internal tiers live only in RAM (threaded/copy-and-patch, instant vector
 * compile, in-process LLVM ORC). They are never written to the .mbcd
 * dictionary. */
int mj_tier_internal(int tier)
{
    return tier == MJ_TIER_MOCHILLI || tier == MJ_TIER_VECTORJET1 ||
           tier == MJ_TIER_MOCHILLVM;
}

/* External tiers are heavyweight codegen results (DLL/SO/DYLIB payloads)
 * persisted into the per-arch .mbcd dictionary. */
int mj_tier_external(int tier)
{
    return tier == MJ_TIER_VECTORJET2 || tier == MJ_TIER_VECTORJET3 ||
           tier == MJ_TIER_TURBOJET4 || tier == MJ_TIER_TURBOJET5 ||
           tier == MJ_TIER_MOCHITURBOJ_PGO;
}

const char *mj_tier_storage(int tier)
{
    if (mj_tier_internal(tier)) return "internal";
    if (mj_tier_external(tier)) return "external";
    if (tier == MJ_TIER_AUTO) return "policy";
    return "unknown";
}

/* Basename of the active C compiler without the .exe suffix ("gcc", "clang"),
 * recorded in the entry metadata: a dictionary entry is only valid for the
 * compiler that baked it. */
static const char *mj_cc_base(void)
{
    static char base[64];
    const char *cc = mj_cc_default();
    const char *s = strrchr(cc, '/');
    const char *bs = strrchr(cc, '\\');
    char *dot;
    if (bs > s) s = bs;
    snprintf(base, sizeof base, "%s", s ? s + 1 : cc);
    dot = strrchr(base, '.');
    if (dot && strcmp(dot, ".exe") == 0) *dot = 0;
    return base;
}

/* Read the field names out of `struct mj_st_<id> { long long a; ... };`
 * emitted by mj_extract_slice. `types[i]` is 0 for an i64 field and 1 for a
 * pointer field (`long long *a;` - array access). Returns the count or MJ_ERR. */
static int mj_parse_fields(const char *slice, int block_id,
                           char names[][MJ_FIELD_NAME], int *types, int max)
{
    char pat[64];
    int pn = snprintf(pat, sizeof pat, "struct mj_st_%d {", block_id);
    if (pn <= 0) return MJ_ERR;
    const char *p = strstr(slice, pat);
    if (!p) return MJ_ERR;
    p = strchr(p, '{');
    if (!p) return MJ_ERR;
    p++;
    const char *end = strchr(p, '}');
    if (!end) return MJ_ERR;
    int n = 0;
    while (p < end && n < max) {
        const char *t = strstr(p, "long long ");
        if (!t || t >= end) break;
        t += 10;
        while (t < end && (*t == ' ' || *t == '\t')) t++;
        types[n] = 0;
        if (t < end && *t == '*') { types[n] = 1; t++; }
        while (t < end && (*t == ' ' || *t == '\t')) t++;
        int k = 0;
        while (t < end && (isalnum((unsigned char)*t) || *t == '_') &&
               k < MJ_FIELD_NAME - 1) {
            names[n][k++] = *t++;
        }
        names[n][k] = 0;
        if (k) n++;
        p = t;
    }
    return n > 0 ? n : MJ_ERR;
}

/* Build the exported wrapper with a flat ABI:
 *   long long mj_entry(long long *a, int n)
 * a[] is read into the state struct in field order, the block runs, the
 * final state is written back to a[], the block's return value is returned.
 */
static char *mj_build_wrapper(const char *slice, int block_id,
                             char names[][MJ_FIELD_NAME], const int *types,
                             int nf)
{
    size_t cap = strlen(slice) + (size_t)nf * 256 + 1024;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    size_t off = 0;
    int w = snprintf(out + off, cap - off,
                     "\nMJ_EXPORT long long mj_entry(long long *a, int n)\n"
                     "{\n  struct mj_st_%d st;\n  int k = 0;\n", block_id);
    if (w < 0) { free(out); return NULL; }
    off += (size_t)w;
    for (int i = 0; i < nf; i++) {
        w = snprintf(out + off, cap - off, types[i]
                         ? "  if (k < n) st.%s = (long long *)a[k]; else st.%s = 0; k++;\n"
                         : "  if (k < n) st.%s = a[k]; else st.%s = 0; k++;\n",
                     names[i], names[i]);
        if (w < 0 || (size_t)w >= cap - off) { free(out); return NULL; }
        off += (size_t)w;
    }
    w = snprintf(out + off, cap - off, "  long long r = mj_b%d(&st);\n  k = 0;\n",
                 block_id);
    if (w < 0 || (size_t)w >= cap - off) { free(out); return NULL; }
    off += (size_t)w;
    for (int i = 0; i < nf; i++) {
        w = snprintf(out + off, cap - off, types[i]
                         ? "  a[k++] = (long long)st.%s;\n"
                         : "  a[k++] = st.%s;\n", names[i]);
        if (w < 0 || (size_t)w >= cap - off) { free(out); return NULL; }
        off += (size_t)w;
    }
    w = snprintf(out + off, cap - off, "  return r;\n}\n");
    if (w < 0 || (size_t)w >= cap - off) { free(out); return NULL; }
    return out;
}

int mj_register(MjEngine *e, const char *src, const char *name,
                char *table, size_t table_sz, char *err, size_t errsz)
{
    if (err && errsz) err[0] = 0;
    if (!e || !src) return MJ_ERR;
    int ids[MJ_MAX_BLOCKS];
    int n = mj_scan_blocks(src, ids, MJ_MAX_BLOCKS, err, errsz);
    if (n < 0) return MJ_ERR;
    if (table && table_sz) {
        uint64_t h = mbcd_hash(src, strlen(src));
        size_t off = 0;
        int w = snprintf(table, table_sz,
                         "{\"name\":\"%s\",\"fn_hash\":\"%016llx\",\"blocks\":[",
                         name ? name : "<anon>", (unsigned long long)h);
        if (w < 0) return MJ_ERR;
        off = (size_t)w;
        for (int i = 0; i < n && off < table_sz; i++) {
            w = snprintf(table + off, table_sz - off,
                         "%s{\"id\":%d,\"kind\":\"%s\"}", i ? "," : "", ids[i],
                         ids[i] == 0 ? "entry" : "loop");
            if (w < 0) break;
            off += (size_t)w;
        }
        if (off < table_sz) snprintf(table + off, table_sz - off, "]}");
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* Tier 0 (MochiLLI): execute, do not compile                         */
/* ------------------------------------------------------------------ */
/*
 * Tier 0's contract is "no C compiler in the loop". For the affine subset the
 * engine can evaluate the loop itself, so the block is run here and the result
 * is exposed through the SAME entry ABI as a compiled block
 * (`long long (*)(long long *args, int nargs)`, field order as metadata).
 *
 * The parameters live in a small static table because `entry` is a plain C
 * function pointer with no user-data argument; that is the existing ABI and
 * tier 0 must fit it rather than invent a second calling convention.
 */
typedef struct MjTier0Slot {
    int used;
    MjAffineLoop loop;
    int idx_field, acc_field, bound_field;
    int nfields;
} MjTier0Slot;

#define MJ_TIER0_SLOTS 64
static MjTier0Slot g_t0[MJ_TIER0_SLOTS];

/* The tier-0 thunk receives no user-data pointer (the entry ABI is a plain
 * `long long (*)(long long *, int)`), so the slot it should run is published
 * here when the block is registered. One tier-0 block executes at a time. */
static MjTier0Slot *g_t0_active;

static long long mj_tier0_entry(long long *args, int nargs);

static int mj_find_field(char names[][MJ_FIELD_NAME], int nf, const char *want)
{
    int i;
    for (i = 0; i < nf; i++)
        if (strcmp(names[i], want) == 0) return i;
    return -1;
}

static MjBlock *mj_tier0_run(MjEngine *e, const char *src, const char *name,
                             int block_id, char *err, size_t errsz)
{
    MjAffineLoop loop;
    char slice[8192];
    char names[MJ_FIELDS_MAX][MJ_FIELD_NAME];
    int types[MJ_FIELDS_MAX];
    int nf, slot, idx, acc, bound;
    uint64_t fn_hash;
    MjBlock *out;

    if (!mj_detect_affine(src, block_id, &loop)) {
        /* Not the affine subset. Say so plainly instead of silently compiling:
         * a caller that asked for tier 0 must know it did not get it. */
        if (err && errsz)
            snprintf(err, errsz,
                     "tier 0 (MochiLLI) cannot execute this block: it is not "
                     "an affine loop of the form "
                     "for (i=A; i<=N; i++) acc = acc*K + i");
        return NULL;
    }
    if (mj_extract_slice(src, block_id, slice, sizeof slice, err, errsz) != MJ_OK)
        return NULL;
    nf = mj_parse_fields(slice, block_id, names, types, MJ_FIELDS_MAX);
    if (nf <= 0) {
        if (err && errsz) snprintf(err, errsz, "tier 0: no state fields");
        return NULL;
    }
    idx   = mj_find_field(names, nf, loop.idx);
    acc   = mj_find_field(names, nf, loop.acc);
    bound = mj_find_field(names, nf, loop.bound);
    if (idx < 0 || acc < 0 || bound < 0) {
        if (err && errsz)
            snprintf(err, errsz,
                     "tier 0: loop variables (%s,%s,%s) are not state fields",
                     loop.idx, loop.acc, loop.bound);
        return NULL;
    }

    for (slot = 0; slot < MJ_TIER0_SLOTS; slot++)
        if (!g_t0[slot].used) break;
    if (slot == MJ_TIER0_SLOTS) {
        if (err && errsz) snprintf(err, errsz, "tier 0: slot table full");
        return NULL;
    }
    g_t0[slot].used = 1;
    g_t0[slot].loop = loop;
    g_t0[slot].idx_field = idx;
    g_t0[slot].acc_field = acc;
    g_t0[slot].bound_field = bound;
    g_t0[slot].nfields = nf;
    /* `entry` carries no user-data pointer, so the slot the thunk should use
     * is published here. The engine executes one tier-0 block at a time. */
    g_t0_active = &g_t0[slot];

    fn_hash = mbcd_hash(src, strlen(src));
    if (e->nblocks >= MJ_MAX_BLOCKS) {
        if (err && errsz) snprintf(err, errsz, "block table full");
        return NULL;
    }
    {
        MjLoaded *b = &e->blocks[e->nblocks];
        memset(b, 0, sizeof *b);
        b->fn_hash = fn_hash;
        b->block_id = block_id;
        b->tier = (uint8_t)MJ_TIER_MOCHILLI;
        b->kind = MBCD_KIND_DLL;      /* no raw payload; nothing to persist */
        b->entry = (void *)(uintptr_t)slot;
        snprintf(b->symbol, sizeof b->symbol, "mj_tier0_entry");
        b->artifact[0] = '\0';
        snprintf(b->meta, sizeof b->meta,
                 "{\"name\":\"%s\",\"block\":%d,\"tier\":%d,"
                 "\"tier_name\":\"%s\",\"policy\":\"%s\",\"opt\":\"none\","
                 "\"storage\":\"internal\",\"persist\":false,"
                 "\"executed_in_process\":true,\"slot\":%d,"
                 "\"arch\":\"%s\",\"entry\":\"mj_tier0_entry\","
                 "\"fields\":\"",
                 name ? name : "<anon>", block_id, (int)MJ_TIER_MOCHILLI,
                 mj_tier_name((int)MJ_TIER_MOCHILLI), "mochilli", slot,
                 mj_arch_name(mj_engine_arch(e)));
        {
            size_t mo = strlen(b->meta);
            int i;
            for (i = 0; i < nf && mo < sizeof b->meta; i++)
                mo += (size_t)snprintf(b->meta + mo, sizeof b->meta - mo,
                                       "%s%s", i ? "," : "", names[i]);
            if (mo < sizeof b->meta)
                snprintf(b->meta + mo, sizeof b->meta - mo, "\"}");
        }
        e->nblocks++;
    }

    out = (MjBlock *)calloc(1, sizeof *out);
    if (!out) return NULL;
    out->fn_hash = fn_hash;
    out->block_id = block_id;
    out->tier = (uint8_t)MJ_TIER_MOCHILLI;
    out->kind = MBCD_KIND_DLL;
    /* The entry is a real function; the slot is passed through a global
     * because the ABI has no user-data parameter. */
    out->entry = (void *)mj_tier0_entry;
    snprintf(out->symbol, sizeof out->symbol, "mj_tier0_entry");
    snprintf(out->meta, sizeof out->meta, "%s", e->blocks[e->nblocks - 1].meta);
    return out;
}

/*
 * Execute the most recently registered tier-0 block. `args` follows the same
 * field order the metadata advertises, so a caller can drive tier 0 and tier
 * 3+ with identical code.
 */
static long long mj_tier0_entry(long long *args, int nargs)
{
    /* Hot path (portable C99 "register machine"): every loop-carried value
     * lives in a local the compiler keeps in a register; args[] is read
     * once and written once. The previous form stored acc+idx to memory
     * and re-tested loop.strict on EVERY iteration. Strict/non-strict are
     * split outside the loop, and the affine recurrence is reassociated
     * 8-wide exactly like the tier 2+ slice emitter (mj_emit_affine):
     *   s8 = s*K^8 + i*A8 + B8   (unsigned wrap, defined)
     * so the multiply and add dependency chains run in parallel instead
     * of one serial chain. The 8-wide form is used only while the index
     * fits 32 bits, matching the scalar form's (u & 0xFFFFFFFF) mask. */
    MjTier0Slot *s = g_t0_active;
    long long n;
    unsigned long long u, lim, k, acc;

    if (!s || !args || s->nfields > nargs) return 0;
    n = args[s->bound_field];
    acc = (unsigned long long)args[s->acc_field];
    k = s->loop.k;
    u = s->loop.start;

    if (n < 0) {                       /* negative bound: no iterations */
        args[s->idx_field] = (long long)u;
        return (long long)acc;
    }
    lim = (unsigned long long)n;
    if (lim <= 0xFFFFFFF0ULL) {
        unsigned long long pw = 1, ka = 0, kb = 0, k8;
        int e;
        for (e = 0; e < 8; e++) {
            ka += pw;
            kb += (unsigned long long)(7 - e) * pw;
            pw *= k;
        }
        k8 = pw;
        if (s->loop.strict) {
            for (; u + 8 <= lim; u += 8)
                acc = acc * k8 + u * ka + kb;
            for (; u < lim; u++)
                acc = acc * k + u;
        } else {
            for (; u + 7 <= lim; u += 8)
                acc = acc * k8 + u * ka + kb;
            for (; u <= lim; u++)
                acc = acc * k + u;
        }
    } else if (s->loop.strict) {
        for (; u < lim; u++)
            acc = acc * k + (u & 0xFFFFFFFFu);
    } else {
        for (; u <= lim; u++)
            acc = acc * k + (u & 0xFFFFFFFFu);
    }
    args[s->acc_field] = (long long)acc;
    args[s->idx_field] = (long long)(s->loop.strict ? lim : lim + 1);
    return (long long)acc;
}

void mj_tier0_select(int slot)
{
    g_t0_active = (slot >= 0 && slot < MJ_TIER0_SLOTS) ? &g_t0[slot] : NULL;
}

/* ------------------------------------------------------------------ */
/* Tier 1.5 / 2 (LLVM): JIT the block with LLVM ORC LLJIT, in-process */
/* ------------------------------------------------------------------ */
static MjBlock *mj_llvm_run(MjEngine *e, const char *src, const char *name,
                            int block_id, int tier, char *err, size_t errsz)
{
    const char *tier_label = (tier == MJ_TIER_VECTORJET1)
                                  ? "tier 1 (VectorJet LLVM)"
                                  : "tier 1.5 (LLVM)";
    const char *policy_name = (tier == MJ_TIER_VECTORJET1)
                                  ? "vectorjet1-llvm" : "llvm1";
    MjAffineLoop loop;
    char slice[8192];
    char names[MJ_FIELDS_MAX][MJ_FIELD_NAME];
    int types[MJ_FIELDS_MAX];
    int nf, idx, acc, bound;
    void *fn;

    if (!mj_detect_affine(src, block_id, &loop)) {
        if (err && errsz)
            snprintf(err, errsz,
                     "%s cannot JIT this block: it is not "
                     "an affine loop of the form "
                     "for (i=A; i<=N; i++) acc = acc*K + i", tier_label);
        return NULL;
    }
    if (mj_extract_slice(src, block_id, slice, sizeof slice, err, errsz) != MJ_OK)
        return NULL;
    nf = mj_parse_fields(slice, block_id, names, types, MJ_FIELDS_MAX);
    if (nf <= 0) {
        if (err && errsz) snprintf(err, errsz, "%s: no state fields", tier_label);
        return NULL;
    }
    idx   = mj_find_field(names, nf, loop.idx);
    acc   = mj_find_field(names, nf, loop.acc);
    bound = mj_find_field(names, nf, loop.bound);
    if (idx < 0 || acc < 0 || bound < 0) {
        if (err && errsz)
            snprintf(err, errsz,
                     "%s: loop variables (%s,%s,%s) are not state fields",
                     tier_label, loop.idx, loop.acc, loop.bound);
        return NULL;
    }

    fn = mj_llvm_compile_affine(loop.start, loop.k, loop.strict,
                                 idx, acc, bound, nf, err, errsz);
    if (!fn) {
        if (err && errsz && err[0] == '\0')
            snprintf(err, errsz, "%s: JIT failed", tier_label);
        return NULL;
    }

    if (e->nblocks >= MJ_MAX_BLOCKS) {
        if (err && errsz) snprintf(err, errsz, "block table full");
        return NULL;
    }
    {
        uint64_t fn_hash = mbcd_hash(src, strlen(src));
        MjLoaded *b = &e->blocks[e->nblocks];
        memset(b, 0, sizeof *b);
        b->fn_hash = fn_hash;
        b->block_id = block_id;
        b->tier = (uint8_t)tier;
        b->kind = MBCD_KIND_DLL;
        b->entry = fn;
        snprintf(b->symbol, sizeof b->symbol, "mj_b1_llvm");
        b->artifact[0] = '\0';
        snprintf(b->meta, sizeof b->meta,
                 "{\"name\":\"%s\",\"block\":%d,\"tier\":%d,"
                 "\"tier_name\":\"%s\",\"policy\":\"%s\","
                 "\"opt\":\"none\",\"jit\":\"llvm-orc\","
                 "\"storage\":\"internal\",\"persist\":false,"
                 "\"arch\":\"%s\",\"entry\":\"mj_b1_llvm\","
                 "\"fields\":\"",
                 name ? name : "<anon>", block_id, tier,
                 mj_tier_name(tier), policy_name,
                 mj_arch_name(mj_engine_arch(e)));
        {
            size_t mo = strlen(b->meta);
            int i;
            for (i = 0; i < nf && mo < sizeof b->meta; i++)
                mo += (size_t)snprintf(b->meta + mo, sizeof b->meta - mo,
                                       "%s%s", i ? "," : "", names[i]);
            if (mo < sizeof b->meta)
                snprintf(b->meta + mo, sizeof b->meta - mo, "\"}");
        }
        e->nblocks++;
    }

    {
        MjBlock *out = (MjBlock *)calloc(1, sizeof *out);
        if (!out) return NULL;
        MjLoaded *b = &e->blocks[e->nblocks - 1];
        out->fn_hash = b->fn_hash;
        out->block_id = b->block_id;
        out->tier = b->tier;
        out->kind = b->kind;
        out->entry = b->entry;
        snprintf(out->symbol, sizeof out->symbol, "mj_b1_llvm");
        snprintf(out->meta, sizeof out->meta, "%s", b->meta);
        return out;
    }
}

MjBlock *mj_compile_slice(MjEngine *e, const char *src, const char *name,
                          int block_id, MjTier tier, char *err, size_t errsz)
{
    if (err && errsz) err[0] = 0;
    if (!e || !src) return NULL;
    /* Tier values are tier*2 and therefore NOT contiguous (0,2,3,4,6,8,10):
     * a range check would accept 1, 5, 7 and 9, which name no tier at all. */
    if (!mj_tier_valid((int)tier)) {
        if (err && errsz)
            snprintf(err, errsz, "invalid tier %d (%s)", (int)tier,
                     mj_tier_name((int)tier));
        return NULL;
    }
    if (block_id < 0) {
        if (err && errsz)
            snprintf(err, errsz,
                     "block -1 (whole function) is not sliceable yet: name a loop block");
        return NULL;
    }

    /* Warm path, internal tiers (0/1/1.5): a repeated request for the
     * same block in this process reuses the RAM artifact instead of
     * re-running affine detection / LLVM JIT / slot allocation. External
     * tiers already had this via the table lookup below; internal tiers
     * bypassed it and paid full compile cost on every tier-up request. */
    if (tier == MJ_TIER_MOCHILLI || tier == MJ_TIER_VECTORJET1 ||
        tier == MJ_TIER_MOCHILLVM) {
        uint64_t wh = mbcd_hash(src, strlen(src));
        int have = mj_engine_find(e, wh, block_id, (int)tier);
        if (have >= 0) {
            MjLoaded *b = &e->blocks[have];
            MjBlock *out = (MjBlock *)calloc(1, sizeof *out);
            if (!out) return NULL;
            out->fn_hash = b->fn_hash;
            out->block_id = b->block_id;
            out->tier = b->tier;
            out->kind = b->kind;
            out->entry = (tier == MJ_TIER_MOCHILLI)
                             ? (void *)mj_tier0_entry : b->entry;
            snprintf(out->symbol, sizeof out->symbol, "%s", b->symbol);
            snprintf(out->meta, sizeof out->meta, "%s", b->meta);
            if (tier == MJ_TIER_MOCHILLI)
                mj_tier0_select((int)(uintptr_t)b->entry);
            return out;
        }
    }

    /* Tier 0 (MochiLLI) does not compile at all: it executes the block in
     * this process. Handled before any cache lookup so a tier-0 request can
     * never be satisfied by a compiled artifact from an older run. */
    if (tier == MJ_TIER_MOCHILLI)
        return mj_tier0_run(e, src, name, block_id, err, errsz);

    /* Tier 1 (VectorJet(1), INTERNAL): affine blocks use the in-process LLVM
     * ORC JIT (host SIMD target, ~20 ms startup) so the internal tier keeps
     * its startup budget instead of spawning gcc (~420 ms). Blocks outside
     * the affine subset fall through to the C99 vector policy below. */
    if (tier == MJ_TIER_VECTORJET1) {
        MjBlock *vb = mj_llvm_run(e, src, name, block_id, (int)tier, NULL, 0);
        if (vb) return vb;
    }

    /* Tier 1.5 (LLVM, INTERNAL): JITs the block in-process via LLVM ORC
     * LLJIT in RAM. Handled before any cache lookup/export: internal tiers
     * are never persisted to .mbcd. */
    if (tier == MJ_TIER_MOCHILLVM)
        return mj_llvm_run(e, src, name, block_id, (int)tier, err, errsz);

    /* Tier 7 (MochiAuto) is policy, not a backend: pick the best concrete
     * tier this host can run (in-process LLVM 1.5 when available, else the
     * external VectorJet 3) and record the resolved tier in the metadata.
     * The LLVM path is attempted directly: calling mj_llvm_available() first
     * loads and unloads libLLVM twice, which doubled Auto startup. */
    if (tier == MJ_TIER_AUTO) {
        MjBlock *picked = mj_llvm_run(e, src, name, block_id,
                                      (int)MJ_TIER_MOCHILLVM, NULL, 0);
        if (!picked)
            picked = mj_compile_slice(e, src, name, block_id,
                                      MJ_TIER_VECTORJET3, err, errsz);
        if (picked) {
            if (e->nblocks > 0) {
                MjLoaded *lb = &e->blocks[e->nblocks - 1];
                size_t ml = strlen(lb->meta);
                if (ml + 64 < sizeof lb->meta) {
                    if (ml > 0 && lb->meta[ml - 1] == '}')
                        snprintf(lb->meta + ml - 1, sizeof lb->meta - ml + 1,
                                 ",\"tier_requested\":%d,\"resolved_tier\":%d}",
                                 (int)MJ_TIER_AUTO, (int)picked->tier);
                }
                snprintf(picked->meta, sizeof picked->meta, "%s", lb->meta);
            }
        }
        return picked;
    }

    /* Already loaded in this process? No recompilation, no re-emit. Only
     * external tiers consult the in-memory table/dictionary: internal tiers
     * (like VectorJet 1) are built fresh in RAM and never persisted. */
    uint64_t fn_hash = mbcd_hash(src, strlen(src));
    int have = mj_tier_external((int)tier)
                   ? mj_engine_find(e, fn_hash, block_id, (int)tier)
                   : -1;
    if (have >= 0) {
        MjLoaded *b = &e->blocks[have];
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

    /* Extract exactly one block as C. */
    size_t slice_sz = strlen(src) * 2 + 4096;
    char *slice = (char *)malloc(slice_sz);
    if (!slice) return NULL;
    int rc = mj_extract_slice(src, block_id, slice, slice_sz, err, errsz);
    if (rc != MJ_OK) {
        free(slice);
        return NULL;
    }

    char names[MJ_FIELDS_MAX][MJ_FIELD_NAME];
    int types[MJ_FIELDS_MAX];
    int nf = mj_parse_fields(slice, block_id, names, types, MJ_FIELDS_MAX);
    if (nf < 0) {
        if (err && errsz) snprintf(err, errsz, "no state struct in slice %d",
                                  block_id);
        free(slice);
        return NULL;
    }
    char *wrapper = mj_build_wrapper(slice, block_id, names, types, nf);
    if (!wrapper) { free(slice); return NULL; }

    /* Full translation unit: slice function + exported flat wrapper. */
    size_t full_sz = strlen(slice) + strlen(wrapper) + 64;
    char *full = (char *)malloc(full_sz);
    if (!full) { free(slice); free(wrapper); return NULL; }
    snprintf(full, full_sz, "%s\n%s", slice, wrapper);

    /*
     * The artifact tag covers everything that can change the DLL bytes:
     *   - the emitted C source,
     *   - the compiler identity (MJ_CC changes flags/ABI, not the source),
     *   - the tier's compilation POLICY, not merely the tier number, so a
     *     change to a tier's flags invalidates that tier's cache instead of
     *     silently reusing a DLL built with different flags.
     */
    const MjEmitPolicy *pol = mj_emit_policy_for_tier((int)tier);
    char tag[32];
    uint64_t th = mbcd_hash(full, strlen(full)) ^
                  (mj_emit_policy_tag(pol) * 0x9E3779B97F4A7C15ULL) ^
                  (mbcd_hash(mj_cc_default(), strlen(mj_cc_default())) << 1);
    snprintf(tag, sizeof tag, "mj-%016llx", (unsigned long long)th);

    void *entry = NULL;
    char dll_path[MJ_PATH_MAX];
    int er = mj_emit_dll_ex(full, "mj_entry", e->cache_dir, tag, pol, &entry,
                            dll_path, sizeof dll_path, err, errsz);
    free(slice);
    free(wrapper);
    free(full);
    if (er != MJ_OK || !entry) return NULL;

    if (e->nblocks >= MJ_MAX_BLOCKS) {
        if (err && errsz) snprintf(err, errsz, "block table full");
        return NULL;
    }
    MjLoaded *b = &e->blocks[e->nblocks];
    memset(b, 0, sizeof *b);
    b->fn_hash = fn_hash;
    b->block_id = block_id;
    b->tier = (uint8_t)tier;
    b->kind =
#if defined(_WIN32)
        MBCD_KIND_DLL;
#elif defined(__APPLE__)
        MBCD_KIND_DYLIB;
#else
        MBCD_KIND_SO;
#endif
    /* Record the ISA requirement actually emitted: external policies ask
     * for AVX2 only when this host has it (mj_emit_c99 drops the flag
     * otherwise), so a shared dictionary can refuse AVX2 payloads on a
     * CPU without AVX2 instead of crashing. */
    b->cpu_features = (mj_host_cpu_flags() & 1) ? MBCD_F_AVX2 : 0;
    b->flags = (uint16_t)b->cpu_features;
    b->entry = entry;
    snprintf(b->symbol, sizeof b->symbol, "mj_entry");
    snprintf(b->artifact, sizeof b->artifact, "%s", dll_path);
    size_t mo = 0;
    /* "policy" is the part that makes a tier observable: two tiers with the
     * same policy would produce identical artifacts, and the record makes
     * that visible instead of hidden behind a tier number. */
    int persist = mj_tier_external((int)tier);
    int w = snprintf(b->meta, sizeof b->meta,
                     "{\"name\":\"%s\",\"block\":%d,\"tier\":%d,"
                     "\"tier_name\":\"%s\",\"policy\":\"%s\",\"opt\":\"%s\","
                     "\"storage\":\"%s\",\"persist\":%s,"
                     "\"arch\":\"%s\",\"os\":\"%s\",\"abi\":\"%s\","
                     "\"schema\":%llu,"
                     "\"entry\":\"mj_entry\",\"cc\":\"%s\",\"fields\":\"",
                     name ? name : "<anon>", block_id, (int)tier,
                     mj_tier_name((int)tier), pol->name ? pol->name : "default",
                     pol->opt ? pol->opt : "-O3",
                     persist ? "external" : "internal",
                     persist ? "true" : "false",
                     mj_arch_name(mj_engine_arch(e)),
#if defined(_WIN32)
                     "windows", "mingw",
#elif defined(__APPLE__)
                     "darwin", "posix-cc",
#elif defined(__linux__)
                     "linux", "posix-cc",
#else
                     "posix", "posix-cc",
#endif
                     (unsigned long long)MJ_DICT_SCHEMA_ID, mj_cc_base());
    if (w > 0) mo = (size_t)w;
    for (int i = 0; i < nf && mo < sizeof b->meta; i++) {
        w = snprintf(b->meta + mo, sizeof b->meta - mo, "%s%s", i ? "," : "",
                     names[i]);
        if (w < 0) break;
        mo += (size_t)w;
    }
    if (mo < sizeof b->meta)
        mo += (size_t)snprintf(b->meta + mo, sizeof b->meta - mo,
                              "\",\"field_types\":\"");
    for (int i = 0; i < nf && mo < sizeof b->meta; i++) {
        w = snprintf(b->meta + mo, sizeof b->meta - mo, "%s%s", i ? "," : "",
                     types[i] ? "ptr" : "i64");
        if (w < 0) break;
        mo += (size_t)w;
    }
    if (mo < sizeof b->meta) snprintf(b->meta + mo, sizeof b->meta - mo, "\"}");
    e->nblocks++;

    MjBlock *out = (MjBlock *)calloc(1, sizeof *out);
    if (!out) return NULL;
    out->fn_hash = b->fn_hash;
    out->block_id = b->block_id;
    out->tier = b->tier;
    out->kind = b->kind;
    out->entry = b->entry;
    snprintf(out->symbol, sizeof out->symbol, "%s", b->symbol);
    snprintf(out->meta, sizeof out->meta, "%s", b->meta);
    /* Persist ONLY external tiers (2, 3, 4, 5, 6) to the per-arch dictionary
     * (best effort): the next run loads the block instead of recompiling.
     * Internal tiers (0, 1, 1.5) stay in RAM and never touch the dictionary. */
    if (persist &&
        mj_cache_path(e, e->arch, dll_path, sizeof dll_path) == MJ_OK)
        mj_cache_export(e, e->arch, NULL, 0);
    return out;
}

void *mj_entry(const MjBlock *b)
{
    return b ? b->entry : NULL;
}

void mj_block_free(MjBlock *b)
{
    free(b);
}

int mj_compile_batch(MjEngine *e, const char *const *requests, int n,
                     int jobs, int *status, char *err, size_t errsz)
{
    (void)jobs; /* C core is sequential per engine; the JS face parallelizes */
    if (err && errsz) err[0] = 0;
    if (!e || !requests || n < 0) return MJ_ERR;
    int ok = 0;
    for (int i = 0; i < n; i++) {
        char src[1024], name[128];
        int block = 0, tier = 0;
        if (sscanf(requests[i], "%1023[^|]|%127[^|]|%d|%d", src, name, &block,
                   &tier) != 4) {
            if (status) status[i] = MJ_ERR;
            continue;
        }
        char e2[256] = {0};
        MjBlock *b = mj_compile_slice(e, src, name, block, (MjTier)tier, e2,
                                      sizeof e2);
        if (b) {
            mj_block_free(b);
            if (status) status[i] = MJ_OK;
            ok++;
        } else {
            if (status) status[i] = MJ_ERR;
            if (err && errsz && !err[0]) snprintf(err, errsz, "%s", e2);
        }
    }
    return ok;
}
