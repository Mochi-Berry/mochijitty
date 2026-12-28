/*
 * mj_llvm.c - LLVM tiers (1.5 and 2): an in-process LLVM JIT for an affine
 * loop block.
 *
 * Replaces the old "tier 3 = gcc with generic flags" placeholder with a
 * genuine JIT: the loop body is emitted as LLVM IR and lowered at load time,
 * with no external C compiler involved.
 *
 * MCJIT is deliberately never used - it access-violates inside LLVM-C.dll on
 * this host. ORC LLJIT is the only path.
 *
 * Everything needed is resolved dynamically with LoadLibraryA+GetProcAddress,
 * so there is no link-time dependency on LLVM and no fixed LLVM version.
 *
 * Symbol names differ across LLVM versions; the ones used here are the LLVM
 * 22 spellings verified against LLVM-C.dll on this host:
 *   LLVMBuildLoad2, LLVMBuildPhi, LLVMBuildInBoundsGEP2, LLVMBuildStore,
 *   LLVMBuildGEP2 is NOT exported - the in-bounds form is.
 */
#include "mj_platform.h"
#include "mj_llvm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The LLVM tier is optional everywhere: the shared library is loaded
 * dynamically (LoadLibrary on Windows, dlopen on Linux/macOS/BSD) and
 * every failure is a clean "tier unavailable", never a build error.
 * MJ_LLVM_LIB overrides the search list. */
#if defined(_WIN32)
#  include <windows.h>
#else
#  include <dlfcn.h>
#endif

typedef void *P;

static void *g_dll;
static int g_init_target_done;

static P gp(const char *n)
{
#if defined(_WIN32)
    return (P)GetProcAddress((HMODULE)g_dll, n);
#else
    return (P)dlsym(g_dll, n);
#endif
}
static int have(const char *n) { return gp(n) != NULL; }

static void dll_unload(void)
{
    if (!g_dll) return;
#if defined(_WIN32)
    FreeLibrary((HMODULE)g_dll);
#else
    dlclose(g_dll);
#endif
    g_dll = NULL;
}

static int dll_try(const char *path)
{
#if defined(_WIN32)
    g_dll = (void *)LoadLibraryA(path);
#else
    g_dll = dlopen(path, RTLD_NOW | RTLD_LOCAL);
#endif
    return g_dll != NULL;
}

static int dll_load(char *err, size_t errsz)
{
    static const char *const candidates[] = {
#if defined(_WIN32)
        "LLVM-C.dll",
        "C:/Program Files/LLVM/bin/LLVM-C.dll",
#elif defined(__APPLE__)
        "libLLVM.dylib",
        "/opt/homebrew/opt/llvm/lib/libLLVM.dylib",
        "/usr/local/opt/llvm/lib/libLLVM.dylib",
        "/opt/local/libexec/llvm/lib/libLLVM.dylib",
#else
        "libLLVM.so",
        "libLLVM-22.so", "libLLVM-21.so", "libLLVM-20.so",
        "libLLVM-19.so", "libLLVM-18.so", "libLLVM-17.so",
        "/usr/lib/llvm/lib/libLLVM.so",
        "/usr/local/lib/libLLVM.so",
#endif
        NULL
    };
    const char *env = getenv("MJ_LLVM_LIB");
    int i;
    if (g_dll) return 1;
    if (env && *env) {
        if (dll_try(env)) return 1;
        if (err && errsz)
            snprintf(err, errsz, "mj_llvm: cannot load MJ_LLVM_LIB=\"%s\"", env);
        return 0;
    }
    for (i = 0; candidates[i]; i++)
        if (dll_try(candidates[i])) return 1;
    if (err && errsz)
        snprintf(err, errsz,
                 "mj_llvm: LLVM shared library not found (set MJ_LLVM_LIB)");
    return 0;
}

/* Native-target registration symbol prefix for this host, or NULL when
 * the LLVM tier has no native backend wired here (clean fallback). */
