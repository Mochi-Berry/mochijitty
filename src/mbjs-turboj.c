/*
 * mbjs-turboj.c — MochiJIT Tier 0 + TurboJet Tier 1 (direct machine code).
 *
 * Pipeline:
 *
 *   JS source (pure integer subset)
 *      -> hand-written recursive-descent parser/compiler
 *      -> x86-64 template emitter (no assembler, no C compiler)
 *      -> VirtualAlloc/mmap RWX -> VirtualProtect/mprotect RX
 *      -> MBJSJitFn-compatible trampoline
 *
 * The generated function computes with 64-bit integers. The Tier 1 guard
 * (mbjs_turbo_invoke) only enters native code when every argument is an
 * int32-tagged MBJS value; overflow, division by zero, INT64_MIN / -1 and
 * any non-int argument fall back to the interpreter with the original
 * source, so observable semantics stay those of the engine.
 *
 * Supported subset (everything else is rejected at compile time and keeps
 * the existing CC-backend path):
 *
 *   function expression/declaration with <= 4 parameters
 *   var x = <expr>;            return <expr>;
 *   if/else, while, do/while, for (classic), switch/case/default
 *   break / continue (nearest enclosing loop; break also leaves a switch)
 *   + - * / %   < <= > >=   == === != !==
 *   & | ^ ~ << >> >>>   (ECMAScript 32-bit ToInt32/ToUint32 semantics)
 *   && || ?:   unary + - ! ~
 *   assignment = += -= *= /= %= &= |= ^= <<= >>= >>>=   ++ -- (identifiers)
 *   self recursion via the function name or arguments.callee(...)
 *   strict-mode self tail calls (return f(...);) compile to a loop jump
 *   back to the body (proper tail call, no native frame growth)
 *
 * Deliberately not supported yet: strings, objects, arrays, calls to other
 * functions, doubles, property access. Those need inline caches / type
 * feedback and belong to TurboJet Tier 2+.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mbjs-turboj.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE 1
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#include <sys/mman.h>
#include <unistd.h>
#if defined(MAP_ANONYMOUS)
#define TJ_MAP_ANON MAP_ANONYMOUS
#elif defined(MAP_ANON)
#define TJ_MAP_ANON MAP_ANON
#else
#define TJ_MAP_ANON 0
#endif
#endif

#define TJ_DEOPT_CONST INT64_MIN
/* JS integers are exact up to 2^53; keep every fast-path result inside that
 * range so bailing out to the double-based interpreter is always available
 * and INT64_MIN stays a collision-free deopt sentinel. */
#define TJ_SAFE_INT_MAX 9007199254740992LL

#define TJ_MAX_LOCALS 64
#define TJ_MAX_LABELS 1024
#define TJ_MAX_FIXUPS 4096
#define TJ_MAX_SELFCALLS 256
#define TJ_MAX_LOOPS 64
#define TJ_MAX_CASES 64
#define TJ_MAX_PARAMS 4
/* Deepest expression stack a deopt stub is generated for; deeper
 * expressions reject to the interpreter instead of risking a bad frame. */
#define TJ_MAX_DEOPT_DEPTH 64

/* ------------------------------------------------------------------ */
/* Program                                                             */
/* ------------------------------------------------------------------ */

struct MBJSTurboProgram {
    void *mem;                 /* executable mapping (raw + trampoline)  */
    size_t mem_size;
    void *raw;                 /* native function                        */
    void *shim;                /* loads r11 = stack_floor, r10 = sentinel */
    void *entry;               /* MBJSJitFn-compatible trampoline        */
    int nparams;
    char *source;
    char *name;

    unsigned long *calls_stat; /* optional counters owned by the JIT      */
    unsigned long *deopt_stat;
    unsigned long *interp_stat;
    /* Lowest rsp a native self-recursive chain may reach; armed by the C
     * caller before every top-level invocation. The entry shim loads the
     * value into r11 (and the deopt sentinel into r10); generated code
     * never clobbers either register. */
    uint64_t stack_floor;
    unsigned long local_calls;
    unsigned long local_deopts;
    int disabled;              /* too many bailouts: stop entering raw   */

    MBJSContext *cached_ctx;   /* interpreter fallback function cache    */
    MBJSValue cached_fn;
    int has_cached;
    unsigned compile_us;

    /* Global helper functions inlined at compile time. Their source text is
     * re-checked on every top-level native call so reassigning the global
     * falls back to the interpreter instead of running stale code. */
    int ndeps;
    char **dep_names;
    char **dep_srcs;
    int *dep_lens;
};

/* ------------------------------------------------------------------ */
/* Code buffer                                                         */
/* ------------------------------------------------------------------ */

typedef struct TJCode {
    unsigned char *p;
    size_t len;
    size_t cap;
    int oom;
    /* A lazy `push rax` that has not been written yet: if the very next
     * operation pops it back (or moves it into an ABI register), the push and
     * pop cancel and no stack traffic is emitted at all. */
    int pending_push;
} TJCode;

static void tj_code_need(TJCode *b, size_t n)
{
    if (b->oom)
        return;
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        unsigned char *np;
        while (cap < b->len + n)
            cap *= 2;
        np = (unsigned char *)realloc(b->p, cap);
        if (np == NULL) {
            b->oom = 1;
            return;
        }
        b->p = np;
        b->cap = cap;
    }
}

static size_t tj_raw8(TJCode *b, unsigned v)
{
    tj_code_need(b, 1);
    if (b->oom)
        return b->len;
    b->p[b->len] = (unsigned char)(v & 0xff);
    return b->len++;
}

static void tj_flush_push(TJCode *b)
{
    if (b->pending_push) {
        b->pending_push = 0;
        tj_raw8(b, 0x50); /* push rax */
    }
}

static size_t tj_emit8(TJCode *b, unsigned v)
{
    tj_flush_push(b);
    return tj_raw8(b, v);
}

static void tj_emit32(TJCode *b, uint32_t v)
{
    tj_emit8(b, v & 0xff);
    tj_emit8(b, (v >> 8) & 0xff);
    tj_emit8(b, (v >> 16) & 0xff);
    tj_emit8(b, (v >> 24) & 0xff);
}

static void tj_emit64(TJCode *b, uint64_t v)
{
    int i;
    for (i = 0; i < 8; i++)
        tj_emit8(b, (unsigned)((v >> (8 * i)) & 0xff));
}

static void tj_patch32(TJCode *b, size_t at, int32_t v)
{
    uint32_t u = (uint32_t)v;
    if (at + 4 > b->len)
        return;
    b->p[at + 0] = (unsigned char)(u & 0xff);
    b->p[at + 1] = (unsigned char)((u >> 8) & 0xff);
    b->p[at + 2] = (unsigned char)((u >> 16) & 0xff);
    b->p[at + 3] = (unsigned char)((u >> 24) & 0xff);
}

/* ------------------------------------------------------------------ */
/* Compiler state                                                      */
/* ------------------------------------------------------------------ */

typedef struct TJFixup {
    size_t at; /* position of the rel32 field */
    int label;
} TJFixup;

#define TJ_MAX_DEPS 16

typedef struct TJDep {
    char *name;
    char *src;
    int len;
} TJDep;

typedef struct TJComp {
    const char *src;
    const char *p;
    TJCode code;

    char err[256];
    int failed;

    int depth; /* number of 8-byte stack slots pushed by expressions */

    /* Relational/equality/logical operators produce JS booleans; inside the
     * integer fast path they are only allowed while evaluating a condition,
     * where the value is immediately tested and never observed as a value.
     * This keeps MBJSValue tag semantics exact without a full type system. */
    int cond_ctx;

    /* >0 while parsing an operand whose value is added to / subtracted
     * from an integer (right operand of +/-, RHS of +=/-=): the sign
     * of a zero result is unobservable there (x + -0 == x), so the
     * % -0 deopt is skipped. Cleared at assignment stores and calls,
     * where the value can escape. This keeps `s += (-i) % 97` native
     * at exact multiples. */
    int zero_sign_dead;

    int nparams;
    int nlocals;
    int max_nlocals; /* high-water mark across inlined scopes */
    int scope_base;  /* first local visible in the current function scope */
    int inline_ret;  /* label for inlined `return`, or -1 */
    const char *(*resolve_global)(void *opaque, const char *name,
                                  int *out_len);
    void *resolve_opaque;
    TJDep deps[TJ_MAX_DEPS];
    int ndeps;
    char locals[TJ_MAX_LOCALS][40];
    unsigned char local_const[TJ_MAX_LOCALS]; /* const decl: no writes */

    char self_name[40];

    size_t labels[TJ_MAX_LABELS];
    int nlabels;
    TJFixup fixes[TJ_MAX_FIXUPS];
    int nfix;
    size_t selfcalls[TJ_MAX_SELFCALLS];
    int nselfcalls;

    /* Active loop nesting for break/continue. Each entry records the label to
     * jump to for `break` (after the loop) and for `continue` (the update /
     * condition step). */
    struct {
        int lbreak;
        int lcontinue;
    } loops[TJ_MAX_LOOPS];
    int nloops;

    /* Break targets: loops and switch bodies both accept `break`. `continue`
     * still consults the loop stack only, so `continue` inside a switch that
     * sits inside a loop targets that loop, matching JavaScript. */
    int brk_stack[TJ_MAX_LOOPS];
    int nbrk;

    int temp_seq; /* generates unique hidden local names for switch values */

    size_t frame_patch;
    int frame_size;

    /* Prologue pushes for the four register-mapped local slots; unused ones
     * are patched to NOPs at finalize once the real local count is known. */
    size_t pro_push_pos[4];
    int pro_push_size[4];

    int lret;
    int ldeopt;
    /* Per-depth deopt stubs (label per expression depth, -1 = none yet).
     * A deopt can fire mid-expression with operand slots still pushed
     * (e.g. the lhs of `s += i / 3`); the no-rbp epilogue assumes rsp is
     * back at the frame base, so those jumps detour through a stub that
     * drops the pushed slots first. Depth 0 jumps straight to ldeopt. */
    int deopt_stub[TJ_MAX_DEOPT_DEPTH + 1];
    int lbody;      /* body entry, after parameters are stored */
    int ltail;      /* tail-loop cleanup (zero non-param locals) */
    int strict;     /* strict mode: proper tail calls apply */
    int has_tail_loop;

    /* Last setcc/movzx pair emitted for a condition compare, so an
     * immediately following test+jcc consumer can fuse into a direct
     * conditional jump on the compare flags (fib's n<2 test). Valid
     * only while it is still the code tail and no label lands on or
     * after it; tj_label_define invalidates. */
    size_t last_setcc_pos;
    size_t last_setcc_end;
    unsigned last_setcc_cc;
} TJComp;

static int tj_fail(TJComp *c, const char *msg)
{
    if (!c->failed) {
        snprintf(c->err, sizeof(c->err), "turboj: %s near '%.32s'", msg, c->p);
        c->failed = 1;
    }
    return 0;
}

static void tj_ws(TJComp *c)
{
    const char *p = c->p;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
            p++;
        if (p[0] == '/' && p[1] == '/') {
            p += 2;
            while (*p && *p != '\n')
                p++;
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/'))
                p++;
            if (*p)
                p += 2;
            continue;
        }
        break;
    }
    c->p = p;
}

static int tj_isid0(char ch)
{
    unsigned char u = (unsigned char)ch;
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_' ||
           u == '$';
}

static int tj_isid(char ch)
{
    unsigned char u = (unsigned char)ch;
    return tj_isid0(ch) || (u >= '0' && u <= '9');
}

static int tj_tok(TJComp *c, const char *s)
{
    size_t n;
    tj_ws(c);
    n = strlen(s);
    if (strncmp(c->p, s, n) != 0)
        return 0;
    if (n > 0 && tj_isid(s[n - 1]) && tj_isid(c->p[n]))
        return 0;
    return 1;
}

static int tj_accept(TJComp *c, const char *s)
{
    if (!tj_tok(c, s))
        return 0;
    c->p += strlen(s);
    return 1;
}

static int tj_ident(TJComp *c, char *out, size_t out_size)
{
    size_t i = 0;
    tj_ws(c);
    if (!tj_isid0(*c->p))
        return 0;
    while (tj_isid(*c->p)) {
        if (i + 1 < out_size)
            out[i++] = *c->p;
        c->p++;
    }
    if (out_size > 0)
        out[i] = '\0';
    return 1;
}

static int tj_number(TJComp *c, int64_t *out)
{
    const char *p;
    uint64_t v = 0;
    int any = 0, base = 10;

    tj_ws(c);
    p = c->p;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        base = 16;
        p += 2;
        while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') ||
               (*p >= 'A' && *p <= 'F')) {
            int d = (*p <= '9') ? (*p - '0')
                                : ((*p | 0x20) - 'a' + 10);
            if (v > ((uint64_t)INT64_MAX - (uint64_t)d) / 16)
                return tj_fail(c, "number literal overflow");
            v = v * 16 + (uint64_t)d;
            p++;
            any = 1;
        }
    } else {
        while (*p >= '0' && *p <= '9') {
            int d = *p - '0';
            if (v > ((uint64_t)INT64_MAX - (uint64_t)d) / 10)
                return tj_fail(c, "number literal overflow");
            v = v * 10 + (uint64_t)d;
            p++;
            any = 1;
        }
    }
    (void)base;
    if (!any)
        return 0;
    if (tj_isid(*p))
        return tj_fail(c, "malformed number literal");
    c->p = p;
    *out = (int64_t)v;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Local slots                                                         */
/* ------------------------------------------------------------------ */

static int tj_local_find(TJComp *c, const char *name)
{
    int i;
    for (i = c->scope_base; i < c->nlocals; i++) {
        if (strcmp(c->locals[i], name) == 0)
            return i;
    }
    return -1;
}

static int tj_local_add(TJComp *c, const char *name)
{
    int slot = tj_local_find(c, name);
    if (slot >= 0)
        return slot;
    if (c->nlocals >= TJ_MAX_LOCALS) {
        tj_fail(c, "too many locals");
        return -1;
    }
    snprintf(c->locals[c->nlocals], sizeof(c->locals[0]), "%s", name);
    c->local_const[c->nlocals] = 0;
    slot = c->nlocals++;
    if (c->nlocals > c->max_nlocals)
        c->max_nlocals = c->nlocals;
    return slot;
}

/* ------------------------------------------------------------------ */
/* Labels and fixups                                                   */
/* ------------------------------------------------------------------ */

static int tj_label_new(TJComp *c)
{
    int id;
    if (c->nlabels >= TJ_MAX_LABELS) {
        tj_fail(c, "too many labels");
        return -1;
    }
    id = c->nlabels++;
    c->labels[id] = (size_t)-1;
    return id;
}

static void tj_fixup_add(TJComp *c, size_t rel_pos, int label)
{
    if (c->nfix >= TJ_MAX_FIXUPS) {
        tj_fail(c, "too many jump fixups");
        return;
    }
    c->fixes[c->nfix].at = rel_pos;
    c->fixes[c->nfix].label = label;
    c->nfix++;
}

static void tj_label_define(TJComp *c, int id)
{
    int i;
    if (id < 0 || id >= c->nlabels)
        return;
    tj_flush_push(&c->code);
    if (c->code.len >= c->last_setcc_pos)
        c->last_setcc_cc = 0; /* a jump may land here: no truncation */
    c->labels[id] = c->code.len;
    for (i = 0; i < c->nfix; i++) {
        if (c->fixes[i].label == id) {
            int32_t rel = (int32_t)((int64_t)c->code.len -
                                    ((int64_t)c->fixes[i].at + 4));
            tj_patch32(&c->code, c->fixes[i].at, rel);
            c->fixes[i].label = -1;
        }
    }
}

/* Resolve a jump target: deopts taken with operand slots still pushed
 * (c->depth > 0) go to the stub for that depth, which restores rsp to
 * the frame base before falling into the shared deopt epilogue. The
 * pending lazy push is flushed by the jump emission itself, so the
 * real pushed count at the jump equals c->depth. */
