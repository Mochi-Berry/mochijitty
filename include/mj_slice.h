/*
 * mj_slice.h - block scanner + slice extraction (mochijitty).
 *
 * A block is the function entry (0) or one loop body (for/while/do-while),
 * numbered in source order. mj_extract_slice turns ONE loop block into a
 * self-contained C99 function with the mj_st_<id> / mj_b<id> ABI.
 */
#ifndef MJ_SLICE_H
#define MJ_SLICE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fill ids with block ids (ids[0] = 0 = entry, ids[k] = k per loop) and return
 * the block count (>= 1), or MJ_ERR (err filled). Up to `max` ids are written;
 * the returned count may exceed max when the table is too small. */
int mj_scan_blocks(const char *src, int *ids, int max, char *err,
                   size_t errsz);

/* Extract loop block `block_id` as a standalone C99 function:
 *   struct mj_st_<id> { long long <name>; ... };
 *   long long mj_b<id>(struct mj_st_<id> *st);
 * Returns MJ_OK, MJ_ERR (buffer/bad args) or MJ_UNSUPPORTED (no such loop).
 * The field set is a coarse live-in/live-out set: every identifier used by
 * the loop text, no liveness analysis in v0. */
int mj_extract_slice(const char *src, int block_id, char *out, size_t out_sz,
                     char *err, size_t errsz);

/*
 * Affine-loop recogniser, exposed so tier 0 (MochiLLI) can EXECUTE a block
 * without invoking a C compiler at all.
 *
 * Recognises exactly
 *     for (i = start; i <= bound | i < bound; i++) { acc = acc * k + i; }
 * and reports the parameters. Returns 1 on a match, 0 otherwise. The caller
 * is expected to have checked that `idx`/`acc`/`bound` are real fields of the
 * block; names that cannot be resolved are reported through the out params
 * and the caller decides.
 */
typedef struct MjAffineLoop {
    char idx[64];      /* induction variable name      */
    char acc[64];      /* accumulator name             */
    char bound[64];    /* loop bound name              */
    unsigned long long start;
    unsigned long long k;
    int  strict;       /* 1 = `i < bound`, 0 = `i <= bound` */
} MjAffineLoop;

int mj_detect_affine(const char *src, int block_id, MjAffineLoop *out);

#ifdef __cplusplus
}
#endif
#endif /* MJ_SLICE_H */
