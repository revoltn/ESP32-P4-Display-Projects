/*
 * blink_core: the hub link's messages, without HTTP or WebSocket code.
 * SPDX-License-Identifier: MIT
 *
 * Everything the display reads from or writes to the hub that is not part of
 * the clip upload (bc_upload.h):
 *
 *   - the events channel (WS /api/v1/device/ws): hub messages parsed into one
 *     struct (bc_hubmsg_parse), and the display's status, cmd_result and
 *     journal messages built (bc_hubmsg_status / _cmd_result / _journal);
 *   - POST /device/register: the request body and the answer;
 *   - GET /device/config: the few values the display uses;
 *   - GET /cameras: the camera list, and which cameras get the four tiles;
 *   - small helpers: ETag quoting, the screen's "HH:MM-HH:MM" sleep window,
 *     UTF-8 safe truncation.
 *
 * Authoritative shapes: contract/device-hub.openapi.yaml and
 * contract/ws-messages.schema.json. Unknown members are skipped (newer hubs
 * may add some); a message type this code does not know parses as
 * BC_HM_UNKNOWN, not as an error.
 */
#ifndef BC_HUBMSG_H
#define BC_HUBMSG_H

#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BC_ID_MAX       65u    /* camera or device id: [a-z0-9_-], at most 64 characters */
#define BC_LABEL_MAX    130u   /* a name shown on screen, UTF-8 bytes incl. NUL (longer is cut) */
#define BC_ETAG_MAX     72u    /* an ETag without its quotes */
#define BC_TILES_MAX    4u     /* tiles on the summary screen (design 3.7: 2x2, no paging) */
#define BC_SUMMARY_MAX  8u     /* summary_cameras kept from the configuration */
#define BC_TITLE_MAX    130u   /* an alert's title, UTF-8 bytes incl. NUL (the hub's 96 characters, cut if longer) */
#define BC_ALERT_CAMS_MAX 16u  /* device.alerts.cameras kept (more than that = every camera) */

/* ---- small helpers ---------------------------------------------------------------------- */

/* Strip white space, a weak-validator prefix W/ and the surrounding quotes from
 * an ETag header value: "\"9f3c\"" -> "9f3c". out gets "" for NULL or empty. */
void bc_etag_unquote(const char *in, char *out, size_t out_size);

/* Cut s to at most max_bytes bytes without splitting a UTF-8 sequence.
 * Returns the new length. */
size_t bc_utf8_trunc(char *s, size_t max_bytes);

/* "HH:MM-HH:MM" -> minutes of the day. False for an empty or malformed string. */
bool bc_time_window_parse(const char *s, uint16_t *start_min, uint16_t *end_min);

/* Is now_min inside [start, end)? The window may pass midnight (23:00-06:30).
 * start == end is an empty window. */
bool bc_time_in_window(uint16_t start_min, uint16_t end_min, uint16_t now_min);

/* ---- hub -> display, events channel -------------------------------------------------------- */

typedef enum {
    BC_HM_UNKNOWN = 0,      /* a type this firmware does not know: ignore it */
    BC_HM_HELLO,
    BC_HM_PING,
    BC_HM_STILL,
    BC_HM_EVENT,
    BC_HM_ALERT,
    BC_HM_DOORBELL,
    BC_HM_MOTION,           /* immediate movement from Blink push: a quiet tile highlight, nothing else */
    BC_HM_CONFIG_CHANGED,
    BC_HM_LIVE,
    BC_HM_BLINK,
    BC_HM_CMD,
    BC_HM_OTA
} bc_hm_type_t;

typedef enum {
    BC_CMD_NONE = 0,
    BC_CMD_REBOOT,
    BC_CMD_RESCAN,
    BC_CMD_USB_RECONNECT,
    BC_CMD_CLEANUP,
    BC_CMD_OTHER            /* an op this firmware does not know: answer "not supported" */
} bc_cmd_op_t;

typedef enum {
    BC_BLINK_UNKNOWN = 0,
    BC_BLINK_OK,
    BC_BLINK_NEEDS_LOGIN,
    BC_BLINK_UNREACHABLE,
    BC_BLINK_NOT_CONFIGURED
} bc_blink_state_t;

