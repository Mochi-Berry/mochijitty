/*
 * mochijitty.h - MochiJIT / MochiTurboJ slice compiler and .mbcd cache owner.
 *
 * mochijitty is the JIT *owner*: tier policy, block slicing, codegen,
 * loading and the persistent .mbcd dictionary. libmochiberry keeps the
 * interpreter and the Tier 0/1 emitter bootstrap; the migration moves the
 * embedded JIT out of libmochiberry into this module (see docs/DESIGN.md).
 *
 * Tiers. The scale is in HALVES (value = tier * 2) because MochiLLVM sits at
 * 1.5 and 2: an integer enum cannot hold 1.5, and rounding it to 1 or 2 would
 * silently make the LLVM tier collide with VectorJet. Two decimals of the
 * design therefore become exact integers here:
 *
 *   value name             tier   storage   backend
 *   -------------------------------------------------------------------
 *    0    MochiLLI         0      internal  threaded interpreter + copy-and-patch
 *    2    VectorJet(1)     1      internal  vector hot loop, lane guards (RAM)
 *    3    LLVM(1.5)        1.5    internal  LLVM ORC LLJIT (mid-tier, RAM)
 *    4    VectorJet(2)     2      external  LLVM-style vector policy -> DLL in .mbcd
 *    6    VectorJet(3)     3      external  VectorJet + superblock slicing -> .mbcd
 *    8    MochiTurboJ(4)   4      external  template emitter + entry guards -> .mbcd
 *   10    TurboJet(5)      5      external  PGO + persistent .mbcd
 *   12    MochiTurboJ-PGO(6) 6    external  tier 5 + loop peeling / frame-less -> .mbcd
 *   14    MochiAuto(7)     7      policy    resolves to best available concrete tier
 *
 * Internal vs external storage
 * ----------------------------
 *   Internal tiers (0, 1, 1.5) live only in RAM for the lifetime of the
 *   process: they are cheap to build (threaded/copy-and-patch, fast vector
 *   compile, in-process LLVM ORC JIT) and are never written to the .mbcd
 *   dictionary. External tiers (2, 3, 4, 5, 6) are heavyweight codegen
 *   products (DLL/SO/DYLIB payloads) that are persisted into the per-arch
 *   .mbcd dictionary so the next process starts without warmup. MochiAuto
 *   (7) is a policy tier: it picks a concrete tier and is never stored as
 *   itself.
 */
#ifndef MOCHIJITTY_H
#define MOCHIJITTY_H

#include <stddef.h>
#include <stdint.h>
#include "mbcd.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum MjTier {
    /* values are tier numbers doubled - see the table above */
    MJ_TIER_MOCHILLI     = 0,   /* 0    MochiLLI: threaded + copy-and-patch  */
    MJ_TIER_VECTORJET1   = 2,   /* 1    VectorJet(1): internal vector loop   */
    MJ_TIER_MOCHILLVM    = 3,   /* 1.5  LLVM(1.5): in-process LLVM ORC       */
    MJ_TIER_VECTORJET2   = 4,   /* 2    VectorJet(2): LLVM vector policy     */
    MJ_TIER_VECTORJET3   = 6,   /* 3    VectorJet(3): superblock slicing     */
    MJ_TIER_TURBOJET4    = 8,   /* 4    MochiTurboJ(4): template emitter     */
    MJ_TIER_TURBOJET5    = 10,  /* 5    TurboJet(5): PGO + persistent        */
    MJ_TIER_MOCHITURBOJ_PGO = 12, /* 6  MochiTurboJ-PGO(6)                   */
    MJ_TIER_AUTO         = 14,  /* 7    MochiAuto(7): policy tier            */
    MJ_TIER_COUNT        = 15   /* one past the highest value (14)           */
} MjTier;

/* Newer / shorter spellings. */
#define MJ_TIER_LLVM1      MJ_TIER_MOCHILLVM
#define MJ_TIER_LLVM2      MJ_TIER_VECTORJET2
#define MJ_TIER_VECTORJET  MJ_TIER_VECTORJET3
#define MJ_TIER_MOCHITURBOJ MJ_TIER_TURBOJET4
#define MJ_TIER_TURBOJET   MJ_TIER_TURBOJET5

/*
 * Dictionary schema id. Bump this whenever the MEANING of a stored field
 * changes - not merely the file layout. The tier renumbering (MochiLLI=0,
 * VectorJet 1..3, MochiLLVM 1.5, TurboJet 4..5) is exactly such a change: a
 * file written before it stores "tier 3" meaning VectorJet, while tier 3 now
 * means MochiLLVM. Loading that file would silently execute the wrong tier's
 * artifact, so the id is written by every export and checked on every load.
 */
/* Schema 3: tier 2/4 are LLVM tiers, 8/10 are MochiTurboJ/TurboJet, 12 and
 * 14 added (MochiTurboJ-PGO, MochiAuto). */
#define MJ_DICT_SCHEMA_ID  0x00000004ULL