static int tj_jump_target(TJComp *c, int id)
{
    int stub;
    if (id != c->ldeopt || c->depth <= 0)
        return id;
    if (c->depth > TJ_MAX_DEOPT_DEPTH) {
        tj_fail(c, "expression nested too deeply for deopt");
        return id;
    }
    stub = c->deopt_stub[c->depth];
    if (stub < 0) {
        stub = tj_label_new(c);
        if (stub < 0)
            return id;
        c->deopt_stub[c->depth] = stub;
    }
    return stub;
}

static void tj_emit_jmp_label(TJComp *c, int id)
{
    size_t pos;
    if (id < 0)
        return;
    id = tj_jump_target(c, id);
    tj_emit8(&c->code, 0xE9);
    pos = c->code.len;
    tj_emit32(&c->code, 0);
    if (c->labels[id] != (size_t)-1) {
        int32_t rel = (int32_t)((int64_t)c->labels[id] - ((int64_t)pos + 4));
        tj_patch32(&c->code, pos, rel);
    } else {
        tj_fixup_add(c, pos, id);
    }
}

static void tj_emit_jcc_label(TJComp *c, unsigned cc, int id)
{
    size_t pos;
    if (id < 0)
        return;
    id = tj_jump_target(c, id);
    tj_emit8(&c->code, 0x0F);
    tj_emit8(&c->code, cc);
    pos = c->code.len;
    tj_emit32(&c->code, 0);
    if (c->labels[id] != (size_t)-1) {
        int32_t rel = (int32_t)((int64_t)c->labels[id] - ((int64_t)pos + 4));
        tj_patch32(&c->code, pos, rel);
    } else {
        tj_fixup_add(c, pos, id);
    }
}

/* ------------------------------------------------------------------ */
/* x86-64 emitter helpers                                              */
/* ------------------------------------------------------------------ */

enum {
    TJ_RAX = 0,
    TJ_RCX = 1,
    TJ_RDX = 2,
    TJ_RBX = 3,
    TJ_RSI = 6,
    TJ_RDI = 7,
    TJ_R8 = 8,
    TJ_R9 = 9,
    TJ_R12 = 12,
    TJ_R13 = 13,
    TJ_R14 = 14
};

/* First four locals live in callee-saved registers on both SysV and Windows
 * x64, so recursive calls preserve them for free. Further locals stay on the
 * stack with the same rbp-relative layout as before. */
#define TJ_NREG_LOCALS 4
static const int tj_reg_locals[TJ_NREG_LOCALS] = {
    TJ_RBX, TJ_R12, TJ_R13, TJ_R14
};

static void tj_mov_rax_imm64(TJComp *c, int64_t v)
{
    /* Shortest exact encoding: zero-extended imm32 for positive values,
     * sign-extended imm32 for negative int32, movabs otherwise. */
    if (v >= 0 && (uint64_t)v <= 0xFFFFFFFFULL) {
        tj_emit8(&c->code, 0xB8);
        tj_emit32(&c->code, (uint32_t)v);
    } else if (v >= -2147483648LL && v <= 2147483647LL) {
        tj_emit8(&c->code, 0x48);
        tj_emit8(&c->code, 0xC7);
        tj_emit8(&c->code, 0xC0);
        tj_emit32(&c->code, (uint32_t)(int32_t)v);
    } else {
        tj_emit8(&c->code, 0x48);
        tj_emit8(&c->code, 0xB8);
        tj_emit64(&c->code, (uint64_t)v);
    }
}

static void tj_mov_rcx_imm64(TJComp *c, int64_t v)
{
    if (v >= 0 && (uint64_t)v <= 0xFFFFFFFFULL) {
        tj_emit8(&c->code, 0xB9);
        tj_emit32(&c->code, (uint32_t)v);
    } else if (v >= -2147483648LL && v <= 2147483647LL) {
        tj_emit8(&c->code, 0x48);
        tj_emit8(&c->code, 0xC7);
        tj_emit8(&c->code, 0xC1);
        tj_emit32(&c->code, (uint32_t)(int32_t)v);
    } else {
        tj_emit8(&c->code, 0x48);
        tj_emit8(&c->code, 0xB9);
        tj_emit64(&c->code, (uint64_t)v);
    }
}

static void tj_add_rax_imm64(TJComp *c, int64_t v)
{
    if (v >= -128 && v <= 127) {
        tj_emit8(&c->code, 0x48); tj_emit8(&c->code, 0x83);
        tj_emit8(&c->code, 0xC0); tj_emit8(&c->code, (unsigned char)v);
    } else if (v >= -2147483648LL && v <= 2147483647LL) {
        tj_emit8(&c->code, 0x48); tj_emit8(&c->code, 0x05);
        tj_emit32(&c->code, (uint32_t)(int32_t)v);
    } else {
        tj_mov_rcx_imm64(c, v);
        tj_emit8(&c->code, 0x48); tj_emit8(&c->code, 0x01);
        tj_emit8(&c->code, 0xC8);              /* add rax, rcx */
    }
}

static void tj_sub_rax_imm64(TJComp *c, int64_t v)
{
    if (v >= -128 && v <= 127) {
        tj_emit8(&c->code, 0x48); tj_emit8(&c->code, 0x83);
        tj_emit8(&c->code, 0xE8); tj_emit8(&c->code, (unsigned char)v);
    } else if (v >= -2147483648LL && v <= 2147483647LL) {
        tj_emit8(&c->code, 0x48); tj_emit8(&c->code, 0x2D);
        tj_emit32(&c->code, (uint32_t)(int32_t)v);
    } else {
        tj_mov_rcx_imm64(c, v);
        tj_emit8(&c->code, 0x48); tj_emit8(&c->code, 0x29);
        tj_emit8(&c->code, 0xC8);              /* sub rax, rcx */
    }
}

static void tj_push_rax(TJComp *c)
{
    if (c->code.pending_push) {
        c->code.pending_push = 0;
        tj_raw8(&c->code, 0x50);
    }
    c->code.pending_push = 1;
}

static void tj_pop_rax(TJComp *c)
{
    if (c->code.pending_push) {
        c->code.pending_push = 0;
        return;
    }
    tj_raw8(&c->code, 0x58);
}

static void tj_pop_rcx(TJComp *c)
{
    if (c->code.pending_push) {
        c->code.pending_push = 0;
        /* mov rcx, rax */
        tj_raw8(&c->code, 0x48);
        tj_raw8(&c->code, 0x89);
        tj_raw8(&c->code, 0xC1);
        return;
    }
    tj_raw8(&c->code, 0x59);
}

static void tj_mov_reg_rax(TJComp *c, int reg)
{
    unsigned rex = 0x48 | ((reg >= 8) ? 0x01 : 0); /* REX.W (+ B) */
    tj_raw8(&c->code, rex);
    tj_raw8(&c->code, 0x89);
    tj_raw8(&c->code, 0xC0 | (reg & 7));
}

static void tj_pop_reg(TJComp *c, int reg)
{
    if (c->code.pending_push) {
        c->code.pending_push = 0;
        tj_mov_reg_rax(c, reg);
        return;
    }
    if (reg >= 8) {
        tj_raw8(&c->code, 0x41);
        tj_raw8(&c->code, 0x58 + (reg & 7));
    } else {
        tj_raw8(&c->code, 0x58 + reg);
    }
}

static void tj_mov_rax_rcx(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x89);
    tj_emit8(&c->code, 0xC8);
}

static void tj_mov_rax_rdx(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x89);
    tj_emit8(&c->code, 0xD0);
}

static void tj_mov_rcx_rax(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x89);
    tj_emit8(&c->code, 0xC1);
}

static void tj_mov_rdx_imm64(TJComp *c, int64_t v)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0xBA);
    tj_emit64(&c->code, (uint64_t)v);
}

static void tj_cmp_rax_rdx(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x39);
    tj_emit8(&c->code, 0xD0);
}

static void tj_add_rax_rcx(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x01);
    tj_emit8(&c->code, 0xC8);
}

static void tj_sub_rax_rcx(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x29);
    tj_emit8(&c->code, 0xC8);
}

static void tj_imul_rax_rcx(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x0F);
    tj_emit8(&c->code, 0xAF);
    tj_emit8(&c->code, 0xC1);
}

static void tj_neg_rax(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0xF7);
    tj_emit8(&c->code, 0xD8);
}

static void tj_cqo(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x99);
}

static void tj_idiv_rcx(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0xF7);
    tj_emit8(&c->code, 0xF9);
}

static void tj_test_rax_rax(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x85);
    tj_emit8(&c->code, 0xC0);
}

static void tj_test_rcx_rcx(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x85);
    tj_emit8(&c->code, 0xC9);
}

static void tj_test_rdx_rdx(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x85);
    tj_emit8(&c->code, 0xD2);
}

static void tj_cmp_rax_rcx(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x39);
    tj_emit8(&c->code, 0xC8);
}

static void tj_cmp_rax_imm64(TJComp *c, int64_t v)
{
    if (v >= -128 && v <= 127) {
        tj_emit8(&c->code, 0x48);
        tj_emit8(&c->code, 0x83);
        tj_emit8(&c->code, 0xF8);
        tj_emit8(&c->code, (unsigned char)v);
    } else if (v >= -2147483648LL && v <= 2147483647LL) {
        tj_emit8(&c->code, 0x48);
        tj_emit8(&c->code, 0x3D);
        tj_emit32(&c->code, (uint32_t)(int32_t)v);
    } else {
        tj_mov_rcx_imm64(c, v);
        tj_cmp_rax_rcx(c);
    }
}

static void tj_cmp_rcx_imm8(TJComp *c, unsigned v)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x83);
    tj_emit8(&c->code, 0xF9);
    tj_emit8(&c->code, v);
}

static void tj_setcc_al(TJComp *c, unsigned cc)
{
    c->last_setcc_pos = c->code.len;
    c->last_setcc_cc = cc;
    tj_emit8(&c->code, 0x0F);
    tj_emit8(&c->code, cc);
    tj_emit8(&c->code, 0xC0);
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x0F);
    tj_emit8(&c->code, 0xB6);
    tj_emit8(&c->code, 0xC0); /* movzx rax, al */
    c->last_setcc_end = c->code.len;
}

/* Jump to id when the just-evaluated condition value in rax is false
 * (or true). If the value came straight from a compare setcc at the
 * code tail, drop the setcc/movzx and branch on the compare flags
 * directly; otherwise test rax as before. */
static void tj_emit_cond_jump(TJComp *c, int jump_when_true, int id)
{
    static const struct { unsigned setcc, jcc_true, jcc_false; } map[] = {
        { 0x94, 0x84, 0x85 }, /* sete  -> je / jne */
        { 0x95, 0x85, 0x84 }, /* setne -> jne / je */
        { 0x9C, 0x8C, 0x8D }, /* setl  -> jl / jge */
        { 0x9D, 0x8D, 0x8C }, /* setge -> jge / jl */
        { 0x9E, 0x8E, 0x8F }, /* setle -> jle / jg */
        { 0x9F, 0x8F, 0x8E }, /* setg  -> jg / jle */
    };
    size_t i;
    if (c->last_setcc_cc && c->code.len == c->last_setcc_end &&
        !c->code.pending_push) {
        for (i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
            if (map[i].setcc == c->last_setcc_cc) {
                c->code.len = c->last_setcc_pos;
                c->last_setcc_cc = 0;
                tj_emit_jcc_label(c, jump_when_true ? map[i].jcc_true
                                                    : map[i].jcc_false,
                                  id);
                return;
            }
        }
    }
    tj_test_rax_rax(c);
    tj_emit_jcc_label(c, jump_when_true ? 0x85 : 0x84, id);
}

static void tj_add_rax_imm8(TJComp *c, unsigned v)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x83);
    tj_emit8(&c->code, 0xC0);
    tj_emit8(&c->code, v);
}

static void tj_sub_rax_imm8(TJComp *c, unsigned v)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x83);
    tj_emit8(&c->code, 0xE8);
    tj_emit8(&c->code, v);
}

/* 32-bit conversions and bitwise helpers. */
static void tj_movsxd_rax_eax(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x63);
    tj_emit8(&c->code, 0xC0); /* movsxd rax, eax: ToInt32 */
}

static void tj_movsxd_rcx_ecx(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x63);
    tj_emit8(&c->code, 0xC9); /* movsxd rcx, ecx: ToInt32 */
}

static void tj_zero_ext_rax(TJComp *c)
{
    tj_emit8(&c->code, 0x89);
    tj_emit8(&c->code, 0xC0); /* mov eax, eax: ToUint32 */
}

static void tj_zero_ext_rcx(TJComp *c)
{
    tj_emit8(&c->code, 0x89);
    tj_emit8(&c->code, 0xC9); /* mov ecx, ecx: ToUint32 */
}

static void tj_and_rax_rcx(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x21);
    tj_emit8(&c->code, 0xC8);
}

static void tj_or_rax_rcx(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x09);
    tj_emit8(&c->code, 0xC8);
}

static void tj_xor_rax_rcx(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x31);
    tj_emit8(&c->code, 0xC8);
}

static void tj_not_rax(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0xF7);
    tj_emit8(&c->code, 0xD0);
}

static void tj_and_ecx_imm8(TJComp *c, unsigned v)
{
    tj_emit8(&c->code, 0x83);
    tj_emit8(&c->code, 0xE1);
    tj_emit8(&c->code, v); /* and ecx, imm8: JS shift count & 31 */
}

static void tj_shl_eax_cl(TJComp *c)
{
    tj_emit8(&c->code, 0xD3);
    tj_emit8(&c->code, 0xE0);
}

static void tj_sar_eax_cl(TJComp *c)
{
    tj_emit8(&c->code, 0xD3);
    tj_emit8(&c->code, 0xF8);
}

static void tj_shr_eax_cl(TJComp *c)
{
    tj_emit8(&c->code, 0xD3);
    tj_emit8(&c->code, 0xE8);
}

static void tj_to_i32(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x63);
    tj_emit8(&c->code, 0xC0); /* movsxd rax, eax */
}

/* lhs (rax) <op> compile-time int32 constant; leaves int32/uint32 result
 * sign-extended as needed, always inside the safe integer range. */
static void tj_bitop_imm(TJComp *c, char op, int64_t imm)
{
    uint32_t u = (uint32_t)(uint64_t)imm;
    switch (op) {
    case 'L':
        tj_emit8(&c->code, 0xC1); tj_emit8(&c->code, 0xE0);
        tj_emit8(&c->code, u & 31u); tj_to_i32(c);
        break;
    case 'R':
        tj_emit8(&c->code, 0xC1); tj_emit8(&c->code, 0xF8);
        tj_emit8(&c->code, u & 31u); tj_to_i32(c);
        break;
    case 'U':
        tj_emit8(&c->code, 0xC1); tj_emit8(&c->code, 0xE8);
        tj_emit8(&c->code, u & 31u); /* zero-extends to positive uint32 */
        break;
    case '&':
        if (u == 0xffffffffu) {
            tj_to_i32(c);
        } else if (u == 0) {
            tj_emit8(&c->code, 0x31); tj_emit8(&c->code, 0xC0); /* xor eax,eax */
        } else {
            tj_emit8(&c->code, 0x25); tj_emit32(&c->code, u); /* and eax,imm32 */
            tj_to_i32(c);
        }
        break;
    case '|':
        if (u == 0) {
            tj_to_i32(c);
        } else if (u == 0xffffffffu) {
            tj_emit8(&c->code, 0x48); tj_emit8(&c->code, 0xC7);
            tj_emit8(&c->code, 0xC0); tj_emit32(&c->code, 0xffffffffu);
        } else {
            tj_emit8(&c->code, 0x0D); tj_emit32(&c->code, u); /* or eax,imm32 */
            tj_to_i32(c);
        }
        break;
    case '^':
        if (u == 0) {
            tj_to_i32(c);
        } else if (u == 0xffffffffu) {
            tj_emit8(&c->code, 0xF7); tj_emit8(&c->code, 0xD0); /* not eax */
            tj_to_i32(c);
        } else {
            tj_emit8(&c->code, 0x35); tj_emit32(&c->code, u); /* xor eax,imm32 */
            tj_to_i32(c);
        }
        break;
    default:
        tj_fail(c, "internal: bad immediate bitwise op");
        break;
    }
}