static const char *llvm_target_prefix(void)
{
#if defined(__x86_64__) || defined(_M_X64)
    return "LLVMInitializeX86";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "LLVMInitializeAArch64";
#else
    return NULL;
#endif
}

static int llvm_init_target(char *err, size_t errsz)
{
    static const char *const suffixes[] = {
        "TargetInfo", "Target", "TargetMC", "AsmPrinter", NULL
    };
    const char *prefix = llvm_target_prefix();
    char name[96];
    int i;
    if (!prefix) {
        if (err && errsz)
            snprintf(err, errsz, "mj_llvm: no native LLVM backend for this arch");
        return 0;
    }
    if (g_init_target_done) return 1;
    for (i = 0; suffixes[i]; i++) {
        void (*fn)(void);
        snprintf(name, sizeof name, "%s%s", prefix, suffixes[i]);
        fn = (void (*)(void))gp(name);
        if (!fn) {
            if (err && errsz)
                snprintf(err, errsz, "mj_llvm: missing symbol %s", name);
            return 0;
        }
        fn();
    }
    g_init_target_done = 1;
    return 1;
}

static void report_orc_error(char *err, size_t errsz, const char *what)
{
    /* LLVMOrcErrorRef -> const char * */
    const char *(*get_msg)(P) = (const char *(*)(P))gp("LLVMGetErrorMessage");
    void (*dispose_msg)(P) = (void (*)(P))gp("LLVMDisposeErrorMessage");
    const char *m = get_msg ? get_msg(gp("mj_llvm_nil_unused")) : NULL;
    (void)m;
    /* the ORC error string must be extracted with the error ref passed in:
       the caller passes it through the static below. */
    (void)what;
    if (err && errsz) {
        snprintf(err, errsz, "mj_llvm: ORC error (%s)", what ? what : "?");
        err[errsz - 1] = '\0';
    }
    (void)dispose_msg;
}

/* Last ORC error ref, set by the caller of report_orc_error. */
static P g_orc_err;

static void orc_err_msg(char *err, size_t errsz)
{
    const char *(*get_msg)(P) = (const char *(*)(P))gp("LLVMGetErrorMessage");
    if (get_msg && g_orc_err) {
        const char *m = get_msg(g_orc_err);
        if (m && err && errsz) {
            snprintf(err, errsz, "%s", m);
            err[errsz - 1] = '\0';
        }
    }
}

int mj_llvm_available(void)
{
    static int cached = -1;
    if (cached >= 0) return cached;
    if (!dll_load(NULL, 0)) {
        cached = 0;
        return 0;
    }
    int ok = have("LLVMOrcCreateLLJITBuilder") &&
             have("LLVMOrcCreateLLJIT") &&
             have("LLVMOrcLLJITLookup") &&
             have("LLVMOrcCreateNewThreadSafeModule") &&
             have("LLVMOrcLLJITGetMainJITDylib") &&
             have("LLVMOrcLLJITAddLLVMIRModule") &&
             (have("LLVMOrcCreateNewThreadSafeContextFromLLVMContext") ||
              (have("LLVMOrcCreateNewThreadSafeContext") &&
               have("LLVMOrcThreadSafeContextGetContext"))) &&
             have("LLVMBuildLoad2") &&
             have("LLVMBuildPhi") &&
             have("LLVMBuildInBoundsGEP2") &&
             have("LLVMBuildStore") &&
             have("LLVMContextCreate") &&
             llvm_target_prefix() != NULL;
    dll_unload();
    cached = ok ? 1 : 0;
    return cached;
}

void mj_llvm_shutdown(void)
{
    dll_unload();
}