/* Human-readable name; also accepts the legacy spellings so old .mbcd files
 * and existing callers keep working. */
const char *mj_tier_name(int tier);

/* True when `tier` is one of the defined values (not merely in range). */
int mj_tier_valid(int tier);

/* Storage class of a tier:
 *   mj_tier_internal(t) != 0  -> in-memory only (0, 1, 1.5), never in .mbcd
 *   mj_tier_external(t) != 0  -> persisted in the .mbcd dictionary (2, 3, 4,
 *                                5, 6)
 *   MochiAuto (7) is a policy tier: neither, it resolves to a concrete tier. */
int mj_tier_internal(int tier);
int mj_tier_external(int tier);
const char *mj_tier_storage(int tier);

typedef enum MjStatus {
    MJ_OK = 0,
    MJ_ERR = -1,
    MJ_UNSUPPORTED = -2,   /* block outside the sliceable subset */
    MJ_NO_CACHE = -3      /* .mbcd miss */
} MjStatus;

typedef struct MjOptions {
    const char *cache_dir;  /* where MochiJitty-<arch>.mbcd lives; NULL = MJ_CACHE_DIR or OS cache dir */
    const char *cc;         /* C compiler for the C99 path; NULL = "gcc"     */
    const char *cc_flags;   /* NULL = "-O3 -mavx2 -shared -fPIC"              */
    int jobs;               /* parallel compile slots; 0 = 1                 */
    int arch;               /* MbcdArch; 0 = host                           */
} MjOptions;

typedef struct MjEngine MjEngine;

typedef struct MjBlock {
    uint64_t fn_hash;
    int32_t  block_id;
    uint8_t  tier;
    uint8_t  kind;          /* MbcdKind */
    void    *entry;         /* callable entry point (dll symbol / raw pc) */
    char     symbol[64];
    char     meta[512];
} MjBlock;

/* ---- lifecycle ---- */
MjEngine *mj_new(const MjOptions *opts);
void mj_free(MjEngine *e);

/* Register a JS source; scans it into blocks (function entry = 0, one id per
 * loop body). Writes a JSON block table into `table` when non-NULL.
 * Returns the number of blocks, or MJ_ERR. */
int mj_register(MjEngine *e, const char *src, const char *name,
                char *table, size_t table_sz, char *err, size_t errsz);

/* Slice-compile ONE block at ONE tier. Reuses an already loaded block or a
 * .mbcd entry; only compiles when missing. `block_id` < 0 = the whole
 * registered function as a single block. */
MjBlock *mj_compile_slice(MjEngine *e, const char *src, const char *name,
                          int block_id, MjTier tier, char *err, size_t errsz);

/* Return the callable entry of a compiled slice (NULL on error). */
void *mj_entry(const MjBlock *b);

/*
 * Tier 0 (MochiLLI) executes a block in-process instead of compiling it, so
 * its entry is a plain C function taking the flat argument array. Because
 * that ABI has no user-data pointer, the block a tier-0 entry should run is
 * selected explicitly. Call this with the slot reported in the block metadata
 * (`"slot":N`) before invoking a tier-0 entry. Passing -1 clears it.
 */
void mj_tier0_select(int slot);

/* Release a compiled slice handle (the engine keeps the loaded artifact). */
void mj_block_free(MjBlock *b);

/* ---- .mbcd cache ---- */
/* File name for an arch: "MochiJitty-x86_64.mbcd" etc. */
const char *mj_arch_name(int arch);
int mj_cache_path(MjEngine *e, int arch, char *out, size_t out_sz);

/* Persist every loaded block into cache_dir/MochiJitty-<arch>.mbcd. */
int mj_cache_export(MjEngine *e, int arch, char *err, size_t errsz);

/* Load all usable entries from one .mbcd into the in-memory table. */
int mj_cache_load(MjEngine *e, const char *mbcd_path, char *err, size_t errsz);

/* Lookup only (no compile) in the loaded dictionary. */
MjBlock *mj_cache_lookup(MjEngine *e, const char *src, int block_id,
                         MjTier tier);

/* ---- introspection ---- */
int mj_block_count(const MjEngine *e);
int mj_block_info(const MjEngine *e, int idx, uint64_t *fn_hash,
                  int *block_id, int *tier, int *kind);

/* Block scanner used by mj_register: fills ids of loop blocks (0 = entry).
 * Returns count or MJ_ERR. */
int mj_scan_blocks(const char *src, int *ids, int max, char *err,
                   size_t errsz);

/* ---- parallel compile (mochimcp integration) ---- */
/* Compile a list of slices. jobs > 1 is honoured by the JS face
 * (script/index.js) via mochimcp workers; the C core is sequential and
 * thread-safe per engine. Each request is "src|name|block|tier". */
int mj_compile_batch(MjEngine *e, const char *const *requests, int n,
                     int jobs, int *status, char *err, size_t errsz);

#ifdef __cplusplus
}
#endif
#endif /* MOCHIJITTY_H */