static void tj_mov_reg_reg(TJComp *c, int dst, int src)
{
    unsigned rex = 0x48;
    if (src >= 8)
        rex |= 0x04; /* REX.R: source in ModRM.reg */
    if (dst >= 8)
        rex |= 0x01; /* REX.B: destination in ModRM.rm */
    tj_emit8(&c->code, rex);
    tj_emit8(&c->code, 0x89);
    tj_emit8(&c->code, 0xC0 | ((src & 7) << 3) | (dst & 7));
}

static void tj_store_slot(TJComp *c, int slot)
{
    if (slot < TJ_NREG_LOCALS) {
        int reg = tj_reg_locals[slot];
        unsigned rex = 0x48 | (reg >= 8 ? 0x01 : 0);
        tj_emit8(&c->code, rex);
        tj_emit8(&c->code, 0x89);
        tj_emit8(&c->code, 0xC0 | (reg & 7)); /* mov reg, rax */
        return;
    }
    {
        int32_t disp = -(int32_t)(8 * (slot + 1));
        tj_emit8(&c->code, 0x48);
        tj_emit8(&c->code, 0x89);
        tj_emit8(&c->code, 0x85);
        tj_emit32(&c->code, (uint32_t)disp);
    }
}

static void tj_load_slot(TJComp *c, int slot)
{
    if (slot < TJ_NREG_LOCALS) {
        int reg = tj_reg_locals[slot];
        unsigned rex = 0x48 | (reg >= 8 ? 0x01 : 0);
        tj_emit8(&c->code, rex);
        tj_emit8(&c->code, 0x8B);
        tj_emit8(&c->code, 0xC0 | (reg & 7)); /* mov rax, reg */
        return;
    }
    {
        int32_t disp = -(int32_t)(8 * (slot + 1));
        tj_emit8(&c->code, 0x48);
        tj_emit8(&c->code, 0x8B);
        tj_emit8(&c->code, 0x85);
        tj_emit32(&c->code, (uint32_t)disp);
    }
}

static void tj_store_param_reg(TJComp *c, int slot, int reg)
{
    if (slot < TJ_NREG_LOCALS) {
        tj_mov_reg_reg(c, tj_reg_locals[slot], reg);
        return;
    }
    {
        int32_t disp = -(int32_t)(8 * (slot + 1));
        unsigned modrm = 0x85u | ((unsigned)(reg & 7) << 3);
        tj_emit8(&c->code, reg >= 8 ? 0x4C : 0x48);
        tj_emit8(&c->code, 0x89);
        tj_emit8(&c->code, modrm);
        tj_emit32(&c->code, (uint32_t)disp);
    }
}

static void tj_sub_rsp8(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x83);
    tj_emit8(&c->code, 0xEC);
    tj_emit8(&c->code, 0x08);
}

static void tj_add_rsp8(TJComp *c)
{
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x83);
    tj_emit8(&c->code, 0xC4);
    tj_emit8(&c->code, 0x08);
}

/* ------------------------------------------------------------------ */
/* Higher-level emission                                               */
/* ------------------------------------------------------------------ */

static void tj_emit_overflow_check(TJComp *c)
{
    /* jo -> deopt (0F 80 rel32) */
    tj_emit_jcc_label(c, 0x80, c->ldeopt);
}

static void tj_emit_safe_range_check(TJComp *c)
{
    /* Deopt outside [-2^53, 2^53-1] (conservative subset of the exact safe
     * integer range; deopting keeps observable doubles identical).
     *   mov rdx,rax; sar rdx,53; inc rdx; cmp rdx,1; ja deopt
     * 5 short instructions instead of two movabs immediates + compares. */
    tj_emit8(&c->code, 0x48); tj_emit8(&c->code, 0x89);
    tj_emit8(&c->code, 0xC2);                  /* mov rdx, rax */
    tj_emit8(&c->code, 0x48); tj_emit8(&c->code, 0xC1);
    tj_emit8(&c->code, 0xFA); tj_emit8(&c->code, 53);   /* sar rdx, 53 */
    tj_emit8(&c->code, 0x48); tj_emit8(&c->code, 0xFF);
    tj_emit8(&c->code, 0xC2);                  /* inc rdx */
    tj_emit8(&c->code, 0x48); tj_emit8(&c->code, 0x83);
    tj_emit8(&c->code, 0xFA); tj_emit8(&c->code, 1);    /* cmp rdx, 1 */
    tj_emit_jcc_label(c, 0x87, c->ldeopt);     /* ja deopt */
}

static void tj_emit_div_guard(TJComp *c)
{
    int ok = tj_label_new(c);

    /* divisor in rcx; dividend in rax */
    tj_test_rcx_rcx(c);
    tj_emit_jcc_label(c, 0x84, c->ldeopt); /* jz deopt */
    tj_cmp_rcx_imm8(c, 0xFF);              /* cmp rcx, -1 */
    tj_emit_jcc_label(c, 0x85, ok);        /* jne ok */
    tj_mov_rdx_imm64(c, TJ_DEOPT_CONST);
    tj_cmp_rax_rdx(c);
    tj_emit_jcc_label(c, 0x84, c->ldeopt); /* INT64_MIN / -1 */
    tj_label_define(c, ok);
}

static void tj_binop(TJComp *c, char op)
{
    tj_pop_rcx(c); /* rhs */
    tj_pop_rax(c); /* lhs */
    c->depth -= 2;

    switch (op) {
    case '+':
        tj_add_rax_rcx(c);
        /* Operands are kept inside the safe-integer range by construction,
         * so an add/sub cannot wrap 64 bits: the range check alone catches
         * every non-exact result and saves the `jo` branch per operation. */
        tj_emit_safe_range_check(c);
        break;
    case '-':
        tj_sub_rax_rcx(c);
        tj_emit_safe_range_check(c);
        break;
    case '*': {
        int ok = tj_label_new(c);
        if (!c->zero_sign_dead)
            tj_mov_reg_rax(c, TJ_RDX);  /* save lhs sign for -0 check */
        tj_imul_rax_rcx(c);
        tj_emit_overflow_check(c);
        if (!c->zero_sign_dead) {
            /* 0 * negative (or negative * 0) is JS -0, unrepresentable
             * in the integer lane: deopt unless zero sign is dead. */
            tj_test_rax_rax(c);
            tj_emit_jcc_label(c, 0x85, ok); /* jnz ok */
            tj_emit8(&c->code, 0x48); tj_emit8(&c->code, 0x31);
            tj_emit8(&c->code, 0xD1);       /* xor rcx, rdx */
            tj_emit_jcc_label(c, 0x88, c->ldeopt); /* js deopt */
            tj_label_define(c, ok);
        }
        tj_emit_safe_range_check(c);
        break;
    }
    case '/':
        tj_emit_div_guard(c);
        tj_cqo(c);
        tj_idiv_rcx(c);
        /* JS division has double semantics: a non-zero remainder would be a
         * fraction, so only exact integer divisions stay on the fast path. */
        tj_test_rdx_rdx(c);
        tj_emit_jcc_label(c, 0x85, c->ldeopt); /* jnz deopt */
        if (!c->zero_sign_dead) {
            /* 0 / negative is JS -0: deopt unless zero sign is dead. */
            int ok = tj_label_new(c);
            tj_test_rax_rax(c);
            tj_emit_jcc_label(c, 0x85, ok); /* jnz ok */
            tj_test_rcx_rcx(c);
            tj_emit_jcc_label(c, 0x88, c->ldeopt); /* js deopt */
            tj_label_define(c, ok);
        }
        break;
    case '%': {
        int ok = tj_label_new(c);
        tj_emit_div_guard(c);
        tj_cqo(c);
        tj_idiv_rcx(c);
        /* JS remainder keeps the dividend's sign: an exact division of
         * a negative dividend is -0, which the integer lane cannot
         * represent, so deopt. Remainder 0 with a != 0 implies q != 0,
         * and sign(a) = sign(q) XOR sign(b): xor rcx,rax; js deopt. */
        if (!c->zero_sign_dead) {
            tj_test_rdx_rdx(c);
            tj_emit_jcc_label(c, 0x85, ok); /* jnz ok */
            tj_emit8(&c->code, 0x48); tj_emit8(&c->code, 0x31);
            tj_emit8(&c->code, 0xC1);       /* xor rcx, rax */
            tj_emit_jcc_label(c, 0x88, c->ldeopt); /* js deopt */
            tj_label_define(c, ok);
        }
        tj_mov_rax_rdx(c);
        break;
    }
    case '&':
        tj_movsxd_rax_eax(c);
        tj_movsxd_rcx_ecx(c);
        tj_and_rax_rcx(c);
        break;
    case '|':
        tj_movsxd_rax_eax(c);
        tj_movsxd_rcx_ecx(c);
        tj_or_rax_rcx(c);
        break;
    case '^':
        tj_movsxd_rax_eax(c);
        tj_movsxd_rcx_ecx(c);
        tj_xor_rax_rcx(c);
        break;
    case 'L': /* << */
        tj_zero_ext_rcx(c);
        tj_and_ecx_imm8(c, 31);
        tj_movsxd_rax_eax(c);
        tj_shl_eax_cl(c);
        tj_movsxd_rax_eax(c);
        break;
    case 'R': /* >> (arithmetic) */
        tj_zero_ext_rcx(c);
        tj_and_ecx_imm8(c, 31);
        tj_movsxd_rax_eax(c);
        tj_sar_eax_cl(c);
        tj_movsxd_rax_eax(c);
        break;
    case 'U': /* >>> (unsigned) */
        tj_zero_ext_rcx(c);
        tj_and_ecx_imm8(c, 31);
        tj_zero_ext_rax(c);
        tj_shr_eax_cl(c);
        break;
    default:
        tj_fail(c, "internal: bad binary operator");
        return;
    }
    tj_push_rax(c);
    c->depth++;
}

static void tj_compare(TJComp *c, unsigned cc)
{
    tj_pop_rcx(c);
    tj_pop_rax(c);
    c->depth -= 2;
    tj_cmp_rax_rcx(c);
    tj_setcc_al(c, cc);
    tj_push_rax(c);
    c->depth++;
}

static void tj_emit_call_self(TJComp *c)
{
    int pad = (c->depth & 1) != 0;
    size_t pos;

    /* Native recursion guard: r11 holds prog->stack_floor itself (loaded
     * by the entry shim on every top-level entry, after tj_arm_stack) and
     * r10 holds the deopt sentinel; generated code never clobbers either,
     * so both survive recursive calls. Register compares keep the guard
     * off memory: no [r11] load and no movabs per call. If rsp fell below
     * the floor, bail out before the recursive call; the sentinel
     * propagates back to the interpreter, which enforces RangeError. */
    tj_emit8(&c->code, 0x4C);
    tj_emit8(&c->code, 0x39);
    tj_emit8(&c->code, 0xDC); /* cmp rsp, r11 */
    tj_emit_jcc_label(c, 0x82, c->ldeopt); /* jb deopt */

    if (pad)
        tj_sub_rsp8(c);
    tj_emit8(&c->code, 0xE8);
    pos = c->code.len;
    tj_emit32(&c->code, 0);
    if (c->nselfcalls >= TJ_MAX_SELFCALLS) {
        tj_fail(c, "too many recursive calls");
        return;
    }
    c->selfcalls[c->nselfcalls++] = pos;
    if (pad)
        tj_add_rsp8(c);
}

/* Pop argument values (pushed left to right) into the ABI registers. */
static void tj_pop_call_args(TJComp *c, int nargs)
{
#ifdef _WIN32
    static const int regs[4] = { TJ_RCX, TJ_RDX, TJ_R8, TJ_R9 };
#else
    static const int regs[6] = { TJ_RDI, TJ_RSI, TJ_RDX, TJ_RCX, TJ_R8, TJ_R9 };
#endif
    int i;
    for (i = nargs - 1; i >= 0; i--)
        tj_pop_reg(c, regs[i]);
    c->depth -= nargs;
}

/* ------------------------------------------------------------------ */
/* Parser / compiler                                                   */
/* ------------------------------------------------------------------ */

static int tj_parse_assign(TJComp *c);
static int tj_stmt(TJComp *c);

/* Parse an expression that is used as a condition: boolean operators are
 * allowed here because the value is tested immediately. */
static int tj_cond_expr(TJComp *c)
{
    int ok;
    c->cond_ctx++;
    ok = tj_parse_assign(c);
    c->cond_ctx--;
    return ok;
}

static int tj_parse_call(TJComp *c)
{
    int nargs = 0;

    if (c->inline_ret >= 0)
        return tj_fail(c, "recursive calls inside an inlined function are not supported");
    if (!tj_accept(c, "("))
        return tj_fail(c, "expected '(' after callee");
    if (!tj_accept(c, ")")) {
        for (;;) {
            int saved = c->cond_ctx;
            int saved_z = c->zero_sign_dead;
            c->cond_ctx = 0;
            c->zero_sign_dead = 0; /* argument can escape into callee */
            if (!tj_parse_assign(c)) {
                c->cond_ctx = saved;
                c->zero_sign_dead = saved_z;
                return 0;
            }
            c->cond_ctx = saved;
            c->zero_sign_dead = saved_z;
            nargs++;
            if (tj_accept(c, ","))
                continue;
            break;
        }
        if (!tj_accept(c, ")"))
            return tj_fail(c, "expected ')' after arguments");
    }
    if (nargs != c->nparams)
        return tj_fail(c, "recursive call argument count must match parameters");
    if (nargs > TJ_MAX_PARAMS)
        return tj_fail(c, "too many call arguments");

    tj_pop_call_args(c, nargs);
    tj_emit_call_self(c);
    if (c->failed)
        return 0;
    /* A deopt inside a recursive call must bail out of the whole expression
     * tree instead of turning the sentinel into an integer. */
    tj_emit8(&c->code, 0x4C);
    tj_emit8(&c->code, 0x39);
    tj_emit8(&c->code, 0xD0); /* cmp rax, r10 (deopt sentinel) */
    tj_emit_jcc_label(c, 0x84, c->ldeopt); /* je deopt */
    tj_push_rax(c);
    c->depth++;
    return 1;
}

/* Inline a call to a global helper function resolved by source text. The
 * helper must be a pure side-effect-free function in the TJ subset with no
 * nested calls; arguments and locals get fresh slots in the caller frame,
 * `return` jumps to a local end label and the fall-through path deopts. */
