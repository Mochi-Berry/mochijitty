/*
 * mj_slice.c - block scanner + slice signature extraction for mochijitty.
 *
 * A block is the function entry (0) or one loop body. mj_scan_blocks walks
 * the source lexically and numbers loops in source order; mj_extract_slice
 * turns ONE loop block into a self-contained C99 function with the ABI:
 *
 *   struct mj_st_<id> { long long <name>; ... };
 *   long long mj_b<id>(struct mj_st_<id> *st);
 *
 * The struct is a deliberately coarse live-in/live-out set: every identifier
 * used by the loop (minus keywords, literals, builtins) becomes an int64
 * field. There is no liveness analysis in v0 - see docs/DESIGN.md section 4.
 *
 * do-while note: `do` is not counted as its own loop; a do-while is counted at
 * its terminating `while`, so every loop form (for / while / do-while) gets
 * exactly one block id. Extracting that `while` slice captures only the tail
 * of a do-while (v0 limitation).
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "mochijitty.h"
#include "mj_slice.h"

#define MJ_MAX_FIELDS 256
#define MJ_MAX_NAME   64

static const char *const mj_keywords[] = {
    /* C */
    "auto", "break", "case", "char", "const", "continue", "default", "do",
    "double", "else", "enum", "extern", "float", "for", "goto", "if", "inline",
    "int", "long", "register", "restrict", "return", "short", "signed",
    "sizeof", "static", "struct", "switch", "typedef", "union", "unsigned",
    "void", "volatile", "while", "_Bool",
    /* JS */
    "var", "let", "function", "new", "this", "typeof", "instanceof", "in",
    "of", "delete", "null", "true", "false", "undefined", "yield", "await",
    "class", "extends", "super", "throw", "try", "catch", "finally", "import",
    "export", "from", "as", "async"
};

static const char *const mj_builtins[] = { "Math", "arguments" };

static void mj_set_err(char *err, size_t errsz, const char *msg)
{
    if (err && errsz) {
        strncpy(err, msg, errsz - 1);
        err[errsz - 1] = '\0';
    }
}

static int mj_id0(char c)
{
    return isalpha((unsigned char)c) || c == '_' || c == '$';
}

static int mj_idc(char c)
{
    return isalnum((unsigned char)c) || c == '_' || c == '$';
}

/* If s[i] starts a string or a comment, return the index just past it;
 * otherwise return i unchanged. Template-literal ${...} is treated as text. */
static int mj_skip_lex(const char *s, int i, int n)
{
    char c = s[i];

    if (c == '\'' || c == '"' || c == '`') {
        char q = c;
        i++;
        while (i < n) {
            if (s[i] == '\\') { i += 2; continue; }
            if (s[i] == q) { i++; break; }
            i++;
        }
        return i;
    }
    if (c == '/' && i + 1 < n && s[i + 1] == '/') {
        i += 2;
        while (i < n && s[i] != '\n') i++;
        return i;
    }
    if (c == '/' && i + 1 < n && s[i + 1] == '*') {
        i += 2;
        while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
        if (i + 1 < n) i += 2; else i = n;
        return i;
    }
    return i;
}

static int mj_skip_number(const char *s, int i, int n)
{
    while (i < n && (isalnum((unsigned char)s[i]) || s[i] == '.')) i++;
    return i;
}

static int mj_in_list(const char *const *list, size_t n, const char *w,
                      int len)
{
    size_t i;
    for (i = 0; i < n; i++)
        if ((int)strlen(list[i]) == len && !memcmp(list[i], w, (size_t)len))
            return 1;
    return 0;
}

static int mj_is_loop_kw(const char *w, int len)
{
    return (len == 3 && !memcmp(w, "for", 3)) ||
           (len == 5 && !memcmp(w, "while", 5));
}

int mj_scan_blocks(const char *src, int *ids, int max, char *err, size_t errsz)
{
    int n, i = 0, count = 0;

    if (!src) { mj_set_err(err, errsz, "slice: null source"); return MJ_ERR; }
    if (max < 1) {
        mj_set_err(err, errsz, "slice: block table too small");
        return MJ_ERR;
    }
    n = (int)strlen(src);
    if (ids) ids[0] = 0;

    while (i < n) {
        int j = mj_skip_lex(src, i, n);
        if (j != i) { i = j; continue; }
        if (mj_id0(src[i])) {
            int st = i, len;
            while (i < n && mj_idc(src[i])) i++;
            len = i - st;
            if (mj_is_loop_kw(src + st, len)) {
                count++;
                if (ids && count < max) ids[count] = count;
            }
            continue;
        }
        i++;
    }
    return count + 1;
}

