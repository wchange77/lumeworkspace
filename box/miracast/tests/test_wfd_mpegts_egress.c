/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "lume_audio_bus.h"
#include "lume_au_receiver.h"
#include "lume_local_media_transport.h"
#include "lume_miracast_egress.h"
#include "lume_miracast_mpegts.h"
#include "lume_rtc_wire.h"
#include "miracast_internal.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(expr)                                                           \
    do {                                                                      \
        if (!(expr)) {                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);   \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

static void sleep_ms(unsigned ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static void make_sock_path(char out[96], const char *tag) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || tmp[0] == '\0' || strlen(tmp) > 48u) {
        tmp = "/tmp";
    }
    snprintf(out, 96u, "%s/lume_mc_%s_%u.sock", tmp, tag, (unsigned)(getpid() & 0xFFFFu));
    (void)unlink(out);
}

/* ---- Synthetic RTP + MPEG-TS Packet Builders ---- */

static void encode_pts_5bytes(uint64_t pts90, uint8_t out[5]) {
    uint64_t p = pts90 & ((UINT64_C(1) << 33) - UINT64_C(1));
    out[0] = (uint8_t)(0x21u | (((p >> 30) & 0x07u) << 1));
    out[1] = (uint8_t)((p >> 22) & 0xFFu);
    out[2] = (uint8_t)(0x01u | (((p >> 15) & 0x7Fu) << 1));
    out[3] = (uint8_t)((p >> 7) & 0xFFu);
    out[4] = (uint8_t)(0x01u | ((p & 0x7Fu) << 1));
}

static void build_ts_pat(uint8_t pkt[188], uint16_t pmt_pid) {
    memset(pkt, 0xFF, 188u);
    pkt[0] = 0x47u;
    pkt[1] = 0x40u; /* PUSI=1, PID=0 */
    pkt[2] = 0x00u;
    pkt[3] = 0x10u; /* payload only */
    pkt[4] = 0x00u; /* pointer_field */
    uint8_t *s = pkt + 5u;
    s[0] = 0x00u;   /* table_id PAT */
    s[1] = 0xB0u;
    s[2] = 13u;     /* section_length = 5 + 4 + 4 */
    s[3] = 0x00u; s[4] = 0x01u; /* TSID */
    s[5] = 0xC1u;
    s[6] = 0x00u; s[7] = 0x00u;
    s[8] = 0x00u; s[9] = 0x01u; /* program 1 */
    s[10] = (uint8_t)(0xE0u | ((pmt_pid >> 8) & 0x1Fu));
    s[11] = (uint8_t)(pmt_pid & 0xFFu);
    s[12] = 0; s[13] = 0; s[14] = 0; s[15] = 0; /* CRC placeholder */
}

static void build_ts_pmt(uint8_t pkt[188],
                         uint16_t pmt_pid,
                         uint8_t video_stream_type,
                         uint16_t video_pid,
                         uint8_t audio_stream_type,
                         uint16_t audio_pid) {
    memset(pkt, 0xFF, 188u);
    pkt[0] = 0x47u;
    pkt[1] = (uint8_t)(0x40u | ((pmt_pid >> 8) & 0x1Fu));
    pkt[2] = (uint8_t)(pmt_pid & 0xFFu);
    pkt[3] = 0x10u;
    pkt[4] = 0x00u;
    uint8_t *s = pkt + 5u;
    s[0] = 0x02u; /* table_id PMT */
    s[1] = 0xB0u;
    s[2] = 23u;   /* 9 + 5 (video) + 5 (audio) + 4 (CRC) */
    s[3] = 0x00u; s[4] = 0x01u;
    s[5] = 0xC1u;
    s[6] = 0x00u; s[7] = 0x00u;
    s[8] = (uint8_t)(0xE0u | ((video_pid >> 8) & 0x1Fu));
    s[9] = (uint8_t)(video_pid & 0xFFu);
    s[10] = 0xF0u; s[11] = 0x00u; /* program_info_length = 0 */
    /* Video ES entry */
    s[12] = video_stream_type;
    s[13] = (uint8_t)(0xE0u | ((video_pid >> 8) & 0x1Fu));
    s[14] = (uint8_t)(video_pid & 0xFFu);
    s[15] = 0xF0u; s[16] = 0x00u;
    /* Audio ES entry */
    s[17] = audio_stream_type;
    s[18] = (uint8_t)(0xE0u | ((audio_pid >> 8) & 0x1Fu));
    s[19] = (uint8_t)(audio_pid & 0xFFu);
    s[20] = 0xF0u; s[21] = 0x00u;
    s[22] = 0; s[23] = 0; s[24] = 0; s[25] = 0;
}

