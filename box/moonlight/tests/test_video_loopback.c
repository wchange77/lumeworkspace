/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_au_receiver.h"
#include "lume_local_media_transport.h"
#include "lume_ml_video.h"
#include "lume_rtc_wire.h"
#include "ml_internal.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

typedef struct {
    pthread_mutex_t mu;
    uint32_t count;
    uint64_t last_seq;
    uint64_t last_media_pts;
    size_t last_len;
    uint8_t first_bytes[64];
} RxCapture;

static int d2_pts_sink(void *ctx, uint64_t seq, uint64_t capture_ts_us,
                       uint64_t media_pts_us, const uint8_t *au, size_t len) {
    (void)capture_ts_us;
    RxCapture *c = (RxCapture *)ctx;
    pthread_mutex_lock(&c->mu);
    c->count++;
    c->last_seq = seq;
    c->last_media_pts = media_pts_us;
    c->last_len = len;
    size_t cp = len < sizeof(c->first_bytes) ? len : sizeof(c->first_bytes);
    memcpy(c->first_bytes, au, cp);
    pthread_mutex_unlock(&c->mu);
    return 0;
}

static int lau1_sink(void *ctx, uint64_t seq, uint64_t capture_ts_us, const uint8_t *au, size_t len) {
    return d2_pts_sink(ctx, seq, capture_ts_us, 0u, au, len);
}

static bool wait_for_count(RxCapture *c, uint32_t target, int timeout_ms) {
    uint64_t deadline = lume_ml_mono_ms() + (uint64_t)timeout_ms;
    while (lume_ml_mono_ms() < deadline) {
        pthread_mutex_lock(&c->mu);
        uint32_t cur = c->count;
        pthread_mutex_unlock(&c->mu);
        if (cur >= target) return true;
        struct timespec ts = { 0, 2000000L };
        nanosleep(&ts, NULL);
    }
    return false;
}