/* End (exclusive) of the loop statement whose keyword starts at i. */
static int mj_loop_end(const char *s, int i, int n)
{
    int depth;

    while (i < n && mj_idc(s[i])) i++;              /* the keyword */
    for (;;) {                                     /* up to '(' */
        int j = mj_skip_lex(s, i, n);
        if (j != i) { i = j; continue; }
        if (i >= n) return n;
        if (s[i] == '(') break;
        i++;
    }
    depth = 0;                                     /* match the header */
    while (i < n) {
        int j = mj_skip_lex(s, i, n);
        if (j != i) { i = j; continue; }
        if (s[i] == '(') depth++;
        else if (s[i] == ')') { depth--; if (depth == 0) { i++; break; } }
        i++;
    }
    for (;;) {                                     /* the body */
        int j = mj_skip_lex(s, i, n);
        if (j != i) { i = j; continue; }
        if (i < n && isspace((unsigned char)s[i])) { i++; continue; }
        break;
    }
    if (i < n && s[i] == '{') {
        int d = 0;
        while (i < n) {
            int j = mj_skip_lex(s, i, n);
            if (j != i) { i = j; continue; }
            if (s[i] == '{') d++;
            else if (s[i] == '}') { d--; i++; if (d == 0) return i; continue; }
            i++;
        }
        return n;
    }
    {                                              /* single statement */
        int pd = 0, bd = 0;
        while (i < n) {
            int j = mj_skip_lex(s, i, n);
            if (j != i) { i = j; continue; }
            if (s[i] == '(') pd++;
            else if (s[i] == ')') pd--;
            else if (s[i] == '{') bd++;
            else if (s[i] == '}') bd--;
            else if (s[i] == ';' && pd == 0 && bd == 0) { i++; return i; }
            i++;
        }
        return n;
    }
}

static int mj_find_loop(const char *src, int block_id, int *start, int *end)
{
    int n = (int)strlen(src);
    int i = 0, k = 0;

    while (i < n) {
        int j = mj_skip_lex(src, i, n);
        if (j != i) { i = j; continue; }
        if (mj_id0(src[i])) {
            int st = i, len;
            while (i < n && mj_idc(src[i])) i++;
            len = i - st;
            if (mj_is_loop_kw(src + st, len)) {
                k++;
                if (k == block_id) {
                    *start = st;
                    *end = mj_loop_end(src, st, n);
                    return 1;
                }
            }
            continue;
        }
        i++;
    }
    return 0;
}

static int mj_collect_fields(const char *s, int len,
                             char names[][MJ_MAX_NAME], int max)
{
    int i = 0, count = 0;

    while (i < len) {
        int j = mj_skip_lex(s, i, len);
        if (j != i) { i = j; continue; }
        if (isdigit((unsigned char)s[i])) {
            i = mj_skip_number(s, i, len);
            continue;
        }
        if (mj_id0(s[i])) {
            int st = i, wl, d, dup = 0, cl;
            while (i < len && mj_idc(s[i])) i++;
            wl = i - st;
            if (mj_in_list(mj_keywords,
                           sizeof(mj_keywords) / sizeof(mj_keywords[0]),
                           s + st, wl) ||
                mj_in_list(mj_builtins,
                           sizeof(mj_builtins) / sizeof(mj_builtins[0]),
                           s + st, wl))
                continue;
            for (d = 0; d < count; d++)
                if ((int)strlen(names[d]) == wl &&
                    !memcmp(names[d], s + st, (size_t)wl)) { dup = 1; break; }
            if (!dup && count < max) {
                cl = wl < MJ_MAX_NAME - 1 ? wl : MJ_MAX_NAME - 1;
                memcpy(names[count], s + st, (size_t)cl);
                names[count][cl] = '\0';
                count++;
            }
            continue;
        }
        i++;
    }
    return count;
}

