/*
 * mbcd.c - MochiBerry Bytecode Cache Dictionary (.mbcd) v1.
 *
 * In-memory image of the whole file: 64-byte header, fixed-capacity index,
 * append-only data area. See docs/MBCD-FORMAT.md.
 */
#include "mbcd.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  include <direct.h>
#else
#  include <sys/stat.h>
#  include <sys/types.h>
#endif

/*
 * Create the directories leading up to `path`. A dictionary is often the
 * first thing written into a fresh cache dir, and fopen() will not make the
 * parents itself, so a clean checkout used to fail with a NULL FILE here.
 * Best effort: if the directory already exists, or cannot be created, we let
 * the following fopen() report the real error.
 */
static int mbcd_mkdir_one(const char *p)
{
#ifdef _WIN32
    return _mkdir(p);
#else
    return mkdir(p, 0777);
#endif
}

static void mbcd_mkdir_parents(const char *path)
{
    char tmp[1024];
    size_t n, i;

    if (!path) return;
    n = strlen(path);
    if (n == 0 || n >= sizeof tmp) return;
    memcpy(tmp, path, n + 1);

    for (i = 1; i < n; i++) {
        if (tmp[i] != '/' && tmp[i] != '\\') continue;
        if (tmp[i - 1] == ':') continue;          /* keep "C:" intact */
        tmp[i] = 0;
        if (mbcd_mkdir_one(tmp) != 0 && errno != EEXIST) return;
        tmp[i] = path[i];
    }
}

/* Structured-header field offsets, relative to the MBCD_BANNER base.
 * Magic is 5 bytes ("MBCD1"), so everything after 0 shifts by 1 from v1. */
enum {
    H_MAGIC = 0, H_VERSION = 5, H_HDRSIZE = 7, H_ARCH = 9, H_FLAGS = 13,
    H_BUILD = 17, H_INDEX_OFF = 25, H_COUNT = 33, H_CAP = 37,
    H_DATA_OFF = 41, H_DATA_END = 49, H_CRC = 57
};

/* All absolute offsets in the file: the banner sits at 0, the structured
 * header at MBCD_BANNER, the index at MBCD_INDEX_OFF. */
#define HBASE MBCD_BANNER

/* Index entry field offsets, relative to the entry start. */
enum {
    I_FN = 0, I_BLOCK = 8, I_TIER = 12, I_KIND = 13, I_FLAGS = 14, I_CPU = 16,
    I_CODE_OFF = 20, I_CODE_LEN = 24, I_RELOC_OFF = 28, I_RELOC_LEN = 32,
    I_META_OFF = 36, I_META_LEN = 40, I_CRC = 44
};

struct Mbcd {
    char    *path;
    uint8_t *buf;
    size_t   size;      /* allocated bytes */
    size_t   file_size; /* valid bytes (data_end for a created file) */
    size_t   data_off;
    size_t   data_end;
    uint32_t count;
    uint32_t cap;
    uint32_t arch;
    uint32_t flags;
    uint64_t build_id;
    int      readonly;
};
/* Arch names for the banner, so the 128-byte line is readable text. */
static const char *arch_banner_name(uint32_t arch)
{
    switch (arch) {
    case MBCD_ARCH_X86_64:  return "x86_64";
    case MBCD_ARCH_AARCH64: return "aarch64";
    case MBCD_ARCH_RISCV64: return "riscv64";
    case MBCD_ARCH_ARM:     return "arm";
    default:                return "unknown";
    }
}

/* Rewrite the 128-byte ASCII banner so head/hexdump/file show the file.
 * NUL-padded; line 1 is the identity stamp, line 2 the facts. */
static void banner_sync(Mbcd *m)
{
    char tmp[MBCD_BANNER];
    int n;
    memset(tmp, 0, sizeof tmp);
    n = snprintf(tmp, sizeof tmp,
                 "MBCD1 - MochiBerry Cache Dictionary v2\n"
                 "arch=%s flags=0x%llx build_id=0x%016llx entries=%u\n",
                 arch_banner_name(m->arch),
                 (unsigned long long)m->flags,
                 (unsigned long long)m->build_id,
                 (unsigned int)m->count);
    if (n < 0) n = 0;
    if (n > (int)sizeof tmp) n = (int)sizeof tmp;
    memcpy(m->buf, tmp, (size_t)n);
    memset(m->buf + n, 0, (size_t)MBCD_BANNER - (size_t)n);
}