static int test_d2_h265_loopback_and_key_request(void) {
    char sock_path[128];
    snprintf(sock_path, sizeof(sock_path), "/tmp/lume_ml_d2_%ld.sock", (long)getpid());
    (void)unlink(sock_path);

    LumeLocalMediaReceiverConfig rcfg = {0};
    rcfg.socket_path = sock_path;
    rcfg.tile_id = 4u;
    rcfg.codec = LUME_CODEC_H265;
    rcfg.ring_slots = 4u;
    rcfg.max_au_bytes = 64u * 1024u;

    LumeLocalMediaReceiver *rx = NULL;
    CHECK(lume_local_media_receiver_create(&rcfg, &rx) == 0);

    RxCapture cap = { .mu = PTHREAD_MUTEX_INITIALIZER };
    CHECK(lume_local_media_receiver_start_pts(rx, d2_pts_sink, &cap) == 0);

    LumeMlVideoConfig vcfg = {0};
    vcfg.tile_id = 4u;
    vcfg.codec = LUME_ML_CODEC_H265;
    vcfg.egress_mode = LUME_ML_VIDEO_EGRESS_D2_LOCAL_SHM;
    vcfg.d2_unix_socket_path = sock_path;
    vcfg.d2_ring_slots = 4u;
    vcfg.d2_slot_bytes = 64u * 1024u;

    LumeMlVideoPipeline *vp = NULL;
    CHECK(lume_ml_video_create(&vcfg, &vp) == 0);

    /* H.265 VPS (32), SPS (33), PPS (34), IDR (19) */
    static const uint8_t k_vps[] = { 0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0C, 0x01 };
    static const uint8_t k_sps[] = { 0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x60 };
    static const uint8_t k_pps[] = { 0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xC1, 0x72 };
    static const uint8_t k_idr[] = { 0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xAF, 0x00, 0x11, 0x22 };
    static const uint8_t k_pfr[] = { 0x00, 0x00, 0x00, 0x01, 0x02, 0x01, 0xD0, 0x33, 0x44 };

    /* Submit initial IDR with VPS+SPS+PPS separate buffers -> caches param sets */
    LumeMlBufferEntry e_idr = { k_idr, sizeof(k_idr), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlBufferEntry e_pps = { k_pps, sizeof(k_pps), LUME_ML_BUFFER_TYPE_PPS, &e_idr };
    LumeMlBufferEntry e_sps = { k_sps, sizeof(k_sps), LUME_ML_BUFFER_TYPE_SPS, &e_pps };
    LumeMlBufferEntry e_vps = { k_vps, sizeof(k_vps), LUME_ML_BUFFER_TYPE_VPS, &e_sps };

    LumeMlDecodeUnit du1 = {0};
    du1.frame_number = 1;
    du1.frame_type = LUME_ML_FRAME_TYPE_IDR;
    du1.receive_time_us = 1000000ULL;
    du1.presentation_time_us = 1000500ULL;
    du1.buffer_list = &e_vps;
    CHECK(lume_ml_video_submit_du(vp, &du1) == LUME_ML_DR_OK);
    CHECK(lume_ml_video_has_cached_params(vp));
    CHECK(lume_ml_video_flush(vp, 0u) == 1);
    CHECK(wait_for_count(&cap, 1u, 2000));

    pthread_mutex_lock(&cap.mu);
    CHECK(cap.last_media_pts == 1000500ULL);
    CHECK(cap.last_len == sizeof(k_vps) + sizeof(k_sps) + sizeof(k_pps) + sizeof(k_idr));
    pthread_mutex_unlock(&cap.mu);

    /* Second IDR WITHOUT VPS/SPS/PPS in bufferList -> pipeline must auto-prepend cached VPS+SPS+PPS */
    LumeMlBufferEntry e_idr_only = { k_idr, sizeof(k_idr), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlDecodeUnit du2 = {0};
    du2.frame_number = 2;
    du2.frame_type = LUME_ML_FRAME_TYPE_IDR;
    du2.receive_time_us = 1016667ULL;
    du2.presentation_time_us = 1017000ULL;
    du2.buffer_list = &e_idr_only;
    CHECK(lume_ml_video_submit_du(vp, &du2) == LUME_ML_DR_OK);
    CHECK(lume_ml_video_flush(vp, 0u) == 1);
    CHECK(wait_for_count(&cap, 2u, 2000));

    LumeMlVideoStats st;
    lume_ml_video_get_stats(vp, &st);
    CHECK(st.param_sets_prepended == 1u);

    pthread_mutex_lock(&cap.mu);
    CHECK(cap.last_len == sizeof(k_vps) + sizeof(k_sps) + sizeof(k_pps) + sizeof(k_idr));
    CHECK(memcmp(cap.first_bytes, k_vps, sizeof(k_vps)) == 0);
    pthread_mutex_unlock(&cap.mu);

    /* Receiver requests IDR over D2 backchannel -> next P-frame must trigger DR_NEED_IDR */
    lume_local_media_receiver_request_idr(rx, 4u, LUME_IDR_GAP, 1u);
    CHECK(lume_ml_video_poll_key_request(vp, 1000) == 1);

    LumeMlBufferEntry e_p = { k_pfr, sizeof(k_pfr), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlDecodeUnit du_p = {0};
    du_p.frame_number = 3;
    du_p.frame_type = LUME_ML_FRAME_TYPE_PFRAME;
    du_p.buffer_list = &e_p;
    CHECK(lume_ml_video_submit_du(vp, &du_p) == LUME_ML_DR_NEED_IDR);

    lume_ml_video_destroy(vp);
    lume_local_media_receiver_stop(rx);
    lume_local_media_receiver_destroy(rx);
    (void)unlink(sock_path);
    return 0;
}

static int test_lau1_h264_fallback_loopback(void) {
    LumeAuReceiverConfig rcfg = {0};
    rcfg.transport = LUME_AU_TRANSPORT_TCP;
    rcfg.bind_addr = "127.0.0.1";
    rcfg.port = 0u;
    rcfg.tile_id = 5u;
    rcfg.codec = LUME_CODEC_H264;

    LumeAuReceiver *rx = NULL;
    CHECK(lume_au_receiver_create(&rcfg, &rx) == 0);
    uint16_t port = lume_au_receiver_port(rx);
    CHECK(port != 0u);

    RxCapture cap = { .mu = PTHREAD_MUTEX_INITIALIZER };
    CHECK(lume_au_receiver_start(rx, lau1_sink, &cap) == 0);

    LumeMlVideoConfig vcfg = {0};
    vcfg.tile_id = 5u;
    vcfg.stream_id = 9u;
    vcfg.codec = LUME_ML_CODEC_H264;
    vcfg.egress_mode = LUME_ML_VIDEO_EGRESS_LAU1_TCP;
    vcfg.lau1_host = "127.0.0.1";
    vcfg.lau1_port = port;

    LumeMlVideoPipeline *vp = NULL;
    CHECK(lume_ml_video_create(&vcfg, &vp) == 0);

    /* H.264 SPS (7), PPS (8), IDR (5), non-IDR P (1) */
    static const uint8_t k_sps[] = { 0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1F };
    static const uint8_t k_pps[] = { 0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x3C, 0x80 };
    static const uint8_t k_idr[] = { 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21 };
    static const uint8_t k_p[]   = { 0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x22, 0x11 };

    LumeMlBufferEntry e_idr = { k_idr, sizeof(k_idr), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlBufferEntry e_pps = { k_pps, sizeof(k_pps), LUME_ML_BUFFER_TYPE_PPS, &e_idr };
    LumeMlBufferEntry e_sps = { k_sps, sizeof(k_sps), LUME_ML_BUFFER_TYPE_SPS, &e_pps };

    LumeMlDecodeUnit du1 = {0};
    du1.frame_number = 1;
    du1.frame_type = LUME_ML_FRAME_TYPE_IDR;
    du1.buffer_list = &e_sps;
    CHECK(lume_ml_video_submit_du(vp, &du1) == LUME_ML_DR_OK);

    LumeMlBufferEntry e_p = { k_p, sizeof(k_p), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlDecodeUnit du2 = {0};
    du2.frame_number = 2;
    du2.frame_type = LUME_ML_FRAME_TYPE_PFRAME;
    du2.buffer_list = &e_p;
    CHECK(lume_ml_video_submit_du(vp, &du2) == LUME_ML_DR_OK);

    CHECK(lume_ml_video_flush(vp, 0u) == 2);
    CHECK(wait_for_count(&cap, 2u, 2000));

    /* LAU1 backchannel KEY_REQUEST -> DR_NEED_IDR */
    lume_au_receiver_request_idr(rx, 5u, LUME_IDR_DECODE_ERROR, 1u);
    CHECK(lume_ml_video_poll_key_request(vp, 1000) == 1);
    CHECK(lume_ml_video_submit_du(vp, &du2) == LUME_ML_DR_NEED_IDR);

    lume_ml_video_destroy(vp);
    lume_au_receiver_stop(rx);
    lume_au_receiver_destroy(rx);
    return 0;
}

typedef struct {
    uint32_t delivered;
    bool last_is_key;
    size_t last_len;
    uint8_t last_first_byte;
} Av1SinkRec;

static int av1_sink_cb(void *ctx, uint64_t seq, uint64_t cap_us, uint64_t pts_us,
                       LumeMlVideoCodec codec, bool is_key, const uint8_t *au, size_t len) {
    (void)seq; (void)cap_us; (void)pts_us;
    if (codec != LUME_ML_CODEC_AV1) return -EINVAL;
    Av1SinkRec *r = (Av1SinkRec *)ctx;
    r->delivered++;
    r->last_is_key = is_key;
    r->last_len = len;
    r->last_first_byte = (len > 0u) ? au[0] : 0u;
    return 0;
}

static int test_av1_and_1gop_backpressure_dr_need_idr(void) {
    Av1SinkRec rec = {0};
    LumeMlVideoConfig vcfg = {0};
    vcfg.tile_id = 6u;
    vcfg.codec = LUME_ML_CODEC_AV1;
    vcfg.egress_mode = LUME_ML_VIDEO_EGRESS_SINK_ONLY;
    vcfg.max_gop_frames = 3u;
    vcfg.max_gop_bytes = 4096u;
    vcfg.sink_cb = av1_sink_cb;
    vcfg.sink_ctx = &rec;

    LumeMlVideoPipeline *vp = NULL;
    CHECK(lume_ml_video_create(&vcfg, &vp) == 0);

    /* AV1 OBU_SEQUENCE_HEADER (type=1 -> hdr=(1<<3)|0x02 = 0x0A, size=3, payload) */
    static const uint8_t k_seq_hdr[] = { 0x0Au, 0x03u, 0x00u, 0x00u, 0x00u };
    /* AV1 OBU_FRAME KEY_FRAME (type=6 -> hdr=(6<<3)|0x02 = 0x32, size=4, first byte 0x00 => show_existing=0, frame_type=0) */
    static const uint8_t k_key_obu[] = { 0x32u, 0x04u, 0x00u, 0x11u, 0x22u, 0x33u };
    /* AV1 OBU_FRAME INTER_FRAME (first byte 0x20 => show_existing=0, frame_type=1) */
    static const uint8_t k_inter_obu[] = { 0x32u, 0x04u, 0x20u, 0x44u, 0x55u, 0x66u };

    LumeMlBufferEntry e_kf = { k_key_obu, sizeof(k_key_obu), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlBufferEntry e_sh = { k_seq_hdr, sizeof(k_seq_hdr), LUME_ML_BUFFER_TYPE_PICDATA, &e_kf };
    LumeMlDecodeUnit du_kf = {0};
    du_kf.frame_number = 1;
    du_kf.frame_type = LUME_ML_FRAME_TYPE_PFRAME; /* Detected via AV1 OBU header even if flag wasn't set */
    du_kf.buffer_list = &e_sh;
    CHECK(lume_ml_video_submit_du(vp, &du_kf) == LUME_ML_DR_OK);
    CHECK(lume_ml_video_has_cached_params(vp));

    /* Fill remaining 2 slots of 3-frame bounded GOP queue without flushing */
    LumeMlBufferEntry e_inter = { k_inter_obu, sizeof(k_inter_obu), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlDecodeUnit du_p = {0};
    du_p.frame_number = 2;
    du_p.frame_type = LUME_ML_FRAME_TYPE_PFRAME;
    du_p.buffer_list = &e_inter;
    CHECK(lume_ml_video_submit_du(vp, &du_p) == LUME_ML_DR_OK);
    du_p.frame_number = 3;
    CHECK(lume_ml_video_submit_du(vp, &du_p) == LUME_ML_DR_OK);

    /* 4th non-keyframe overflows bounded 1-GOP queue -> drops & returns DR_NEED_IDR! */
    du_p.frame_number = 4;
    CHECK(lume_ml_video_submit_du(vp, &du_p) == LUME_ML_DR_NEED_IDR);

    /* Fresh AV1 keyframe WITHOUT sequence header evicts stale GOP, prepends cached SeqHdr, and recovers! */
    LumeMlDecodeUnit du_kf2 = {0};
    du_kf2.frame_number = 5;
    du_kf2.frame_type = LUME_ML_FRAME_TYPE_IDR;
    du_kf2.buffer_list = &e_kf;
    CHECK(lume_ml_video_submit_du(vp, &du_kf2) == LUME_ML_DR_OK);

    LumeMlVideoStats st;
    lume_ml_video_get_stats(vp, &st);
    CHECK(st.dropped_non_key_backpressure == 1u);
    CHECK(st.dropped_gop_evictions == 3u);
    CHECK(st.param_sets_prepended == 1u);
    CHECK(st.queued_frames == 1u);

    CHECK(lume_ml_video_flush(vp, 0u) == 1);
    CHECK(rec.delivered == 1u);
    CHECK(rec.last_is_key);
    CHECK(rec.last_len == sizeof(k_seq_hdr) + sizeof(k_key_obu));
    CHECK(rec.last_first_byte == 0x0Au);

    lume_ml_video_destroy(vp);
    return 0;
}

int main(void) {
    if (test_d2_h265_loopback_and_key_request() != 0) return 1;
    if (test_lau1_h264_fallback_loopback() != 0) return 1;
    if (test_av1_and_1gop_backpressure_dr_need_idr() != 0) return 1;
    printf("test_video_loopback: PASS\n");
    return 0;
}
