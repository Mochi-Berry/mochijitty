/*
 * mj_mailard.c - mochijitty <-> Mailard bridge (tier 2/3).
 *
 * Built with -DMJ_WITH_MAILARD to link the Mailard C API; otherwise every
 * call reports MJ_UNSUPPORTED. The Mailard API has no module destructor,
 * so the parsed module is a bounded per-call leak (ponytail: free it when
 * mailard_module_destroy() exists upstream).
 */
#include "mj_mailard.h"
#include "mochijitty.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef MJ_WITH_MAILARD
#include "mailard.h"
#endif

static void set_err(char *err, size_t errsz, const char *msg) {
    if (!err || !errsz) return;
    snprintf(err, errsz, "%s", msg);
}

#ifdef MJ_WITH_MAILARD
static void take_err(char *err, size_t errsz, char *msg) {
    set_err(err, errsz, msg ? msg : "mailard error");
    free(msg);
}
#endif

int mj_mailard_available(void) {
#ifdef MJ_WITH_MAILARD
    return 1;
#else
    return 0;
#endif
}

void mj_mailard_free(MjMailardOut *out) {
    if (!out) return;
    free(out->mlir);
    free(out->c99);
    out->mlir = NULL;
    out->c99 = NULL;
}

#ifdef MJ_WITH_MAILARD
int mj_mailard_parse(const char *mbcc_src, size_t len, MjMailardOut *out,
                     char *err, size_t errsz) {
    MailardCtx *ctx;
    MailardModule *m;
    char *perr = NULL;
    const char *v;
    char *mlir = NULL, *c99 = NULL;
    size_t mlen = 0, clen = 0;
    int np;

    if (!mbcc_src || !out) {
        set_err(err, errsz, "invalid argument");
        return MJ_ERR;
    }
    if (err && errsz) err[0] = 0;
    memset(out, 0, sizeof *out);
    out->tier = 2;

    ctx = mailard_ctx_create();
    if (!ctx) {
        set_err(err, errsz, "out of memory");
        return MJ_ERR;
    }
    m = mailard_parse_mbcc(ctx, mbcc_src, len, &perr);
    if (!m) {
        take_err(err, errsz, perr);
        mailard_ctx_destroy(ctx);
        return MJ_ERR;
    }
    free(perr);
    perr = NULL;

    /* tier: invalid text keeps the default 2, otherwise clamp to 0..5 */
    v = mailard_meta_get(m, "tier");
    if (v) {
        char *endp = NULL;
        long t = strtol(v, &endp, 10);
        if (endp && endp != v) {
            if (t < 0) t = 0;
            if (t > 5) t = 5;
            out->tier = (int)t;
        }
    }
    v = mailard_meta_get(m, "vectorize");
    if (v) out->vectorize = atoi(v) != 0;
    v = mailard_meta_get(m, "entry");
    if (v) {
        size_t el = strlen(v);
        if (el >= sizeof out->entry) el = sizeof out->entry - 1;
        memcpy(out->entry, v, el);
        out->entry[el] = 0;
    }

    if (out->vectorize) {
        static const char *vnames[] = { "mem2reg", "loop-vectorize" };
        np = mailard_run_passes(m, vnames, 2, &perr);
    } else {
        np = mailard_run_passes(m, NULL, 0, &perr);
    }
    if (np < 0) {
        take_err(err, errsz, perr);
        mailard_ctx_destroy(ctx);
        return MJ_ERR;
    }
    free(perr);
    perr = NULL;

    if (!mailard_verify(m, &perr)) {
        take_err(err, errsz, perr);
        mailard_ctx_destroy(ctx);
        return MJ_ERR;
    }
    free(perr);
    perr = NULL;

    out->nops = mailard_module_num_ops(m);

    if (mailard_emit_mlir(m, &mlir, &mlen) != 0) {
        set_err(err, errsz, "mailard_emit_mlir failed");
        mailard_ctx_destroy(ctx);
        return MJ_ERR;
    }
    if (mailard_emit_c99(m, &c99, &clen) != 0) {
        free(mlir);
        set_err(err, errsz, "mailard_emit_c99 failed");
        mailard_ctx_destroy(ctx);
        return MJ_ERR;
    }
    (void)mlen;
    (void)clen;

    /* Mailard hands back malloc'd buffers: adopt them, mj_mailard_free frees. */
    out->mlir = mlir;
    out->c99 = c99;
    if (!out->mlir || !out->c99) {
        mj_mailard_free(out);
        set_err(err, errsz, "out of memory");
        mailard_ctx_destroy(ctx);
        return MJ_ERR;
    }

    mailard_ctx_destroy(ctx);
    return MJ_OK;
}
#else
int mj_mailard_parse(const char *mbcc_src, size_t len, MjMailardOut *out,
                     char *err, size_t errsz) {
    (void)mbcc_src;
    (void)len;
    (void)out;
    set_err(err, errsz, "mailard not built");
    return MJ_UNSUPPORTED;
}
#endif
