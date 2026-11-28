/*
 * blink_core: error names and the log sink.
 * SPDX-License-Identifier: MIT
 */
#include "bc_types.h"

static bc_log_fn s_log_fn;
static void *s_log_ctx;

const char *bc_err_str(bc_err_t err)
{
    switch (err) {
    case BC_OK:              return "ok";
    case BC_ERR_ARG:         return "bad argument";
    case BC_ERR_IO:          return "i/o error";
    case BC_ERR_NOT_FOUND:   return "not found";
    case BC_ERR_NO_FS:       return "no supported filesystem";
    case BC_ERR_TRANSIENT:   return "inconsistent read, retry";
    case BC_ERR_NO_SPACE:    return "table full";
    case BC_ERR_ABORTED:     return "aborted";
    case BC_ERR_DENIED:      return "denied";
    case BC_ERR_STATE:       return "wrong state";
    case BC_ERR_UNSUPPORTED: return "unsupported";
    default:                 return "unknown error";
    }
}

void bc_log_set(bc_log_fn fn, void *ctx)
{
    s_log_fn = fn;
    s_log_ctx = ctx;
}

void bc_log(int level, const char *tag, const char *fmt, ...)
{
    bc_log_fn fn = s_log_fn;
    if (fn == NULL) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    fn(s_log_ctx, level, tag, fmt, ap);
    va_end(ap);
}
