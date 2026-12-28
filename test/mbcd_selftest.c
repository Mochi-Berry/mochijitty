/*
 * mbcd_selftest.c - assert-based self-check for the MBCD v1 container.
 * No framework: prints PASS <name> per check, ALL MBCD TESTS PASSED at the end.
 */
#include "mbcd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#define make_dir(p) _mkdir(p)
#else
#include <sys/stat.h>
#define make_dir(p) mkdir((p), 0755)
#endif

static int fails;

#define CHECK(cond, name)                                  \
    do {                                                   \
        if (cond) {                                        \
            printf("PASS %s\n", name);                     \
        } else {                                           \
            printf("FAIL %s\n", name);                     \
            fails++;                                       \
        }                                                  \
    } while (0)

static const unsigned char CODE_A[] = {
    0x55, 0x48, 0x89, 0xe5, 0x90, 0x90, 0xc3, 0xcc,
    0x01, 0x02, 0x03, 0x04, 0xaa, 0xbb, 0xcc, 0xdd,
    0x11, 0x22, 0x33, 0x44
};
static const unsigned char CODE_B[] = {
    0x0f, 0x1f, 0x44, 0x00, 0x00, 0x66, 0x0f, 0x1f,
    0x84, 0x00, 0x00, 0x00, 0x00, 0x00, 0x48, 0x8b,
    0x05, 0xde, 0xad, 0xbe, 0xef, 0xc3, 0x90, 0x90,
    0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
    0x90
};
static const unsigned char CODE_C[] = {
    'M', 'Z', 0x90, 0x00, 0x03, 0x00, 0x00, 0x00,
    0x04, 0x00, 0x00, 0x00, 0xff, 0xff, 0x00, 0x00
};
static const unsigned char CODE_D[] = {
    0xc3, 0xcc, 0xcc, 0xcc, 0xc3, 0x90, 0x5d, 0xc3
};

static uint32_t reloc_records[8] = {
    3u, 1u, 0u, 0u,      /* off 3, REL32, sym 0 */
    12u, 0u, 1u, 0x10u   /* off 12, ABS32, sym 1, addend 0x10 */
};

static const char META_B[] = "{\"entry\":\"mj_b7_t2\",\"symbols\":[\"mbjs_NewInt32\"]}";
static const char META_C[] = "{\"entry\":\"mj_loop_3\"}";

