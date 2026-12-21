/*
 * mj_mailard.h - mochijitty bridge to the Mailard C API.
 *
 * Parses a .mbcc slice (C99 body + `// @mailard.*` annotations), runs the
 * Mailard passes and returns MLIR text + C99 text ready for the tier 2/3
 * codegen path. See docs/DESIGN.md §5 and §7.
 */
#ifndef MJ_MAILARD_H
#define MJ_MAILARD_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MjMailardOut {
    int    tier;            /* @mailard.tier, default 2 */
    int    vectorize;       /* @mailard.vectorize, default 0 */
    size_t nops;
    char   entry[128];      /* @mailard.entry or "" */
    char  *mlir;            /* malloc'd, NUL-terminated */
    char  *c99;             /* malloc'd, NUL-terminated */
} MjMailardOut;

/* Parse + optimize + emit one .mbcc slice. Returns MJ_OK (0), MJ_ERR (-1)
 * or MJ_UNSUPPORTED (-2, built without MJ_WITH_MAILARD). On error `err`
 * carries the message when errsz > 0. */
int  mj_mailard_parse(const char *mbcc_src, size_t len, MjMailardOut *out,
                     char *err, size_t errsz);

/* Release the emitted strings (out itself is caller-owned). */
void mj_mailard_free(MjMailardOut *out);

/* 1 when built with MJ_WITH_MAILARD, else 0. */
int  mj_mailard_available(void);

#ifdef __cplusplus
}
#endif

#endif /* MJ_MAILARD_H */
