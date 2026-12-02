/* SPDX-License-Identifier: GPL-3.0-only */
/* LumeRtcTile: pool + decode ingress + optional AU receiver (lume_rtc_android.h). */

#define _POSIX_C_SOURCE 200809L
#include "lume_rtc_android.h"

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "lume_rtc_wire.h"

struct LumeRtcTile {
    LumeRtcTileConfig cfg; /* rx_bind_addr is not kept */
    LumeFramePool* pool;
    LumeDecodeIngress* in;
    LumeAuReceiver* rx;
    bool started;
    bool stopped;
};

static bool visibility_ok(int v) {
    return v == LUME_TILE_HIDDEN || v == LUME_TILE_PERIPHERAL || v == LUME_TILE_FOCUS;
}

/* LumeIdrRequestFn: called from ingress threads with no ingress lock held. */
static void on_idr(void* ctx, uint32_t tile, uint32_t reason, uint32_t attempt) {
    LumeRtcTile* t = ctx;
    if (t->rx != NULL) {
        lume_au_receiver_request_idr(t->rx, tile, reason, attempt);
    }
    if (t->cfg.request_idr != NULL) {
        t->cfg.request_idr(t->cfg.ctx, tile, reason, attempt);
    }
}

/* LumeAuSinkFn -> the ingress, on the receiver thread. */
static int push_to_ingress(void* ctx, uint64_t seq, uint64_t capture_ts_us, const uint8_t* au, size_t len) {
    return lume_decode_ingress_push_au(ctx, seq, capture_ts_us, au, len);
}

int lume_rtc_tile_create(const LumeRtcTileConfig* cfg, LumeRtcTile** out) {
    if (cfg == NULL || out == NULL || (cfg->codec != LUME_CODEC_H264 && cfg->codec != LUME_CODEC_H265) ||
        cfg->width == 0 || cfg->height == 0 || !visibility_ok((int)cfg->initial) ||
        (cfg->rx_transport != LUME_AU_TRANSPORT_NONE && cfg->rx_transport != LUME_AU_TRANSPORT_UDP &&
         cfg->rx_transport != LUME_AU_TRANSPORT_TCP)) {
        return -EINVAL;
    }
    *out = NULL;
    LumeRtcTile* t = calloc(1, sizeof *t);
    if (t == NULL) {
        return -ENOMEM;
    }
    t->cfg = *cfg;
    t->cfg.rx_bind_addr = NULL;
    if (lume_frame_pool_create(cfg->tile_id, LUME_FRAME_POOL_MAX_IN_FLIGHT, &t->pool) != LUME_POOL_OK) {
        free(t);
        return -ENOMEM;
    }
    if (cfg->rx_transport != LUME_AU_TRANSPORT_NONE) {
        LumeAuReceiverConfig rc;
        memset(&rc, 0, sizeof rc);
        rc.transport = cfg->rx_transport;
        rc.bind_addr = cfg->rx_bind_addr;
        rc.port = cfg->rx_port;
        rc.tile_id = cfg->tile_id;
        rc.codec = cfg->codec;
        int r = lume_au_receiver_create(&rc, &t->rx);
        if (r != 0) {
            lume_frame_pool_destroy(t->pool);
            free(t);
            return r;
        }
    }
    *out = t;
    return 0;
}

int lume_rtc_tile_start(LumeRtcTile* t) {
    if (t == NULL) {
        return -EINVAL;
    }
    if (t->started) {
        return -EALREADY;
    }
    LumeDecodeIngressConfig ic;
    memset(&ic, 0, sizeof ic);
    ic.backend = "mediacodec";
    ic.tile_id = t->cfg.tile_id;
    ic.codec = t->cfg.codec;
    ic.width = t->cfg.width;
    ic.height = t->cfg.height;
    ic.max_width = t->cfg.max_width;
    ic.max_height = t->cfg.max_height;
    ic.initial = t->cfg.initial;
    ic.request_idr = on_idr;
    ic.ctx = t;
    int rc = lume_decode_ingress_create(&ic, t->pool, &t->in);
    if (rc != 0) {
        return rc;
    }
    if (t->rx != NULL && (rc = lume_au_receiver_start(t->rx, push_to_ingress, t->in)) != 0) {
        lume_decode_ingress_destroy(t->in); /* no AU was pushed: nothing outstanding */
        t->in = NULL;
        return rc;
    }
    t->started = true;
    return 0;
}

int lume_rtc_tile_push_au(LumeRtcTile* t, uint64_t seq, uint64_t capture_ts_us, const uint8_t* au, size_t len) {
    if (t == NULL || t->in == NULL || t->stopped) {
        return -EINVAL;
    }
    if (t->rx != NULL) {
        return -EBUSY; /* the receiver thread is the tile's only pusher */
    }
    return lume_decode_ingress_push_au(t->in, seq, capture_ts_us, au, len);
}

void lume_rtc_tile_set_visibility(LumeRtcTile* t, LumeTileVisibility v) {
    if (t == NULL || !visibility_ok((int)v)) {
        return;
    }
    if (t->in != NULL) {
        lume_decode_ingress_set_visibility(t->in, v);
    } else {
        t->cfg.initial = v;
    }
}

int lume_rtc_tile_consume_latest_ahb(LumeRtcTile* t, LumeFrameDescriptor* out_desc, LumeFrameToken* out_token) {
    if (t == NULL || out_desc == NULL || out_token == NULL) {
        return -EINVAL;
    }
    LumePoolStatus s = lume_frame_pool_consume_latest(t->pool, out_desc, out_token);
    return s == LUME_POOL_OK ? 1 : s == LUME_POOL_EMPTY ? 0 : -EINVAL;
}

int lume_rtc_tile_release_frame(LumeRtcTile* t, LumeFrameToken token) {
    if (t == NULL) {
        return -EINVAL;
    }
    return lume_frame_pool_release(t->pool, token) == LUME_POOL_OK ? 0 : -EINVAL;
}

void lume_rtc_tile_get_stats(LumeRtcTile* t, LumeRtcTileStats* out) {
    if (t == NULL || out == NULL) {
        return;
    }
    memset(out, 0, sizeof *out);
    if (t->in != NULL) {
        lume_decode_ingress_get_stats(t->in, &out->ingress);
    }
    lume_frame_pool_get_stats(t->pool, &out->pool);
    if (t->rx != NULL) {
        lume_au_receiver_get_stats(t->rx, &out->rx);
        out->rx_port = lume_au_receiver_port(t->rx);
    }
    out->started = t->started;
}

void lume_rtc_tile_stop(LumeRtcTile* t) {
    if (t == NULL) {
        return;
    }
    lume_au_receiver_stop(t->rx); /* no more AUs ... */
    lume_decode_ingress_stop(t->in); /* ... and no more frames */
    t->stopped = true;
}

int lume_rtc_tile_destroy(LumeRtcTile* t) {
    if (t == NULL) {
        return 0;
    }
    lume_rtc_tile_stop(t);
    LumeFramePoolStats ps;
    lume_frame_pool_get_stats(t->pool, &ps);
    if (ps.consumed != 0) {
        return -EBUSY; /* the GPU may still read those buffers */
    }
    lume_frame_pool_destroy(t->pool); /* drops the pending frame through the ingress */
    if (t->in != NULL) {
        lume_decode_ingress_destroy(t->in); /* 0: the pool has released every frame */
    }
    lume_au_receiver_destroy(t->rx); /* after the ingress: it may request a key frame until stopped */
    free(t);
    return 0;
}