typedef struct {
    bc_hm_type_t type;
    char        t[24];                 /* the "t" member as sent (kept for unknown types) */
    uint64_t    ts;                    /* hello, ping, event, alert, doorbell, motion: epoch seconds */
    char        camera[BC_ID_MAX];     /* still, event (may be empty), alert, doorbell, motion */
    char        etag[BC_ETAG_MAX];     /* still, config_changed */
    char        config_etag[BC_ETAG_MAX];  /* hello */
    char        hub_version[32];       /* hello */
    bc_blink_state_t blink;            /* hello ("blink"), blink ("state") */
    char        event[48];             /* event, alert */
    char        kind[16];              /* event, alert: motion, doorbell, system */
    char        src[8];                /* event (optional): "clip" or "push" */
    bool        fresh;                 /* event (optional): a clip that ended within 3 minutes of being filed */
    char        label[24];             /* alert (optional): person, vehicle, animal */
    char        title[BC_TITLE_MAX];   /* alert (optional): the hub's rendered title */
    char        still[48];             /* alert (optional): the id of the event's still */
    char        sid[32];               /* live */
    char        live_state[16];        /* live: starting, streaming, ended, error */
    uint32_t    cmd_id;                /* cmd */
    bc_cmd_op_t op;                    /* cmd */
    char        op_str[24];            /* cmd: the op as sent */
    char        version[32];           /* ota */
    uint64_t    size;                  /* ota */
    char        url[128];              /* ota (optional until the hub sends it): path below /api/v1 or beyond */
    char        sha256[65];            /* ota (optional): 64 hex digits */
} bc_hubmsg_t;

/*
 * Parse one text frame from the hub.
 *   BC_OK       out->type says what it is (BC_HM_UNKNOWN for a type not known here)
 *   BC_ERR_ARG  not a JSON object, no "t", or a known type without a required member
 */
bc_err_t bc_hubmsg_parse(const char *json, size_t len, bc_hubmsg_t *out);

const char *bc_hm_type_str(bc_hm_type_t t);
const char *bc_cmd_op_str(bc_cmd_op_t op);
const char *bc_blink_state_str(bc_blink_state_t s);
bc_blink_state_t bc_blink_state_from_str(const char *s);

/* ---- display -> hub, events channel -------------------------------------------------------- */

/* The heartbeat (design 4.3). A negative number, or a NULL string, leaves that
 * member out (the contract allows null for every figure). */
typedef struct {
    int64_t     uptime_s;
    int64_t     int_free, int_min, dma_largest, psram_free;
    bool        have_rssi;
    int32_t     rssi;
    const char *usb_state;             /* bc_drive_state_str() */
    int64_t     idle_s;                /* seconds since the Sync Module last wrote */
    int         sd_ok;                 /* -1 omit, 0 false, 1 true */
    const char *sd_fs;                 /* "exfat", "fat32", "none" */
    int64_t     sd_size_mb, sd_free_mb;
    int64_t     clips_pending, clips_uploaded, clips_failed;
    bool        live_active;
    /* extra members (StatusMsg allows them) */
    const char *firmware;              /* "fw" */
    int         safe_mode;             /* -1 omit, else "safe_mode": bool */
    /* Wi-Fi link diagnostics, inside "wifi" (extra members). rssi_min/max cover the samples since
     * the previous status (have_rssi_window); drops and down_s count since boot (-1 omit);
     * ps is the modem power-save mode (-1 omit, 0 off, 1 on). */
    bool        have_rssi_window;
    int32_t     rssi_min, rssi_max;
    int64_t     wifi_drops, wifi_down_s;
    int         wifi_ps;
    int         amp_on;                /* -1 omit, else "live":{"amp":bool}: speaker amplifier powered */
} bc_status_t;

/* Initialise every figure to "omit". */
void bc_status_init(bc_status_t *s);

/* Returns the length, 0 if it does not fit. */
size_t bc_hubmsg_status(const bc_status_t *s, char *buf, size_t buf_size);

/* {"t":"cmd_result","id":N,"ok":true,"detail":"..."}. Returns the length, 0 if it does not fit. */
size_t bc_hubmsg_cmd_result(uint32_t id, bool ok, const char *detail, char *buf, size_t buf_size);

/* {"t":"journal","code":"...","msg":"...","level":"warn","ts":N}. code is cut to 48
 * bytes and msg to 300 (the contract's limits, without splitting a character);
 * level is "info", "warn" or "error" (anything else becomes "info"); ts 0 leaves
 * it out (the hub then uses "now"). Returns the length, 0 if it does not fit. */
size_t bc_hubmsg_journal(const char *code, const char *msg, const char *level, uint64_t ts,
                         char *buf, size_t buf_size);

/* ---- POST /device/register ------------------------------------------------------------------ */

/* {"firmware":...,"hardware":...,"capabilities":{"live":L,"talk":false,"rot":R,
 *  "stills":true,"usb_drive":true},"reset_reason":...}. Returns the length, 0 if it does not fit. */
size_t bc_hubmsg_register_body(const char *firmware, const char *hardware, const char *reset_reason,
                               int rot, bool live, char *buf, size_t buf_size);