void *mj_llvm_compile_affine(unsigned long long start,
                             unsigned long long k,
                             int strict,
                             int idx_field,
                             int acc_field,
                             int bound_field,
                             int nfields,
                             char *err, size_t errsz)
{
    P ctx, mod, i64, i32, ptr, fnty, fn, args_ptr;
    P entry, loop, body, tail_header, tail_body, exitb, bldr;
    P acc_al, i_al, n_load, init_acc;
    P phi_i, phi_acc, cond, product, next_acc, next_i;
    P preds[2], in_i[2], in_acc[2];
    P gep_idx_n[1], gep_idx_acc[1], gep_idx_ret_acc[1], gep_idx_ret_i[1];
    P jit = NULL, bld, tsc = NULL, tsm, dyl, oerr, addr;
    int32_t idx_n_val = (int32_t)bound_field;
    int32_t idx_acc_val = (int32_t)acc_field;
    int32_t idx_ret_acc_val = (int32_t)acc_field;
    int32_t idx_ret_i_val = (int32_t)idx_field;
    char *verr = NULL;
    int bad;

    if (err && errsz) err[0] = '\0';
    if (idx_field < 0 || acc_field < 0 || bound_field < 0 || nfields < 1 ||
        idx_field >= nfields || acc_field >= nfields || bound_field >= nfields) {
        if (err && errsz) snprintf(err, errsz, "mj_llvm: bad field indices");
        return NULL;
    }
    if (k == 0) {
        if (err && errsz) snprintf(err, errsz, "mj_llvm: K must be nonzero");
        return NULL;
    }

    if (!dll_load(err, errsz)) return NULL;

#define REQUIRE(sym) do { if (!gp(sym)) {                                \
        if (err && errsz) snprintf(err, errsz, "mj_llvm: missing symbol %s", sym); \
        dll_unload(); return NULL; } } while (0)
    REQUIRE("LLVMContextCreate");
    REQUIRE("LLVMModuleCreateWithNameInContext");
    REQUIRE("LLVMInt64TypeInContext");
    REQUIRE("LLVMInt32TypeInContext");
    REQUIRE("LLVMPointerTypeInContext");
    REQUIRE("LLVMFunctionType");
    REQUIRE("LLVMAddFunction");
    REQUIRE("LLVMAppendBasicBlockInContext");
    REQUIRE("LLVMCreateBuilderInContext");
    REQUIRE("LLVMGetParam");
    REQUIRE("LLVMBuildAlloca");
    REQUIRE("LLVMBuildLoad2");
    REQUIRE("LLVMBuildStore");
    REQUIRE("LLVMBuildInBoundsGEP2");
    REQUIRE("LLVMBuildICmp");
    REQUIRE("LLVMBuildCondBr");
    REQUIRE("LLVMBuildBr");
    REQUIRE("LLVMBuildPhi");
    REQUIRE("LLVMBuildAdd");
    REQUIRE("LLVMBuildMul");
    REQUIRE("LLVMConstInt");
    REQUIRE("LLVMBuildRet");
    REQUIRE("LLVMPositionBuilderAtEnd");
    REQUIRE("LLVMAddIncoming");
    REQUIRE("LLVMVerifyModule");
    REQUIRE("LLVMOrcCreateNewThreadSafeModule");
    REQUIRE("LLVMOrcCreateLLJITBuilder");
    REQUIRE("LLVMOrcCreateLLJIT");
    REQUIRE("LLVMOrcLLJITGetMainJITDylib");
    REQUIRE("LLVMOrcLLJITAddLLVMIRModule");
    REQUIRE("LLVMOrcLLJITLookup");
    REQUIRE("LLVMGetErrorMessage");
