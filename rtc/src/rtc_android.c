/* SPDX-License-Identifier: GPL-3.0-only */
/* LumeRtcTile: pool + decode ingress + optional AU receiver (lume_rtc_android.h). */

#define _POSIX_C_SOURCE 200809L
#include "lume_rtc_android.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "au_wire.h"
#include "decode_ingress_internal.h"
#include "lume_rtc_wire.h"
#include "tile_scheduler_internal.h"

struct LumeRtcTile {
    LumeRtcTileConfig cfg; /* initial doubles as current visibility on the control thread */
    LumeFramePool* pool;   /* fixed from create to destroy */
    LumeAuReceiver* rx;    /* fixed from create to destroy */
    LumeVideoTransport transport;
    LumeTileScheduler* scheduler; /* set before start */
    LumeTileFence fence;          /* dual-fence reclamation guard */
    /* Published by start only once the ingress and receiver both run
     * (release); read by the decode and stats threads (acquire). */
    _Atomic(LumeDecodeIngress*) in;
    atomic_bool started;
    atomic_bool stopped; /* set before anything is stopped; start is refused after it */
};

static bool visibility_ok(int v) {
    return v == LUME_TILE_HIDDEN || v == LUME_TILE_PERIPHERAL || v == LUME_TILE_FOCUS;
}

/* LumeIdrRequestFn: called from ingress threads with no ingress lock held. */
static void on_idr(void* ctx, uint32_t tile, uint32_t reason, uint32_t attempt) {
    LumeRtcTile* t = ctx;
    if (!atomic_load(&t->stopped)) {
        if (t->transport.request_idr != NULL) {
            t->transport.request_idr(t->transport.ctx, tile, reason, attempt);
        }
        if (t->cfg.request_idr != NULL) {
            t->cfg.request_idr(t->cfg.ctx, tile, reason, attempt);
        }
    }
    if (t->scheduler != NULL) {
        lume_tile_scheduler_finish_idr(t->scheduler);
    }
}

/* Transport adapters use these sinks (start_pts preserves decoupled media_pts_us). */
static int push_to_ingress(void* ctx, uint64_t seq, uint64_t capture_ts_us, const uint8_t* au, size_t len) {
    return lume_decode_ingress_push_au(ctx, seq, capture_ts_us, au, len);
}

static int push_to_ingress_pts(void* ctx, uint64_t seq, uint64_t capture_ts_us, uint64_t media_pts_us,
                               const uint8_t* au, size_t len) {
    return lume_decode_ingress_push_au_pts(ctx, seq, capture_ts_us, media_pts_us, au, len);
}

static int rx_start(void* ctx, LumeVideoAuSinkFn sink, void* sink_ctx) {
    return lume_au_receiver_start(ctx, sink, sink_ctx);
}

static void rx_stop(void* ctx) {
    lume_au_receiver_stop(ctx);
}

static int on_rx_codec(void* ctx, uint32_t codec) {
    return lume_decode_ingress_set_codec(ctx, codec);
}

