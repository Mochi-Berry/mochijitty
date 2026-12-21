/*
 * mj_llvm.h - MochiLLVM tier (1.5): an in-process LLVM JIT for an affine
 * loop block.
 *
 * Replaces the old "tier 3 = gcc with generic flags" placeholder with a
 * genuine JIT: the loop body is emitted as LLVM IR and lowered at load time,
 * with no external C compiler involved.
 *
 * The result is callable through the same flat ABI as every other tier:
 *
 *     long long (*)(long long *args, int nargs)
 *
 * where `args` holds the block's state fields in field order (same as the
 * compiled tiers). `nargs` is ignored; the signature is kept for drop-in
 * compatibility with mj_engine.
 *
 * The returned pointer is always NULL on failure (with a message in err),
 * never a partially-built function; mj_llvm_available() is the cheap check
 * for whether the host can run this tier at all.
 */
#ifndef MJ_LLVM_H
#define MJ_LLVM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 1 if LLVM ORC LLJIT is available and works on this host. Returns 0 (never
 * crashes) on any failure - missing DLL, missing symbol, or an IR build
 * error - so callers can fall back cleanly. */
int mj_llvm_available(void);

void *mj_llvm_compile_affine(unsigned long long start,
                             unsigned long long k,
                             int strict,
                             int idx_field,
                             int acc_field,
                             int bound_field,
                             int nfields,
                             char *err, size_t errsz);

/* Tear down. Safe to call without prior compiles. */
void mj_llvm_shutdown(void);

#ifdef __cplusplus
}
#endif
#endif /* MJ_LLVM_H */