#undef REQUIRE

    /* native target registration (idempotent, arch-aware) */
    if (!llvm_init_target(err, errsz)) { dll_unload(); return NULL; }

    /* ---- build the module ---- */
    /* LLVM >= 22 wraps an existing context; older LLVM creates the
     * thread-safe context first and lends its context out. Support both
     * spellings so distro libLLVM (17-21) works, not just LLVM 22. */
    if (gp("LLVMOrcCreateNewThreadSafeContextFromLLVMContext")) {
        ctx = ((P (*)(void))gp("LLVMContextCreate"))();
    } else if (gp("LLVMOrcCreateNewThreadSafeContext") &&
               gp("LLVMOrcThreadSafeContextGetContext")) {
        tsc = ((P (*)(void))gp("LLVMOrcCreateNewThreadSafeContext"))();
        ctx = tsc ? ((P (*)(P))gp("LLVMOrcThreadSafeContextGetContext"))(tsc)
                  : NULL;
    } else {
        if (err && errsz)
            snprintf(err, errsz, "mj_llvm: missing ThreadSafeContext symbols");
        dll_unload(); return NULL;
    }
    if (!ctx) { if (err && errsz) snprintf(err, errsz, "mj_llvm: ctx"); dll_unload(); return NULL; }
    mod   = ((P (*)(const char *, P))gp("LLVMModuleCreateWithNameInContext"))("mj_llvm", ctx);
    i64   = ((P (*)(P))gp("LLVMInt64TypeInContext"))(ctx);
    i32   = ((P (*)(P))gp("LLVMInt32TypeInContext"))(ctx);
    ptr   = ((P (*)(P))gp("LLVMPointerTypeInContext"))(ctx);
    {
        P params[2] = { ptr, i32 };
        fnty = ((P (*)(P, P *, unsigned, int))gp("LLVMFunctionType"))(i64, params, 2, 0);
    }
    fn = ((P (*)(P, const char *, P))gp("LLVMAddFunction"))(mod, "mj_b1_llvm", fnty);
    args_ptr = ((P (*)(P, unsigned))gp("LLVMGetParam"))(fn, 0);

    entry = ((P (*)(P, P, const char *))gp("LLVMAppendBasicBlockInContext"))(ctx, fn, "entry");
    loop  = ((P (*)(P, P, const char *))gp("LLVMAppendBasicBlockInContext"))(ctx, fn, "loop");
    body  = ((P (*)(P, P, const char *))gp("LLVMAppendBasicBlockInContext"))(ctx, fn, "body");
    tail_header = ((P (*)(P, P, const char *))gp("LLVMAppendBasicBlockInContext"))(ctx, fn, "tail");
    tail_body   = ((P (*)(P, P, const char *))gp("LLVMAppendBasicBlockInContext"))(ctx, fn, "tail_body");
    exitb = ((P (*)(P, P, const char *))gp("LLVMAppendBasicBlockInContext"))(ctx, fn, "exit");
    bldr  = ((P (*)(P))gp("LLVMCreateBuilderInContext"))(ctx);