static int tj_parse_inline_call(TJComp *c, const char *name)
{
    int base = c->depth;
    int nargs = 0, nparams = 0, i, ok = 0;
    int wrapped = 0;
    int ret_label;
    char pnames[TJ_MAX_PARAMS][40];
    char cname[40];
    const char *csrc = NULL;
    int clen = 0;
    const char *save_p;
    char save_self[40];
    int save_scope, save_inline_ret, save_cond, save_z, save_nloops, save_nbrk;
    int save_nlocals;

    if (c->inline_ret >= 0)
        return tj_fail(c, "nested inline calls are not supported");
    if (!tj_accept(c, "("))
        return tj_fail(c, "expected '(' after callee");
    if (!tj_accept(c, ")")) {
        for (;;) {
            int saved = c->cond_ctx;
            int saved_z = c->zero_sign_dead;
            c->cond_ctx = 0;
            c->zero_sign_dead = 0; /* argument can escape into callee */
            if (!tj_parse_assign(c)) {
                c->cond_ctx = saved;
                c->zero_sign_dead = saved_z;
                return 0;
            }
            c->cond_ctx = saved;
            c->zero_sign_dead = saved_z;
            nargs++;
            if (nargs > TJ_MAX_PARAMS)
                return tj_fail(c, "too many call arguments");
            if (tj_accept(c, ","))
                continue;
            break;
        }
        if (!tj_accept(c, ")"))
            return tj_fail(c, "expected ')' after arguments");
    }
    if (c->resolve_global == NULL)
        return tj_fail(c, "calls to other functions are not supported");
    csrc = c->resolve_global(c->resolve_opaque, name, &clen);
    if (csrc == NULL || clen <= 0)
        return tj_fail(c, "unknown function");

    save_p = c->p;
    save_scope = c->scope_base;
    save_inline_ret = c->inline_ret;
    save_cond = c->cond_ctx;
    save_z = c->zero_sign_dead;
    c->zero_sign_dead = 0; /* helper body values can escape via return */
    save_nloops = c->nloops;
    save_nbrk = c->nbrk;
    save_nlocals = c->nlocals;
    memcpy(save_self, c->self_name, sizeof(save_self));

    c->p = csrc;
    c->cond_ctx = 0;
    c->nloops = 0;
    c->nbrk = 0;
    c->scope_base = c->nlocals;
    c->self_name[0] = '\0';
    c->inline_ret = -1;

    tj_ws(c);
    if (tj_accept(c, "("))
        wrapped = 1;
    if (!tj_accept(c, "function"))
        goto out;
    tj_ws(c);
    if (tj_isid0(*c->p)) {
        if (!tj_ident(c, cname, sizeof(cname)))
            goto out;
    }
    if (!tj_accept(c, "("))
        goto out;
    if (!tj_accept(c, ")")) {
        for (;;) {
            if (nparams >= TJ_MAX_PARAMS)
                goto out;
            if (!tj_ident(c, pnames[nparams], sizeof(pnames[nparams])))
                goto out;
            nparams++;
            if (tj_accept(c, ","))
                continue;
            break;
        }
        if (!tj_accept(c, ")"))
            goto out;
    }
    if (!tj_accept(c, "{"))
        goto out;
    if (nargs != nparams)
        goto out;
    {
        int slots[TJ_MAX_PARAMS];
        for (i = 0; i < nparams; i++) {
            slots[i] = tj_local_add(c, pnames[i]);
            if (slots[i] < 0)
                goto out;
        }
        for (i = nargs - 1; i >= 0; i--) {
            tj_pop_rax(c);
            c->depth--;
            tj_store_slot(c, slots[i]);
        }
    }
    if (c->depth != base)
        goto out;
    ret_label = tj_label_new(c);
    if (ret_label < 0)
        goto out;
    c->inline_ret = ret_label;
    while (!tj_accept(c, "}")) {
        if (!tj_stmt(c))
            goto out;
    }
    if (wrapped && !tj_accept(c, ")"))
        goto out;
    tj_ws(c);
    if (tj_accept(c, ";"))
        tj_ws(c);
    if (*c->p != '\0')
        goto out;
    /* Falling off the end returns undefined in JS, which is outside the
     * integer subset: bail out to the interpreter. */
    tj_emit_jmp_label(c, c->ldeopt);
    tj_label_define(c, ret_label);
    if (c->depth != base)
        goto out;
    tj_push_rax(c);
    c->depth++;
    if (c->ndeps >= TJ_MAX_DEPS)
        goto out;
    {
        char *nm = (char *)malloc(strlen(name) + 1);
        char *ss = (char *)malloc((size_t)clen + 1);
        if (nm == NULL || ss == NULL) {
            free(nm);
            free(ss);
            goto out;
        }
        strcpy(nm, name);
        memcpy(ss, csrc, (size_t)clen);
        ss[clen] = '\0';
        c->deps[c->ndeps].name = nm;
        c->deps[c->ndeps].src = ss;
        c->deps[c->ndeps].len = clen;
        c->ndeps++;
    }
    ok = 1;
out:
    c->p = save_p;
    c->scope_base = save_scope;
    c->inline_ret = save_inline_ret;
    c->cond_ctx = save_cond;
    c->zero_sign_dead = save_z;
    c->nloops = save_nloops;
    c->nbrk = save_nbrk;
    c->nlocals = save_nlocals;
    memcpy(c->self_name, save_self, sizeof(save_self));
    if (!ok) {
        if (!c->failed)
            tj_fail(c, "invalid inline function");
        return 0;
    }
    return 1;
}

/* primary: leaves one value on the machine stack. Returns lvalue slot in
 * *lv_slot when the primary is a plain local identifier, else -1. */
static int tj_parse_primary(TJComp *c, int *lv_slot)
{
    int64_t num;
    char name[40];

    *lv_slot = -1;
    tj_ws(c);

    if (tj_number(c, &num)) {
        if (num > TJ_SAFE_INT_MAX)
            return tj_fail(c, "number literal outside the safe integer range");
        tj_mov_rax_imm64(c, num);
        tj_push_rax(c);
        c->depth++;
        return 1;
    }
    if (c->failed)
        return 0;
    if (tj_accept(c, "(")) {
        if (!tj_parse_assign(c))
            return 0;
        if (!tj_accept(c, ")"))
            return tj_fail(c, "expected ')'");
        return 1;
    }
    if (tj_ident(c, name, sizeof(name))) {
        int slot;
        if (strcmp(name, "arguments") == 0) {
            char prop[40];
            if (!tj_accept(c, "."))
                return tj_fail(c, "unsupported use of 'arguments'");
            if (!tj_ident(c, prop, sizeof(prop)) ||
                strcmp(prop, "callee") != 0)
                return tj_fail(c, "unsupported use of 'arguments'");
            return tj_parse_call(c);
        }
        if (tj_tok(c, "(")) {
            if (c->self_name[0] != '\0' && strcmp(name, c->self_name) == 0)
                return tj_parse_call(c);
            return tj_parse_inline_call(c, name);
        }
        slot = tj_local_find(c, name);
        if (slot < 0)
            return tj_fail(c, "unknown identifier");
        tj_load_slot(c, slot);
        tj_push_rax(c);
        c->depth++;
        *lv_slot = slot;
        return 1;
    }
    return tj_fail(c, "expected expression");
}

static int tj_parse_postfix(TJComp *c)
{
    int slot;
    if (!tj_parse_primary(c, &slot))
        return 0;
    for (;;) {
        int inc;
        tj_ws(c);
        if (c->p[0] == '+' && c->p[1] == '+')
            inc = 1;
        else if (c->p[0] == '-' && c->p[1] == '-')
            inc = 0;
        else
            break;
        if (slot < 0)
            return tj_fail(c, "++/-- needs an identifier");
        if (c->local_const[slot])
            return tj_fail(c, "assignment to const");
        c->p += 2;
        tj_pop_rax(c);
        c->depth--;
        tj_mov_rcx_rax(c); /* old value */
        if (inc)
            tj_add_rax_imm8(c, 1);
        else
            tj_sub_rax_imm8(c, 1);
        tj_emit_safe_range_check(c);
        tj_store_slot(c, slot);
        tj_mov_rax_rcx(c);
        tj_push_rax(c);
        c->depth++;
    }
    return 1;
}

/* Probe a standalone numeric literal operand (followed only by a token that
 * cannot continue a tighter-binding expression). Used by the immediate fast
 * paths in parse_add/parse_rel so `n - 1` and `n < 2` avoid pushing/poping
 * the literal through the value stack. */
static int tj_number_ahead_plain(TJComp *c, int64_t *out)
{
    const char *save = c->p;
    const char *p;
    int64_t v;
    char ch;

    while (*c->p == ' ' || *c->p == '\t') c->p++;
    if (!(*c->p >= '0' && *c->p <= '9')) { c->p = save; return 0; }
    if (!tj_number(c, &v) || c->failed) { c->p = save; return 0; }
    p = c->p;
    while (*p == ' ' || *p == '\t') p++;
    ch = *p;
    if (!(ch == 0 || ch == ')' || ch == ';' || ch == ',' || ch == '?' ||
          ch == ':' || ch == '}' || ch == ']' || ch == '\n' || ch == '\r')) {
        c->p = save;
        return 0;
    }
    c->p = p;
    *out = v;
    return 1;
}

static int tj_parse_unary(TJComp *c)
{
    char name[40];
    int slot;

    if (tj_accept(c, "++") || tj_accept(c, "--")) {
        int inc = c->p[-1] == '+';
        if (!tj_ident(c, name, sizeof(name)))
            return tj_fail(c, "++/-- needs an identifier");
        slot = tj_local_find(c, name);
        if (slot < 0)
            return tj_fail(c, "unknown identifier");
        if (c->local_const[slot])
            return tj_fail(c, "assignment to const");
        tj_load_slot(c, slot);
        if (inc)
            tj_add_rax_imm8(c, 1);
        else
            tj_sub_rax_imm8(c, 1);
        tj_emit_safe_range_check(c);
        tj_store_slot(c, slot);
        tj_push_rax(c);
        c->depth++;
        return 1;
    }
    if (tj_accept(c, "-")) {
        if (!tj_parse_unary(c))
            return 0;
        tj_pop_rax(c);
        c->depth--;
        tj_neg_rax(c);
        if (!c->zero_sign_dead) {
            /* -(0) is JS -0: deopt unless zero sign is dead. */
            int ok = tj_label_new(c);
            tj_test_rax_rax(c);
            tj_emit_jcc_label(c, 0x85, ok); /* jnz ok */
            tj_emit_jcc_label(c, 0x84, c->ldeopt); /* jz deopt */
            tj_label_define(c, ok);
        }
        tj_emit_safe_range_check(c);
        tj_push_rax(c);
        c->depth++;
        return 1;
    }
    if (tj_accept(c, "+"))
        return tj_parse_unary(c);
    if (tj_accept(c, "~")) {
        if (!tj_parse_unary(c))
            return 0;
        tj_pop_rax(c);
        c->depth--;
        tj_movsxd_rax_eax(c);
        tj_not_rax(c);
        tj_push_rax(c);
        c->depth++;
        return 1;
    }
    if (tj_accept(c, "!")) {
        if (!c->cond_ctx)
            return tj_fail(c, "'!' is only supported in a condition");
        if (!tj_parse_unary(c))
            return 0;
        tj_pop_rax(c);
        c->depth--;
        tj_test_rax_rax(c);
        tj_setcc_al(c, 0x94); /* sete */
        tj_push_rax(c);
        c->depth++;
        return 1;
    }
    return tj_parse_postfix(c);
}

static int tj_parse_mul(TJComp *c)
{
    if (!tj_parse_unary(c))
        return 0;
    for (;;) {
        char op;
        tj_ws(c);
        if (*c->p == '*') {
            op = '*';
            c->p++;
        } else if (*c->p == '/') {
            op = '/';
            c->p++;
        } else if (*c->p == '%') {
            op = '%';
            c->p++;
        } else {
            break;
        }
        {
            /* x / -0 is -Infinity: zero sign of a divisor is observable
             * even when the quotient itself is added to an integer. */
            int saved_z = c->zero_sign_dead;
            if (op == '/')
                c->zero_sign_dead = 0;
            if (!tj_parse_unary(c)) {
                c->zero_sign_dead = saved_z;
                return 0;
            }
            c->zero_sign_dead = saved_z;
        }
        tj_binop(c, op);
        if (c->failed)
            return 0;
    }
    return 1;
}

static int tj_parse_add(TJComp *c)
{
    if (!tj_parse_mul(c))
        return 0;
    for (;;) {
        char op;
        tj_ws(c);
        if (c->p[0] == '+' && c->p[1] == '+') {
            /* leave prefix increment to the next unary position */
            break;
        }
        if (c->p[0] == '-' && c->p[1] == '-')
            break;
        if (*c->p == '+') {
            op = '+';
            c->p++;
        } else if (*c->p == '-') {
            op = '-';
            c->p++;
        } else {
            break;
        }
        {
            int64_t imm;
            if (tj_number_ahead_plain(c, &imm)) {
                tj_pop_rax(c);
                c->depth--;
                if (op == '+') tj_add_rax_imm64(c, imm);
                else tj_sub_rax_imm64(c, imm);
                tj_emit_safe_range_check(c);
                tj_push_rax(c);
                c->depth++;
                continue;
            }
        }
        c->zero_sign_dead++;
        if (!tj_parse_mul(c)) {
            c->zero_sign_dead--;
            return 0;
        }
        c->zero_sign_dead--;
        tj_binop(c, op);
        if (c->failed)
            return 0;
    }
    return 1;
}

static int tj_parse_shift(TJComp *c)
{
    if (!tj_parse_add(c))
        return 0;
    for (;;) {
        char op;
        tj_ws(c);
        if (c->p[0] == '<' && c->p[1] == '<' && c->p[2] != '=') {
            op = 'L';
            c->p += 2;
        } else if (c->p[0] == '>' && c->p[1] == '>' && c->p[2] == '>' &&
                   c->p[3] != '=') {
            op = 'U';
            c->p += 3;
        } else if (c->p[0] == '>' && c->p[1] == '>' && c->p[2] != '>' &&
                   c->p[2] != '=') {
            op = 'R';
            c->p += 2;
        } else {
            break;
        }
        {
            int64_t imm;
            if (tj_number_ahead_plain(c, &imm)) {
                tj_pop_rax(c);
                c->depth--;
                tj_bitop_imm(c, op, imm);
                tj_push_rax(c);
                c->depth++;
                continue;
            }
        }
        if (!tj_parse_add(c))
            return 0;
        tj_binop(c, op);
        if (c->failed)
            return 0;
    }
    return 1;
}

static int tj_parse_rel(TJComp *c)
{
    if (!tj_parse_shift(c))
        return 0;
    for (;;) {
        unsigned cc;
        tj_ws(c);
        if (tj_accept(c, "<="))
            cc = 0x9E; /* setle */
        else if (tj_accept(c, ">="))
            cc = 0x9D; /* setge */
        else if (tj_accept(c, "<"))
            cc = 0x9C; /* setl */
        else if (tj_accept(c, ">"))
            cc = 0x9F; /* setg */
        else
            break;
        if (!c->cond_ctx)
            return tj_fail(c, "comparisons are only supported in a condition");
        {
            int64_t imm;
            if (tj_number_ahead_plain(c, &imm)) {
                tj_pop_rax(c);
                c->depth--;
                tj_cmp_rax_imm64(c, imm);
                tj_setcc_al(c, cc);
                tj_push_rax(c);
                c->depth++;
                continue;
            }
        }
        if (!tj_parse_shift(c))
            return 0;
        tj_compare(c, cc);
    }
    return 1;
}

static int tj_parse_eq(TJComp *c)
{
    if (!tj_parse_rel(c))
        return 0;
    for (;;) {
        unsigned cc;
        tj_ws(c);
        if (tj_accept(c, "===") || tj_accept(c, "=="))
            cc = 0x94; /* sete */
        else if (tj_accept(c, "!==") || tj_accept(c, "!="))
            cc = 0x95; /* setne */
        else
            break;
        if (!c->cond_ctx)
            return tj_fail(c, "comparisons are only supported in a condition");
        if (!tj_parse_rel(c))
            return 0;
        tj_compare(c, cc);
    }
    return 1;
}

static int tj_parse_bitand(TJComp *c)
{
    if (!tj_parse_eq(c))
        return 0;
    for (;;) {
        tj_ws(c);
        if (c->p[0] == '&' && c->p[1] != '&' && c->p[1] != '=')
            c->p++;
        else
            break;
        {
            int64_t imm;
            if (tj_number_ahead_plain(c, &imm)) {
                tj_pop_rax(c);
                c->depth--;
                tj_bitop_imm(c, '&', imm);
                tj_push_rax(c);
                c->depth++;
                continue;
            }
        }
        if (!tj_parse_eq(c))
            return 0;
        tj_binop(c, '&');
        if (c->failed)
            return 0;
    }
    return 1;
}

static int tj_parse_bitxor(TJComp *c)
{
    if (!tj_parse_bitand(c))
        return 0;
    for (;;) {
        tj_ws(c);
        if (c->p[0] == '^' && c->p[1] != '=')
            c->p++;
        else
            break;
        {
            int64_t imm;
            if (tj_number_ahead_plain(c, &imm)) {
                tj_pop_rax(c);
                c->depth--;
                tj_bitop_imm(c, '^', imm);
                tj_push_rax(c);
                c->depth++;
                continue;
            }
        }
        if (!tj_parse_bitand(c))
            return 0;
        tj_binop(c, '^');
        if (c->failed)
            return 0;
    }
    return 1;
}