typedef struct {
    uint64_t server_time;              /* epoch seconds, UTC */
    char     timezone[64];
    char     tz_posix[64];
    char     config_etag[BC_ETAG_MAX];
    char     events_url[96];           /* path of the events WebSocket */
    char     hub_version[32];
    char     device_id[BC_ID_MAX];
    uint32_t heartbeat_s;              /* 30 when absent */
    bool     cap_snapshot, cap_live, cap_talk, cap_arm;
} bc_register_ans_t;

/* BC_ERR_ARG if a required member (server_time, config_etag, events_url) is missing. */
bc_err_t bc_hubmsg_parse_register(const char *json, size_t len, bc_register_ans_t *out);

/* ---- GET /device/config ------------------------------------------------------------------------ */

/* device.live: what the display asks for in POST /live. Out-of-range values are clamped.
 * doorbell_s is the one member from system.live: how long a session opened by a doorbell press runs
 * before it ends by itself (bc_live_limit_t). An older hub does not send it: 60. */
typedef struct {
    char     fit[8];                   /* "contain" or "cover" */
    uint8_t  fps_max;                  /* 1..15 */
    uint8_t  quality;                  /* 30..90 */
    bool     auto_open_doorbell;
    uint16_t doorbell_s;               /* system.live.doorbell_s: 60, 15..300 */
} bc_livecfg_t;

/* The hub's defaults: contain, 15 fps, quality 60, no auto-open, doorbell sessions 60 s. */
void bc_livecfg_default(bc_livecfg_t *c);

/* device.alerts: what the display does with an alert. Defaults (the hub's) when the block, or a
 * member of it, is absent or of the wrong type; numbers are clamped. */
typedef struct {
    bool     banner;                   /* true */
    uint16_t banner_s;                 /* 20, 3..300 */
    bool     chime;                    /* true */
    uint8_t  chime_volume;             /* 45, 0..100 */
    bool     have_quiet;               /* a quiet window is set */
    uint16_t quiet_start, quiet_end;   /* minutes of the day; default 22:00-07:00; "" = none */
    unsigned n_cameras;                /* 0 = alerts from every camera */
    char     cameras[BC_ALERT_CAMS_MAX][BC_ID_MAX];
    uint16_t ring_s;                   /* doorbell tile highlight, a camera without its own settings: 30, 5..3600 */
    uint16_t hl_s;                     /* movement and clip highlight, same fallback: 30, 5..3600 */
} bc_alertcfg_t;

void bc_alertcfg_default(bc_alertcfg_t *c);

typedef struct {
    char     etag[BC_ETAG_MAX];
    uint64_t version;
    char     timezone[64];
    char     tz_posix[64];
    char     name[BC_LABEL_MAX];       /* device.name */
    unsigned n_summary;
    char     summary[BC_SUMMARY_MAX][BC_ID_MAX];   /* device.summary_cameras, in order */
    char     screen_sleep[16];         /* device.screen.sleep, "" = never */
    bool     wake_on_motion;
    bool     archive_backup;           /* system.card.archive_backup_folder: also upload blink_backup/
                                          (false when absent, as the hub's default) */
    bc_livecfg_t live;                 /* device.live (the hub's defaults when absent) */
    bc_alertcfg_t alerts;              /* device.alerts (the hub's defaults when absent) */
} bc_devcfg_t;

/* BC_ERR_ARG if etag, system or device is missing. */
bc_err_t bc_hubmsg_parse_config(const char *json, size_t len, bc_devcfg_t *out);

/* ---- GET /cameras ------------------------------------------------------------------------------- */

/* A camera's tile highlights (the "hl" member of a /cameras item): seconds per kind, 0 = off. */
#define BC_HL_S_MAX 300u
typedef struct {
    bool     have;                     /* the hub sent "hl" (an older hub does not: use device.alerts) */
    uint16_t bell_s;                   /* doorbell press: 0 or 5..300 */
    uint16_t mov_s;                    /* immediate movement (push): 0 or 5..300 */
    uint16_t clip_s;                   /* a fresh clip from the queue: 0 or 5..300 */
} bc_camera_hl_t;

typedef struct {
    char     id[BC_ID_MAX];
    char     name[BC_LABEL_MAX];
    bool     doorbell;
    bool     visible;
    uint32_t order;
    int8_t   online;                   /* -1 unknown, 0, 1 */
    int8_t   battery_low;              /* -1 unknown, 0 ok, 1 low */
    uint64_t last_motion;              /* epoch seconds; 0 = none */
    char     still_etag[BC_ETAG_MAX];  /* "" = no still yet */
    uint64_t still_ts;
    bc_camera_hl_t hl;                 /* "hl": tile highlight seconds */
} bc_camera_t;

/* Fill out[0..max-1]; *n is the number of cameras in the answer (cameras past
 * max are counted, not kept). blink may be NULL. */
bc_err_t bc_hubmsg_parse_cameras(const char *json, size_t len, bc_camera_t *out, unsigned max,
                                 unsigned *n, bc_blink_state_t *blink);