static void mj_last_assigned(const char *s, int len,
                             char names[][MJ_MAX_NAME], int count,
                             char *out, size_t outsz)
{
    int i = 0;

    out[0] = '\0';
    while (i < len) {
        int j = mj_skip_lex(s, i, len);
        if (j != i) { i = j; continue; }
        if (mj_id0(s[i])) {
            int st = i, wl, a, k;
            while (i < len && mj_idc(s[i])) i++;
            wl = i - st;
            for (k = 0; k < count; k++)
                if ((int)strlen(names[k]) == wl &&
                    !memcmp(names[k], s + st, (size_t)wl)) break;
            if (k == count) continue;
            a = i;
            while (a < len && isspace((unsigned char)s[a])) a++;
            if (a + 1 < len &&
                ((s[a] == '=' && s[a + 1] != '=') ||
                 ((s[a] == '+' || s[a] == '-' || s[a] == '*' ||
                   s[a] == '/' || s[a] == '%') && s[a + 1] == '=') ||
                 (s[a] == '+' && s[a + 1] == '+') ||
                 (s[a] == '-' && s[a + 1] == '-'))) {
                snprintf(out, outsz, "%s", names[k]);
                continue;
            }
            if (st >= 2 && ((s[st - 1] == '+' && s[st - 2] == '+') ||
                            (s[st - 1] == '-' && s[st - 2] == '-')))
                snprintf(out, outsz, "%s", names[k]);
            continue;
        }
        i++;
    }
}

/* Classify fields: a name that appears with a subscript (`a[...]`) and is
 * never assigned as a scalar is an array/pointer field. The caller passes an
 * address in that struct slot and the copied loop body indexes it directly,
 * so no per-iteration bounds check is emitted (v0: none at all, not even one
 * at entry beyond the null guard in mj_extract_slice). */
static void mj_classify_fields(const char *s, int len,
                               char names[][MJ_MAX_NAME], int count,
                               int *is_ptr)
{
    int i = 0, k;

    for (k = 0; k < count; k++) is_ptr[k] = 0;
    while (i < len) {
        int j = mj_skip_lex(s, i, len);
        if (j != i) { i = j; continue; }
        if (mj_id0(s[i])) {
            int st = i, wl, a;
            while (i < len && mj_idc(s[i])) i++;
            wl = i - st;
            for (k = 0; k < count; k++)
                if ((int)strlen(names[k]) == wl &&
                    !memcmp(names[k], s + st, (size_t)wl)) break;
            if (k == count) continue;
            a = i;
            while (a < len && (s[a] == ' ' || s[a] == '\t')) a++;
            if (a < len && s[a] == '[') is_ptr[k] |= 1;          /* subscript */
            if (a < len &&
                ((s[a] == '=' && (a + 1 >= len || s[a + 1] != '=')) ||
                 ((s[a] == '+' || s[a] == '-' || s[a] == '*' ||
                   s[a] == '/' || s[a] == '%') && a + 1 < len && s[a + 1] == '=') ||
                 (s[a] == '+' && a + 1 < len && s[a + 1] == '+') ||
                 (s[a] == '-' && a + 1 < len && s[a + 1] == '-')))
                is_ptr[k] |= 2;                                  /* assigned */
            continue;
        }
        i++;
    }
    for (k = 0; k < count; k++) is_ptr[k] = (is_ptr[k] == 1);
}

static int mj_app(char *out, size_t sz, size_t *p, const char *fmt, ...)
{
    va_list ap;
    int r;

    va_start(ap, fmt);
    r = vsnprintf(out + *p, sz - *p, fmt, ap);
    va_end(ap);
    if (r < 0 || (size_t)r >= sz - *p) return -1;
    *p += (size_t)r;
    return 0;
}

/* Append loop text verbatim, dropping `var` declaration keywords. */
static int mj_emit_stripped(char *out, size_t sz, size_t *p,
                            const char *s, int len)
{
    int i = 0, seg = 0;

    while (i < len) {
        int j = mj_skip_lex(s, i, len);
        if (j != i) { i = j; continue; }
        if (mj_id0(s[i])) {
            int st = i, wl;
            while (i < len && mj_idc(s[i])) i++;
            wl = i - st;
            if (wl == 3 && !memcmp(s + st, "var", 3)) {
                if (mj_app(out, sz, p, "%.*s", st - seg, s + seg) < 0) return -1;
                seg = i;
                while (seg < len && (s[seg] == ' ' || s[seg] == '\t')) seg++;
                i = seg;
            }
            continue;
        }
        i++;
    }
    if (mj_app(out, sz, p, "%.*s", len - seg, s + seg) < 0) return -1;
    return 0;
}