/* ---- little-endian accessors ---- */

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | (uint16_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32;
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void wr64(uint8_t *p, uint64_t v)
{
    wr32(p, (uint32_t)v);
    wr32(p + 4, (uint32_t)(v >> 32));
}

/* ---- crc32 (IEEE 802.3, reflected) ---- */

static uint32_t crc32_ieee(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c = 0xFFFFFFFFu;
    size_t i;
    int k;
    for (i = 0; i < len; i++) {
        c ^= p[i];
        for (k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

/* ---- misc helpers ---- */

static size_t align_up(size_t v, size_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

static int fail(char *err, size_t errsz, const char *msg)
{
    if (err && errsz)
        snprintf(err, errsz, "%s", msg);
    return -1;
}

static char *dupstr(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}

static int reserve(Mbcd *m, size_t need)
{
    uint8_t *nb;
    size_t ns;
    if (need <= m->size)
        return 0;
    ns = m->size ? m->size : 256;
    while (ns < need)
        ns *= 2;
    nb = (uint8_t *)realloc(m->buf, ns);
    if (!nb)
        return -1;
    memset(nb + m->size, 0, ns - m->size);
    m->buf = nb;
    m->size = ns;
    return 0;
}

static void entry_read(const uint8_t *p, MbcdEntry *e)
{
    e->fn_hash = rd64(p + I_FN);
    e->block_id = rd32(p + I_BLOCK);
    e->tier = p[I_TIER];
    e->kind = p[I_KIND];
    e->flags = rd16(p + I_FLAGS);
    e->cpu_features = rd32(p + I_CPU);
    e->code_off = rd32(p + I_CODE_OFF);
    e->code_len = rd32(p + I_CODE_LEN);
    e->reloc_off = rd32(p + I_RELOC_OFF);
    e->reloc_len = rd32(p + I_RELOC_LEN);
    e->meta_off = rd32(p + I_META_OFF);
    e->meta_len = rd32(p + I_META_LEN);
    e->crc32 = rd32(p + I_CRC);
}

static void entry_write(uint8_t *p, const MbcdEntry *e)
{
    wr64(p + I_FN, e->fn_hash);
    wr32(p + I_BLOCK, e->block_id);
    p[I_TIER] = e->tier;
    p[I_KIND] = e->kind;
    wr16(p + I_FLAGS, e->flags);
    wr32(p + I_CPU, e->cpu_features);
    wr32(p + I_CODE_OFF, e->code_off);
    wr32(p + I_CODE_LEN, e->code_len);
    wr32(p + I_RELOC_OFF, e->reloc_off);
    wr32(p + I_RELOC_LEN, e->reloc_len);
    wr32(p + I_META_OFF, e->meta_off);
    wr32(p + I_META_LEN, e->meta_len);
    wr32(p + I_CRC, e->crc32);
}

static uint8_t *index_slot(const Mbcd *m, uint32_t i)
{
    return m->buf + MBCD_INDEX_OFF + (size_t)i * MBCD_ENTRY;
}

/* Rewrite the mutable header fields + banner + header crc (covers
 * bytes 128..184, i.e. the structured header minus its own crc). */
static void header_sync(Mbcd *m)
{
    banner_sync(m);
    wr32(m->buf + HBASE + H_COUNT, m->count);
    wr32(m->buf + HBASE + H_CAP, m->cap);
    wr64(m->buf + HBASE + H_DATA_END, (uint64_t)m->data_end);
    wr32(m->buf + HBASE + H_CRC,
         crc32_ieee(m->buf + HBASE, H_CRC));
}

static int check_header(const uint8_t *b, size_t n, char *err, size_t errsz)
{
    uint64_t cap, count, doff, dend;
    const uint8_t *hbp;
    /* banner: 128 readable bytes, identity stamp in the first 5. */
    if (n < MBCD_BANNER)
        return fail(err, errsz, "file shorter than 128-byte banner");
    if (memcmp(b, MBCD_MAGIC, 5) == 0) {
        /* v2 — continue with the structured header checks */
    } else if (memcmp(b, "MBCD", 4) == 0) {
        return fail(err, errsz, "v1 format is too old to reinterpret; re-bake");
    } else {
        return fail(err, errsz, "bad banner magic");
    }
    if (n < MBCD_INDEX_OFF)
        return fail(err, errsz, "file shorter than banner + header (192 bytes)");
    hbp = b + HBASE;
    if (memcmp(hbp, MBCD_MAGIC, 5) != 0)
        return fail(err, errsz, "bad magic in structured header");
    if (rd16(hbp + H_VERSION) != MBCD_VERSION)
        return fail(err, errsz, "unsupported version");
    if (rd16(hbp + H_HDRSIZE) != MBCD_HEADER)
        return fail(err, errsz, "bad header size");
    if (rd64(hbp + H_INDEX_OFF) != MBCD_INDEX_OFF)
        return fail(err, errsz, "bad index_off");
    if (rd32(hbp + H_CRC) != crc32_ieee(hbp, H_CRC))
        return fail(err, errsz, "header crc32 mismatch");
    cap = rd32(hbp + H_CAP);
    count = rd32(hbp + H_COUNT);
    doff = rd64(hbp + H_DATA_OFF);
    dend = rd64(hbp + H_DATA_END);
    if (count > cap)
        return fail(err, errsz, "index_count exceeds index_cap");
    if ((uint64_t)MBCD_INDEX_OFF + cap * MBCD_ENTRY > (uint64_t)n)
        return fail(err, errsz, "index table past end of file");
    if (doff < (uint64_t)MBCD_INDEX_OFF + cap * MBCD_ENTRY)
        return fail(err, errsz, "data_off overlaps index table");
    if ((doff & 63u) != 0)
        return fail(err, errsz, "data_off not 64-byte aligned");
    if (doff > (uint64_t)n || dend > (uint64_t)n || dend < doff)
        return fail(err, errsz, "data bounds out of range");
    return 0;
}

/* ---- public API ---- */

uint64_t mbcd_hash(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = 0xcbf29ce484222325ULL; /* FNV offset basis */
    size_t i;
    for (i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001b3ULL;          /* FNV prime */
    }
    return h;
}

Mbcd *mbcd_open(const char *path, char *err, size_t errsz)
{
    FILE *f;
    long sz;
    size_t n;
    uint8_t *b = NULL;
    Mbcd *m;

    if (!path) {
        fail(err, errsz, "null path");
        return NULL;
    }
    f = fopen(path, "rb");
    if (!f) {
        fail(err, errsz, "cannot open file");
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 0) {
        fclose(f);
        fail(err, errsz, "cannot size file");
        return NULL;
    }
    rewind(f);
    n = (size_t)sz;
    b = (uint8_t *)malloc(n ? n : 1);
    if (!b || (n && fread(b, 1, n, f) != n)) {
        free(b);
        fclose(f);
        fail(err, errsz, "cannot read file");
        return NULL;
    }
    fclose(f);
    if (check_header(b, n, err, errsz) != 0) {
        free(b);
        return NULL;
    }
    m = (Mbcd *)calloc(1, sizeof(*m));
    if (!m) {
        free(b);
        fail(err, errsz, "out of memory");
        return NULL;
    }
    m->path = dupstr(path);
    if (!m->path) {
        free(b);
        free(m);
        fail(err, errsz, "out of memory");
        return NULL;
    }
    m->buf = b;
    m->size = n;
    m->file_size = n;
    m->data_off = (size_t)rd64(b + HBASE + H_DATA_OFF);
    m->data_end = (size_t)rd64(b + HBASE + H_DATA_END);
    m->count = rd32(b + HBASE + H_COUNT);
    m->cap = rd32(b + HBASE + H_CAP);
    m->arch = rd32(b + HBASE + H_ARCH);
    m->flags = rd32(b + HBASE + H_FLAGS);
    m->build_id = rd64(b + HBASE + H_BUILD);
    m->readonly = 1;
    return m;
}

Mbcd *mbcd_create(const char *path, MbcdArch arch, char *err, size_t errsz)
{
    Mbcd *m;

    if (!path) {
        fail(err, errsz, "null path");
        return NULL;
    }
    mbcd_mkdir_parents(path); /* a fresh cache dir must not fail at close */
    m = (Mbcd *)calloc(1, sizeof(*m));
    if (!m) {
        fail(err, errsz, "out of memory");
        return NULL;
    }
    m->path = dupstr(path);
    m->cap = MBCD_DEFAULT_CAP;
    m->arch = (uint32_t)arch;
    m->data_off = align_up((size_t)MBCD_INDEX_OFF + (size_t)m->cap * MBCD_ENTRY, 64);
    m->data_end = m->data_off;
    m->size = m->data_off;
    m->file_size = m->data_off;
    m->buf = (uint8_t *)calloc(1, m->size);
    if (!m->path || !m->buf) {
        free(m->buf);
        free(m->path);
        free(m);
        fail(err, errsz, "out of memory");
        return NULL;
    }
    banner_sync(m);
    memcpy(m->buf + HBASE, MBCD_MAGIC, 5);
    wr16(m->buf + HBASE + H_VERSION, (uint16_t)MBCD_VERSION);
    wr16(m->buf + HBASE + H_HDRSIZE, (uint16_t)MBCD_HEADER);
    wr32(m->buf + HBASE + H_ARCH, m->arch);
    wr64(m->buf + HBASE + H_INDEX_OFF, (uint64_t)MBCD_INDEX_OFF);
    wr64(m->buf + HBASE + H_DATA_OFF, (uint64_t)m->data_off);
    header_sync(m);
    return m;
}

int mbcd_close(Mbcd *m)
{
    int rc = 0;

    if (!m)
        return 0;
    if (!m->readonly) {
        FILE *f;
        header_sync(m);
        f = fopen(m->path, "wb");
        if (!f) {
            rc = -1;
        } else {
            if (fwrite(m->buf, 1, m->data_end, f) != m->data_end)
                rc = -1;
            if (fclose(f) != 0)
                rc = -1;
        }
    }
    free(m->buf);
    free(m->path);
    free(m);
    return rc;
}

int mbcd_put(Mbcd *m, MbcdEntry *e, const void *code, size_t code_len,
             const void *reloc, size_t reloc_len, const char *meta)
{
    size_t code_off, reloc_off = 0, meta_off = 0, meta_len, need, p;

    if (!m || !e || m->readonly)
        return -1;
    if (!code || code_len == 0)
        return -1;
    if (reloc_len && !reloc)
        return -1;
    if (m->count >= m->cap)
        return -1;
    if (code_len > 0xFFFFFFFFu || reloc_len > 0xFFFFFFFFu)
        return -1;
    meta_len = meta ? strlen(meta) : 0;
    if (meta_len > 0xFFFFFFFFu)
        return -1;

    code_off = align_up(m->data_end, 16);
    if (code_off > 0xFFFFFFFFu)
        return -1;
    need = code_off + code_len + reloc_len + (meta_len ? meta_len + 1 : 0);
    if (reserve(m, need) != 0)
        return -1;
    if (code_off > m->data_end)
        memset(m->buf + m->data_end, 0, code_off - m->data_end);
    memcpy(m->buf + code_off, code, code_len);
    p = code_off + code_len;
    if (reloc_len) {
        reloc_off = p;
        memcpy(m->buf + p, reloc, reloc_len);
        p += reloc_len;
    }
    if (meta_len) {
        meta_off = p;
        memcpy(m->buf + p, meta, meta_len);
        m->buf[p + meta_len] = 0;
        p += meta_len + 1;
    }
    m->data_end = p;
    m->file_size = p;

    e->code_off = (uint32_t)code_off;
    e->code_len = (uint32_t)code_len;
    e->reloc_off = (uint32_t)reloc_off;
    e->reloc_len = (uint32_t)reloc_len;
    e->meta_off = (uint32_t)meta_off;
    e->meta_len = (uint32_t)meta_len;
    e->crc32 = crc32_ieee(code, code_len);
    entry_write(index_slot(m, m->count), e);
    m->count++;
    header_sync(m);
    return 0;
}

int mbcd_find(const Mbcd *m, uint64_t fn_hash, uint32_t block_id,
              uint8_t tier, MbcdEntry *out)
{
    uint32_t i;
    int found = -1;

    if (!m || !out)
        return -1;
    for (i = 0; i < m->count; i++) {
        MbcdEntry e;
        entry_read(index_slot(m, i), &e);
        if (e.fn_hash == fn_hash && e.block_id == block_id && e.tier == tier) {
            *out = e;
            found = 0; /* keep scanning: a later entry shadows an earlier one */
        }
    }
    return found;
}

int mbcd_code(const Mbcd *m, const MbcdEntry *e, const void **code,
              size_t *code_len)
{
    if (!m || !e || !code)
        return -1;
    if (e->code_off < m->data_off ||
        (uint64_t)e->code_off + e->code_len > (uint64_t)m->data_end)
        return -1;
    *code = m->buf + e->code_off;
    if (code_len)
        *code_len = e->code_len;
    return 0;
}

int mbcd_meta(const Mbcd *m, const MbcdEntry *e, const char **meta)
{
    if (!m || !e || !meta)
        return -1;
    if (e->meta_len == 0) {
        *meta = "";
        return 0;
    }
    if (e->meta_off < m->data_off ||
        (uint64_t)e->meta_off + e->meta_len > (uint64_t)m->data_end)
        return -1;
    *meta = (const char *)(m->buf + e->meta_off);
    return 0;
}

int mbcd_slice(const Mbcd *m, uint64_t fn_hash, uint32_t block_id,
               uint8_t tier, const void **code, size_t *code_len,
               const char **meta)
{
    MbcdEntry e;

    if (mbcd_find(m, fn_hash, block_id, tier, &e) != 0)
        return -1;
    if (code || code_len) {
        const void *c;
        size_t n;
        if (mbcd_code(m, &e, &c, &n) != 0)
            return -1;
        if (code)
            *code = c;
        if (code_len)
            *code_len = n;
    }
    if (meta) {
        if (e.meta_off &&
            ((uint64_t)e.meta_off + e.meta_len > (uint64_t)m->data_end ||
             e.meta_off < m->data_off))
            return -1;
        *meta = e.meta_off ? (const char *)(m->buf + e.meta_off) : "";
    }
    return 0;
}

int mbcd_verify(const Mbcd *m, char *err, size_t errsz)
{
    uint32_t i;

    if (!m)
        return fail(err, errsz, "null dictionary");
    if (check_header(m->buf, m->file_size, err, errsz) != 0)
        return -1;
    for (i = 0; i < m->count; i++) {
        MbcdEntry e;
        char msg[96];
        entry_read(index_slot(m, i), &e);
        if (e.code_off < m->data_off ||
            (uint64_t)e.code_off + e.code_len > (uint64_t)m->data_end) {
            snprintf(msg, sizeof(msg), "entry %u code out of bounds", i);
            return fail(err, errsz, msg);
        }
        if (e.reloc_len &&
            (e.reloc_off < m->data_off ||
             (uint64_t)e.reloc_off + e.reloc_len > (uint64_t)m->data_end)) {
            snprintf(msg, sizeof(msg), "entry %u reloc out of bounds", i);
            return fail(err, errsz, msg);
        }
        if (e.meta_len &&
            (e.meta_off < m->data_off ||
             (uint64_t)e.meta_off + e.meta_len > (uint64_t)m->data_end)) {
            snprintf(msg, sizeof(msg), "entry %u meta out of bounds", i);
            return fail(err, errsz, msg);
        }
        if (crc32_ieee(m->buf + e.code_off, e.code_len) != e.crc32) {
            snprintf(msg, sizeof(msg), "entry %u code crc32 mismatch", i);
            return fail(err, errsz, msg);
        }
    }
    return 0;
}

uint32_t mbcd_count(const Mbcd *m)
{
    return m ? m->count : 0;
}

MbcdArch mbcd_arch(const Mbcd *m)
{
    return m ? (MbcdArch)m->arch : MBCD_ARCH_NONE;
}

uint64_t mbcd_build_id(const Mbcd *m)
{
    return m ? m->build_id : 0;
}

int mbcd_set_build_id(Mbcd *m, uint64_t build_id)
{
    if (!m) return -1;
    m->build_id = build_id;
    wr64(m->buf + HBASE + H_BUILD, build_id);
    header_sync(m);   /* refresh the header CRC so verify() still passes */
    return 0;
}

int mbcd_iterate(const Mbcd *m, int (*cb)(const MbcdEntry *e, void *ud),
                 void *ud)
{
    uint32_t i;

    if (!m || !cb)
        return -1;
    for (i = 0; i < m->count; i++) {
        MbcdEntry e;
        int r;
        entry_read(index_slot(m, i), &e);
        r = cb(&e, ud);
        if (r)
            return r;
    }
    return 0;
}