#define BR(dst)          ((P (*)(P, P))gp("LLVMBuildBr"))(bldr, dst)
#define PHI(ty, nm)      ((P (*)(P, P, const char *))gp("LLVMBuildPhi"))(bldr, ty, nm)
#define ICMP(pred,lhs,rhs,nm) ((P (*)(P, int, P, P, const char *))gp("LLVMBuildICmp"))(bldr, pred, lhs, rhs, nm)
#define CBR(c,t,f)       ((P (*)(P, P, P, P))gp("LLVMBuildCondBr"))(bldr, c, t, f)
#define ADD(a,b,nm)      ((P (*)(P, P, P, const char *))gp("LLVMBuildAdd"))(bldr, a, b, nm)
#define MUL(a,b,nm)      ((P (*)(P, P, P, const char *))gp("LLVMBuildMul"))(bldr, a, b, nm)
#define CI64(v)          ((P (*)(P, uint64_t, int))gp("LLVMConstInt"))(i64, v, 0)
#define RET(v)           ((P (*)(P, P))gp("LLVMBuildRet"))(bldr, v)
#define PE(bb)           ((void (*)(P, P))gp("LLVMPositionBuilderAtEnd"))(bldr, bb)
#define ALLOCA(ty,nm)    ((P (*)(P, P, const char *))gp("LLVMBuildAlloca"))(bldr, ty, nm)
#define LOAD2(ty,ptr)    ((P (*)(P, P, P, const char *))gp("LLVMBuildLoad2"))(bldr, ty, ptr, nm_load)
#define STORE(v,ptr)     ((P (*)(P, P, P))gp("LLVMBuildStore"))(bldr, v, ptr)
#define GEP2(idx_ptr,nm) ((P (*)(P, P, P, P *, unsigned, const char *))gp("LLVMBuildInBoundsGEP2"))(bldr, i64, args_ptr, idx_ptr, 1, nm)
#define ADDINCOMING(phi,vals,blks,cnt) ((void (*)(P, P *, P *, unsigned))gp("LLVMAddIncoming"))(phi, vals, blks, cnt)
#define VERIFY(m,act,msg) ((int (*)(P, int, char **))gp("LLVMVerifyModule"))(m, act, msg)
    {
        /* LLVM 22: LLVMIntSLT = 40, LLVMIntSLE = 41 */
        const int icmp_pred = strict ? 40 : 41;
        static const char *nm_load = "";

        /* Reassociated form (matches the C emitter's peephole): a single
         * multiply-accumulate chain serialises the CPU pipeline, so the loop
         * is split into a group pass (8 iterations per acc update, constants
         * K8/Ka/Kb derived analytically from K) followed by a tail pass.
         *
         *   group: while (i + 7 <= n) acc = acc*K8 + i*Ka + Kb; i += 8;
         *   tail : while (i <= n)      acc = acc*K  + i;         i += 1;
         *
         * For K=31: K8 = 852891037441, Ka = 28429701248, Kb = 947656708.
         */
        unsigned long long pw = 1, K8 = 0, Ka = 0, Kb = 0;
        for (int e = 0; e < 8; e++) {
            K8 = (e == 0) ? 1 : K8;   /* filled by pw loop below */
            Ka += pw;
            Kb += (unsigned long long)(7 - e) * pw;
            pw *= k;
        }
        K8 = pw;                      /* pw is K^8 after the loop */

        /* ---- entry ---- */
        PE(entry);
        acc_al = ALLOCA(i64, "acc");
        i_al   = ALLOCA(i64, "i");
        gep_idx_n[0] = CI64(idx_n_val);
        {
            P p = GEP2(gep_idx_n, "gep_n");
            n_load = LOAD2(i64, p);
        }
        STORE(CI64(start), i_al);
        gep_idx_acc[0] = CI64(idx_acc_val);
        {
            P p = GEP2(gep_idx_acc, "gep_acc");
            init_acc = LOAD2(i64, p);
        }
        STORE(init_acc, acc_al);
        BR(loop);

        /* ---- group loop ---- */
        PE(loop);
        phi_i   = PHI(i64, "phi_i");
        phi_acc = PHI(i64, "phi_acc");
        {
            P i7 = ADD(phi_i, CI64(7), "i7");
            cond = ICMP(37 /*ULE*/, i7, n_load, "gcond");
        }
        CBR(cond, body, tail_header);

        /* ---- group body ---- */
        PE(body);
        product = MUL(phi_acc, CI64(K8), "prod8");
        {
            P lane = MUL(phi_i, CI64(Ka), "lane");
            P sum = ADD(lane, CI64(Kb), "sum");
            next_acc = ADD(product, sum, "next_acc8");
            next_i = ADD(phi_i, CI64(8), "next_i8");
        }
        STORE(next_acc, acc_al);
        STORE(next_i, i_al);
        BR(loop);

        /* ---- tail loop (handles the remaining 0-7 iterations) ---- */
        PE(tail_header);
        {
            P phi_it  = PHI(i64, "phi_it");
            P phi_at  = PHI(i64, "phi_at");
            P cond_t;
            P prod_t, next_at, next_it;

            cond_t = ICMP(41 /*SLE*/, phi_it, n_load, "tcond");
            CBR(cond_t, tail_body, exitb);

            PE(tail_body);
            prod_t = MUL(phi_at, CI64(k), "prod_t");
            next_at = ADD(prod_t, phi_it, "next_at");
            next_it = ADD(phi_it, CI64(1), "next_it");
            STORE(next_at, acc_al);
            STORE(next_it, i_al);
            BR(tail_header);

            {
                P preds_t[2], in_it[2], in_at[2];
                preds_t[0] = loop;       /* the group loop's exit edge */
                preds_t[1] = tail_body;
                in_it[0]   = phi_i;      /* group loop's current i */
                in_it[1]   = next_it;
                in_at[0]   = phi_acc;
                in_at[1]   = next_at;
                ADDINCOMING(phi_it, in_it, preds_t, 2);
                ADDINCOMING(phi_at, in_at, preds_t, 2);
            }
        }

        /* ---- phi incoming values (group loop) ---- */
        preds[0] = entry;  preds[1] = body;
        in_i[0]  = CI64(start);  in_i[1]  = next_i;
        in_acc[0] = init_acc;    in_acc[1] = next_acc;
        ADDINCOMING(phi_i, in_i, preds, 2);
        ADDINCOMING(phi_acc, in_acc, preds, 2);

        /* ---- exit ---- */
        PE(exitb);
        {
            P acc_final = LOAD2(i64, acc_al);
            gep_idx_ret_acc[0] = CI64(idx_ret_acc_val);
            {
                P p = GEP2(gep_idx_ret_acc, "gep_ret_acc");
                STORE(acc_final, p);
            }
            {
                P i_final = LOAD2(i64, i_al);
                gep_idx_ret_i[0] = CI64(idx_ret_i_val);
                {
                    P p = GEP2(gep_idx_ret_i, "gep_ret_i");
                    STORE(i_final, p);
                }
            }
            RET(acc_final);
        }
    }
