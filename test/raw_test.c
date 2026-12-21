/*
 * raw_test.c - RAW payload loading with relocations (no OS loader).
 *
 * 1. Executable check: hand-assembled x86-64 "mov eax,42; ret" runs.
 * 2. Relocation check: "call rel32; ret" is patched for a host symbol. The
 *    patched displacement is read back and compared with the expected
 *    rel32 - the call is not executed because heap and image can be more
 *    than 2 GB apart, which a rel32 cannot reach.
 * 3. Bad inputs are rejected with an error, never executed.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mj_emit.h"

static int fails;

static int answer(void) { return 42; }

static void *resolve(const char *name, void *opaque)
{
    union { int (*fn)(void); void *p; } u;
    (void)opaque;
    if (strcmp(name, "answer") != 0) return NULL;
    u.fn = answer;
    return u.p;
}

struct reloc { uint32_t off, type, sym, addend; };

int main(void)
{
    /* mov eax, 42; ret */
    static const unsigned char ret42[] = { 0xB8, 42, 0, 0, 0, 0xC3 };
    /* call rel32; ret */
    static const unsigned char call_rel[] = { 0xE8, 0, 0, 0, 0, 0xC3 };
    struct reloc rel = { 1, 1, 0, 0 };          /* REL32 at the call operand */
    const char *syms[] = { "answer" };
    char err[256] = {0};
    union { void *p; int (*fn)(void); } u;

    u.p = mj_load_raw(ret42, sizeof ret42, NULL, 0, NULL, 0, NULL, NULL,
                      0, err, sizeof err);
    if (!u.p) {
        printf("FAIL raw exec load: %s\n", err[0] ? err : "?");
        fails++;
    } else {
        int got = u.fn();
        if (got == 42) printf("PASS raw code executes\n");
        else { printf("FAIL raw code: got %d, want 42\n", got); fails++; }
        mj_unload(u.p);
    }

    u.p = mj_load_raw(call_rel, sizeof call_rel, &rel, sizeof rel, syms, 1,
                      resolve, NULL, 0, err, sizeof err);
    if (!u.p) {
        printf("FAIL raw reloc load: %s\n", err[0] ? err : "?");
        fails++;
    } else {
        uint32_t patch = 0;
        uint32_t want = (uint32_t)((intptr_t)answer - ((intptr_t)u.p + 5));
        memcpy(&patch, (unsigned char *)u.p + 1, 4);
        if (patch == want) printf("PASS REL32 relocation patched\n");
        else { printf("FAIL REL32: got %08x want %08x\n", patch, want); fails++; }
        mj_unload(u.p);
    }

    /* Unknown symbol must fail cleanly, not execute garbage. */
    err[0] = 0;
    u.p = mj_load_raw(call_rel, sizeof call_rel, &rel, sizeof rel, syms, 1,
                      NULL, NULL, 0, err, sizeof err);
    if (u.p == NULL && strstr(err, "symbol") != NULL)
        printf("PASS missing resolver is rejected\n");
    else { printf("FAIL missing resolver: %p %s\n", u.p, err); fails++; }

    /* Relocation pointing outside the code must be rejected. */
    rel.off = 100;
    err[0] = 0;
    u.p = mj_load_raw(call_rel, sizeof call_rel, &rel, sizeof rel, syms, 1,
                      resolve, NULL, 0, err, sizeof err);
    if (u.p == NULL && strstr(err, "range") != NULL)
        printf("PASS out-of-range relocation is rejected\n");
    else { printf("FAIL out-of-range relocation: %p %s\n", u.p, err); fails++; }

    if (fails) { printf("%d RAW CHECK(S) FAILED\n", fails); return 1; }
    printf("ALL RAW TESTS PASSED\n");
    return 0;
}
