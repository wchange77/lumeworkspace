/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * AirPlay Video URL Handoff NDJSON receiver over a local Unix domain socket.
 * Wire schema:
 *   {"v":1,"type":"stream.handoff","source":"airplay",
 *    "action":"play|scrub|rate|stop","url":"...","pos":0.0,"rate":1.0,
 *    "tile_id":9001,"epoch":1}
 */
#ifndef LUME_STREAM_HANDOFF_H
#define LUME_STREAM_HANDOFF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lume_stream_url.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_HANDOFF_MAX_LINE_BYTES 4096u
#define LUME_HANDOFF_MAX_TILES      8u
#define LUME_HANDOFF_MAX_CLIENTS    8u

typedef enum LumeHandoffAction {
    LUME_HANDOFF_ACTION_UNKNOWN = 0,
    LUME_HANDOFF_ACTION_PLAY    = 1,
    LUME_HANDOFF_ACTION_SCRUB   = 2,
    LUME_HANDOFF_ACTION_RATE    = 3,
    LUME_HANDOFF_ACTION_STOP    = 4
} LumeHandoffAction;

typedef struct LumeHandoffCommand {
    LumeHandoffAction action;
    char source[32];
    char url[LUME_STREAM_URL_MAX + 1u];
    bool has_url;
    double pos_sec;
    bool has_pos;
    double rate;
    bool has_rate;
    uint32_t tile_id;
    uint64_t epoch;
} LumeHandoffCommand;

typedef enum LumeHandoffPipelineOp {
    LUME_HANDOFF_OP_NONE       = 0,
    LUME_HANDOFF_OP_START_PULL = 1,
    LUME_HANDOFF_OP_SEEK_PULL  = 2,
    LUME_HANDOFF_OP_PAUSE      = 3,
    LUME_HANDOFF_OP_RESUME     = 4,
    LUME_HANDOFF_OP_STOP       = 5
} LumeHandoffPipelineOp;

typedef struct LumeHandoffTileState {
    bool in_use;
    uint32_t tile_id;
    uint64_t last_epoch;
    char active_url[LUME_STREAM_URL_MAX + 1u];
    double pos_sec;
    double rate;
    bool playing;
    bool paused;
} LumeHandoffTileState;

typedef int (*LumeHandoffDispatchFn)(void *ctx,
                                     LumeHandoffPipelineOp op,
                                     const LumeHandoffTileState *state);

typedef struct LumeHandoffReceiver {
    int listen_fd;
    int client_fds[LUME_HANDOFF_MAX_CLIENTS];
    char socket_path[108];
    uint32_t url_flags;
    LumeHandoffTileState tiles[LUME_HANDOFF_MAX_TILES];
    LumeHandoffDispatchFn dispatch_cb;
    void *dispatch_ctx;
    uint64_t accepted_cmds;
    uint64_t rejected_cmds;
} LumeHandoffReceiver;

const char *lume_handoff_action_str(LumeHandoffAction action);

/* Strictly parses & validates a single AirPlay stream.handoff NDJSON line (http/https only). */
int lume_handoff_parse_json(const char *line,
                            size_t line_len,
                            uint32_t url_flags,
                            LumeHandoffCommand *out);

/* `cb` drives the real pull pipeline. With cb == NULL there is none: every command is
 * refused with -ENOTSUP and acknowledged as {"ok":false,"error_code":"not_enabled"}. */
void lume_handoff_receiver_init(LumeHandoffReceiver *rx,
                                uint32_t url_flags,
                                LumeHandoffDispatchFn cb,
                                void *cb_ctx);

/* Applies a validated command to tile epoch/playback state and invokes dispatch_cb. */
int lume_handoff_receiver_apply(LumeHandoffReceiver *rx,
                                const LumeHandoffCommand *cmd,
                                LumeHandoffPipelineOp *op_out);

/* Evicts an existing tile (no-op if not present; preserves last_epoch for future normal handoffs). */
int lume_handoff_receiver_evict_tile(LumeHandoffReceiver *rx, uint32_t tile_id);

/* Binds a 0600 local AF_UNIX SOCK_STREAM socket (with same-UID peer verification). */
int lume_handoff_receiver_bind(LumeHandoffReceiver *rx, const char *socket_path);

/* Polls once for a client connection/request, replies with JSON ack. Returns 1 handled, 0 timeout, -errno. */
int lume_handoff_receiver_poll_once(LumeHandoffReceiver *rx, int timeout_ms);

void lume_handoff_receiver_close(LumeHandoffReceiver *rx);

/* Helper client for tests and AirPlay handoff integration. */
int lume_handoff_send_line(const char *socket_path,
                           const char *ndjson_line,
                           char *ack_out,
                           size_t ack_cap);

#ifdef __cplusplus
}
#endif

#endif /* LUME_STREAM_HANDOFF_H */
