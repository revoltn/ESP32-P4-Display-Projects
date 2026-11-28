/*
 * blink_core: common types, error codes, logging and lock hooks.
 * SPDX-License-Identifier: MIT
 *
 * blink_core uses no operating-system or ESP-IDF header. Time comes in as a
 * monotonic millisecond count passed by the caller, logging goes out through
 * bc_log_set(), and locking through bc_lock_t.
 */
#ifndef BC_TYPES_H
#define BC_TYPES_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bc_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Monotonic time in milliseconds since boot (esp_timer_get_time() / 1000). */
typedef uint64_t bc_ms_t;

typedef enum {
    BC_OK = 0,
    BC_ERR_ARG = -1,         /* bad argument */
    BC_ERR_IO = -2,          /* block device or filesystem I/O error */
    BC_ERR_NOT_FOUND = -3,   /* no such file or directory */
    BC_ERR_NO_FS = -4,       /* no supported filesystem on the card */
    BC_ERR_TRANSIENT = -5,   /* inconsistent structure read from the live volume: retry later */
    BC_ERR_NO_SPACE = -6,    /* a fixed table or buffer is full */
    BC_ERR_ABORTED = -7,     /* stopped because the host wrote, or the caller asked */
    BC_ERR_DENIED = -8,      /* not permitted (write protection) */
    BC_ERR_STATE = -9,       /* wrong state for this call, or the source changed */
    BC_ERR_UNSUPPORTED = -10 /* not built in, or a layout this code does not handle */
} bc_err_t;

const char *bc_err_str(bc_err_t err);

/* A run of sectors on the card, in absolute LBAs. */
typedef struct {
    uint32_t lba;
    uint32_t count;
} bc_extent_t;

/* Optional lock hooks. A zeroed bc_lock_t means "no locking" (single thread). */
typedef struct {
    void (*lock)(void *ctx);
    void (*unlock)(void *ctx);
    void *ctx;
} bc_lock_t;

static inline void bc_lock(const bc_lock_t *l)
{
    if (l != NULL && l->lock != NULL) {
        l->lock(l->ctx);
    }
}

static inline void bc_unlock(const bc_lock_t *l)
{
    if (l != NULL && l->unlock != NULL) {
        l->unlock(l->ctx);
    }
}

/* Logging. Levels follow ESP-IDF's numbering so the hook can pass them on. */
enum { BC_LOG_ERROR = 1, BC_LOG_WARN = 2, BC_LOG_INFO = 3, BC_LOG_DEBUG = 4 };

typedef void (*bc_log_fn)(void *ctx, int level, const char *tag, const char *fmt, va_list ap);

/* Install the log sink. NULL (the default) drops every message. */
void bc_log_set(bc_log_fn fn, void *ctx);

#if defined(__GNUC__)
void bc_log(int level, const char *tag, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#else
void bc_log(int level, const char *tag, const char *fmt, ...);
#endif

#define BC_LOGE(tag, ...) bc_log(BC_LOG_ERROR, tag, __VA_ARGS__)
#define BC_LOGW(tag, ...) bc_log(BC_LOG_WARN, tag, __VA_ARGS__)
#define BC_LOGI(tag, ...) bc_log(BC_LOG_INFO, tag, __VA_ARGS__)
#define BC_LOGD(tag, ...) bc_log(BC_LOG_DEBUG, tag, __VA_ARGS__)

#ifdef __cplusplus
}
#endif

#endif /* BC_TYPES_H */