static int create_tile(const LumeRtcTileConfig* cfg, const LumeVideoTransport* transport, LumeRtcTile** out) {
    bool auto_codec = cfg != NULL && cfg->codec == LUME_CODEC_ANY && transport == NULL &&
                      cfg->rx_transport != LUME_AU_TRANSPORT_NONE;
    if (cfg == NULL || out == NULL ||
        (cfg->codec != LUME_CODEC_H264 && cfg->codec != LUME_CODEC_H265 && !auto_codec) ||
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
    lume_tile_fence_init(&t->fence, cfg->tile_id, cfg->fence_release_cb, cfg->fence_release_ctx);
    atomic_init(&t->in, NULL);
    atomic_init(&t->started, false);
    atomic_init(&t->stopped, false);
    if (lume_frame_pool_create(cfg->tile_id, LUME_FRAME_POOL_MAX_IN_FLIGHT, &t->pool) != LUME_POOL_OK) {
        free(t);
        return -ENOMEM;
    }
    if (transport != NULL) {
        t->transport = *transport;
    } else if (cfg->rx_transport != LUME_AU_TRANSPORT_NONE) {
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
        t->transport = (LumeVideoTransport){
            .ctx = t->rx, .start = rx_start, .set_visibility = lume_au_receiver_set_visibility,
            .request_idr = lume_au_receiver_request_idr, .stop = rx_stop,
        };
    }
    *out = t;
    return 0;
}

int lume_rtc_tile_create(const LumeRtcTileConfig* cfg, LumeRtcTile** out) {
    return create_tile(cfg, NULL, out);
}

int lume_rtc_tile_create_with_transport(const LumeRtcTileConfig* cfg, const LumeVideoTransport* transport,
                                         LumeRtcTile** out) {
    if (cfg == NULL || cfg->rx_transport != LUME_AU_TRANSPORT_NONE || transport == NULL ||
        (transport->start == NULL && transport->start_pts == NULL) || transport->set_visibility == NULL ||
        transport->request_idr == NULL || transport->stop == NULL) {
        return -EINVAL;
    }
    return create_tile(cfg, transport, out);
}

int lume_tile_scheduler_attach(LumeTileScheduler* s, LumeRtcTile* t) {
    if (s == NULL || t == NULL || atomic_load(&t->started) || atomic_load(&t->stopped)) {
        return -EINVAL;
    }
    if (t->scheduler != NULL) {
        return -EALREADY;
    }
    if (!lume_tile_scheduler_dims_allowed(s, t->cfg.width, t->cfg.height)) {
        return -ERANGE;
    }
    if (t->cfg.max_width != 0u || t->cfg.max_height != 0u) {
        uint32_t eff_w = t->cfg.max_width != 0u ? t->cfg.max_width : t->cfg.width;
        uint32_t eff_h = t->cfg.max_height != 0u ? t->cfg.max_height : t->cfg.height;
        if (!lume_tile_scheduler_dims_allowed(s, eff_w, eff_h)) {
            return -ERANGE;
        }
    }
    int rc = lume_tile_scheduler_admit(s, t, t->cfg.tile_id, t->cfg.width, t->cfg.height, t->cfg.initial);
    if (rc == 0) {
        t->scheduler = s;
    }
    return rc;
}

int lume_rtc_tile_start(LumeRtcTile* t) {
    if (t == NULL || atomic_load(&t->stopped)) {
        return -EINVAL;
    }
    if (atomic_load(&t->started)) {
        return -EALREADY;
    }
    LumeDecodeIngressConfig ic;
    memset(&ic, 0, sizeof ic);
    ic.backend = t->cfg.backend != NULL ? t->cfg.backend : "mediacodec";
    ic.tile_id = t->cfg.tile_id;
    ic.codec = t->cfg.codec;
    ic.width = t->cfg.width;
    ic.height = t->cfg.height;
    ic.max_width = t->cfg.max_width;
    ic.max_height = t->cfg.max_height;
    ic.initial = t->cfg.initial;
    ic.request_idr = on_idr;
    ic.ctx = t;
    ic.enable_gop_shadow = t->cfg.enable_gop_shadow;
    ic.gop_shadow_max_bytes = t->cfg.gop_shadow_max_bytes;
    LumeDecodeIngress* in = NULL; /* not visible to other threads until both parts run */
    if (t->transport.set_visibility != NULL) {
        t->transport.set_visibility(t->transport.ctx, t->cfg.initial);
    }
    int rc = lume_decode_ingress_create_paced(&ic, t->pool,
        t->scheduler != NULL ? lume_tile_scheduler_reserve_idr : NULL, t->scheduler, &in);
    if (rc != 0) {
        if (t->transport.set_visibility != NULL) {
            t->transport.set_visibility(t->transport.ctx, LUME_TILE_HIDDEN);
        }
        return rc;
    }
    if (t->scheduler != NULL) {
        lume_decode_ingress_set_budget_filter(in, lume_tile_scheduler_budget_cb, t->scheduler);
    }
    if (t->rx != NULL && t->cfg.codec == LUME_CODEC_ANY) {
        lume_au_receiver_set_codec_cb(t->rx, on_rx_codec, in);
    }
    int start_rc = 0;
    if (t->transport.start_pts != NULL) {
        start_rc = t->transport.start_pts(t->transport.ctx, push_to_ingress_pts, in);
    } else if (t->transport.start != NULL) {
        start_rc = t->transport.start(t->transport.ctx, push_to_ingress, in);
    }
    if (start_rc != 0) {
        rc = start_rc;
        t->transport.set_visibility(t->transport.ctx, LUME_TILE_HIDDEN);
        t->transport.stop(t->transport.ctx);
        if (t->rx != NULL) {
            lume_au_receiver_set_codec_cb(t->rx, NULL, NULL);
        }
        lume_decode_ingress_stop(in);
        lume_frame_pool_drain(t->pool, NULL);
        lume_frame_pool_resume(t->pool);
        lume_decode_ingress_destroy(in);
        return rc;
    }
    atomic_store_explicit(&t->in, in, memory_order_release);
    atomic_store(&t->started, true);
    return 0;
}

int lume_rtc_tile_push_au_pts(LumeRtcTile* t, uint64_t seq, uint64_t capture_ts_us, uint64_t media_pts_us,
                              const uint8_t* au, size_t len) {
    if (t == NULL) {
        return -EINVAL;
    }
    LumeDecodeIngress* in = atomic_load_explicit(&t->in, memory_order_acquire);
    if (in == NULL || atomic_load(&t->stopped)) {
        return -EINVAL;
    }
    if (t->transport.start != NULL || t->transport.start_pts != NULL) {
        return -EBUSY; /* the transport is the tile's only AU source */
    }
    return lume_decode_ingress_push_au_pts(in, seq, capture_ts_us, media_pts_us, au, len);
}

int lume_rtc_tile_push_au(LumeRtcTile* t, uint64_t seq, uint64_t capture_ts_us, const uint8_t* au, size_t len) {
    return lume_rtc_tile_push_au_pts(t, seq, capture_ts_us, capture_ts_us, au, len);
}

static int set_visibility(LumeRtcTile* t, LumeTileVisibility v) {
    if (t == NULL || !visibility_ok((int)v) || atomic_load(&t->stopped)) {
        return -EINVAL;
    }
    if (t->scheduler != NULL) {
        int rc = lume_tile_scheduler_admit(t->scheduler, t, t->cfg.tile_id, t->cfg.width, t->cfg.height, v);
        if (rc != 0) {
            return rc;
        }
    }
    LumeDecodeIngress* in = atomic_load_explicit(&t->in, memory_order_acquire);
    if (in != NULL) {
        if (t->transport.set_visibility != NULL) {
            t->transport.set_visibility(t->transport.ctx, v);
        }
        int rc = lume_decode_ingress_change_visibility(in, v);
        if (rc != 0) {
            if (t->transport.set_visibility != NULL) {
                t->transport.set_visibility(t->transport.ctx, t->cfg.initial);
            }
            if (t->scheduler != NULL) {
                (void)lume_tile_scheduler_admit(t->scheduler, t, t->cfg.tile_id, t->cfg.width, t->cfg.height,
                                                t->cfg.initial);
            }
            return rc;
        }
    }
    t->cfg.initial = v;
    return 0;
}

void lume_rtc_tile_set_visibility(LumeRtcTile* t, LumeTileVisibility v) {
    (void)set_visibility(t, v);
}

int lume_tile_scheduler_set_visibility(LumeTileScheduler* s, LumeRtcTile* t, LumeTileVisibility v) {
    return s == NULL || t == NULL || t->scheduler != s ? -EINVAL : set_visibility(t, v);
}

int lume_rtc_tile_consume_latest_ahb(LumeRtcTile* t, LumeFrameDescriptor* out_desc, LumeFrameToken* out_token) {
    if (t == NULL || out_desc == NULL || out_token == NULL) {
        return -EINVAL;
    }
    if (!atomic_load(&t->started)) {
        return 0;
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
    LumeDecodeIngress* in = atomic_load_explicit(&t->in, memory_order_acquire);
    if (in != NULL) {
        lume_decode_ingress_get_stats(in, &out->ingress);
    }
    lume_frame_pool_get_stats(t->pool, &out->pool);
    if (t->rx != NULL) {
        lume_au_receiver_get_stats(t->rx, &out->rx);
        out->rx_port = lume_au_receiver_port(t->rx);
    }
    out->started = atomic_load(&t->started);
}

void lume_rtc_tile_get_pacing_stats(LumeRtcTile* t, LumeAuPacingStats* out) {
    if (t != NULL && out != NULL) {
        *out = (LumeAuPacingStats){0};
        lume_au_receiver_get_pacing_stats(t->rx, out);
    }
}

void lume_rtc_tile_stop(LumeRtcTile* t) {
    if (t == NULL || atomic_exchange(&t->stopped, true)) {
        return;
    }
    LumeDecodeIngress* in = atomic_load_explicit(&t->in, memory_order_acquire);
    lume_decode_ingress_request_stop(in);
    if (t->transport.stop != NULL && atomic_load(&t->started)) {
        t->transport.stop(t->transport.ctx);
    }
    lume_decode_ingress_stop(in);
    if (t->scheduler != NULL) {
        (void)lume_tile_scheduler_admit(t->scheduler, t, t->cfg.tile_id, t->cfg.width, t->cfg.height,
                                        LUME_TILE_HIDDEN);
    }
}

void lume_rtc_tile_mark_bus_evicted(LumeRtcTile* t) {
    if (t == NULL) {
        return;
    }
    (void)lume_tile_fence_mark_bus_evicted(&t->fence);
}

uint32_t lume_rtc_tile_fence_state(const LumeRtcTile* t) {
    if (t == NULL) {
        return 0u;
    }
    return lume_tile_fence_mask(&t->fence);
}

int lume_rtc_tile_destroy_fenced(LumeRtcTile* t) {
    if (t == NULL) {
        return 0;
    }
    if (lume_tile_fence_is_destroyed(&t->fence)) {
        return -EALREADY;
    }
    lume_rtc_tile_stop(t);
    /* Retire the pending frame (through the ingress, which is still alive). */
    uint32_t consumed = 0;
    lume_frame_pool_drain(t->pool, &consumed);
    if (consumed != 0) {
        return -EBUSY; /* the GPU may still read those buffers */
    }
    /* The pool counts a frame as released before its release_cb has run, so
     * a renderer release may still be inside the backend: check ingress too. */
    LumeDecodeIngress* in = atomic_load_explicit(&t->in, memory_order_acquire);
    if (in != NULL) {
        LumeDecodeIngressStats ist;
        lume_decode_ingress_get_stats(in, &ist);
        if (ist.outstanding != 0) {
            return -EBUSY;
        }
    }
    (void)lume_tile_fence_mark_render_released(&t->fence);
    int frc = lume_tile_fence_claim_destroy(&t->fence);
    if (frc != 0) {
        return frc; /* -EBUSY until BUS_EVICTED is set, or -EALREADY if race lost */
    }
    if (in != NULL) {
        int rc = lume_decode_ingress_destroy(in);
        if (rc != 0) {
            lume_tile_fence_abort_destroy(&t->fence);
            return rc;
        }
        atomic_store_explicit(&t->in, NULL, memory_order_release);
    }
    lume_frame_pool_destroy(t->pool); /* empty: nothing calls back into the ingress */
    lume_au_receiver_destroy(t->rx);  /* after the ingress: it may request a key frame until destroyed */
    lume_tile_scheduler_detach(t->scheduler, t);
    LumeTileFence done_fence = t->fence;
    free(t);
    lume_tile_fence_finish_destroy(&done_fence);
    return 0;
}

int lume_rtc_tile_destroy(LumeRtcTile* t) {
    if (t == NULL) {
        return 0;
    }
    if (!t->cfg.require_bus_evict_fence) {
        lume_rtc_tile_mark_bus_evicted(t);
    }
    return lume_rtc_tile_destroy_fenced(t);
}