#undef BR
#undef PHI
#undef ICMP
#undef CBR
#undef ADD
#undef MUL
#undef CI64
#undef RET
#undef PE
#undef ALLOCA
#undef LOAD2
#undef STORE
#undef GEP2
#undef ADDINCOMING

    bad = VERIFY(mod, 1, &verr);
    if (bad) {
        if (err && errsz)
            snprintf(err, errsz, "mj_llvm: IR invalid: %s", verr ? verr : "(no msg)");
        dll_unload();
        return NULL;
    }

    /* ---- ORC LLJIT ---- */
    bld = ((P (*)(void))gp("LLVMOrcCreateLLJITBuilder"))();
    oerr = ((P (*)(P *, P))gp("LLVMOrcCreateLLJIT"))(&jit, bld);
    if (oerr) {
        g_orc_err = oerr; orc_err_msg(err, errsz);
        dll_unload(); return NULL;
    }
    if (!tsc)
        tsc = ((P (*)(P))gp("LLVMOrcCreateNewThreadSafeContextFromLLVMContext"))(ctx);
    tsm = ((P (*)(P, P))gp("LLVMOrcCreateNewThreadSafeModule"))(mod, tsc);
    dyl = ((P (*)(P))gp("LLVMOrcLLJITGetMainJITDylib"))(jit);
    oerr = ((P (*)(P, P, P))gp("LLVMOrcLLJITAddLLVMIRModule"))(jit, dyl, tsm);
    if (oerr) {
        g_orc_err = oerr; orc_err_msg(err, errsz);
        dll_unload(); return NULL;
    }
    addr = NULL;
    oerr = ((P (*)(P, P *, const char *))gp("LLVMOrcLLJITLookup"))(jit, &addr, "mj_b1_llvm");
    if (oerr) {
        g_orc_err = oerr; orc_err_msg(err, errsz);
        dll_unload(); return NULL;
    }
    if (!addr) {
        if (err && errsz) snprintf(err, errsz, "mj_llvm: lookup returned NULL");
        dll_unload(); return NULL;
    }

    /* Keep the JIT alive for the lifetime of the returned function. A proper
     * teardown is TODO; the OS reclaims the mapping at process exit, and the
     * engine is a one-shot runner. */
    return addr;
}
