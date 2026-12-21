/*
 * tier_test.c - the tier table must be behaviour, not labels.
 *
 * Checks three things the tier number alone cannot tell you:
 *   1. only the defined values are accepted (the scale is tier*2, so 1/5/7/9
 *      sit in the gaps and must be rejected);
 *   2. every tier maps to a distinct compilation policy;
 *   3. the policy is what actually reaches the compiler (-O0 baseline,
 *      vector flags for the VectorJet tiers) and it changes the artifact tag.
 */
#include <stdio.h>
#include <string.h>
#include "mochijitty.h"
#include "mj_emit.h"
static int fails;
#define CHECK(c,n) do{ if(c) printf("PASS %s\n",n); else {printf("FAIL %s\n",n); fails++;} }while(0)
int main(void){
    static const int tiers[] = {0,2,3,4,6,8,10,12,14};
    const int ntiers = (int)(sizeof tiers / sizeof tiers[0]);
    int i, j;
    CHECK(mj_tier_valid(0) && mj_tier_valid(14), "valid tiers accepted");
    CHECK(!mj_tier_valid(1) && !mj_tier_valid(5) && !mj_tier_valid(7) &&
          !mj_tier_valid(9) && !mj_tier_valid(11) && !mj_tier_valid(13),
          "gap values rejected (not contiguous)");
    CHECK(!mj_tier_valid(15) && !mj_tier_valid(-2), "out of range rejected");
    /* the tier table names must match the requested layout */
    CHECK(strstr(mj_tier_name(0), "MochiLLI") != NULL, "tier 0 is MochiLLI");
    CHECK(strstr(mj_tier_name(2), "VectorJet") != NULL, "tier 1 is VectorJet1");
    CHECK(strstr(mj_tier_name(3), "LLVM") != NULL, "tier 1.5 is LLVM");
    CHECK(strstr(mj_tier_name(4), "VectorJet(2)") != NULL, "tier 2 is VectorJet2 (LLVM vector policy)");
    CHECK(strstr(mj_tier_name(6), "VectorJet(3)") != NULL, "tier 3 is VectorJet3");
    CHECK(strstr(mj_tier_name(8), "MochiTurboJ") != NULL, "tier 4 is MochiTurboJ");
    CHECK(strstr(mj_tier_name(10), "TurboJet") != NULL, "tier 5 is TurboJet");
    CHECK(strstr(mj_tier_name(12), "MochiTurboJ-PGO") != NULL, "tier 6 is MochiTurboJ-PGO");
    CHECK(strstr(mj_tier_name(14), "MochiAuto") != NULL, "tier 7 is MochiAuto");
    /* internal vs external .mbcd storage split */
    CHECK(mj_tier_internal(0) && !mj_tier_external(0), "tier 0 MochiLLI is internal");
    CHECK(mj_tier_internal(2) && !mj_tier_external(2), "tier 1 VectorJet1 is internal");
    CHECK(mj_tier_internal(3) && !mj_tier_external(3), "tier 1.5 LLVM is internal");
    CHECK(mj_tier_external(4) && !mj_tier_internal(4), "tier 2 VectorJet2 is external (.mbcd)");
    CHECK(mj_tier_external(6) && !mj_tier_internal(6), "tier 3 VectorJet3 is external (.mbcd)");
    CHECK(mj_tier_external(8) && !mj_tier_internal(8), "tier 4 MochiTurboJ is external (.mbcd)");
    CHECK(mj_tier_external(10) && !mj_tier_internal(10), "tier 5 TurboJet is external (.mbcd)");
    CHECK(mj_tier_external(12) && !mj_tier_internal(12), "tier 6 MochiTurboJ-PGO is external (.mbcd)");
    CHECK(!mj_tier_external(14) && !mj_tier_internal(14), "tier 7 MochiAuto is policy only");
    CHECK(strcmp(mj_tier_storage(0), "internal") == 0 &&
          strcmp(mj_tier_storage(6), "external") == 0 &&
          strcmp(mj_tier_storage(14), "policy") == 0, "tier_storage strings");
    /* every tier has a distinct policy identity */
    for (i = 0; i < ntiers; i++) {
        for (j = i+1; j < ntiers; j++) {
            const MjEmitPolicy *a = mj_emit_policy_for_tier(tiers[i]);
            const MjEmitPolicy *b = mj_emit_policy_for_tier(tiers[j]);
            if (a->opt == b->opt && strcmp(a->name,b->name)==0) {
                printf("FAIL tiers %d and %d share policy %s\n", tiers[i], tiers[j], a->name);
                fails++; return 1;
            }
        }
    }
    printf("PASS all %d tiers have a distinct policy\n", ntiers);
    /* MochiLLI must be the unoptimised baseline, vector tiers must vectorise */
    CHECK(strcmp(mj_emit_policy_for_tier(0)->opt, "-O0") == 0, "tier0 uses -O0");
    CHECK(strcmp(mj_emit_policy_for_tier(2)->opt, "-O3") == 0, "tier1 uses -O3");
    CHECK(mj_emit_policy_for_tier(2)->n_extra >= 2, "VectorJet passes vector flags");
    CHECK(mj_emit_policy_for_tier(6)->n_extra >= 3, "VectorJet(3) passes vector flags");
    CHECK(mj_emit_policy_for_tier(12)->n_extra >= 3, "MochiTurboJ-PGO passes aggressive flags");
    CHECK(mj_emit_policy_tag(mj_emit_policy_for_tier(0)) !=
          mj_emit_policy_tag(mj_emit_policy_for_tier(2)), "policy tags differ");
    if (fails) { printf("%d FAILED\n", fails); return 1; }
    printf("ALL TIER POLICY TESTS PASSED\n");
    return 0;
}