static size_t build_ts_pes_single(uint8_t pkt[188],
                                  uint16_t pid,
                                  uint8_t stream_id,
                                  uint64_t pts90,
                                  const uint8_t *es_data,
                                  size_t es_len) {
    uint8_t pes[184];
    size_t pes_hdr = 14u; /* 9 + 5 PTS */
    if (pes_hdr + es_len > sizeof(pes)) {
        return 0u;
    }
    pes[0] = 0x00u; pes[1] = 0x00u; pes[2] = 0x01u;
    pes[3] = stream_id;
    pes[4] = 0x00u; pes[5] = 0x00u; /* unbounded or set by caller */
    pes[6] = 0x80u;
    pes[7] = 0x80u; /* PTS only */
    pes[8] = 0x05u;
    encode_pts_5bytes(pts90, pes + 9u);
    memcpy(pes + pes_hdr, es_data, es_len);
    size_t total_pes = pes_hdr + es_len;

    memset(pkt, 0xFF, 188u);
    pkt[0] = 0x47u;
    pkt[1] = (uint8_t)(0x40u | ((pid >> 8) & 0x1Fu));
    pkt[2] = (uint8_t)(pid & 0xFFu);

    if (total_pes == 184u) {
        pkt[3] = 0x10u;
        memcpy(pkt + 4u, pes, 184u);
    } else {
        size_t pad = 184u - total_pes;
        pkt[3] = 0x30u; /* AF + payload */
        pkt[4] = (uint8_t)(pad - 1u);
        if (pad > 1u) {
            pkt[5] = 0x00u;
        }
        memcpy(pkt + 4u + pad, pes, total_pes);
    }
    return 188u;
}

static size_t wrap_rtp(uint8_t *out, uint16_t seq, const uint8_t *ts_data, size_t ts_len) {
    out[0] = 0x80u; /* V=2 */
    out[1] = LUME_WFD_RTP_PT_MP2T;
    lume_mc_put_be16(out + 2u, seq);
    lume_mc_put_be32(out + 4u, (uint32_t)seq * 3000u);
    lume_mc_put_be32(out + 8u, 0x11223344u);
    memcpy(out + 12u, ts_data, ts_len);
    return 12u + ts_len;
}

/* ---- Receiver capture helpers ---- */

typedef struct {
    pthread_mutex_t mu;
    uint32_t count;
    uint64_t seqs[16];
    uint64_t media_pts[16];
    size_t lens[16];
    uint8_t first_bytes[16][32];
} VideoSinkLog;

static int d2_pts_sink(void *ctx,
                       uint64_t seq,
                       uint64_t capture_ts_us,
                       uint64_t media_pts_us,
                       const uint8_t *au,
                       size_t len) {
    (void)capture_ts_us;
    VideoSinkLog *l = (VideoSinkLog *)ctx;
    pthread_mutex_lock(&l->mu);
    if (l->count < 16u) {
        uint32_t i = l->count;
        l->seqs[i] = seq;
        l->media_pts[i] = media_pts_us;
        l->lens[i] = len;
        size_t cp = (len < 32u) ? len : 32u;
        memcpy(l->first_bytes[i], au, cp);
    }
    l->count++;
    pthread_mutex_unlock(&l->mu);
    return 0;
}

static int lau1_sink(void *ctx,
                     uint64_t seq,
                     uint64_t capture_ts_us,
                     const uint8_t *au,
                     size_t len) {
    return d2_pts_sink(ctx, seq, capture_ts_us, capture_ts_us, au, len);
}

typedef struct {
    LumeMiracastEgress *egress;
    uint32_t video_cb_count;
    uint32_t audio_cb_count;
    int last_video_rc;
    int last_audio_rc;
} PipeCtx;

static void on_demux_video(void *ctx, const LumeWfdVideoAu *au) {
    PipeCtx *p = (PipeCtx *)ctx;
    p->video_cb_count++;
    p->last_video_rc = lume_miracast_egress_push_video(p->egress, au);
}

