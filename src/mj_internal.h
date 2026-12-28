/*
 * mj_internal.h - shared state between mochijitty C translation units.
 * Not installed; tests include it with -Isrc when they need the engine layout.
 */
#ifndef MJ_INTERNAL_H
#define MJ_INTERNAL_H

#include "mochijitty.h"

#include <string.h>

/* tcc's msvcrt headers have no strtok_r; MinGW and POSIX do. */
#if defined(_WIN32) && defined(__TINYC__)
static char *mj_strtok_r(char *str, const char *delim, char **save) {
    char *start = str ? str : *save;
    char *end;
    if (!start) return NULL;
    start += strspn(start, delim);
    if (!*start) { *save = NULL; return NULL; }
    end = start + strcspn(start, delim);
    if (*end) { *end = 0; *save = end + 1; } else *save = NULL;
    return start;
}
#define strtok_r mj_strtok_r
#endif

#define MJ_MAX_BLOCKS 512
#define MJ_PATH_MAX   1024

/* mj_load.c: C compiler for the C99 path (MJ_CC, tcc, gcc). */
const char *mj_cc_default(void);
const char *mj_default_cache_dir(void);

typedef struct MjLoaded {
    uint64_t fn_hash;
    int32_t  block_id;
    uint8_t  tier;
    uint8_t  kind;
    uint16_t flags;
    uint32_t cpu_features;
    char     symbol[64];
    char     artifact[MJ_PATH_MAX]; /* dll/so path or raw code file  */
    void    *handle;               /* HMODULE / dlopen handle      */
    void    *entry;
    char     meta[512];
} MjLoaded;

struct MjEngine {
    MjOptions opt;
    int       arch;                /* resolved MbcdArch           */
    MjLoaded  blocks[MJ_MAX_BLOCKS];
    int       nblocks;
    /* Warm-path last-hit memo: tier-up/compile requests repeat the same
     * (fn_hash, block, tier) key; blocks are append-only so the index
     * stays valid for the engine lifetime. -1 = empty. */
    int       memo_idx;
    uint64_t  memo_hash;
    int32_t   memo_block;
    int       memo_tier;
    char      cache_dir[MJ_PATH_MAX];
    char      last_error[256];
};

/* mj_cache.c */
int  mj_engine_arch(MjEngine *e);
int  mj_engine_find(MjEngine *e, uint64_t fn_hash, int block_id, int tier);

#endif /* MJ_INTERNAL_H */
