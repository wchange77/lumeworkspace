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

static int test_d2_h265_loopback_pts_anchor_and_large_idr(void) {
    char sock_path[128];
    snprintf(sock_path, sizeof(sock_path), "/tmp/lume_ml_d2_%ld.sock", (long)getpid());
    (void)unlink(sock_path);

    LumeLocalMediaReceiverConfig rcfg = {0};
    rcfg.socket_path = sock_path;
    rcfg.tile_id = 4u;
    rcfg.codec = LUME_CODEC_H265;
    rcfg.ring_slots = 4u;
    rcfg.max_au_bytes = LUME_LOCAL_MEDIA_DEFAULT_MAX_AU; /* 1 MiB */

    LumeLocalMediaReceiver *rx = NULL;
    CHECK(lume_local_media_receiver_create(&rcfg, &rx) == 0);

    RxCapture cap = { .mu = PTHREAD_MUTEX_INITIALIZER };
    CHECK(lume_local_media_receiver_start_pts(rx, d2_pts_sink, &cap) == 0);

    /* Leave d2_slot_bytes == 0 to verify default aligns to >= 1 MiB (not 256 KiB). */
    LumeMlVideoConfig vcfg = {0};
    vcfg.tile_id = 4u;
    vcfg.codec = LUME_ML_CODEC_H265;
    vcfg.egress_mode = LUME_ML_VIDEO_EGRESS_D2_LOCAL_SHM;
    vcfg.d2_unix_socket_path = sock_path;
    vcfg.d2_ring_slots = 4u;

    LumeMlVideoPipeline *vp = NULL;
    CHECK(lume_ml_video_create(&vcfg, &vp) == 0);

    /* Raw VPS/SPS/PPS WITHOUT Annex-B start codes to verify auto-prefixing of 00 00 00 01! */
    static const uint8_t k_vps_raw[] = { 0x40, 0x01, 0x0C, 0x01 };
    static const uint8_t k_sps_raw[] = { 0x42, 0x01, 0x01, 0x60 };
    static const uint8_t k_pps_raw[] = { 0x44, 0x01, 0xC1, 0x72 };
    static const uint8_t k_idr[] = { 0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xAF, 0x00, 0x11, 0x22 };
    static const uint8_t k_pfr[] = { 0x00, 0x00, 0x00, 0x01, 0x02, 0x01, 0xD0, 0x33, 0x44 };

    /* Frame 1: Moonlight relative presentation_time_us = 0 anchored to monotonic receive_time_us = 5,000,000 */
    LumeMlBufferEntry e_idr = { k_idr, sizeof(k_idr), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlBufferEntry e_pps = { k_pps_raw, sizeof(k_pps_raw), LUME_ML_BUFFER_TYPE_PPS, &e_idr };
    LumeMlBufferEntry e_sps = { k_sps_raw, sizeof(k_sps_raw), LUME_ML_BUFFER_TYPE_SPS, &e_pps };
    LumeMlBufferEntry e_vps = { k_vps_raw, sizeof(k_vps_raw), LUME_ML_BUFFER_TYPE_VPS, &e_sps };

    LumeMlDecodeUnit du1 = {0};
    du1.frame_number = 1;
    du1.frame_type = LUME_ML_FRAME_TYPE_IDR;
    du1.receive_time_us = 5000000ULL;
    du1.presentation_time_us = 0ULL;
    du1.buffer_list = &e_vps;
    CHECK(lume_ml_video_submit_du(vp, &du1) == LUME_ML_DR_OK);
    CHECK(lume_ml_video_has_cached_params(vp));
    CHECK(lume_ml_video_flush(vp, 0u) == 1);
    CHECK(wait_for_count(&cap, 1u, 2000));

    static const uint8_t k_sc4[4] = { 0x00, 0x00, 0x00, 0x01 };
    pthread_mutex_lock(&cap.mu);
    CHECK(cap.last_media_pts == 5000000ULL);
    /* Each of raw VPS/SPS/PPS gained a 4-byte Annex-B start code! */
    CHECK(cap.last_len == (4u + sizeof(k_vps_raw)) + (4u + sizeof(k_sps_raw)) +
                          (4u + sizeof(k_pps_raw)) + sizeof(k_idr));
    CHECK(memcmp(cap.first_bytes, k_sc4, 4u) == 0);
    CHECK(memcmp(cap.first_bytes + 4u, k_vps_raw, sizeof(k_vps_raw)) == 0);
    pthread_mutex_unlock(&cap.mu);

    /* Frame 2: Large 300 KiB IDR (>256 KiB!) with relative presentation_time_us = 16667 -> media_pts_us = 5016667 */
    size_t big_len = 300u * 1024u;
    uint8_t *big_idr = (uint8_t *)calloc(1u, big_len);
    CHECK(big_idr != NULL);
    memcpy(big_idr, k_idr, sizeof(k_idr));
    LumeMlBufferEntry e_big = { big_idr, big_len, LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlDecodeUnit du2 = {0};
    du2.frame_number = 2;
    du2.frame_type = LUME_ML_FRAME_TYPE_IDR;
    du2.receive_time_us = 5018000ULL;
    du2.presentation_time_us = 16667ULL;
    du2.buffer_list = &e_big;
    CHECK(lume_ml_video_submit_du(vp, &du2) == LUME_ML_DR_OK);
    CHECK(lume_ml_video_flush(vp, 0u) == 1);
    free(big_idr);
    CHECK(wait_for_count(&cap, 2u, 2000));

    LumeMlVideoStats st;
    lume_ml_video_get_stats(vp, &st);
    CHECK(st.param_sets_prepended == 1u);
    CHECK(st.send_errors == 0u);

    pthread_mutex_lock(&cap.mu);
    CHECK(cap.last_media_pts == 5016667ULL);
    CHECK(cap.last_len == (4u + sizeof(k_vps_raw)) + (4u + sizeof(k_sps_raw)) +
                          (4u + sizeof(k_pps_raw)) + big_len);
    pthread_mutex_unlock(&cap.mu);

    /* Receiver requests IDR over D2 backchannel -> next P-frame triggers DR_NEED_IDR */
    lume_local_media_receiver_request_idr(rx, 4u, LUME_IDR_GAP, 1u);
    CHECK(lume_ml_video_poll_key_request(vp, 1000) == 1);

    LumeMlBufferEntry e_p = { k_pfr, sizeof(k_pfr), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlDecodeUnit du_p = {0};
    du_p.frame_number = 3;
    du_p.frame_type = LUME_ML_FRAME_TYPE_PFRAME;
    du_p.receive_time_us = 5034000ULL;
    du_p.presentation_time_us = 33334ULL;
    du_p.buffer_list = &e_p;
    CHECK(lume_ml_video_submit_du(vp, &du_p) == LUME_ML_DR_NEED_IDR);

    /* Split-start-code IDR arriving while awaiting_idr==true with frame_type==PFRAME:
     * MUST be detected BEFORE awaiting_idr gating, clear awaiting_idr, prepend cached params, and re-anchor backwards PTS! */
    static const uint8_t k_split1[] = { 0x00, 0x00 };
    static const uint8_t k_split2[] = { 0x00, 0x01, 0x26, 0x01, 0xAF, 0x99 };
    LumeMlBufferEntry e_s2 = { k_split2, sizeof(k_split2), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlBufferEntry e_s1 = { k_split1, sizeof(k_split1), LUME_ML_BUFFER_TYPE_PICDATA, &e_s2 };
    LumeMlDecodeUnit du_split_idr = {0};
    du_split_idr.frame_number = 4;
    du_split_idr.frame_type = LUME_ML_FRAME_TYPE_PFRAME;
    du_split_idr.receive_time_us = 6000000ULL;
    du_split_idr.presentation_time_us = 0ULL; /* Backwards reset -> re-anchors to 6,000,000 */
    du_split_idr.buffer_list = &e_s1;
    CHECK(lume_ml_video_submit_du(vp, &du_split_idr) == LUME_ML_DR_OK);
    CHECK(lume_ml_video_flush(vp, 0u) == 1);
    CHECK(wait_for_count(&cap, 3u, 2000));

    pthread_mutex_lock(&cap.mu);
    CHECK(cap.last_media_pts == 6000000ULL);
    pthread_mutex_unlock(&cap.mu);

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
    uint8_t last_tail_byte;
} SinkRec;

static int sink_rec_cb(void *ctx, uint64_t seq, uint64_t cap_us, uint64_t pts_us,
                       LumeMlVideoCodec codec, bool is_key, const uint8_t *au, size_t len) {
    (void)seq; (void)cap_us; (void)pts_us; (void)codec;
    SinkRec *r = (SinkRec *)ctx;
    r->delivered++;
    r->last_is_key = is_key;
    r->last_len = len;
    r->last_first_byte = (len > 0u) ? au[0] : 0u;
    r->last_tail_byte = (len > 0u) ? au[len - 1u] : 0u;
    return 0;
}

static int dispatch_to_vp(void *ctx, const LumeMlDecodeUnit *du) {
    return lume_ml_video_submit_du((LumeMlVideoPipeline *)ctx, du);
}

static int test_over_64_slices_and_limit_guard(void) {
    SinkRec rec = {0};
    LumeMlVideoConfig vcfg = {0};
    vcfg.tile_id = 16u;
    vcfg.codec = LUME_ML_CODEC_H264;
    vcfg.egress_mode = LUME_ML_VIDEO_EGRESS_SINK_ONLY;
    vcfg.sink_cb = sink_rec_cb;
    vcfg.sink_ctx = &rec;

    LumeMlVideoPipeline *vp = NULL;
    CHECK(lume_ml_video_create(&vcfg, &vp) == 0);

    /* Submit 96 slices (>64 stack threshold): ALL 96 must arrive intact without truncation! */
    enum { N_SLICES = 96 };
    static const uint8_t k_idr_hdr[6] = { 0x00, 0x00, 0x00, 0x01, 0x65, 0x88 };
    uint8_t payloads[N_SLICES][8];
    const uint8_t *ptrs[N_SLICES];
    size_t lens[N_SLICES];
    int types[N_SLICES];

    memcpy(payloads[0], k_idr_hdr, sizeof(k_idr_hdr));
    payloads[0][6] = 0x00u;
    payloads[0][7] = 0x00u;
    ptrs[0] = payloads[0];
    lens[0] = 8u;
    types[0] = LUME_ML_BUFFER_TYPE_PICDATA;

    for (size_t i = 1u; i < N_SLICES; i++) {
        memset(payloads[i], (int)(i & 0xFFu), sizeof(payloads[i]));
        ptrs[i] = payloads[i];
        lens[i] = 8u;
        types[i] = LUME_ML_BUFFER_TYPE_PICDATA;
    }

    CHECK(lume_ml_backend_dispatch_slices(1, LUME_ML_FRAME_TYPE_IDR, 2000000ULL, 2000100ULL, 0ULL,
                                          ptrs, lens, types, N_SLICES, dispatch_to_vp, vp) == LUME_ML_DR_OK);
    CHECK(lume_ml_video_flush(vp, 0u) == 1);
    CHECK(rec.delivered == 1u);
    CHECK(rec.last_is_key);
    CHECK(rec.last_len == (size_t)N_SLICES * 8u);
    CHECK(rec.last_tail_byte == (uint8_t)(N_SLICES - 1u)); /* Verifies 96th slice was NOT truncated */

    /* Exceeding LUME_ML_MAX_DECODE_UNIT_ENTRIES fails closed with DR_NEED_IDR */
    CHECK(lume_ml_backend_dispatch_slices(2, LUME_ML_FRAME_TYPE_IDR, 2016000ULL, 2016100ULL, 16667ULL,
                                          ptrs, lens, types, LUME_ML_MAX_DECODE_UNIT_ENTRIES + 1u,
                                          dispatch_to_vp, vp) == LUME_ML_DR_NEED_IDR);

    lume_ml_video_destroy(vp);
    return 0;
}

static int test_av1_and_1gop_backpressure_dr_need_idr(void) {
    SinkRec rec = {0};
    LumeMlVideoConfig vcfg = {0};
    vcfg.tile_id = 6u;
    vcfg.codec = LUME_ML_CODEC_AV1;
    vcfg.egress_mode = LUME_ML_VIDEO_EGRESS_SINK_ONLY;
    vcfg.max_gop_frames = 3u;
    vcfg.max_gop_bytes = 4096u;
    vcfg.sink_cb = sink_rec_cb;
    vcfg.sink_ctx = &rec;

    LumeMlVideoPipeline *vp = NULL;
    CHECK(lume_ml_video_create(&vcfg, &vp) == 0);

    static const uint8_t k_seq_hdr[] = { 0x0Au, 0x03u, 0x00u, 0x00u, 0x00u };
    static const uint8_t k_key_obu[] = { 0x32u, 0x04u, 0x00u, 0x11u, 0x22u, 0x33u };
    static const uint8_t k_inter_obu[] = { 0x32u, 0x04u, 0x20u, 0x44u, 0x55u, 0x66u };

    LumeMlBufferEntry e_kf = { k_key_obu, sizeof(k_key_obu), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlBufferEntry e_sh = { k_seq_hdr, sizeof(k_seq_hdr), LUME_ML_BUFFER_TYPE_PICDATA, &e_kf };
    LumeMlDecodeUnit du_kf = {0};
    du_kf.frame_number = 1;
    du_kf.frame_type = LUME_ML_FRAME_TYPE_PFRAME;
    du_kf.buffer_list = &e_sh;
    CHECK(lume_ml_video_submit_du(vp, &du_kf) == LUME_ML_DR_OK);
    CHECK(lume_ml_video_has_cached_params(vp));

    LumeMlBufferEntry e_inter = { k_inter_obu, sizeof(k_inter_obu), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlDecodeUnit du_p = {0};
    du_p.frame_number = 2;
    du_p.frame_type = LUME_ML_FRAME_TYPE_PFRAME;
    du_p.buffer_list = &e_inter;
    CHECK(lume_ml_video_submit_du(vp, &du_p) == LUME_ML_DR_OK);
    du_p.frame_number = 3;
    CHECK(lume_ml_video_submit_du(vp, &du_p) == LUME_ML_DR_OK);

    du_p.frame_number = 4;
    CHECK(lume_ml_video_submit_du(vp, &du_p) == LUME_ML_DR_NEED_IDR);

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
    if (test_d2_h265_loopback_pts_anchor_and_large_idr() != 0) return 1;
    if (test_lau1_h264_fallback_loopback() != 0) return 1;
    if (test_over_64_slices_and_limit_guard() != 0) return 1;
    if (test_av1_and_1gop_backpressure_dr_need_idr() != 0) return 1;
    printf("test_video_loopback: PASS\n");
    return 0;
}