static int tj_parse_bitor(TJComp *c)
{
    if (!tj_parse_bitxor(c))
        return 0;
    for (;;) {
        tj_ws(c);
        if (c->p[0] == '|' && c->p[1] != '|' && c->p[1] != '=')
            c->p++;
        else
            break;
        {
            int64_t imm;
            if (tj_number_ahead_plain(c, &imm)) {
                tj_pop_rax(c);
                c->depth--;
                tj_bitop_imm(c, '|', imm);
                tj_push_rax(c);
                c->depth++;
                continue;
            }
        }
        if (!tj_parse_bitxor(c))
            return 0;
        tj_binop(c, '|');
        if (c->failed)
            return 0;
    }
    return 1;
}

static int tj_parse_and(TJComp *c)
{
    if (!tj_parse_bitor(c))
        return 0;
    while (tj_tok(c, "&&")) {
        int lfalse, lend;
        if (!c->cond_ctx)
            return tj_fail(c, "'&&' is only supported in a condition");
        tj_accept(c, "&&");
        /* stack: lhs */
        tj_pop_rax(c);
        c->depth--;
        lfalse = tj_label_new(c);
        lend = tj_label_new(c);
        if (lfalse < 0 || lend < 0)
            return 0;
        tj_emit_cond_jump(c, 0, lfalse);
        if (!tj_parse_bitor(c))
            return 0;
        tj_pop_rax(c);
        c->depth--;
        tj_emit_jmp_label(c, lend);
        tj_label_define(c, lfalse);
        tj_mov_rax_imm64(c, 0);
        tj_label_define(c, lend);
        tj_push_rax(c);
        c->depth++;
    }
    return 1;
}

static int tj_parse_or(TJComp *c)
{
    if (!tj_parse_and(c))
        return 0;
    while (tj_tok(c, "||")) {
        int ltrue, lend;
        if (!c->cond_ctx)
            return tj_fail(c, "'||' is only supported in a condition");
        tj_accept(c, "||");
        tj_pop_rax(c);
        c->depth--;
        ltrue = tj_label_new(c);
        lend = tj_label_new(c);
        if (ltrue < 0 || lend < 0)
            return 0;
        tj_emit_cond_jump(c, 1, ltrue);
        if (!tj_parse_and(c))
            return 0;
        tj_pop_rax(c);
        c->depth--;
        tj_emit_jmp_label(c, lend);
        tj_label_define(c, ltrue);
        /* rax already holds the non-zero lhs */
        tj_label_define(c, lend);
        tj_push_rax(c);
        c->depth++;
    }
    return 1;
}

/* Condition of ?: has to stop at the logical-or level so the '?' itself is
 * not consumed by an assignment/ternary recursion. */
static int tj_cond_or(TJComp *c)
{
    int ok;
    c->cond_ctx++;
    ok = tj_parse_or(c);
    c->cond_ctx--;
    return ok;
}

/* True when a ternary '?' occurs at nesting depth 0 in the expression that
 * starts at c->p. Boolean operators are only legal inside that condition;
 * without this lookahead every value expression would be parsed in condition
 * context and could leak a raw int where JS expects a boolean. */
static int tj_ternary_ahead(TJComp *c)
{
    const char *p = c->p;
    int depth = 0;

    while (*p) {
        if (p[0] == '/' && p[1] == '/') {
            p += 2;
            while (*p && *p != '\n')
                p++;
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/'))
                p++;
            if (*p)
                p += 2;
            continue;
        }
        if (*p == '(') {
            depth++;
        } else if (*p == ')') {
            if (depth == 0)
                break;
            depth--;
        } else if (depth == 0 &&
                   (*p == ';' || *p == ',' || *p == '}' || *p == ':')) {
            break;
        } else if (depth == 0 && *p == '?') {
            return 1;
        }
        p++;
    }
    return 0;
}

static int tj_parse_ternary(TJComp *c)
{
    if (tj_ternary_ahead(c)) {
        int base, lfalse, lend;

        if (!tj_cond_or(c))
            return 0;
        if (!tj_accept(c, "?"))
            return tj_fail(c, "expected '?' in conditional expression");
        base = c->depth - 1; /* condition leaves one value */

        tj_pop_rax(c);
        c->depth = base;
        lfalse = tj_label_new(c);
        lend = tj_label_new(c);
        if (lfalse < 0 || lend < 0)
            return 0;
        tj_emit_cond_jump(c, 0, lfalse);

        if (!tj_parse_assign(c))
            return 0;
        if (c->depth != base + 1)
            return tj_fail(c, "inconsistent ternary branch");
        tj_pop_rax(c);
        c->depth = base;
        tj_emit_jmp_label(c, lend);

        if (!tj_accept(c, ":"))
            return tj_fail(c, "expected ':' in conditional expression");
        tj_label_define(c, lfalse);
        if (!tj_parse_assign(c))
            return 0;
        if (c->depth != base + 1)
            return tj_fail(c, "inconsistent ternary branch");
        tj_pop_rax(c);
        c->depth = base;

        tj_label_define(c, lend);
        tj_push_rax(c);
        c->depth++;
        return 1;
    }
    return tj_parse_or(c);
}

/* Match an assignment operator. Returns 1 and stores the op char or '=' for
 * plain assignment. Never consumes '==' / '==='. */
static int tj_assign_op(TJComp *c, char *out)
{
    tj_ws(c);
    if (c->p[0] == '>' && c->p[1] == '>' && c->p[2] == '>' && c->p[3] == '=') {
        c->p += 4; *out = 'U'; return 1;
    }
    if (c->p[0] == '>' && c->p[1] == '>' && c->p[2] == '=') {
        c->p += 3; *out = 'R'; return 1;
    }
    if (c->p[0] == '<' && c->p[1] == '<' && c->p[2] == '=') {
        c->p += 3; *out = 'L'; return 1;
    }
    if (c->p[0] == '+' && c->p[1] == '=') { c->p += 2; *out = '+'; return 1; }
    if (c->p[0] == '-' && c->p[1] == '=') { c->p += 2; *out = '-'; return 1; }
    if (c->p[0] == '*' && c->p[1] == '=') { c->p += 2; *out = '*'; return 1; }
    if (c->p[0] == '/' && c->p[1] == '=') { c->p += 2; *out = '/'; return 1; }
    if (c->p[0] == '%' && c->p[1] == '=') { c->p += 2; *out = '%'; return 1; }
    if (c->p[0] == '&' && c->p[1] == '=') { c->p += 2; *out = '&'; return 1; }
    if (c->p[0] == '|' && c->p[1] == '=') { c->p += 2; *out = '|'; return 1; }
    if (c->p[0] == '^' && c->p[1] == '=') { c->p += 2; *out = '^'; return 1; }
    if (c->p[0] == '=' && c->p[1] != '=') { c->p += 1; *out = '='; return 1; }
    return 0;
}

static int tj_parse_assign(TJComp *c)
{
    const char *save = c->p;
    char name[40];
    char op;

    tj_ws(c);
    if (tj_ident(c, name, sizeof(name))) {
        int slot = tj_local_find(c, name);
        if (slot >= 0 && c->local_const[slot]) {
            const char *save2 = c->p;
            char dummy;
            if (tj_assign_op(c, &dummy))
                return tj_fail(c, "assignment to const");
            c->p = save2;
        }
        if (slot >= 0 && tj_assign_op(c, &op)) {
            if (op == '=') {
                int saved = c->cond_ctx;
                int saved_z = c->zero_sign_dead;
                c->cond_ctx = 0;
                c->zero_sign_dead = 0; /* stored value can escape */
                if (!tj_parse_assign(c)) {
                    c->cond_ctx = saved;
                    c->zero_sign_dead = saved_z;
                    return 0;
                }
                c->cond_ctx = saved;
                c->zero_sign_dead = saved_z;
                if (c->depth < 1)
                    return tj_fail(c, "internal stack underflow");
                tj_pop_rax(c);
                c->depth--;
                tj_store_slot(c, slot);
                tj_push_rax(c);
                c->depth++;
                return 1;
            }
            tj_load_slot(c, slot);
            tj_push_rax(c);
            c->depth++;
            {
                int saved = c->cond_ctx;
                int saved_z = c->zero_sign_dead;
                c->cond_ctx = 0;
                /* s += e / s -= e: zero sign of e is unobservable.
                 * Other compound ops store e's effect in a form where
                 * it can escape (s *= -0), so clear there. */
                c->zero_sign_dead = (op == '+' || op == '-') ? 1 : 0;
                if (!tj_parse_assign(c)) {
                    c->cond_ctx = saved;
                    c->zero_sign_dead = saved_z;
                    return 0;
                }
                c->cond_ctx = saved;
                c->zero_sign_dead = saved_z;
            }
            tj_binop(c, op);
            if (c->failed)
                return 0;
            tj_pop_rax(c);
            c->depth--;
            tj_store_slot(c, slot);
            tj_push_rax(c);
            c->depth++;
            return 1;
        }
    }
    c->p = save;
    return tj_parse_ternary(c);
}

static int tj_expr_discard(TJComp *c)
{
    if (!tj_parse_assign(c))
        return 0;
    if (c->depth < 1)
        return tj_fail(c, "internal stack underflow");
    tj_pop_rax(c);
    c->depth--;
    return 1;
}

/* var/let/const declaration. let/const are accepted only in the shape
 * where function-scoped slots are exact: a fresh name (no shadowing, no
 * redeclaration, initializer cannot see the new binding, so no TDZ case)
 * with an initializer. Anything else rejects and the interpreter owns it.
 * const slots reject every later write at compile time. */
static int tj_var_decl(TJComp *c, int need_semi)
{
    int is_lexical = 0, is_const = 0;
    if (tj_accept(c, "var")) {
    } else if (tj_accept(c, "let")) {
        is_lexical = 1;
    } else if (tj_accept(c, "const")) {
        is_lexical = 1;
        is_const = 1;
    } else {
        return tj_fail(c, "expected declaration");
    }
    do {
        char name[40];
        int slot;
        if (!tj_ident(c, name, sizeof(name)))
            return tj_fail(c, "expected variable name");
        if (is_lexical && tj_local_find(c, name) >= 0)
            return tj_fail(c, "let/const shadowing outside subset");
        if (!tj_accept(c, "="))
            return tj_fail(c, "variable declaration needs an initializer");
        if (!tj_parse_assign(c))
            return 0;
        if (c->depth < 1)
            return tj_fail(c, "internal stack underflow");
        tj_pop_rax(c);
        c->depth--;
        slot = tj_local_add(c, name);
        if (slot < 0)
            return 0;
        if (is_const)
            c->local_const[slot] = 1;
        tj_store_slot(c, slot);
    } while (tj_accept(c, ","));
    if (need_semi && !tj_accept(c, ";"))
        return tj_fail(c, "expected ';' after declaration");
    return 1;
}


/* Scan ahead from just after "return": is this exactly `return self(...);`
 * (or `return self(...) }` / ASI newline) with nothing after the call?
 * Pure text scan with paren nesting, strings and comments skipped, so a
 * following operator (`return self(x) + 1`) is never mistaken for a tail
 * call. Returns 1 when the whole return expression is the self call. */
static int tj_tail_call_ahead(TJComp *c)
{
    const char *p = c->p;
    size_t n;
    int depth = 0;
    if (c->self_name[0] == '\0')
        return 0;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    n = strlen(c->self_name);
    if (strncmp(p, c->self_name, n) != 0 || tj_isid(p[n]))
        return 0;
    p += n;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    if (*p != '(')
        return 0;
    for (; *p; p++) {
        if (*p == '"' || *p == '\'' || *p == '`') {
            char q = *p++;
            while (*p && *p != q) {
                if (*p == '\\' && p[1])
                    p++;
                p++;
            }
            if (!*p)
                return 0;
        } else if (p[0] == '/' && p[1] == '/') {
            while (*p && *p != '\n')
                p++;
            if (!*p)
                return 0;
        } else if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/'))
                p++;
            if (!*p)
                return 0;
            p++;
        } else if (*p == '(' || *p == '[' || *p == '{') {
            depth++;
        } else if (*p == ')' || *p == ']' || *p == '}') {
            depth--;
            if (depth == 0) {
                if (*p != ')')
                    return 0;
                p++;
                while (*p == ' ' || *p == '\t' || *p == '\r')
                    p++;
                /* ';', '}', newline (ASI) or end: pure tail call */
                return *p == ';' || *p == '}' || *p == '\n' || *p == '\0';
            }
            if (depth < 0)
                return 0;
        }
    }
    return 0;
}

/* Compile `return self(args);` in strict mode as a proper tail call:
 * evaluate every argument first (left to right, pushed), then move them
 * into the parameter slots and jump back to the body. No native frame is
 * pushed, so a strict tail-recursive loop runs in constant stack exactly
 * like the interpreter trampoline, only native. Non-parameter locals are
 * zeroed by the cleanup block in tj_finalize (fresh-frame semantics). */
static int tj_parse_tail_call(TJComp *c)
{
    static const int temps[TJ_MAX_PARAMS] = { TJ_R8, TJ_R9, TJ_RCX, TJ_RDX };
    char name[40];
    int nargs = 0, i;

    if (!tj_ident(c, name, sizeof(name)))
        return tj_fail(c, "expected self name in tail call");
    if (!tj_accept(c, "("))
        return tj_fail(c, "expected '(' in tail call");
    if (!tj_accept(c, ")")) {
        for (;;) {
            int saved = c->cond_ctx;
            int saved_z = c->zero_sign_dead;
            c->cond_ctx = 0;
            c->zero_sign_dead = 0;
            if (!tj_parse_assign(c)) {
                c->cond_ctx = saved;
                c->zero_sign_dead = saved_z;
                return 0;
            }
            c->cond_ctx = saved;
            c->zero_sign_dead = saved_z;
            nargs++;
            if (tj_accept(c, ","))
                continue;
            break;
        }
        if (!tj_accept(c, ")"))
            return tj_fail(c, "expected ')' after tail call arguments");
    }
    if (nargs != c->nparams)
        return tj_fail(c, "tail call argument count must match parameters");
    tj_accept(c, ";");
    for (i = nargs - 1; i >= 0; i--)
        tj_pop_reg(c, temps[i]);
    c->depth -= nargs;
    for (i = 0; i < nargs; i++)
        tj_store_param_reg(c, i, temps[i]);
    c->has_tail_loop = 1;
    tj_emit_jmp_label(c, c->ltail);
    return 1;
}