/*
 * Affine loop peephole. Recognizes exactly
 *
 *   for (I = A; I <= N; I++) { S = S * K + I; }
 *
 * and emits an 8x unrolled, reassociated version on unsigned arithmetic
 * (defined wrap - the signed original is UB on overflow):
 *
 *   S8 = S0 * K^8 + I * A8 + B8  per group of 8 iterations
 *
 * so the two dependency chains (multiplicative and additive) run in parallel
 * instead of one 8-step chain. Anything that does not match token-for-token
 * keeps the verbatim body - no partial transformations.
 */
typedef struct { const char *s; int n, i; } MjCur;

static void mj_cur_ws(MjCur *c)
{
    while (c->i < c->n && isspace((unsigned char)c->s[c->i])) c->i++;
}

static int mj_cur_ident(MjCur *c, char *out, size_t osz)
{
    int st, k = 0;

    mj_cur_ws(c);
    if (c->i >= c->n || !mj_id0(c->s[c->i])) return 0;
    st = c->i;
    while (c->i < c->n && mj_idc(c->s[c->i])) c->i++;
    if (out) {
        while (st < c->i && (size_t)k + 1 < osz) out[k++] = c->s[st++];
        out[k] = '\0';
    }
    return 1;
}

static int mj_cur_num(MjCur *c, unsigned long long *v)
{
    unsigned long long r = 0;
    int any = 0;

    mj_cur_ws(c);
    while (c->i < c->n && isdigit((unsigned char)c->s[c->i])) {
        r = r * 10 + (unsigned)(c->s[c->i] - '0');
        c->i++;
        any = 1;
    }
    if (v) *v = r;
    return any;
}

static int mj_cur_ch(MjCur *c, char ch)
{
    mj_cur_ws(c);
    if (c->i < c->n && c->s[c->i] == ch) { c->i++; return 1; }
    return 0;
}

static int mj_cur_word(MjCur *c, const char *w)
{
    char id[MJ_MAX_NAME];

    if (!mj_cur_ident(c, id, sizeof id)) return 0;
    return strcmp(id, w) == 0;
}

static int mj_match_affine(const char *s, int len, char *idx, char *acc,
                           char *bound, unsigned long long *start,
                           unsigned long long *k, int *strict)
{
    MjCur c = { s, len, 0 };
    char w1[MJ_MAX_NAME], w2[MJ_MAX_NAME], w3[MJ_MAX_NAME];
    char i2[MJ_MAX_NAME], i3[MJ_MAX_NAME];
    char a2[MJ_MAX_NAME], s2[MJ_MAX_NAME];
    unsigned long long a, kk;
    int lt = 0;

    if (!mj_cur_word(&c, "for") || !mj_cur_ch(&c, '(')) return 0;
    {   /* optional var/let/const in the init clause */
        char kw[MJ_MAX_NAME];
        int save = c.i;
        if (mj_cur_ident(&c, kw, sizeof kw) &&
            (strcmp(kw, "var") == 0 || strcmp(kw, "let") == 0 ||
             strcmp(kw, "const") == 0)) {
            /* consumed */
        } else {
            c.i = save;
        }
    }
    if (!mj_cur_ident(&c, w1, sizeof w1) || !mj_cur_ch(&c, '=')) return 0;
    if (!mj_cur_num(&c, &a) || !mj_cur_ch(&c, ';')) return 0;
    if (!mj_cur_ident(&c, w2, sizeof w2) || strcmp(w1, w2)) return 0;
    if (!mj_cur_ch(&c, '<')) return 0;
    lt = mj_cur_ch(&c, '=') ? 0 : 1; /* 1 = exclusive bound (i < n) */
    if (!mj_cur_ident(&c, w3, sizeof w3) || !mj_cur_ch(&c, ';')) return 0;
    if (!mj_cur_ident(&c, i2, sizeof i2) || strcmp(w1, i2)) return 0;
    if (!mj_cur_ch(&c, '+') || !mj_cur_ch(&c, '+') || !mj_cur_ch(&c, ')'))
        return 0;
    if (!mj_cur_ch(&c, '{')) return 0;
    if (!mj_cur_ident(&c, a2, sizeof a2) || !mj_cur_ch(&c, '=')) return 0;
    if (!mj_cur_ident(&c, s2, sizeof s2) || strcmp(a2, s2)) return 0;
    if (!mj_cur_ch(&c, '*') || !mj_cur_num(&c, &kk) || !mj_cur_ch(&c, '+'))
        return 0;
    if (!mj_cur_ident(&c, i3, sizeof i3) || strcmp(w1, i3)) return 0;
    if (!mj_cur_ch(&c, ';') || !mj_cur_ch(&c, '}')) return 0;
    mj_cur_ws(&c);
    if (c.i != c.n) return 0;
    if (kk == 0 || strcmp(a2, w1) == 0) return 0;

    snprintf(idx, MJ_MAX_NAME, "%s", w1);
    snprintf(acc, MJ_MAX_NAME, "%s", a2);
    snprintf(bound, MJ_MAX_NAME, "%s", w3);
    *start = a;
    *k = kk;
    *strict = lt;
    return 1;
}