static uint64_t ref_fnv1a(const void *data, size_t len)
{
    const unsigned char *p = data;
    uint64_t h = 0xcbf29ce484222325ULL;
    size_t i;
    for (i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

static int count_cb(const MbcdEntry *e, void *ud)
{
    (void)e;
    (*(uint32_t *)ud)++;
    return 0;
}

int main(void)
{
    static char dirbuf[1024], pathbuf[1088];
    const char *base = getenv("MJ_TEST_CACHE_DIR");
    const char *dir, *path;
    if (!base || !*base) base = getenv("TMPDIR");
    if (!base || !*base) base = getenv("TEMP");
    if (!base || !*base) base = "bin";
    snprintf(dirbuf, sizeof dirbuf, "%s/mochijitty-test", base);
    snprintf(pathbuf, sizeof pathbuf, "%s/mbcd_selftest.mbcd", dirbuf);
    dir = dirbuf; path = pathbuf;
    char err[256];
    Mbcd *m;
    MbcdEntry e, e2, out;
    uint64_t h_sum = mbcd_hash("sum", 3);
    uint64_t h_loop = mbcd_hash("loop", 4);
    uint64_t h_load = mbcd_hash("load", 4);
    uint32_t seen = 0;
    uint32_t code_off_a;

    make_dir(dir);

    /* ---- create + put ---- */
    err[0] = 0;
    m = mbcd_create(path, MBCD_ARCH_X86_64, err, sizeof(err));
    CHECK(m != NULL, "create");
    CHECK(mbcd_arch(m) == MBCD_ARCH_X86_64, "create arch stored");
    CHECK(mbcd_count(m) == 0, "create count 0");
    CHECK(mbcd_build_id(m) == 0, "create build_id 0");

    memset(&e, 0, sizeof(e));
    e.fn_hash = h_sum;
    e.block_id = 0;
    e.tier = 1;
    e.kind = MBCD_KIND_RAW;
    e.flags = MBCD_F_AVX2;
    e.cpu_features = 0x2;
    CHECK(mbcd_put(m, &e, CODE_A, sizeof(CODE_A), NULL, 0, NULL) == 0,
          "put A raw/meta-null");
    CHECK(e.code_len == sizeof(CODE_A), "put A code_len filled");
    CHECK(e.crc32 != 0, "put A crc filled");

    memset(&e2, 0, sizeof(e2));
    e2.fn_hash = h_loop;
    e2.block_id = 7;
    e2.tier = 2;
    e2.kind = MBCD_KIND_RAW;
    e2.cpu_features = 0x1;
    CHECK(mbcd_put(m, &e2, CODE_B, sizeof(CODE_B),
                   reloc_records, sizeof(reloc_records), META_B) == 0,
          "put B reloc+meta");
    CHECK(e2.reloc_len == sizeof(reloc_records), "put B reloc_len filled");
    CHECK(e2.meta_len == strlen(META_B), "put B meta_len excludes NUL");

    memset(&e, 0, sizeof(e));
    e.fn_hash = h_load;
    e.block_id = 0;
    e.tier = 0;
    e.kind = MBCD_KIND_DLL;
    CHECK(mbcd_put(m, &e, CODE_C, sizeof(CODE_C), NULL, 0, META_C) == 0,
          "put C dll");

    /* zero-length code rejected */
    memset(&e, 0, sizeof(e));
    e.fn_hash = 0xdeadbeefULL;
    CHECK(mbcd_put(m, &e, CODE_A, 0, NULL, 0, NULL) == -1, "put zero-length code rejected");
    CHECK(mbcd_count(m) == 3, "count 3 after rejected put");

    /* ---- shadowing: same key as B, later entry wins ---- */
    memset(&e, 0, sizeof(e));
    e.fn_hash = h_loop;
    e.block_id = 7;
    e.tier = 2;
    e.kind = MBCD_KIND_RAW;
    CHECK(mbcd_put(m, &e, CODE_D, sizeof(CODE_D), NULL, 0, NULL) == 0,
          "put D shadowing B");
    CHECK(mbcd_count(m) == 4, "count 4 after shadow put");

    CHECK(mbcd_verify(m, err, sizeof(err)) == 0, "verify in-memory OK");
    CHECK(mbcd_iterate(m, count_cb, &seen) == 0 && seen == 4, "iterate 4 entries");

    CHECK(mbcd_close(m) == 0, "close writes file");

    /* ---- reopen ---- */
    err[0] = 0;
    m = mbcd_open(path, err, sizeof(err));
    CHECK(m != NULL, "reopen");
    CHECK(mbcd_count(m) == 4, "reopen count 4");
    CHECK(mbcd_arch(m) == MBCD_ARCH_X86_64, "reopen arch");

    CHECK(mbcd_find(m, h_sum, 0, 1, &out) == 0, "find A");
    CHECK(out.code_len == sizeof(CODE_A), "find A code_len");
    CHECK(mbcd_find(m, h_loop, 7, 2, &out) == 0, "find shadowed key");
    CHECK(out.code_len == sizeof(CODE_D), "shadowing: last entry wins");
    CHECK(mbcd_find(m, h_load, 0, 0, &out) == 0, "find C");
    CHECK(out.kind == MBCD_KIND_DLL, "find C kind DLL");
    CHECK(out.meta_len == strlen(META_C), "find C meta_len");
    CHECK(mbcd_find(m, h_load, 0, 1, &out) == -1, "find wrong tier misses");
    CHECK(mbcd_find(m, 0x1234ULL, 0, 0, &out) == -1, "find unknown key misses");

    /* ---- slicing one block ---- */
    {
        const void *code = NULL;
        size_t code_len = 0;
        const char *meta = NULL;
        CHECK(mbcd_slice(m, h_sum, 0, 1, &code, &code_len, &meta) == 0, "slice A");
        CHECK(code_len == sizeof(CODE_A) && memcmp(code, CODE_A, code_len) == 0,
              "slice A code bytes match");
        CHECK(meta != NULL && meta[0] == '\0', "slice A NULL meta -> empty string");
        code = NULL;
        meta = NULL;
        CHECK(mbcd_slice(m, h_load, 0, 0, &code, &code_len, &meta) == 0, "slice C independently");
        CHECK(code_len == sizeof(CODE_C) && memcmp(code, CODE_C, code_len) == 0,
              "slice C code bytes match");
        CHECK(meta != NULL && strcmp(meta, META_C) == 0, "slice C meta NUL-terminated");
        CHECK(memcmp(code, CODE_A, sizeof(CODE_A) < code_len ? sizeof(CODE_A) : code_len) != 0,
              "slice C does not need A's payload");
        code = NULL;
        CHECK(mbcd_slice(m, h_loop, 7, 2, &code, &code_len, &meta) == 0, "slice shadowed key");
        CHECK(code_len == sizeof(CODE_D) && memcmp(code, CODE_D, code_len) == 0,
              "slice shadowed bytes are D");
    }

    /* ---- verify OK, then corrupt one code byte ---- */
    err[0] = 0;
    CHECK(mbcd_verify(m, err, sizeof(err)) == 0, "verify reopened OK");

    CHECK(mbcd_find(m, h_sum, 0, 1, &out) == 0, "find A for corruption");
    code_off_a = out.code_off;

    /* read-only file rejects put */
    memset(&e, 0, sizeof(e));
    e.fn_hash = 1;
    CHECK(mbcd_put(m, &e, CODE_A, sizeof(CODE_A), NULL, 0, NULL) == -1,
          "put on read-only rejected");

    CHECK(mbcd_close(m) == 0, "close reopened");

    {
        FILE *f = fopen(path, "r+b");
        unsigned char b;
        CHECK(f != NULL, "open file for corruption");
        if (f) {
            fseek(f, (long)code_off_a + 5, SEEK_SET);
            CHECK(fread(&b, 1, 1, f) == 1, "read code byte");
            b ^= 0xFF;
            fseek(f, (long)code_off_a + 5, SEEK_SET);
            CHECK(fwrite(&b, 1, 1, f) == 1, "write corrupted code byte");
            fclose(f);
        }
    }

    err[0] = 0;
    m = mbcd_open(path, err, sizeof(err));
    CHECK(m != NULL, "reopen after corruption");
    CHECK(mbcd_verify(m, err, sizeof(err)) == -1, "verify fails on corrupted code");
    CHECK(mbcd_close(m) == 0, "close after corruption");

    /* ---- hash stability ---- */
    CHECK(mbcd_hash("hello", 5) == ref_fnv1a("hello", 5), "hash matches FNV-1a reference");
    CHECK(mbcd_hash("hello", 5) == mbcd_hash("hello", 5), "hash stable across calls");
    CHECK(mbcd_hash("hello", 5) != mbcd_hash("hellp", 5), "hash differs for different data");
    CHECK(mbcd_hash("", 0) == 0xcbf29ce484222325ULL, "hash of empty is FNV offset basis");

    remove(path);

    if (fails) {
        printf("%d CHECK(S) FAILED\n", fails);
        return 1;
    }
    printf("ALL MBCD TESTS PASSED\n");
    return 0;
}