static int tj_stmt(TJComp *c)
{
    int base = c->depth;

    tj_ws(c);
    if (tj_accept(c, ";"))
        return 1;
    if (tj_tok(c, "break")) {
        c->p += 5;
        if (c->nbrk <= 0)
            return tj_fail(c, "'break' outside a loop or switch");
        tj_accept(c, ";");
        tj_emit_jmp_label(c, c->brk_stack[c->nbrk - 1]);
        return 1;
    }
    if (tj_tok(c, "continue")) {
        c->p += 8;
        if (c->nloops <= 0)
            return tj_fail(c, "'continue' outside a loop");
        tj_accept(c, ";");
        tj_emit_jmp_label(c, c->loops[c->nloops - 1].lcontinue);
        return 1;
    }
    if (tj_accept(c, "{")) {
        while (!tj_accept(c, "}")) {
            if (!tj_stmt(c))
                return 0;
        }
        return 1;
    }
    if (tj_tok(c, "var") || tj_tok(c, "let") || tj_tok(c, "const"))
        return tj_var_decl(c, 1);
    if (tj_accept(c, "return")) {
        if (c->strict && c->inline_ret < 0 &&
            tj_local_find(c, c->self_name) < 0 &&
            tj_tail_call_ahead(c)) {
            if (!tj_parse_tail_call(c))
                return 0;
            if (c->depth != base)
                return tj_fail(c, "inconsistent tail call");
            return 1;
        }
        if (!tj_parse_assign(c))
            return 0;
        if (c->depth != base + 1)
            return tj_fail(c, "inconsistent return expression");
        tj_pop_rax(c);
        c->depth = base;
        if (c->inline_ret >= 0)
            tj_emit_jmp_label(c, c->inline_ret);
        else
            tj_emit_jmp_label(c, c->lret);
        return 1;
    }
    if (tj_accept(c, "if")) {
        int lelse, lend;
        if (!tj_accept(c, "("))
            return tj_fail(c, "expected '(' after if");
        if (!tj_cond_expr(c))
            return 0;
        if (!tj_accept(c, ")"))
            return tj_fail(c, "expected ')' after if condition");
        if (c->depth != base + 1)
            return tj_fail(c, "inconsistent if condition");
        tj_pop_rax(c);
        c->depth = base;
        lelse = tj_label_new(c);
        lend = tj_label_new(c);
        if (lelse < 0 || lend < 0)
            return 0;
        tj_emit_cond_jump(c, 0, lelse);
        if (!tj_stmt(c))
            return 0;
        if (tj_tok(c, "else")) {
            tj_emit_jmp_label(c, lend);
            tj_label_define(c, lelse);
            c->p += 4;
            if (!tj_stmt(c))
                return 0;
            tj_label_define(c, lend);
        } else {
            tj_label_define(c, lelse);
        }
        return 1;
    }
    if (tj_accept(c, "while")) {
        int lstart, lend;
        if (!tj_accept(c, "("))
            return tj_fail(c, "expected '(' after while");
        lstart = tj_label_new(c);
        lend = tj_label_new(c);
        if (lstart < 0 || lend < 0)
            return 0;
        if (c->nloops >= TJ_MAX_LOOPS || c->nbrk >= TJ_MAX_LOOPS)
            return tj_fail(c, "loops nested too deeply");
        c->loops[c->nloops].lbreak = lend;
        c->loops[c->nloops].lcontinue = lstart;
        c->nloops++;
        c->brk_stack[c->nbrk++] = lend;
        tj_label_define(c, lstart);
        if (!tj_cond_expr(c))
            return 0;
        if (!tj_accept(c, ")"))
            return tj_fail(c, "expected ')' after while condition");
        if (c->depth != base + 1)
            return tj_fail(c, "inconsistent while condition");
        tj_pop_rax(c);
        c->depth = base;
        tj_emit_cond_jump(c, 0, lend);
        if (!tj_stmt(c))
            return 0;
        c->nloops--;
        c->nbrk--;
        tj_emit_jmp_label(c, lstart);
        tj_label_define(c, lend);
        return 1;
    }
    if (tj_accept(c, "do")) {
        int lstart, lcond, lend;
        if (c->nloops >= TJ_MAX_LOOPS || c->nbrk >= TJ_MAX_LOOPS)
            return tj_fail(c, "loops nested too deeply");
        lstart = tj_label_new(c);
        lcond = tj_label_new(c);
        lend = tj_label_new(c);
        if (lstart < 0 || lcond < 0 || lend < 0)
            return 0;
        /* continue jumps to the condition check, break to the end. */
        c->loops[c->nloops].lbreak = lend;
        c->loops[c->nloops].lcontinue = lcond;
        c->nloops++;
        c->brk_stack[c->nbrk++] = lend;
        tj_label_define(c, lstart);
        if (!tj_stmt(c))
            return 0;
        c->nloops--;
        c->nbrk--;
        if (!tj_accept(c, "while"))
            return tj_fail(c, "expected 'while' after do body");
        if (!tj_accept(c, "("))
            return tj_fail(c, "expected '(' after do-while");
        tj_label_define(c, lcond);
        if (!tj_cond_expr(c))
            return 0;
        if (!tj_accept(c, ")"))
            return tj_fail(c, "expected ')' after do-while condition");
        if (c->depth != base + 1)
            return tj_fail(c, "inconsistent do-while condition");
        tj_pop_rax(c);
        c->depth = base;
        tj_emit_cond_jump(c, 1, lstart); /* repeat while true */
        tj_accept(c, ";");
        tj_label_define(c, lend);
        return 1;
    }
    if (tj_accept(c, "for")) {
        int lstart, lcont, lend;
        const char *after_update = NULL;
        char *update_src = NULL;
        size_t update_len = 0;

        if (!tj_accept(c, "("))
            return tj_fail(c, "expected '(' after for");
        if (tj_accept(c, ";")) {
            /* empty init */
        } else if (tj_tok(c, "var") || tj_tok(c, "let") ||
                   tj_tok(c, "const")) {
            if (!tj_var_decl(c, 0))
                return 0;
            if (!tj_accept(c, ";"))
                return tj_fail(c, "expected ';' after for init");
        } else {
            if (!tj_expr_discard(c))
                return 0;
            if (!tj_accept(c, ";"))
                return tj_fail(c, "expected ';' after for init");
        }
        lstart = tj_label_new(c);
        lcont = tj_label_new(c);
        lend = tj_label_new(c);
        if (lstart < 0 || lcont < 0 || lend < 0)
            return 0;
        if (c->nloops >= TJ_MAX_LOOPS || c->nbrk >= TJ_MAX_LOOPS)
            return tj_fail(c, "loops nested too deeply");
        /* continue runs the update step, break leaves the loop. */
        c->loops[c->nloops].lbreak = lend;
        c->loops[c->nloops].lcontinue = lcont;
        c->nloops++;
        c->brk_stack[c->nbrk++] = lend;
        tj_label_define(c, lstart);
        if (!tj_accept(c, ";")) {
            if (!tj_cond_expr(c))
                return 0;
            if (c->depth != base + 1)
                return tj_fail(c, "inconsistent for condition");
            tj_pop_rax(c);
            c->depth = base;
            tj_emit_cond_jump(c, 0, lend);
            if (!tj_accept(c, ";"))
                return tj_fail(c, "expected ';' after for condition");
        }
        if (!tj_accept(c, ")")) {
            /* The update runs after the body, but its syntax comes first.
             * Capture the text now and compile it after tj_stmt(). */
            const char *start = c->p;
            const char *q = start;
            int depth = 0;
            while (*q) {
                if (*q == '(') {
                    depth++;
                } else if (*q == ')') {
                    if (depth == 0)
                        break;
                    depth--;
                } else if (*q == '"' || *q == '\'' || *q == '{' ||
                           *q == '}' || *q == ';') {
                    return tj_fail(c, "unsupported character in for update");
                }
                q++;
            }
            if (*q != ')' || depth != 0)
                return tj_fail(c, "expected ')' after for update");
            update_len = (size_t)(q - start);
            update_src = (char *)malloc(update_len + 1);
            if (update_src == NULL)
                return tj_fail(c, "out of memory");
            memcpy(update_src, start, update_len);
            update_src[update_len] = '\0';
            after_update = q + 1;
            c->p = after_update;
        }
        if (!tj_stmt(c)) {
            free(update_src);
            return 0;
        }
        c->nloops--;
        c->nbrk--;
        tj_label_define(c, lcont);
        if (update_src != NULL) {
            const char *resume = c->p;
            c->p = update_src;
            if (!tj_expr_discard(c)) {
                free(update_src);
                return 0;
            }
            c->p = resume;
            free(update_src);
        }
        tj_emit_jmp_label(c, lstart);
        tj_label_define(c, lend);
        return 1;
    }
    if (tj_accept(c, "switch")) {
        int64_t case_val[TJ_MAX_CASES];
        int case_lbl[TJ_MAX_CASES];
        int ncase = 0;
        int ldisp, lend, ldefault = -1;
        char tmpname[24];
        int slot, saved;
        int i;

        if (!tj_accept(c, "("))
            return tj_fail(c, "expected '(' after switch");
        saved = c->cond_ctx;
        c->cond_ctx = 0; /* the discriminant is a value, not a condition */
        if (!tj_parse_assign(c)) {
            c->cond_ctx = saved;
            return 0;
        }
        c->cond_ctx = saved;
        if (!tj_accept(c, ")"))
            return tj_fail(c, "expected ')' after switch value");
        if (c->depth != base + 1)
            return tj_fail(c, "inconsistent switch value");
        tj_pop_rax(c);
        c->depth = base;
        /* Stash the discriminant in a hidden local so each case can re-test. */
        snprintf(tmpname, sizeof(tmpname), "$sw%d", c->temp_seq++);
        slot = tj_local_add(c, tmpname);
        if (slot < 0)
            return 0;
        tj_store_slot(c, slot);
        if (!tj_accept(c, "{"))
            return tj_fail(c, "expected '{' after switch");
        ldisp = tj_label_new(c);
        lend = tj_label_new(c);
        if (ldisp < 0 || lend < 0)
            return 0;
        if (c->nbrk >= TJ_MAX_LOOPS)
            return tj_fail(c, "switch nested too deeply");
        tj_emit_jmp_label(c, ldisp); /* run the dispatch chain first */
        c->brk_stack[c->nbrk++] = lend;
        /* Compile the case bodies in source order; each case label is defined
         * at the body position so fallthrough behaves like JavaScript. */
        while (!tj_accept(c, "}")) {
            tj_ws(c);
            if (tj_tok(c, "case")) {
                int64_t v;
                int lbl;
                c->p += 4;
                tj_ws(c);
                if (tj_accept(c, "-")) {
                    if (!tj_number(c, &v))
                        return tj_fail(c, "case label must be an integer");
                    v = -v;
                } else if (!tj_number(c, &v)) {
                    return tj_fail(c, "case label must be an integer literal");
                }
                if (v > TJ_SAFE_INT_MAX || v < -TJ_SAFE_INT_MAX)
                    return tj_fail(c, "case label outside the safe range");
                if (!tj_accept(c, ":"))
                    return tj_fail(c, "expected ':' after case label");
                if (ncase >= TJ_MAX_CASES)
                    return tj_fail(c, "too many case labels");
                lbl = tj_label_new(c);
                if (lbl < 0)
                    return 0;
                case_val[ncase] = v;
                case_lbl[ncase] = lbl;
                ncase++;
                tj_label_define(c, lbl);
            } else if (tj_tok(c, "default")) {
                c->p += 7;
                if (!tj_accept(c, ":"))
                    return tj_fail(c, "expected ':' after default");
                ldefault = tj_label_new(c);
                if (ldefault < 0)
                    return 0;
                tj_label_define(c, ldefault);
            } else if (!tj_stmt(c)) {
                return 0;
            }
        }
        c->nbrk--;
        tj_emit_jmp_label(c, lend); /* fall off the last case -> end */
        /* Dispatch chain: re-load the discriminant and compare each label. */
        tj_label_define(c, ldisp);
        for (i = 0; i < ncase; i++) {
            tj_load_slot(c, slot);
            tj_mov_rdx_imm64(c, case_val[i]);
            tj_cmp_rax_rdx(c);
            tj_emit_jcc_label(c, 0x84, case_lbl[i]); /* je case */
        }
        tj_emit_jmp_label(c, ldefault >= 0 ? ldefault : lend);
        tj_label_define(c, lend);
        return 1;
    }
    return tj_expr_discard(c);
}

/* ------------------------------------------------------------------ */
/* Executable memory                                                   */
/* ------------------------------------------------------------------ */

static void *tj_exec_alloc(size_t n)
{
#if defined(_WIN32)
    return VirtualAlloc(NULL, n, MEM_COMMIT | MEM_RESERVE,
                        PAGE_EXECUTE_READWRITE);
#elif defined(__unix__) || defined(__APPLE__)
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | TJ_MAP_ANON, -1, 0);
    return p == MAP_FAILED ? NULL : p;
#else
    (void)n;
    return NULL;
#endif
}

static int tj_exec_protect(void *p, size_t n)
{
#if defined(_WIN32)
    DWORD old;
    if (VirtualProtect(p, n, PAGE_EXECUTE_READ, &old))
        return 1;
    return 0; /* RWX mapping still works */
#elif defined(__unix__) || defined(__APPLE__)
    return mprotect(p, n, PROT_READ | PROT_EXEC) == 0;
#else
    (void)p;
    (void)n;
    return 0;
#endif
}

static void tj_exec_free(void *p, size_t n)
{
#if defined(_WIN32)
    (void)n;
    if (p != NULL)
        VirtualFree(p, 0, MEM_RELEASE);
#elif defined(__unix__) || defined(__APPLE__)
    if (p != NULL)
        munmap(p, n);
#else
    (void)p;
    (void)n;
#endif
}

/* ------------------------------------------------------------------ */
/* Compilation                                                         */
/* ------------------------------------------------------------------ */

static size_t tj_align16(size_t n)
{
    return (n + 15) & ~(size_t)15;
}

static void tj_emit_prologue(TJComp *c)
{
    /* push rbp; mov rbp, rsp; push rbx/r12/r13/r14; sub rsp, <frame> */
    tj_emit8(&c->code, 0x55);
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x89);
    tj_emit8(&c->code, 0xE5);
    c->pro_push_pos[0] = c->code.len;
    tj_emit8(&c->code, 0x53); /* push rbx */
    c->pro_push_size[0] = 1;
    c->pro_push_pos[1] = c->code.len;
    tj_emit8(&c->code, 0x41);
    tj_emit8(&c->code, 0x54); /* push r12 */
    c->pro_push_size[1] = 2;
    c->pro_push_pos[2] = c->code.len;
    tj_emit8(&c->code, 0x41);
    tj_emit8(&c->code, 0x55); /* push r13 */
    c->pro_push_size[2] = 2;
    c->pro_push_pos[3] = c->code.len;
    tj_emit8(&c->code, 0x41);
    tj_emit8(&c->code, 0x56); /* push r14 */
    c->pro_push_size[3] = 2;
    tj_emit8(&c->code, 0x48);
    tj_emit8(&c->code, 0x81);
    tj_emit8(&c->code, 0xEC);
    c->frame_patch = c->code.len;
    tj_emit32(&c->code, 0);
}

static int tj_store_parameters(TJComp *c)
{
    int i;
#ifdef _WIN32
    static const int regs[TJ_MAX_PARAMS] = { TJ_RCX, TJ_RDX, TJ_R8, TJ_R9 };
#else
    static const int regs[TJ_MAX_PARAMS] = { TJ_RDI, TJ_RSI, TJ_RDX, TJ_RCX };
#endif
    for (i = 0; i < c->nparams; i++)
        tj_store_param_reg(c, i, regs[i]);
    return 1;
}

static int tj_parse_function_header(TJComp *c)
{
    int wrapped = 0;
    char params[4][40];
    int np = 0;

    tj_ws(c);
    if (tj_accept(c, "("))
        wrapped = 1;
    if (!tj_accept(c, "function"))
        return tj_fail(c, "source is not a function expression");

    tj_ws(c);
    if (tj_isid0(*c->p)) {
        if (!tj_ident(c, c->self_name, sizeof(c->self_name)))
            return 0;
    }
    if (!tj_accept(c, "("))
        return tj_fail(c, "expected '(' before parameters");
    if (!tj_accept(c, ")")) {
        for (;;) {
            if (np >= TJ_MAX_PARAMS)
                return tj_fail(c, "more than 4 parameters are not supported");
            if (!tj_ident(c, params[np], sizeof(params[np])))
                return tj_fail(c, "expected parameter name");
            np++;
            if (tj_accept(c, ","))
                continue;
            break;
        }
        if (!tj_accept(c, ")"))
            return tj_fail(c, "expected ')' after parameters");
    }
    c->nparams = np;

    {
        int i;
        for (i = 0; i < np; i++) {
            if (tj_local_add(c, params[i]) < 0)
                return 0;
        }
    }
    if (!tj_accept(c, "{"))
        return tj_fail(c, "expected '{' before function body");

    tj_emit_prologue(c);
    tj_store_parameters(c);
    tj_label_define(c, c->lbody);

    /* A "use strict" directive prologue makes this function strict even
     * when the caller did not tell us (direct mbjs_turbo_compile use). */
    {
        const char *save = c->p;
        tj_ws(c);
        if ((strncmp(c->p, "\"use strict\"", 12) == 0 ||
             strncmp(c->p, "'use strict'", 12) == 0)) {
            c->p += 12;
            tj_accept(c, ";");
            c->strict = 1;
        } else {
            c->p = save;
        }
    }

    while (!tj_accept(c, "}")) {
        if (!tj_stmt(c))
            return 0;
    }
    if (wrapped && !tj_accept(c, ")"))
        return tj_fail(c, "expected ')' after function expression");
    tj_ws(c);
    if (tj_accept(c, ";"))
        tj_ws(c);
    if (*c->p != '\0')
        return tj_fail(c, "trailing input after function");
    return 1;
}