/*
 * Which cameras get the summary tiles. With summary ids (device.summary_cameras),
 * those cameras in that order, skipping ids the list does not have; without,
 * every visible camera by "order" (ties keep the hub's order). At most max.
 * out[] receives indexes into cams. Returns the number of tiles.
 */
unsigned bc_tiles_select(const bc_camera_t *cams, unsigned n, const char (*summary)[BC_ID_MAX],
                         unsigned n_summary, unsigned *out, unsigned max);

/* ---- live view (milestone M3): POST /live, DELETE /live/{sid}, the video socket's text ---------
 *
 *   POST /live  {"camera":"front","video":{"w":800,"h":1120,"rot":90,"fit":"contain",
 *                "fps_max":15,"q":60},"audio":{"rate":16000}}
 *     201  {"sid":"lv_...","camera":"front","state":"starting","cap_s":300,
 *           "video_ws":"/api/v1/live/<sid>/video","audio_ws":"/api/v1/live/<sid>/audio"}
 *     4xx/5xx  {"error":"live_resting","detail":"...","retry_after_s":40}
 *   video socket, hub -> display:
 *     {"t":"live","sid":"...","camera":"front","state":"starting|streaming|ended|error",
 *      "reason":"cap","detail":"...","remaining_s":N|null}
 *   video socket, display -> hub:
 *     {"ack":7,"dec_ms":11}  {"ack":8,"dec_ms":0,"drop":1}  {"ack":9,"dec_ms":3,"err":"decode"}
 *     {"t":"set","q":50,"fps":10}
 */

#define BC_LIVE_SID_MAX   48u      /* session id */
#define BC_LIVE_PATH_MAX  128u     /* video_ws / audio_ws path */
#define BC_LIVE_TEXT_MAX  160u     /* a "detail" kept for the screen (UTF-8 bytes incl. NUL) */

/* Returns the length, 0 if it does not fit. */
size_t bc_live_request_body(const char *camera, unsigned w, unsigned h, int rot, const char *fit,
                            unsigned fps_max, unsigned quality, unsigned audio_rate,
                            char *buf, size_t buf_size);

typedef struct {
    char     sid[BC_LIVE_SID_MAX];
    char     camera[BC_ID_MAX];
    char     state[16];
    uint32_t cap_s;                    /* 0 when absent */
    char     video_ws[BC_LIVE_PATH_MAX];
    char     audio_ws[BC_LIVE_PATH_MAX];   /* "" = no audio socket offered */
} bc_live_start_t;

/* The 201 answer. BC_ERR_ARG without sid or video_ws (a path starting with '/'). */
bc_err_t bc_live_parse_start(const char *json, size_t len, bc_live_start_t *out);

/* Any error answer of the hub: {"error":"<word>","detail":"<text>"|null, ...}. */
typedef struct {
    char    error[32];
    char    detail[BC_LIVE_TEXT_MAX];
    int64_t retry_after_s;             /* -1 = absent */
} bc_hub_error_t;

/* BC_ERR_ARG when the body is not JSON or has no "error". */
bc_err_t bc_hub_parse_error(const char *json, size_t len, bc_hub_error_t *out);

typedef enum {
    BC_LIVE_UNKNOWN = 0,               /* a state this firmware does not know */
    BC_LIVE_STARTING,
    BC_LIVE_STREAMING,
    BC_LIVE_ENDED,
    BC_LIVE_ERROR
} bc_live_state_t;

typedef struct {
    char            sid[BC_LIVE_SID_MAX];
    char            camera[BC_ID_MAX];
    bc_live_state_t state;
    char            reason[24];
    char            detail[BC_LIVE_TEXT_MAX];
    int32_t         remaining_s;       /* -1 = null or absent (no video yet) */
} bc_live_msg_t;

/* A text frame on the video socket. BC_ERR_ARG unless it is {"t":"live",...} with a state. */
bc_err_t bc_live_parse_msg(const char *json, size_t len, bc_live_msg_t *out);

/* A short sentence for the screen for an ended/error reason; NULL for a reason not known here
 * (show the hub's detail instead). */
const char *bc_live_reason_text(const char *reason);

/* {"ack":seq,"dec_ms":n} with ,"drop":1 or ,"err":"..." when the frame was not shown.
 * Returns the length, 0 if it does not fit. */
size_t bc_live_ack(uint32_t seq, uint32_t dec_ms, bool drop, const char *err, char *buf, size_t buf_size);

/* {"t":"set","q":q,"fps":fps}. Returns the length, 0 if it does not fit. */
size_t bc_live_set(unsigned q, unsigned fps, char *buf, size_t buf_size);

#ifdef __cplusplus
}
#endif

#endif /* BC_HUBMSG_H */
