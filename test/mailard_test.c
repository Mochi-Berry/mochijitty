/*
 * mailard_test.c - assert-based checks for the mj_mailard bridge.
 *
 * Documented behaviour for a malformed annotation: `@mailard.tier = x`
 * still parses (Mailard never rejects a .mbcc) and the invalid number
 * keeps the default tier 2.
 */
#include "mj_mailard.h"
#include "mochijitty.h"

#include <stdio.h>
#include <string.h>

static int fails;

#define CHECK(cond, msg)                                   \
    do {                                                   \
        if (cond) {                                        \
            printf("PASS %s\n", msg);                       \
        } else {                                           \
            printf("FAIL %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            fails++;                                       \
        }                                                  \
    } while (0)

int main(void) {
    static const char *sample =
        "// @mailard.tier = 3\n"
        "// @mailard.vectorize = 1\n"
        "// @mailard.entry = \"mj_b1\"\n"
        "long long mj_b1(long long n) { long long s = 0; for (long long i = 1; i <= n; i++) { s += i; } return s; }\n";
    static const char *garbage =
        "// @mailard.tier = x\n";
    MjMailardOut out;
    char err[256];
    int rc;

#ifdef MJ_WITH_MAILARD
    CHECK(mj_mailard_available() == 1, "mailard available when built with MJ_WITH_MAILARD");
#else
    CHECK(mj_mailard_available() == 0, "mailard unavailable without MJ_WITH_MAILARD");
#endif

    err[0] = 0;
    rc = mj_mailard_parse(sample, strlen(sample), &out, err, sizeof err);
    CHECK(rc == MJ_OK, "sample .mbcc parses");
    if (rc == MJ_OK) {
        CHECK(out.tier == 3, "tier == 3");
        CHECK(out.vectorize == 1, "vectorize == 1");
        CHECK(strcmp(out.entry, "mj_b1") == 0, "entry == mj_b1");
        CHECK(out.mlir && out.mlir[0], "mlir non-empty");
        CHECK(out.mlir && (strstr(out.mlir, "for") || strstr(out.mlir, "s")),
              "mlir contains loop body token");
        CHECK(out.c99 && out.c99[0], "c99 non-empty");
        CHECK(out.c99 && strstr(out.c99, "mj_b1"), "c99 contains mj_b1");
        CHECK(out.nops > 0, "nops > 0");
        printf("  mlir: %s", out.mlir);
        mj_mailard_free(&out);
        CHECK(out.mlir == NULL && out.c99 == NULL, "free clears pointers");
    }

    err[0] = 0;
    rc = mj_mailard_parse(garbage, strlen(garbage), &out, err, sizeof err);
    CHECK(rc == MJ_OK, "garbage tier still parses (Mailard accepts any .mbcc)");
    if (rc == MJ_OK) {
        CHECK(out.tier == 2, "invalid tier keeps default 2");
        CHECK(out.entry[0] == 0, "entry empty without annotation");
        mj_mailard_free(&out);
    }

    if (fails) {
        printf("%d MAILARD TEST(S) FAILED\n", fails);
        return 1;
    }
    printf("ALL MAILARD TESTS PASSED\n");
    return 0;
}