static int mj_emit_affine(char *out, size_t sz, size_t *p, const char *idx,
                          const char *acc, const char *bound,
                          unsigned long long start, unsigned long long k,
                          int strict)
{
    unsigned long long pw = 1, ka = 0, kb = 0, k8;
    const char *grp = strict ? "mjt_i + 8 <= mjt_n" : "mjt_i + 7 <= mjt_n";
    const char *tail = strict ? "mjt_i < mjt_n" : "mjt_i <= mjt_n";
    int e;

    for (e = 0; e < 8; e++) {
        ka += pw;
        kb += (unsigned long long)(7 - e) * pw;
        pw *= k;
    }
    k8 = pw;
    return mj_app(out, sz, p,
        "{ unsigned long long mjt_s = (unsigned long long)%s, mjt_i,"
        " mjt_n = (unsigned long long)%s;\n"
        "  %s = %llu;\n"
        "  if (%s >= 0) { mjt_i = (unsigned long long)%s;\n"
        "    for (; %s; mjt_i += 8)"
        " mjt_s = mjt_s * %lluULL + mjt_i * %lluULL + %lluULL;\n"
        "    for (; %s; mjt_i++) mjt_s = mjt_s * %lluULL + mjt_i;\n"
        "    %s = (long long)mjt_i; }\n"
        "  %s = (long long)mjt_s; }\n",
        acc, bound, idx, start, bound, idx, grp, k8, ka, kb, tail, k, idx, acc);
}

static int mj_has_name(char names[][MJ_MAX_NAME], int count, const char *w)
{
    int i;

    for (i = 0; i < count; i++)
        if (strcmp(names[i], w) == 0) return 1;
    return 0;
}

