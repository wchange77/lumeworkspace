/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * AirPlay Video URL Push handoff helper (Contract 3/stream.handoff).
 *
 * Strictly validates http:// and https:// URLs, enforces fail-closed consent
 * gating (zero emission or socket I/O prior to media_admitted), formats
 * stdout NDJSON events and Contract stream.handoff frames, and delivers them
 * over a non-blocking bounded AF_UNIX socket so UxPlay callbacks never stall.
 */

#ifndef LUME_AIRPLAY_VIDEO_URL_H
#define LUME_AIRPLAY_VIDEO_URL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_AIRPLAY_MAX_VIDEO_URL_LEN 2048u
#define LUME_AIRPLAY_VIDEO_URL_SEND_TIMEOUT_MS 20

typedef enum {
    LUME_AIRPLAY_VIDEO_ACTION_PLAY  = 1,
    LUME_AIRPLAY_VIDEO_ACTION_SCRUB = 2,
    LUME_AIRPLAY_VIDEO_ACTION_RATE  = 3,
    LUME_AIRPLAY_VIDEO_ACTION_STOP  = 4
} lume_airplay_video_action_t;

typedef void (*lume_airplay_json_emit_fn)(void *ctx, const char *json_line);

typedef struct {
    char socket_path[512];
    int sock_fd;
    uint32_t tile_id;
    lume_airplay_json_emit_fn emit_stdout;
    void *emit_ctx;

    bool active;
    char current_url[LUME_AIRPLAY_MAX_VIDEO_URL_LEN + 1u];
    double position;
    double duration;
    float rate;
    uint64_t epoch;

    bool has_pending;
    char pending_url[LUME_AIRPLAY_MAX_VIDEO_URL_LEN + 1u];
    double pending_pos;
    float pending_rate;
    uint64_t pending_epoch;

    uint64_t handoff_sent_count;
    uint64_t handoff_dropped_count;
} lume_airplay_video_url_t;

const char *lume_airplay_video_action_name(lume_airplay_video_action_t action);

/*
 * Validates an AirPlay Video URL:
 *   - Allows ONLY lowercase "http://" or "https://".
 *   - Requires non-empty host authority and length <= LUME_AIRPLAY_MAX_VIDEO_URL_LEN (2048).
 *   - Rejects ASCII control characters, whitespace, CRLF, DEL, and UTF-8 C1 control bytes.
 */
bool lume_airplay_validate_video_url(const char *url);

/*
 * Formats stdout NDJSON event (without trailing newline):
 *   {"event":"video_url","action":"play|scrub|rate|stop","url":"...","pos":0.0,"rate":1.0,"epoch":N}
 */
bool lume_airplay_format_video_url_event(
    char *out,
    size_t out_cap,
    lume_airplay_video_action_t action,
    const char *url,
    double pos,
    double rate,
    uint64_t epoch
);

/*
 * Formats Contract handoff NDJSON line (WITH trailing '\n'):
 *   {"v":1,"type":"stream.handoff","source":"airplay","action":"play|scrub|rate|stop","url":"...","pos":0.0,"rate":1.0,"tile_id":9001,"epoch":N}\n
 */
bool lume_airplay_format_stream_handoff(
    char *out,
    size_t out_cap,
    lume_airplay_video_action_t action,
    const char *url,
    double pos,
    double rate,
    uint32_t tile_id,
    uint64_t epoch
);

/*
 * Parses stdin command "STREAM_HANDOFF_SOCK <path>" (or "STREAM_HANDOFF_SOCK" / "-" to clear).
 */
bool lume_airplay_video_url_parse_sock_cmd(const char *line, char *out_path, size_t out_cap);

void lume_airplay_video_url_init(
    lume_airplay_video_url_t *st,
    uint32_t tile_id,
    lume_airplay_json_emit_fn emit_stdout,
    void *emit_ctx
);

void lume_airplay_video_url_destroy(lume_airplay_video_url_t *st);

bool lume_airplay_video_url_set_socket(lume_airplay_video_url_t *st, const char *path);

void lume_airplay_video_url_reset(lume_airplay_video_url_t *st);

/*
 * Non-blocking bounded send of an arbitrary pre-formatted NDJSON handoff frame
 * to st->socket_path. Never blocks longer than LUME_AIRPLAY_VIDEO_URL_SEND_TIMEOUT_MS.
 */
bool lume_airplay_video_url_send_raw(lume_airplay_video_url_t *st, const char *payload, size_t len);

/*
 * Callback handlers (all fail-closed when media_admitted == false).
 * Returns true if the event was forwarded (media_admitted && valid), false if blocked or invalid.
 */
bool lume_airplay_video_url_on_play(
    lume_airplay_video_url_t *st,
    const char *url,
    float pos,
    uint64_t epoch,
    bool media_admitted
);

bool lume_airplay_video_url_on_scrub(
    lume_airplay_video_url_t *st,
    float pos,
    uint64_t epoch,
    bool media_admitted
);

bool lume_airplay_video_url_on_rate(
    lume_airplay_video_url_t *st,
    float rate,
    uint64_t epoch,
    bool media_admitted
);

bool lume_airplay_video_url_on_stop(
    lume_airplay_video_url_t *st,
    uint64_t epoch,
    bool media_admitted
);

/*
 * Promotes a cached pre-consent play URL once ADMIT <epoch> is granted for the matching epoch.
 */
bool lume_airplay_video_url_on_admitted(lume_airplay_video_url_t *st, uint64_t epoch);

/*
 * Populates playback info fields for UxPlay cb_on_info.
 */
void lume_airplay_video_url_get_playback_info(
    const lume_airplay_video_url_t *st,
    double *duration_out,
    double *position_out,
    float *rate_out,
    bool *ready_out
);

#ifdef __cplusplus
}
#endif

#endif /* LUME_AIRPLAY_VIDEO_URL_H */
