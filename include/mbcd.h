/*
 * mbcd.h - MochiBerry Bytecode Cache Dictionary (.mbcd) v2.
 *
 * A .mbcd file is a random-access container of *hot block* native artifacts
 * (raw machine code, or a DLL/SO/DYLIB payload) keyed by
 * (fn_hash, block_id, tier). One file per target arch:
 *
 *   MochiJitty-x86_64.mbcd   MochiJitty-aarch64.mbcd   MochiJitty-riscv64.mbcd
 *
 * Slicing contract: mbcd_slice() resolves ONE block by key and never touches
 * the other entries' payloads. Compiling block 7 of loop 3 at tier 2 must not
 * recompile loop 3, the function, or any other block.
 *
 * v2 layout (v1 files are refused, not reinterpreted):
 *
 *   +0      128 B  ASCII banner ("MBCD1 - MochiBerry Cache Dictionary v2\n"
 *                          "arch=... build_id=0x... entries=N\n", NUL padded)
 *                  so head/hexdump/file show something readable.
 *   +128     64 B  structured header (relative offsets unchanged from v1)
 *   +192          index table (cap entries x MBCD_ENTRY)
 *   +data_off     data area (64-byte aligned)
 */
#ifndef MBCD_H
#define MBCD_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MBCD_MAGIC     "MBCD1"
#define MBCD_VERSION   2u
#define MBCD_BANNER    128u /* ASCII banner size, at offset 0            */
#define MBCD_HEADER    64u  /* structured header size, at MBCD_BANNER    */
#define MBCD_INDEX_OFF (MBCD_BANNER + MBCD_HEADER) /* 192: index table */
#define MBCD_ENTRY     48u
#define MBCD_DEFAULT_CAP 1024u

typedef enum MbcdArch {
    MBCD_ARCH_NONE    = 0,
    MBCD_ARCH_X86_64  = 1,
    MBCD_ARCH_AARCH64 = 2,
    MBCD_ARCH_RISCV64 = 3,
    MBCD_ARCH_ARM     = 4
} MbcdArch;

typedef enum MbcdKind {
    MBCD_KIND_RAW   = 0, /* position-independent machine code + reloc table */
    MBCD_KIND_DLL   = 1, /* PE payload, loaded with LoadLibrary          */
    MBCD_KIND_SO    = 2, /* ELF payload, dlopen                          */
    MBCD_KIND_DYLIB = 3  /* Mach-O payload, dlopen                      */
} MbcdKind;

typedef enum MbcdFlags {
    MBCD_F_AVX2   = 1u << 0,
    MBCD_F_AVX512 = 1u << 1,
    MBCD_F_NEON   = 1u << 2,
    MBCD_F_SVE    = 1u << 3,
    MBCD_F_EXEC   = 1u << 4  /* payload already has an entry trampoline */
} MbcdFlags;

/* One index record. Offsets are absolute file offsets. */
typedef struct MbcdEntry {
    uint64_t fn_hash;      /* hash of the canonical function source      */
    uint32_t block_id;     /* block/loop id inside the function         */
    uint8_t  tier;         /* 0..5, see mochijitty.h                     */
    uint8_t  kind;         /* MbcdKind                                   */
    uint16_t flags;        /* MbcdFlags                                  */
    uint32_t cpu_features; /* requirement bitmask (AVX2, NEON, ...)      */
    uint32_t code_off, code_len;
    uint32_t reloc_off, reloc_len;
    uint32_t meta_off, meta_len; /* JSON metadata (symbol table, entry)   */
    uint32_t crc32;        /* crc32 of the code payload                  */
} MbcdEntry;

typedef struct Mbcd Mbcd;

/* Open an existing .mbcd read-only (whole file is read into memory). */
Mbcd *mbcd_open(const char *path, char *err, size_t errsz);

/* Create/truncate a .mbcd for `arch`. Written to disk on mbcd_close(). */
Mbcd *mbcd_create(const char *path, MbcdArch arch, char *err, size_t errsz);

/* Flush (when created) and release. Returns 0 on success. */
int mbcd_close(Mbcd *m);

/* Insert one block. `e` supplies the key + kind/flags; the payload fields of
 * `e` (offsets/lengths/crc) are filled in and written back. `meta` is a
 * NUL-terminated JSON string (may be NULL). Returns 0 on success. */
int mbcd_put(Mbcd *m, MbcdEntry *e,
             const void *code, size_t code_len,
             const void *reloc, size_t reloc_len,
             const char *meta);

/* Resolve one entry by key. Returns 0 when found. */
int mbcd_find(const Mbcd *m, uint64_t fn_hash, uint32_t block_id,
              uint8_t tier, MbcdEntry *out);

/* Pointer to the code payload of a found entry (valid until mbcd_close). */
int mbcd_code(const Mbcd *m, const MbcdEntry *e, const void **code,
              size_t *code_len);

/* Pointer to the entry-own metadata string (NUL-terminated, or empty). */
int mbcd_meta(const Mbcd *m, const MbcdEntry *e, const char **meta);

/* One-shot slice: lookup + code pointer + metadata string. */
int mbcd_slice(const Mbcd *m, uint64_t fn_hash, uint32_t block_id,
               uint8_t tier, const void **code, size_t *code_len,
               const char **meta);

/* Structural + per-entry CRC verification. Returns 0 when valid. */
int mbcd_verify(const Mbcd *m, char *err, size_t errsz);

uint32_t mbcd_count(const Mbcd *m);
MbcdArch mbcd_arch(const Mbcd *m);
uint64_t mbcd_build_id(const Mbcd *m);

/* Stamp the dictionary with the writer's schema/build id. Readers compare it
 * with their own; a mismatch means the numeric meaning of fields (notably the
 * tier numbers) may differ, so the file must not be reinterpreted. */
int mbcd_set_build_id(Mbcd *m, uint64_t build_id);

/* Stable FNV-1a 64-bit hash used for fn_hash. */
uint64_t mbcd_hash(const void *data, size_t len);

/* Iterate entries in insertion order; cb returns 0 to continue. */
int mbcd_iterate(const Mbcd *m,
                 int (*cb)(const MbcdEntry *e, void *ud), void *ud);

#ifdef __cplusplus
}
#endif
#endif /* MBCD_H */