/* Final layout: body was emitted after the prologue. */
static int tj_finalize(TJComp *c)
{
    int i;

    if (c->failed)
        return 0;

    /* Tail-loop cleanup: zero every non-parameter local slot (fresh frame
     * semantics for var/let/const slots, including ones declared after
     * the tail call in source order), then jump back to the body. Only
     * reached from a tail call; body fall-through jumps over it. */
    if (c->has_tail_loop) {
        int slot;
        tj_emit_jmp_label(c, c->ldeopt);
        tj_label_define(c, c->ltail);
        if (c->max_nlocals > c->nparams) {
            tj_emit8(&c->code, 0x48);
            tj_emit8(&c->code, 0x31);
            tj_emit8(&c->code, 0xC0); /* xor rax, rax */
            for (slot = c->nparams; slot < c->max_nlocals; slot++)
                tj_store_slot(c, slot);
        }
        tj_emit_jmp_label(c, c->lbody);
    }

    /* All deopt jumps land here and leave the collision-free sentinel in
     * rax. Fall-through (JS returns undefined) takes the same path. */
    tj_label_define(c, c->ldeopt);
    tj_mov_rax_imm64(c, TJ_DEOPT_CONST);

    /* Epilogue. When every local lives in a register (the fib shape:
     * max_nlocals <= 4) there are no rbp-relative stack slots, so the
     * rbp frame is dropped entirely: push rbp/mov rbp,rsp in the
     * prologue are NOPed out below, the frame is just alignment padding
     * (0 or 8 bytes, chosen so rsp is 16-byte aligned at call sites),
     * and the epilogue is add rsp,frame / pop saved regs / ret. That
     * removes three prologue instructions and the lea/pop rbp pair
     * from every recursive call. With stack locals the classic
     * rbp frame stays. */
    tj_label_define(c, c->lret);
    {
        int k = c->max_nlocals < TJ_NREG_LOCALS ? c->max_nlocals : TJ_NREG_LOCALS;
        int i, nstack, frame;
        int no_rbp = c->max_nlocals <= TJ_NREG_LOCALS;

        nstack = c->max_nlocals > TJ_NREG_LOCALS
                     ? c->max_nlocals - TJ_NREG_LOCALS
                     : 0;
        if (no_rbp) {
            /* entry rsp % 16 == 8; after k saved-reg pushes and the
             * padding frame, rsp must be 16-byte aligned at calls */
            frame = (k & 1) ? 0 : 8;
        } else {
            frame = (int)tj_align16((size_t)nstack * 8);
            if ((frame & 8) != ((k * 8) & 8))
                frame += 8;
        }

        if (no_rbp) {
            if (frame) {
                tj_emit8(&c->code, 0x48);
                tj_emit8(&c->code, 0x83);
                tj_emit8(&c->code, 0xC4);
                tj_emit8(&c->code, (unsigned char)frame); /* add rsp, frame */
            }
        } else {
            /* lea rsp, [rbp - 8*k] */
            tj_emit8(&c->code, 0x48);
            tj_emit8(&c->code, 0x8D);
            tj_emit8(&c->code, 0x65);
            tj_emit8(&c->code, (unsigned char)(-8 * k));
        }
        for (i = k - 1; i >= 0; i--) {
            int reg = tj_reg_locals[i];
            if (reg >= 8) {
                tj_emit8(&c->code, 0x41);
                tj_emit8(&c->code, 0x58 + (reg & 7));
            } else {
                tj_emit8(&c->code, 0x58 + reg);
            }
        }
        if (!no_rbp)
            tj_emit8(&c->code, 0x5D); /* pop rbp */
        tj_emit8(&c->code, 0xC3); /* ret */

        if (c->code.oom)
            return tj_fail(c, "out of memory emitting code");

        /* NOP out prologue pushes for local slots that do not exist. */
        for (i = k; i < TJ_NREG_LOCALS; i++) {
            if (i == 0) {
                c->code.p[c->pro_push_pos[i]] = 0x90;
            } else {
                c->code.p[c->pro_push_pos[i]] = 0x66;
                c->code.p[c->pro_push_pos[i] + 1] = 0x90;
            }
        }
        if (no_rbp) {
            /* push rbp; mov rbp, rsp -> 4-byte NOP at offset 0 */
            c->code.p[0] = 0x0F;
            c->code.p[1] = 0x1F;
            c->code.p[2] = 0x40;
            c->code.p[3] = 0x00;
        }
        c->frame_size = frame;
        if (frame == 0) {
            /* sub rsp, 0 -> 7-byte NOP */
            unsigned char *q = c->code.p + c->frame_patch - 3;
            q[0] = 0x0F; q[1] = 0x1F; q[2] = 0x80;
            q[3] = 0; q[4] = 0; q[5] = 0; q[6] = 0;
        } else {
            tj_patch32(&c->code, c->frame_patch, c->frame_size);
        }
    }

    /* Per-depth deopt stubs, after the epilogue ret so nothing falls
     * into them: drop the operand slots that were pushed when the deopt
     * fired, then join the shared deopt path with rsp at the frame base
     * (the rbp-frame epilogue would reset rsp anyway; the no-rbp one
     * cannot). Only deopt paths pay for this. */
    {
        int d;
        c->depth = 0; /* stub jumps go straight to ldeopt */
        for (d = 1; d <= TJ_MAX_DEOPT_DEPTH; d++) {
            int bytes;
            if (c->deopt_stub[d] < 0)
                continue;
            tj_label_define(c, c->deopt_stub[d]);
            bytes = d * 8;
            tj_emit8(&c->code, 0x48);
            if (bytes <= 127) {
                tj_emit8(&c->code, 0x83);
                tj_emit8(&c->code, 0xC4);
                tj_emit8(&c->code, (unsigned char)bytes); /* add rsp, bytes */
            } else {
                tj_emit8(&c->code, 0x81);
                tj_emit8(&c->code, 0xC4);
                tj_emit32(&c->code, (uint32_t)bytes);     /* add rsp, bytes */
            }
            tj_emit_jmp_label(c, c->ldeopt);
        }
    }

    /* Resolve all forward jumps. */
    for (i = 0; i < c->nfix; i++) {
        if (c->fixes[i].label >= 0)
            return tj_fail(c, "unresolved jump label");
    }
    /* Resolve recursive self-calls to offset 0. */
    for (i = 0; i < c->nselfcalls; i++) {
        int32_t rel = (int32_t)(0 - ((int64_t)c->selfcalls[i] + 4));
        tj_patch32(&c->code, c->selfcalls[i], rel);
    }
    return 1;
}

static void tj_emit_trampoline(TJComp *c, unsigned char *dst,
                               MBJSTurboProgram *prog)
{
    void *helper = (void *)(uintptr_t)&mbjs_turbo_invoke;
    (void)c;
#if defined(_WIN32)
    /* Windows x64 ABI for the incoming MBJSJitFn call:
     *   rcx = hidden return buffer (MBJSValue is 16 bytes),
     *   rdx = ctx, r8 = &this_val, r9d = argc,
     *   [rsp+0x28] = argv.
     * The helper has the same first four slots plus prog as a sixth stack
     * argument.  Keep rcx/rdx/r8/r9 untouched, shift argv down one stack
     * slot and place prog in the next one. */
    size_t o = 0;
    /* sub rsp, 0x38 (16-byte aligned at the call, room for both slots) */
    dst[o++] = 0x48; dst[o++] = 0x81; dst[o++] = 0xEC;
    dst[o++] = 0x38; dst[o++] = 0x00; dst[o++] = 0x00; dst[o++] = 0x00;
    /* mov rax, [rsp+0x60]   ; original argv */
    dst[o++] = 0x48; dst[o++] = 0x8B; dst[o++] = 0x84; dst[o++] = 0x24;
    dst[o++] = 0x60; dst[o++] = 0x00; dst[o++] = 0x00; dst[o++] = 0x00;
    /* mov [rsp+0x20], rax */
    dst[o++] = 0x48; dst[o++] = 0x89; dst[o++] = 0x44; dst[o++] = 0x24;
    dst[o++] = 0x20;
    /* mov rax, prog */
    dst[o++] = 0x48; dst[o++] = 0xB8;
    memcpy(dst + o, &prog, sizeof(prog)); o += sizeof(prog);
    /* mov [rsp+0x28], rax */
    dst[o++] = 0x48; dst[o++] = 0x89; dst[o++] = 0x44; dst[o++] = 0x24;
    dst[o++] = 0x28;
    /* mov rax, helper; call rax */
    dst[o++] = 0x48; dst[o++] = 0xB8;
    memcpy(dst + o, &helper, sizeof(helper)); o += sizeof(helper);
    dst[o++] = 0xFF; dst[o++] = 0xD0;
    /* add rsp, 0x38; ret */
    dst[o++] = 0x48; dst[o++] = 0x81; dst[o++] = 0xC4;
    dst[o++] = 0x38; dst[o++] = 0x00; dst[o++] = 0x00; dst[o++] = 0x00;
    dst[o++] = 0xC3;
#else
    /* SysV: ctx=rdi, this_val=rsi+rdx (two eightbytes), argc=rcx, argv=r8,
     * so the fifth argument (prog) goes in r9. For the 8-byte NaN-boxing
     * builds the fourth slot shifts and prog belongs in r8. */
    /* sub rsp, 8 (keep rsp 16-byte aligned at the call) */
    dst[0] = 0x48; dst[1] = 0x83; dst[2] = 0xEC; dst[3] = 0x08;
    /* mov r9, prog  (or r8 for 8-byte MBJSValue) */
    dst[4] = 0x49;
    dst[5] = (sizeof(MBJSValue) == 16) ? 0xB9 : 0xB8;
    memcpy(dst + 6, &prog, sizeof(prog));
    /* mov rax, helper */
    dst[14] = 0x48; dst[15] = 0xB8;
    memcpy(dst + 16, &helper, sizeof(helper));
    /* call rax; add rsp,8; ret */
    dst[24] = 0xFF; dst[25] = 0xD0;
    dst[26] = 0x48; dst[27] = 0x83; dst[28] = 0xC4; dst[29] = 0x08;
    dst[30] = 0xC3;
#endif
}

static void tj_free_comp(TJComp *c)
{
    int i;
    for (i = 0; i < c->ndeps; i++) {
        free(c->deps[i].name);
        free(c->deps[i].src);
    }
    free(c);
}

static MBJSTurboProgram *tj_compile_internal(const char *source, const char *name,
                                             char *err, size_t err_size,
                                             const char *(*resolve)(void *, const char *, int *),
                                             void *resolve_opaque, int strict)
{
    TJComp *c;
    MBJSTurboProgram *prog;
    size_t raw_size, tramp_size, total;
    unsigned char *mem;

    if (err != NULL && err_size > 0)
        err[0] = '\0';
    if (!mbjs_turbo_available()) {
        if (err != NULL && err_size > 0)
            snprintf(err, err_size, "turboj: not available on this host");
        return NULL;
    }
    if (source == NULL || source[0] == '\0') {
        if (err != NULL && err_size > 0)
            snprintf(err, err_size, "turboj: empty source");
        return NULL;
    }

    c = (TJComp *)calloc(1, sizeof(*c));
    if (c == NULL) {
        if (err != NULL && err_size > 0)
            snprintf(err, err_size, "turboj: out of memory");
        return NULL;
    }
    c->src = source;
    c->p = source;
    c->depth = 0;
    c->inline_ret = -1;
    c->resolve_global = resolve;
    c->resolve_opaque = resolve_opaque;
    {
        int d;
        for (d = 0; d <= TJ_MAX_DEOPT_DEPTH; d++)
            c->deopt_stub[d] = -1;
    }
    c->lret = tj_label_new(c);
    c->ldeopt = tj_label_new(c);
    c->lbody = tj_label_new(c);
    c->ltail = tj_label_new(c);
    c->strict = strict;

    if (c->failed || !tj_parse_function_header(c) || !tj_finalize(c)) {
        if (err != NULL && err_size > 0)
            snprintf(err, err_size, "%s",
                     c->err[0] ? c->err : "turboj: unsupported source");
        free(c->code.p);
        tj_free_comp(c);
        return NULL;
    }

    if (getenv("MBJS_TURBOJ_DUMP") != NULL) {
        FILE *f = fopen(getenv("MBJS_TURBOJ_DUMP"), "wb");
        if (f != NULL) {
            fwrite(c->code.p, 1, c->code.len, f);
            fclose(f);
        }
    }

    raw_size = tj_align16(c->code.len);
    tramp_size = 112; /* 64-byte ABI trampoline + 48-byte entry shim */
    total = raw_size + tramp_size;
    mem = (unsigned char *)tj_exec_alloc(total);
    if (mem == NULL) {
        if (err != NULL && err_size > 0)
            snprintf(err, err_size, "turboj: cannot allocate executable memory");
        free(c->code.p);
        tj_free_comp(c);
        return NULL;
    }

    prog = (MBJSTurboProgram *)calloc(1, sizeof(*prog));
    if (prog == NULL) {
        tj_exec_free(mem, total);
        free(c->code.p);
        tj_free_comp(c);
        if (err != NULL && err_size > 0)
            snprintf(err, err_size, "turboj: out of memory");
        return NULL;
    }

    memcpy(mem, c->code.p, c->code.len);
    prog->mem = mem;
    prog->mem_size = total;
    prog->raw = mem;
    prog->entry = mem + raw_size;
    prog->nparams = c->nparams;
    prog->source = strdup(source);
    prog->name = strdup(name != NULL ? name : "turbo");
    if (prog->source == NULL || prog->name == NULL) {
        mbjs_turbo_free(prog);
        free(c->code.p);
        tj_free_comp(c);
        if (err != NULL && err_size > 0)
            snprintf(err, err_size, "turboj: out of memory");
        return NULL;
    }
    if (c->ndeps > 0) {
        int di;
        prog->dep_names = (char **)calloc((size_t)c->ndeps, sizeof(char *));
        prog->dep_srcs = (char **)calloc((size_t)c->ndeps, sizeof(char *));
        prog->dep_lens = (int *)calloc((size_t)c->ndeps, sizeof(int));
        if (prog->dep_names == NULL || prog->dep_srcs == NULL ||
            prog->dep_lens == NULL) {
            mbjs_turbo_free(prog);
            free(c->code.p);
            tj_free_comp(c);
            if (err != NULL && err_size > 0)
                snprintf(err, err_size, "turboj: out of memory");
            return NULL;
        }
        prog->ndeps = c->ndeps;
        for (di = 0; di < c->ndeps; di++) {
            prog->dep_names[di] = c->deps[di].name;
            prog->dep_srcs[di] = c->deps[di].src;
            prog->dep_lens[di] = c->deps[di].len;
            c->deps[di].name = NULL;
            c->deps[di].src = NULL;
        }
    }
    tj_emit_trampoline(c, (unsigned char *)prog->entry, prog);
    if (c->nselfcalls > 0) {
        /* Entry shim: mov r11, &prog->stack_floor; mov r11, [r11];
         * mov r10, TJ_DEOPT_CONST; mov rax, raw; jmp rax. Loading the
         * floor value (armed by tj_arm_stack before entry) and the
         * sentinel into reserved registers keeps every recursive call
         * guard a register compare. It preserves all argument registers
         * and tail-jumps to the body. */
        unsigned char *q = mem + raw_size + 64;
        uint64_t floor_addr = (uint64_t)(uintptr_t)&prog->stack_floor;
        uint64_t raw_addr = (uint64_t)(uintptr_t)prog->raw;
        uint64_t sentinel = (uint64_t)TJ_DEOPT_CONST;
        q[0] = 0x49; q[1] = 0xBB;
        memcpy(q + 2, &floor_addr, sizeof(floor_addr));
        q[10] = 0x4D; q[11] = 0x8B; q[12] = 0x1B; /* mov r11, [r11] */
        q[13] = 0x49; q[14] = 0xBA;
        memcpy(q + 15, &sentinel, sizeof(sentinel));
        q[23] = 0x48; q[24] = 0xB8;
        memcpy(q + 25, &raw_addr, sizeof(raw_addr));
        q[33] = 0xFF; q[34] = 0xE0;
        prog->shim = q;
    }

    if (!tj_exec_protect(prog->mem, prog->mem_size)) {
        /* On platforms where the initial mapping is already executable this
         * is harmless; keep the program usable. */
    }

    free(c->code.p);
    tj_free_comp(c);
    return prog;
}