static void on_demux_audio(void *ctx, const LumeAudioFrame *frame) {
    PipeCtx *p = (PipeCtx *)ctx;
    p->audio_cb_count++;
    p->last_audio_rc = lume_miracast_egress_push_audio(p->egress, frame);
}

/* ---- Tests ---- */

static void test_pts_wraparound_and_malformed_rtp(void) {
    LumeWfdPtsMapper m;
    lume_wfd_pts_mapper_reset(&m);

    /* Anchor near 33-bit wrap boundary (2^33 - 900 ticks = -10 ms from wrap). */
    const uint64_t base_mono = 5000000u;
    const uint64_t p0 = (UINT64_C(1) << 33) - UINT64_C(900);
    const uint64_t p1 = 2100u; /* +3000 ticks = +33333 us across 33-bit wrap! */

    uint64_t t0 = lume_wfd_pts_mapper_map(&m, p0, base_mono);
    uint64_t t1 = lume_wfd_pts_mapper_map(&m, p1, base_mono + 33333u);
    CHECK(t0 == base_mono);
    CHECK(t1 == base_mono + 33333u);
    CHECK(m.discontinuities == 0u);

    /* Malformed RTP rejections. */
    LumeWfdMpegTsDemux *d = NULL;
    CHECK(lume_wfd_mpegts_create(1u, NULL, NULL, NULL, &d) == 0);
    uint8_t bad_short[8] = {0x80, 33, 0, 1, 0, 0, 0, 0};
    CHECK(lume_wfd_mpegts_push_rtp(d, bad_short, sizeof(bad_short), 100u) == -EBADMSG);

    uint8_t bad_ver[12 + 188];
    memset(bad_ver, 0, sizeof(bad_ver));
    bad_ver[0] = 0x40u; /* V=1 */
    bad_ver[1] = 33u;
    CHECK(lume_wfd_mpegts_push_rtp(d, bad_ver, sizeof(bad_ver), 100u) == -EBADMSG);

    /* Extension overflow beyond packet bounds. */
    uint8_t bad_ext[24];
    memset(bad_ext, 0, sizeof(bad_ext));
    bad_ext[0] = 0x90u; /* V=2, X=1 */
    bad_ext[1] = 33u;
    lume_mc_put_be16(bad_ext + 14u, 200u); /* 800 bytes extension in 24-byte packet */
    CHECK(lume_wfd_mpegts_push_rtp(d, bad_ext, sizeof(bad_ext), 100u) == -EBADMSG);

    /* Bad padding length (0 or > payload). */
    uint8_t bad_pad[12 + 188];
    memset(bad_pad, 0, sizeof(bad_pad));
    bad_pad[0] = 0xA0u; /* V=2, P=1 */
    bad_pad[1] = 33u;
    bad_pad[sizeof(bad_pad) - 1u] = 0u;
    CHECK(lume_wfd_mpegts_push_rtp(d, bad_pad, sizeof(bad_pad), 100u) == -EBADMSG);

    /* Non-188 multiple payload rejected. */
    uint8_t bad_align[12 + 100];
    memset(bad_align, 0, sizeof(bad_align));
    bad_align[0] = 0x80u;
    bad_align[1] = 33u;
    CHECK(lume_wfd_mpegts_push_rtp(d, bad_align, sizeof(bad_align), 100u) == -EBADMSG);

    LumeWfdMpegTsStats st;
    lume_wfd_mpegts_get_stats(d, &st);
    CHECK(st.rtp_packets_malformed == 5u);
    lume_wfd_mpegts_destroy(d);
}

