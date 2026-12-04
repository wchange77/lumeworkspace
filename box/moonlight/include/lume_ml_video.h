/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_VIDEO_H
#define LUME_ML_VIDEO_H

#include "lume_ml_backend.h"
#include "lume_local_media_transport.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_ML_VIDEO_DEFAULT_GOP_FRAMES 16u
#define LUME_ML_VIDEO_MAX_GOP_FRAMES 64u
#define LUME_ML_VIDEO_DEFAULT_GOP_BYTES (2u * 1024u * 1024u)
#define LUME_ML_VIDEO_MAX_AU_BYTES LUME_LOCAL_MEDIA_LIMIT_MAX_AU
#define LUME_ML_VIDEO_PARAM_MAX_BYTES 4096u

typedef enum LumeMlVideoEgressMode {
    LUME_ML_VIDEO_EGRESS_SINK_ONLY = 0,
    LUME_ML_VIDEO_EGRESS_D2_LOCAL_SHM = 1, /* Default production: SOCK_SEQPACKET + memfd */
    LUME_ML_VIDEO_EGRESS_LAU1_TCP = 2      /* Fallback: LAU1 TCP */
} LumeMlVideoEgressMode;

typedef int (*LumeMlVideoAuSinkFn)(void *ctx,
                                   uint64_t seq,
                                   uint64_t capture_ts_us,
                                   uint64_t media_pts_us,
                                   LumeMlVideoCodec codec,
                                   bool is_key,
                                   const uint8_t *au,
                                   size_t au_len);

typedef struct LumeMlVideoConfig {
    uint32_t tile_id;
    uint32_t stream_id;
    LumeMlVideoCodec codec;
    LumeMlVideoEgressMode egress_mode;
    const char *d2_unix_socket_path; /* For D2_LOCAL_SHM */
    uint32_t d2_ring_slots;          /* 0 = default */
    uint32_t d2_slot_bytes;          /* 0 = default */
    const char *lau1_host;           /* For LAU1_TCP (default 127.0.0.1) */
    uint16_t lau1_port;              /* For LAU1_TCP */
    uint32_t max_gop_frames;         /* 0 = default (16) */
    size_t max_gop_bytes;            /* 0 = default (2 MiB) */
    LumeMlVideoAuSinkFn sink_cb;     /* Optional direct sink (also used for AV1 & tests) */
    void *sink_ctx;
} LumeMlVideoConfig;

typedef struct LumeMlVideoStats {
    uint64_t decode_units_in;
    uint64_t aus_queued;
    uint64_t aus_flushed;
    uint64_t keyframes_in;
    uint64_t dropped_non_key_backpressure;
    uint64_t dropped_gop_evictions;
    uint64_t idr_requests_out;
    uint64_t idr_requests_from_peer;
    uint64_t param_sets_cached;
    uint64_t param_sets_prepended;
    uint64_t send_errors;
    uint32_t queued_frames;
    size_t queued_bytes;
    bool awaiting_idr;
} LumeMlVideoStats;

typedef struct LumeMlVideoPipeline LumeMlVideoPipeline;

int lume_ml_video_create(const LumeMlVideoConfig *cfg, LumeMlVideoPipeline **out);
void lume_ml_video_destroy(LumeMlVideoPipeline *vp);

/* Submit a Moonlight decode unit into the parameter-set cache & bounded 1-GOP queue.
 * Returns LUME_ML_DR_OK (0) on success, or LUME_ML_DR_NEED_IDR (-1) on backpressure
 * overflow, peer KEY_REQUEST, or awaiting-IDR gating. */
int lume_ml_video_submit_du(LumeMlVideoPipeline *vp, const LumeMlDecodeUnit *du);

/* Flush queued AUs to the configured egress (D2 SOCK_SEQPACKET+memfd, LAU1 TCP, or sink).
 * max_frames == 0 flushes all currently queued frames. Returns number of frames flushed or -errno. */
int lume_ml_video_flush(LumeMlVideoPipeline *vp, uint32_t max_frames);

/* Poll the egress backchannel (D2 or LAU1) for receiver IDR requests.
 * Returns 1 if an IDR request arrived (marks awaiting_idr & triggers DR_NEED_IDR), 0 if none, -errno on error. */
int lume_ml_video_poll_key_request(LumeMlVideoPipeline *vp, int timeout_ms);

/* Inspect cached parameter sets (H.264 SPS/PPS, H.265 VPS/SPS/PPS, AV1 Sequence Header). */
bool lume_ml_video_has_cached_params(const LumeMlVideoPipeline *vp);
void lume_ml_video_get_stats(const LumeMlVideoPipeline *vp, LumeMlVideoStats *out);

#ifdef __cplusplus
}
#endif

#endif /* LUME_ML_VIDEO_H */