MBJSTurboProgram *mbjs_turbo_compile(const char *source, const char *name,
                                      char *err, size_t err_size)
{
    return tj_compile_internal(source, name, err, err_size, NULL, NULL, 0);
}

int mbjs_turbo_available(void)
{
#if defined(_WIN32) || defined(__unix__) || defined(__APPLE__)
# if defined(__x86_64__) || defined(_M_X64)
    return 1;
# else
    return 0;
# endif
#else
    return 0;
#endif
}

int mbjs_turbo_nparams(const MBJSTurboProgram *prog)
{
    return prog != NULL ? prog->nparams : 0;
}

void *mbjs_turbo_entry(const MBJSTurboProgram *prog)
{
    return prog != NULL ? prog->entry : NULL;
}

void mbjs_turbo_set_counters(MBJSTurboProgram *prog, unsigned long *calls,
                             unsigned long *deopts,
                             unsigned long *interp_calls)
{
    if (prog == NULL)
        return;
    prog->calls_stat = calls;
    prog->deopt_stat = deopts;
    prog->interp_stat = interp_calls;
}

typedef int64_t (*TJFn0)(void);
typedef int64_t (*TJFn1)(int64_t);
typedef int64_t (*TJFn2)(int64_t, int64_t);
typedef int64_t (*TJFn3)(int64_t, int64_t, int64_t);
typedef int64_t (*TJFn4)(int64_t, int64_t, int64_t, int64_t);

static void tj_arm_stack(MBJSTurboProgram *p)
{
    volatile char marker;
    p->stack_floor = (uint64_t)(uintptr_t)&marker - (256u * 1024u);
}

static int64_t tj_run_raw(const MBJSTurboProgram *p, const int64_t *a)
{
    void *fn = p->shim != NULL ? p->shim : p->raw;
    switch (p->nparams) {
    case 0:
        return ((TJFn0)fn)();
    case 1:
        return ((TJFn1)fn)(a[0]);
    case 2:
        return ((TJFn2)fn)(a[0], a[1]);
    case 3:
        return ((TJFn3)fn)(a[0], a[1], a[2]);
    case 4:
        return ((TJFn4)fn)(a[0], a[1], a[2], a[3]);
    default:
        return TJ_DEOPT_CONST;
    }
}

static MBJSValue tj_interpreter_fallback(MBJSContext *ctx, MBJSValue this_val,
                                         int argc, MBJSValue *argv,
                                         MBJSTurboProgram *prog)
{
    MBJSValue fn, ret;

    if (prog->interp_stat != NULL)
        (*prog->interp_stat)++;

    if (prog->has_cached && prog->cached_ctx != ctx) {
        MBJS_FreeValue(prog->cached_ctx, prog->cached_fn);
        prog->has_cached = 0;
        prog->cached_ctx = NULL;
    }
    if (!prog->has_cached) {
        fn = MBJS_Eval(ctx, prog->source, strlen(prog->source),
                       "<turboj-fallback>", MBJS_EVAL_TYPE_GLOBAL);
        if (MBJS_IsException(fn))
            return fn;
        prog->cached_fn = fn;
        prog->cached_ctx = ctx;
        prog->has_cached = 1;
    }
    ret = MBJS_Call(ctx, prog->cached_fn, this_val, argc, argv);
    return ret;
}

MBJSValue mbjs_turbo_invoke(MBJSContext *ctx, MBJSValue this_val, int argc,
                            MBJSValue *argv, MBJSTurboProgram *prog)
{
    int64_t args[TJ_MAX_PARAMS];
    int64_t r = TJ_DEOPT_CONST;
    int i, bail = 0;

    if (prog == NULL || ctx == NULL)
        return MBJS_UNDEFINED;

    if (prog->calls_stat != NULL)
        (*prog->calls_stat)++;
    prog->local_calls++;

    if (prog->disabled)
        return tj_interpreter_fallback(ctx, this_val, argc, argv, prog);

    if (argc < prog->nparams) {
        bail = 1;
    } else {
        for (i = 0; i < prog->nparams; i++) {
            MBJSValue v = argv[i];
            if (MBJS_VALUE_GET_TAG(v) != MBJS_TAG_INT) {
                bail = 1;
                break;
            }
            args[i] = (int64_t)MBJS_VALUE_GET_INT(v);
        }
    }

    if (!bail) {
        if (prog->shim != NULL)
            tj_arm_stack(prog);
        r = tj_run_raw(prog, args);
        if (r != TJ_DEOPT_CONST)
            return MBJS_NewInt64(ctx, r);
    }

    prog->local_deopts++;
    if (prog->deopt_stat != NULL)
        (*prog->deopt_stat)++;
    if (prog->local_deopts > 64)
        prog->disabled = 1;
    return tj_interpreter_fallback(ctx, this_val, argc, argv, prog);
}

void mbjs_turbo_cleanup(MBJSTurboProgram *prog, MBJSContext *ctx)
{
    if (prog == NULL || !prog->has_cached)
        return;
    if (ctx == NULL || ctx == prog->cached_ctx) {
        MBJS_FreeValue(prog->cached_ctx, prog->cached_fn);
        prog->has_cached = 0;
        prog->cached_ctx = NULL;
    }
}

void mbjs_turbo_free(MBJSTurboProgram *prog)
{
    if (prog == NULL)
        return;
    if (prog->has_cached) {
        /* The caller should have called mbjs_turbo_cleanup() before tearing
         * the runtime down; free conservatively here when we still can. */
        MBJS_FreeValue(prog->cached_ctx, prog->cached_fn);
        prog->has_cached = 0;
    }
    if (prog->mem != NULL)
        tj_exec_free(prog->mem, prog->mem_size);
    free(prog->source);
    free(prog->name);
    {
        int i;
        for (i = 0; i < prog->ndeps; i++) {
            free(prog->dep_names[i]);
            free(prog->dep_srcs[i]);
        }
        free(prog->dep_names);
        free(prog->dep_srcs);
        free(prog->dep_lens);
    }
    free(prog);
}

/* ------------------------------------------------------------------ */
/* Opt-in whole-program dispatch (MBJS_TURBO_WHOLE=1)                  */
/*                                                                     */
/* The interpreter keeps each function's own source text, so a hot     */
/* bytecode function can be handed to TurboJet verbatim. Calls that    */
/* the template compiler cannot handle (closures, `this`, calls to     */
/* other functions, non-int arguments, overflow) return 0 and the     */
/* caller falls through to the ordinary bytecode path -- the native    */
/* subset is side-effect free, so a deopt never has to be undone.      */
/* ------------------------------------------------------------------ */

typedef struct TJWholeEntry {
    char *src;               /* NUL-terminated copy of the function source */
    int src_len;
    int nparams;
    int strict;              /* strict mode (proper tail calls) */
    int state;               /* 0 = empty, 1 = compiled, 2 = compile failed */
    MBJSTurboProgram *prog;
} TJWholeEntry;

#define TJ_WHOLE_BUCKETS 1024
static TJWholeEntry tj_whole_tab[TJ_WHOLE_BUCKETS];
static int tj_whole_active = -1; /* -1 unknown, 0 off, 1 on */

static unsigned tj_whole_hash(const char *s, int n)
{
    unsigned h = 2166136261u;
    int i;
    for (i = 0; i < n; i++) {
        h ^= (unsigned char)s[i];
        h *= 16777619u;
    }
    return h;
}

int mbjs_turbo_whole_active(void)
{
    if (tj_whole_active < 0) {
        /* Default ON: the interpreter hands eligible bytecode functions to
         * TurboJet automatically, so the plain interpreter, the .mbc VM and
         * the standalone binary all share one tier selector. A deopt or an
         * unsupported body falls back to bytecode unchanged, so this is
         * safe to leave enabled. Set MBJS_TURBO_WHOLE=0 to force it off. */
        const char *e = getenv("MBJS_TURBO_WHOLE");
        tj_whole_active = !(e != NULL && strcmp(e, "0") == 0);
    }
    return tj_whole_active;
}

/* Fast last-hit cache: the caller passes the same source pointer for every
 * call of one function. Hashing + probing the whole table on every call was
 * a measurable tax on recursive/hot calls (millions of calls), so remember
 * the last lookup by pointer+len+nparams and verify the bytes with memcmp
 * (a few ns instead of a byte-by-byte hash). */
static const char *tj_fast_src;
static int tj_fast_len;
static int tj_fast_nparams;
static int tj_fast_strict;
static int tj_fast_hard;               /* 1 when the cached miss is permanent */
static TJWholeEntry *tj_fast_entry;    /* NULL when the last lookup missed */

/* Returns the cached entry, or NULL. *hard is set to 1 when the source is
 * permanently outside the TurboJet subset (compile rejected or disabled by
 * too many deopts) so callers can stop probing it; *hard stays 0 for
 * temporary misses (table full, non-int args). */
static TJWholeEntry *tj_whole_get(const char *src, int src_len, int nparams,
                                  int strict, int *hard,
                                  const char *(*resolve)(void *, const char *, int *),
                                  void *resolve_opaque)
{
    unsigned i;
    if (hard) *hard = 0;
    /* Pointer identity of the bytecode's immutable source string, guarded by
     * length, param count and the first 4 bytes (a recycled allocation with
     * a different function almost never shares all of them). This keeps the
     * per-call rejection path down to a few compares. */
    if (src == tj_fast_src && src_len == tj_fast_len &&
        nparams == tj_fast_nparams && strict == tj_fast_strict &&
        (src_len < 4 ||
         *(const uint32_t *)(const void *)src ==
         *(const uint32_t *)(const void *)tj_fast_src)) {
        if (hard) *hard = tj_fast_hard;
        return tj_fast_entry;
    }
    i = tj_whole_hash(src, src_len) & (TJ_WHOLE_BUCKETS - 1);
    unsigned start = i;
    do {
        TJWholeEntry *e = &tj_whole_tab[i];
        if (e->state == 0) {
            char tjerr[192];
            MBJSTurboProgram *p;
            tjerr[0] = 0;
            p = tj_compile_internal(src, "<whole>", tjerr, sizeof tjerr,
                                    resolve, resolve_opaque, strict);
            if (getenv("MBJS_TJ_TRACE") != NULL) {
                if (p == NULL)
                    fprintf(stderr, "[turboj] reject: %s\n",
                            tjerr[0] ? tjerr : "unsupported source");
                else
                    fprintf(stderr, "[turboj] compiled (%d params): %.48s\n",
                            nparams, src);
            }
            e->src = (char *)malloc((size_t)src_len + 1);
            if (e->src == NULL)
                return NULL;
            memcpy(e->src, src, (size_t)src_len);
            e->src[src_len] = '\0';
            e->src_len = src_len;
            e->nparams = nparams;
            e->strict = strict;
            e->prog = p;
            e->state = p ? 1 : 2;
            tj_fast_src = src;
            tj_fast_len = src_len;
            tj_fast_nparams = nparams;
            tj_fast_strict = strict;
            tj_fast_entry = p ? e : NULL;
            tj_fast_hard = p ? 0 : 1;
            if (hard) *hard = p ? 0 : 1;
            return p ? e : NULL;
        }
        if (e->src_len == src_len && e->nparams == nparams &&
            e->strict == strict &&
            memcmp(e->src, src, (size_t)src_len) == 0) {
            TJWholeEntry *hit = e->state == 1 ? e : NULL;
            tj_fast_src = src;
            tj_fast_len = src_len;
            tj_fast_nparams = nparams;
            tj_fast_strict = strict;
            tj_fast_entry = hit;
            tj_fast_hard = e->state == 2 ? 1 : 0;
            if (hard) *hard = tj_fast_hard;
            return hit;
        }
        i = (i + 1) & (TJ_WHOLE_BUCKETS - 1);
    } while (i != start);
    return NULL; /* table full: give up on caching this function */
}

/* Run one already-compiled program with int32-tagged arguments. Return
 * contract: 1 = ran natively, *out set; 2 = program disabled (caller may
 * mark the function permanently rejected); 0 = temporarily not usable
 * (non-int argument, missing arg, deopt). */
int mbjs_turbo_run_prog(MBJSContext *ctx, void *prog_ptr, int argc,
                        MBJSValueConst *argv, MBJSValue *out)
{
    MBJSTurboProgram *p = (MBJSTurboProgram *)prog_ptr;
    int64_t args[TJ_MAX_PARAMS];
    int64_t r;
    int i, nparams;

    if (ctx == NULL || p == NULL || out == NULL)
        return 0;
    if (p->disabled)
        return 2;
    if (p->ndeps > 0) {
        int di;
        for (di = 0; di < p->ndeps; di++) {
            int len = 0;
            const char *cur = mbjs_turbo_resolve_global_source(
                ctx, p->dep_names[di], &len);
            if (cur == NULL || len != p->dep_lens[di] ||
                memcmp(cur, p->dep_srcs[di], (size_t)len) != 0)
                return 0;
        }
    }
    nparams = p->nparams;
    if (nparams < 0 || nparams > TJ_MAX_PARAMS || argc < nparams)
        return 0;
    for (i = 0; i < nparams; i++) {
        if (MBJS_VALUE_GET_TAG(argv[i]) != MBJS_TAG_INT)
            return 0;
        args[i] = (int64_t)MBJS_VALUE_GET_INT(argv[i]);
    }
    if (p->shim != NULL)
        tj_arm_stack(p);
    r = tj_run_raw(p, args);
    if (r == TJ_DEOPT_CONST) {
        p->local_deopts++;
        if (p->local_deopts <= 3 && getenv("MBJS_TJ_TRACE") != NULL)
            fprintf(stderr, "[turboj] deopt #%lu\n", p->local_deopts);
        if (p->local_deopts > 64)
            p->disabled = 1;
        return 0;
    }
    *out = MBJS_NewInt64(ctx, r);
    return 1;
}

static const char *tj_resolve_global_cb(void *opaque, const char *name,
                                        int *out_len)
{
    return mbjs_turbo_resolve_global_source((MBJSContext *)opaque, name,
                                            out_len);
}

int mbjs_turbo_try_whole_call2(MBJSContext *ctx, const char *source, int source_len,
                              int nparams, int strict, MBJSValue this_val, int argc,
                              MBJSValueConst *argv, MBJSValue *out,
                              void **out_prog)
{
    TJWholeEntry *e;
    int hard = 0;

    (void)this_val;
    if (out_prog != NULL)
        *out_prog = NULL;
    /* Return contract: 1 = ran natively, *out set; 2 = permanently outside
     * the TurboJet subset (caller may stop probing this function); 0 =
     * temporarily not usable (inactive, non-int args, deopt budget). */
    if (ctx == NULL || source == NULL || out == NULL)
        return 0;
    if (tj_whole_active < 0) {
        if (!mbjs_turbo_whole_active())
            return 0;
    } else if (!tj_whole_active) {
        return 0;
    }
    if (nparams < 0 || nparams > TJ_MAX_PARAMS || argc < nparams)
        return 0;
    e = tj_whole_get(source, source_len, nparams, strict, &hard,
                     tj_resolve_global_cb, ctx);
    if (e == NULL) return hard ? 2 : 0;
    if (e->prog == NULL || e->prog->disabled) return 2;
    if (out_prog != NULL)
        *out_prog = e->prog;
    return mbjs_turbo_run_prog(ctx, e->prog, argc, argv, out);
}

int mbjs_turbo_try_whole_call(MBJSContext *ctx, const char *source, int source_len,
                              int nparams, MBJSValue this_val, int argc,
                              MBJSValueConst *argv, MBJSValue *out,
                              void **out_prog)
{
    return mbjs_turbo_try_whole_call2(ctx, source, source_len, nparams, 0,
                                      this_val, argc, argv, out, out_prog);
}