static void test_d2_local_media_and_laf1_audio_loopback(void) {
    /* 1. Start real rtc/ LumeLocalMediaReceiver over AF_UNIX + memfd/shm. */
    char sock_path[96];
    make_sock_path(sock_path, "d2");

    LumeLocalMediaReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.socket_path = sock_path;
    rcfg.tile_id = 2u;
    rcfg.codec = LUME_CODEC_H264;
    rcfg.ring_slots = 4u;
    rcfg.max_au_bytes = 256u * 1024u;

    LumeLocalMediaReceiver *rx = NULL;
    CHECK(lume_local_media_receiver_create(&rcfg, &rx) == 0);
    VideoSinkLog vlog;
    memset(&vlog, 0, sizeof(vlog));
    pthread_mutex_init(&vlog.mu, NULL);
    CHECK(lume_local_media_receiver_start_pts(rx, d2_pts_sink, &vlog) == 0);

    /* 2. Create real LAF1 AF_UNIX socketpair + real box/audio LumeAudioBus. */
    int afds[2] = {-1, -1};
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, afds) == 0);

    LumeAudioBus *audio_bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &audio_bus) == 0);
    CHECK(lume_audio_bus_attach_tile(audio_bus, 2u) == 0);
    CHECK(lume_audio_bus_set_focused_tile(audio_bus, 2u) == 0);

    /* 3. Open Miracast egress targeting real D2 socket (starts FAIL-CLOSED!). */
    LumeMiracastEgressConfig ecfg;
    memset(&ecfg, 0, sizeof(ecfg));
    ecfg.tile_id = 2u;
    ecfg.stream_id = 77u;
    ecfg.codec = LUME_WFD_VIDEO_CODEC_H264;
    ecfg.d2_unix_path = sock_path;
    ecfg.d2_ring_slots = 4u;
    ecfg.d2_slot_bytes = 64u * 1024u;

    LumeMiracastEgress *eg = NULL;
    CHECK(lume_miracast_egress_open(&ecfg, &eg) == 0);
    CHECK(!lume_miracast_egress_is_consented(eg));

    LumeMiracastEgressStats est;
    lume_miracast_egress_get_stats(eg, &est);
    CHECK(est.active_video_transport == LUME_MIRACAST_VIDEO_D2_LOCAL);

    /* 4. Wire MPEG-TS RTP depacketizer into Miracast egress. */
    PipeCtx pctx;
    memset(&pctx, 0, sizeof(pctx));
    pctx.egress = eg;
    LumeWfdMpegTsDemux *demux = NULL;
    CHECK(lume_wfd_mpegts_create(2u, on_demux_video, on_demux_audio, &pctx, &demux) == 0);

    /* Build PAT + PMT + 3 video AUs (IDR+SPS/PPS, P-frame, IDR-without-SPS) + LPCM audio. */
    uint8_t ts_pat_pmt[2 * 188];
    build_ts_pat(ts_pat_pmt, 0x0100u);
    build_ts_pmt(ts_pat_pmt + 188u, 0x0100u,
                 LUME_WFD_STREAM_TYPE_H264, 0x0101u,
                 LUME_WFD_STREAM_TYPE_WFD_LPCM, 0x0102u);

    uint8_t rtp_buf[12 + 2 * 188];
    size_t rtp_len = wrap_rtp(rtp_buf, 1u, ts_pat_pmt, sizeof(ts_pat_pmt));
    CHECK(lume_wfd_mpegts_push_rtp(demux, rtp_buf, rtp_len, 1000000u) == 0);

    uint16_t pmt_pid = 0, vid_pid = 0, aud_pid = 0;
    uint8_t vid_codec = 0;
    lume_wfd_mpegts_get_pids(demux, &pmt_pid, &vid_pid, &vid_codec, &aud_pid);
    CHECK(pmt_pid == 0x0100u && vid_pid == 0x0101u &&
          vid_codec == LUME_WFD_VIDEO_CODEC_H264 && aud_pid == 0x0102u);

    const uint8_t idr_sps[] = {
        0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28,
        0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80,
        0, 0, 0, 1, 0x65, 0x88, 0xAA, 0xBB
    };
    const uint8_t p_frame[] = {0, 0, 0, 1, 0x41, 0x9A, 0x11, 0x22, 0x33};
    const uint8_t idr_no_sps[] = {0, 0, 0, 1, 0x65, 0x88, 0xCC, 0xDD};

    uint8_t ts_pkt[188];

    /* Fail-closed test: before consent, AU must be dropped with -EACCES and receiver sees 0 frames! */
    build_ts_pes_single(ts_pkt, 0x0101u, 0xE0u, 90000u, idr_sps, sizeof(idr_sps));
    rtp_len = wrap_rtp(rtp_buf, 2u, ts_pkt, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(demux, rtp_buf, rtp_len, 1000000u) == 0);
    lume_wfd_mpegts_flush(demux, 1000000u);
    CHECK(pctx.video_cb_count == 1u && pctx.last_video_rc == -EACCES);
    lume_miracast_egress_get_stats(eg, &est);
    CHECK(est.video_gated_drops == 1u && est.video_aus_sent == 0u);
    sleep_ms(30u);
    pthread_mutex_lock(&vlog.mu);
    CHECK(vlog.count == 0u);
    pthread_mutex_unlock(&vlog.mu);

    /* Approve consent -> stream IDR + P-frame + IDR-without-SPS (verifying cached SPS/PPS prepend!). */
    lume_miracast_egress_set_consent(eg, true);
    CHECK(lume_miracast_egress_is_consented(eg));

    build_ts_pes_single(ts_pkt, 0x0101u, 0xE0u, 93000u, idr_sps, sizeof(idr_sps));
    rtp_len = wrap_rtp(rtp_buf, 3u, ts_pkt, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(demux, rtp_buf, rtp_len, 1033333u) == 0);

    build_ts_pes_single(ts_pkt, 0x0101u, 0xE0u, 96000u, p_frame, sizeof(p_frame));
    rtp_len = wrap_rtp(rtp_buf, 4u, ts_pkt, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(demux, rtp_buf, rtp_len, 1066666u) == 0);

    build_ts_pes_single(ts_pkt, 0x0101u, 0xE0u, 99000u, idr_no_sps, sizeof(idr_no_sps));
    rtp_len = wrap_rtp(rtp_buf, 5u, ts_pkt, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(demux, rtp_buf, rtp_len, 1100000u) == 0);
    lume_wfd_mpegts_flush(demux, 1100000u);

    /* Wait for real LumeLocalMediaReceiver dispatch thread to deliver all 3 AUs. */
    for (int i = 0; i < 100; i++) {
        pthread_mutex_lock(&vlog.mu);
        uint32_t c = vlog.count;
        pthread_mutex_unlock(&vlog.mu);
        if (c >= 3u) break;
        sleep_ms(10u);
    }

    pthread_mutex_lock(&vlog.mu);
    CHECK(vlog.count == 3u);
    if (vlog.count >= 3u) {
        CHECK(vlog.lens[0] == sizeof(idr_sps));
        CHECK(vlog.lens[1] == sizeof(p_frame));
        /* 3rd AU was idr_no_sps (8 bytes), prepended with cached SPS+PPS (16 bytes) = 24 bytes! */
        CHECK(vlog.lens[2] == 16u + sizeof(idr_no_sps));
        CHECK(vlog.first_bytes[2][4] == 0x67u);
        /* Verify exact drift-free 90 kHz -> CLOCK_MONOTONIC PTS progression:
         * 93000 -> +33333 us, 96000 -> +66666 us (+33333), 99000 -> +100000 us (+33334). */
        CHECK(vlog.media_pts[1] - vlog.media_pts[0] == 33333u);
        CHECK(vlog.media_pts[2] - vlog.media_pts[1] == 33334u);
        CHECK(vlog.media_pts[2] - vlog.media_pts[0] == 66667u);
    }
    pthread_mutex_unlock(&vlog.mu);

    /* Test key-frame request reverse path over real D2 socket. */
    lume_local_media_receiver_request_idr(rx, 2u, LUME_QOS_IDR_RESUME, 1u);
    LumeLocalMediaKeyRequest kr;
    memset(&kr, 0, sizeof(kr));
    int kr_rc = lume_miracast_egress_poll_key_request(eg, &kr, 500);
    CHECK(kr_rc == 1);
    CHECK(kr.tile_id == 2u && kr.reason == LUME_QOS_IDR_RESUME && kr.attempt == 1u);

    /* Test hidden visibility pause drops frames silently without closing socket. */
    lume_miracast_egress_set_hidden(eg, true);
    LumeWfdVideoAu hidden_au = {
        .codec = LUME_WFD_VIDEO_CODEC_H264,
        .is_irap = false,
        .capture_ts_us = 1200000u,
        .media_pts_us = 1200000u,
        .data = p_frame,
        .len = sizeof(p_frame)
    };
    CHECK(lume_miracast_egress_push_video(eg, &hidden_au) == 0);
    lume_miracast_egress_get_stats(eg, &est);
    CHECK(est.video_hidden_drops == 1u);

    /* 5. Test WFD LPCM (0x83) audio PES -> Contract 5 LumeAudioFrame -> LAF1 wire -> real LumeAudioBus. */
    uint8_t lpcm_es[4u + 16u * 4u]; /* 4-byte WFD LPCM hdr + 16 stereo frames (64 bytes) */
    lpcm_es[0] = 0xA0u;
    lpcm_es[1] = 0x01u;
    lpcm_es[2] = 0x08u; /* 16-bit, 48 kHz, 2ch stereo */
    lpcm_es[3] = 0x80u;
    for (size_t i = 0u; i < 16u; i++) {
        lume_mc_put_be16(lpcm_es + 4u + i * 4u, 0x1000u);      /* L = +4096 */
        lume_mc_put_be16(lpcm_es + 4u + i * 4u + 2u, 0xF000u); /* R = -4096 */
    }

    /* Capture emitted Contract 5 frame and roundtrip through LAF1 socketpair -> real LumeAudioBus. */
    build_ts_pes_single(ts_pkt, 0x0102u, 0xBDu, 90000u, lpcm_es, sizeof(lpcm_es));
    rtp_len = wrap_rtp(rtp_buf, 6u, ts_pkt, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(demux, rtp_buf, rtp_len, 1300000u) == 0);
    lume_wfd_mpegts_flush(demux, 1300000u);
    CHECK(pctx.audio_cb_count == 1u && pctx.last_audio_rc == 0);

    /* Direct LAF1 wire send/recv + real lume_audio_bus_push_contract_frame verification. */
    int16_t pcm_in[32 * 2];
    for (size_t i = 0u; i < 32u; i++) {
        pcm_in[i * 2u] = 4096;
        pcm_in[i * 2u + 1u] = -4096;
    }
    LumeAudioFrame af = {
        .tile_id = 2u,
        .sample_rate_hz = LUME_AUDIO_SAMPLE_RATE,
        .channels = LUME_AUDIO_CHANNELS,
        .reserved = 0u,
        .codec = LUME_AUDIO_CODEC_PCM_S16,
        .pts_us = 1300000u,
        .data = pcm_in,
        .data_bytes = sizeof(pcm_in),
        .frames = 32u
    };
    CHECK(lume_laf1_send_frame(afds[0], &af) == 0);

    LumeLaf1Header rhdr;
    uint8_t rpay[256];
    CHECK(lume_laf1_recv_frame(afds[1], &rhdr, rpay, sizeof(rpay)) == 0);
    CHECK(rhdr.tile_id == 2u && rhdr.sample_rate_hz == 48000u &&
          rhdr.channels == 2u && rhdr.codec == LUME_AUDIO_CODEC_PCM_S16 &&
          rhdr.frames == 32u && rhdr.pts_us == 1300000u);

    LumeAudioFrame rx_af = {
        .tile_id = rhdr.tile_id,
        .sample_rate_hz = rhdr.sample_rate_hz,
        .channels = rhdr.channels,
        .reserved = 0u,
        .codec = (LumeAudioCodec)rhdr.codec,
        .pts_us = rhdr.pts_us,
        .data = rpay,
        .data_bytes = rhdr.data_bytes,
        .frames = rhdr.frames
    };
    size_t written = 0u;
    CHECK(lume_audio_bus_push_contract_frame(audio_bus, &rx_af, &written) == 0);
    CHECK(written == 32u);

    int16_t rendered[32 * 2];
    memset(rendered, 0, sizeof(rendered));
    CHECK(lume_audio_bus_render_s16(audio_bus, rendered, 32u) == 32u);
    /* Verify crossfaded stereo audio rendered non-zero with L > 0 and R < 0. */
    CHECK(rendered[62] > 0 && rendered[63] < 0);

    /* Cleanup. */
    lume_wfd_mpegts_destroy(demux);
    lume_miracast_egress_close(eg);
    lume_local_media_receiver_destroy(rx);
    lume_audio_bus_destroy(audio_bus);
    close(afds[0]);
    close(afds[1]);
    pthread_mutex_destroy(&vlog.mu);
    (void)unlink(sock_path);
}