int mj_extract_slice(const char *src, int block_id, char *out, size_t out_sz,
                     char *err, size_t errsz)
{
    char names[MJ_MAX_FIELDS][MJ_MAX_NAME];
    char ret[MJ_MAX_NAME];
    int is_ptr[MJ_MAX_FIELDS];
    int start = 0, end = 0, len, nfields, k;
    size_t p = 0;

    if (!src || !out || out_sz == 0) {
        mj_set_err(err, errsz, "slice: bad arguments");
        return MJ_ERR;
    }
    out[0] = '\0';
    if (block_id < 1) {
        mj_set_err(err, errsz, "slice: block 0 is the entry, not a loop");
        return MJ_UNSUPPORTED;
    }
    if (!mj_find_loop(src, block_id, &start, &end)) {
        mj_set_err(err, errsz, "slice: block out of range");
        return MJ_UNSUPPORTED;
    }
    len = end - start;
    nfields = mj_collect_fields(src + start, len, names, MJ_MAX_FIELDS);
    mj_classify_fields(src + start, len, names, nfields, is_ptr);

    if (mj_app(out, out_sz, &p, "struct mj_st_%d {", block_id) < 0)
        goto toosmall;
    for (k = 0; k < nfields; k++)
        if (mj_app(out, out_sz, &p, is_ptr[k] ? " long long *%s;" : " long long %s;",
                   names[k]) < 0)
            goto toosmall;
    if (mj_app(out, out_sz, &p, " };\n") < 0) goto toosmall;

    if (mj_app(out, out_sz, &p,
               "long long mj_b%d(struct mj_st_%d *restrict st) {\n",
               block_id, block_id) < 0)
        goto toosmall;
    for (k = 0; k < nfields; k++)
        if (mj_app(out, out_sz, &p, is_ptr[k]
                       ? "  long long *restrict %s = (long long *)st->%s;\n"
                       : "  long long %s = st->%s;\n",
                   names[k], names[k]) < 0)
            goto toosmall;
    for (k = 0; k < nfields; k++)
        if (is_ptr[k] &&
            mj_app(out, out_sz, &p, "  if (!%s) return 0;\n", names[k]) < 0)
            goto toosmall;

    {
        char idx[MJ_MAX_NAME], acc[MJ_MAX_NAME], bound[MJ_MAX_NAME];
        unsigned long long start_i = 0, kk = 0;
        int strict = 0, done = 0;
        if (mj_match_affine(src + start, len, idx, acc, bound, &start_i, &kk,
                            &strict) &&
            !mj_has_name(names, nfields, "mjt_s") &&
            !mj_has_name(names, nfields, "mjt_i") &&
            !mj_has_name(names, nfields, "mjt_n")) {
            if (mj_emit_affine(out, out_sz, &p, idx, acc, bound, start_i, kk,
                               strict) < 0)
                goto toosmall;
            done = 1;
        }
        if (!done &&
            mj_emit_stripped(out, out_sz, &p, src + start, len) < 0)
            goto toosmall;
    }
    if (mj_app(out, out_sz, &p, "\n") < 0) goto toosmall;

    for (k = 0; k < nfields; k++)
        if (mj_app(out, out_sz, &p, "  st->%s = %s;\n", names[k], names[k]) < 0)
            goto toosmall;

    if (nfields == 0) {
        if (mj_app(out, out_sz, &p, "  return 0;\n") < 0) goto toosmall;
    } else {
        mj_last_assigned(src + start, len, names, nfields, ret, sizeof ret);
        if (ret[0]) {
            if (mj_app(out, out_sz, &p, "  return %s;\n", ret) < 0)
                goto toosmall;
        } else if (is_ptr[0]) {
            if (mj_app(out, out_sz, &p, "  return 0;\n") < 0) goto toosmall;
        } else {
            if (mj_app(out, out_sz, &p, "  return st->%s;\n", names[0]) < 0)
                goto toosmall;
        }
    }
    if (mj_app(out, out_sz, &p, "}\n") < 0) goto toosmall;
    return MJ_OK;

toosmall:
    mj_set_err(err, errsz, "slice: output buffer too small");
    return MJ_ERR;
}

/* ------------------------------------------------------------------ */
/* affine-loop detection for tier 0 (MochiLLI)                        */
/* ------------------------------------------------------------------ */

/*
 * Tier 0 must EXECUTE a block without invoking a C compiler. The affine shape
 * is the one subset whose semantics the engine can evaluate itself, so the
 * parameters the emitter already derives analytically are exposed here too.
 *
 * This is deliberately the same matcher the emitter uses: if the two ever
 * disagreed, tier 0 and tier 1+ would compute different answers for the same
 * source, which is exactly the kind of drift the parity test guards against.
 */
int mj_detect_affine(const char *src, int block_id, MjAffineLoop *out)
{
    int start = 0, end = 0;
    unsigned long long start_i = 0, kk = 0;
    int strict = 0;
    char idx[MJ_MAX_NAME], acc[MJ_MAX_NAME], bound[MJ_MAX_NAME];

    if (!src || !out || block_id < 1) return 0;
    if (!mj_find_loop(src, block_id, &start, &end)) return 0;
    if (!mj_match_affine(src + start, end - start, idx, acc, bound, &start_i,
                         &kk, &strict))
        return 0;
    if (kk == 0) return 0;

    memset(out, 0, sizeof *out);
    snprintf(out->idx, sizeof out->idx, "%s", idx);
    snprintf(out->acc, sizeof out->acc, "%s", acc);
    snprintf(out->bound, sizeof out->bound, "%s", bound);
    out->start = start_i;
    out->k = kk;
    out->strict = strict;
    return 1;
}
