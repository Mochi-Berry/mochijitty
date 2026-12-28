/*
 * mj_emit.h - block -> C99 -> DLL/SO -> callable entry.
 *
 * The C99 emit path writes <cache_dir>/<tag>.c, compiles it to
 * <cache_dir>/<tag>.dll/.so/.dylib (per OS) and loads the entry symbol.
 * <tag> is expected to be a deterministic content hash of the C source and
 * the compiler flags, so one tag always names the same payload.
 */
#ifndef MJ_EMIT_H
#define MJ_EMIT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Emit (or reuse) and load one compiled block.
 *
 * Writes the source, with an MJ_EXPORT prelude prepended and nothing else
 * rewritten, to <cache_dir>/<tag>.c, creating cache_dir recursively when
 * missing. It is then compiled with
 *     gcc -O3 -mavx2 -shared -fPIC -o <dll> <c>
 * only when the dll is missing or older than the .c file; an up-to-date dll
 * is reused as-is (cache hit).
 *
 * On success *entry_out is the resolved entry_symbol, dll_path holds the
 * loaded library path and MJ_OK is returned. On any failure MJ_ERR is
 * returned and err (when errsz > 0) holds the reason, including gcc's
 * stderr when the compile failed.
 *
 * The loaded library stays associated with the returned entry: pass the
 * entry to mj_unload to release it.
 */
int mj_emit_dll(const char *c_source, const char *entry_symbol,
                const char *cache_dir, const char *tag,
                void **entry_out, char *dll_path, size_t dll_path_sz,
                char *err, size_t errsz);

/*
 * Per-tier compilation policy. The tiers are not labels: the policy changes
 * the compiler invocation, and the caller folds `flags_id` into the artifact
 * tag so two tiers never share one DLL.
 */
typedef struct MjEmitPolicy {
    const char *opt;        /* "-O0" | "-O2" | "-O3"                          */
    const char *extra[6];   /* NULL-terminated-ish extra flags (may be empty)  */
    int         n_extra;
    const char *name;       /* short label recorded in metadata / cache tag    */
} MjEmitPolicy;

/* Emit/load using an explicit policy. tag must already include the policy
 * identity (see mj_emit_policy_tag). */
int mj_emit_dll_ex(const char *c_source, const char *entry_symbol,
                   const char *cache_dir, const char *tag,
                   const MjEmitPolicy *pol,
                   void **entry_out, char *dll_path, size_t dll_path_sz,
                   char *err, size_t errsz);

/* Policy for a tier value (tier*2 scale). Never returns NULL. */
const MjEmitPolicy *mj_emit_policy_for_tier(int tier);

/* Stable id of a policy, to be mixed into an artifact tag. */
uint64_t mj_emit_policy_tag(const MjEmitPolicy *pol);

/*
 * Release the library behind an entry returned by mj_emit_dll.
 * `handle` may be the entry symbol itself (the usual case) or the raw
 * LoadLibraryA/dlopen handle; the association is dropped either way.
 */
void mj_unload(void *handle);

/* Host arch id: 1 = x86_64, 0 = anything else. */
int mj_host_arch(void);

/* Host CPU feature bits: bit0 = AVX2. */
int mj_host_cpu_flags(void);

/* mkdir -p. 0 when the directory exists afterwards, -1 on error. */
int mj_mkdir_p(const char *path);

/* Run argv[0] (searched in PATH) with stderr captured to logpath.
 * 0 on success. Used by the C99 emit path and the cache tests. */
int mj_spawn_capture(char *const argv[], const char *logpath);

/* Resolve a symbol name to its address in the host engine; NULL = unknown. */
typedef void *(*MjSymbolResolver)(const char *name, void *opaque);

/*
 * Load a RAW payload (MBCD_KIND_RAW): copy `code` into executable memory,
 * resolve the relocation table and patch it, then return `code + entry_off`
 * as the callable entry. Free it with mj_unload(entry).
 *
 * Each relocation is 16 bytes, little-endian: { u32 off; u32 type; u32 sym;
 * u32 addend; }. type 0 = ABS32 (value = addr + addend), type 1 = REL32
 * (value = addr + addend - (base + off + 4), i.e. relative to the end of the
 * patched field). `sym` indexes `symbols`, resolved through `resolve`.
 *
 * Returns NULL on failure with the reason in err.
 */
void *mj_load_raw(const void *code, size_t code_len,
                  const void *reloc, size_t reloc_len,
                  const char *const *symbols, int nsymbols,
                  MjSymbolResolver resolve, void *opaque,
                  size_t entry_off, char *err, size_t errsz);

#ifdef __cplusplus
}
#endif
#endif /* MJ_EMIT_H */