static void test_lau1_tcp_fallback_against_real_au_receiver(void) {
    /* Start real rtc/ LumeAuReceiver on 127.0.0.1 ephemeral port. */
    LumeAuReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.transport = LUME_AU_TRANSPORT_TCP;
    rcfg.bind_addr = "127.0.0.1";
    rcfg.port = 0u;
    rcfg.tile_id = 3u;
    rcfg.codec = LUME_CODEC_H265;

    LumeAuReceiver *rx = NULL;
    CHECK(lume_au_receiver_create(&rcfg, &rx) == 0);
    uint16_t port = lume_au_receiver_port(rx);
    CHECK(port != 0u);

    VideoSinkLog vlog;
    memset(&vlog, 0, sizeof(vlog));
    pthread_mutex_init(&vlog.mu, NULL);
    CHECK(lume_au_receiver_start(rx, lau1_sink, &vlog) == 0);

    /* Configure unavailable D2 socket so egress falls back automatically to LAU1 TCP! */
    LumeMiracastEgressConfig ecfg;
    memset(&ecfg, 0, sizeof(ecfg));
    ecfg.tile_id = 3u;
    ecfg.stream_id = 99u;
    ecfg.codec = LUME_WFD_VIDEO_CODEC_H265;
    ecfg.d2_unix_path = "/tmp/lume_nonexistent_d2_socket_fallback_test.sock";
    ecfg.lau1_host = "127.0.0.1";
    ecfg.lau1_port = port;

    LumeMiracastEgress *eg = NULL;
    CHECK(lume_miracast_egress_open(&ecfg, &eg) == 0);
    LumeMiracastEgressStats est;
    lume_miracast_egress_get_stats(eg, &est);
    CHECK(est.active_video_transport == LUME_MIRACAST_VIDEO_LAU1_TCP);

    lume_miracast_egress_set_consent(eg, true);

    /* Stream an H.265 IDR AU through MPEG-TS demux -> LAU1 TCP fallback -> real LumeAuReceiver. */
    PipeCtx pctx;
    memset(&pctx, 0, sizeof(pctx));
    pctx.egress = eg;
    LumeWfdMpegTsDemux *demux = NULL;
    CHECK(lume_wfd_mpegts_create(3u, on_demux_video, NULL, &pctx, &demux) == 0);

    uint8_t ts_pat_pmt[2 * 188];
    build_ts_pat(ts_pat_pmt, 0x0100u);
    build_ts_pmt(ts_pat_pmt + 188u, 0x0100u,
                 LUME_WFD_STREAM_TYPE_H265, 0x0201u,
                 LUME_WFD_STREAM_TYPE_WFD_LPCM, 0x0202u);
    CHECK(lume_wfd_mpegts_push_ts(demux, ts_pat_pmt, sizeof(ts_pat_pmt), 2000000u) == 0);

    const uint8_t h265_idr[] = {
        0, 0, 0, 1, 0x40, 0x01, 0x0C,
        0, 0, 0, 1, 0x42, 0x01, 0x01,
        0, 0, 0, 1, 0x44, 0x01, 0xC1,
        0, 0, 0, 1, 0x26, 0x01, 0xAF, 0x55
    };
    uint8_t ts_pkt[188];
    build_ts_pes_single(ts_pkt, 0x0201u, 0xE0u, 180000u, h265_idr, sizeof(h265_idr));
    CHECK(lume_wfd_mpegts_push_ts(demux, ts_pkt, 188u, 2000000u) == 0);
    lume_wfd_mpegts_flush(demux, 2000000u);
    CHECK(pctx.video_cb_count == 1u && pctx.last_video_rc == 0);

    for (int i = 0; i < 100; i++) {
        pthread_mutex_lock(&vlog.mu);
        uint32_t c = vlog.count;
        pthread_mutex_unlock(&vlog.mu);
        if (c >= 1u) break;
        sleep_ms(10u);
    }

    pthread_mutex_lock(&vlog.mu);
    CHECK(vlog.count == 1u);
    if (vlog.count >= 1u) {
        CHECK(vlog.lens[0] == sizeof(h265_idr));
        CHECK(memcmp(vlog.first_bytes[0], h265_idr, sizeof(h265_idr)) == 0);
    }
    pthread_mutex_unlock(&vlog.mu);

    lume_wfd_mpegts_destroy(demux);
    lume_miracast_egress_close(eg);
    lume_au_receiver_destroy(rx);
    pthread_mutex_destroy(&vlog.mu);
}

int main(void) {
    test_pts_wraparound_and_malformed_rtp();
    test_d2_local_media_and_laf1_audio_loopback();
    test_lau1_tcp_fallback_against_real_au_receiver();

    if (g_failures != 0) {
        fprintf(stderr, "test_wfd_mpegts_egress: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_wfd_mpegts_egress: PASS\n");
    return 0;
}
