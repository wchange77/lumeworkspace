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

static void encode_pts_5bytes(uint8_t prefix_nibble, uint64_t pts90, uint8_t out[5]) {
    uint64_t p = pts90 & ((UINT64_C(1) << 33) - UINT64_C(1));
    out[0] = (uint8_t)((prefix_nibble << 4) | 0x01u | (((p >> 30) & 0x07u) << 1));
    out[1] = (uint8_t)((p >> 22) & 0xFFu);
    out[2] = (uint8_t)(0x01u | (((p >> 15) & 0x7Fu) << 1));
    out[3] = (uint8_t)((p >> 7) & 0xFFu);
    out[4] = (uint8_t)(0x01u | ((p & 0x7Fu) << 1));
}

static void build_ts_pat(uint8_t pkt[188], uint16_t pmt_pid) {
    memset(pkt, 0xFF, 188u);
    pkt[0] = 0x47u;
    pkt[1] = 0x40u;
    pkt[2] = 0x00u;
    pkt[3] = 0x10u;
    pkt[4] = 0x00u;
    uint8_t *s = pkt + 5u;
    s[0] = 0x00u;
    s[1] = 0xB0u;
    s[2] = 13u;
    s[3] = 0x00u; s[4] = 0x01u;
    s[5] = 0xC1u;
    s[6] = 0x00u; s[7] = 0x00u;
    s[8] = 0x00u; s[9] = 0x01u;
    s[10] = (uint8_t)(0xE0u | ((pmt_pid >> 8) & 0x1Fu));
    s[11] = (uint8_t)(pmt_pid & 0xFFu);
    lume_mc_put_be32(s + 12u, lume_mc_mpeg_crc32(s, 12u));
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
    s[0] = 0x02u;
    s[1] = 0xB0u;
    s[2] = 23u;
    s[3] = 0x00u; s[4] = 0x01u;
    s[5] = 0xC1u;
    s[6] = 0x00u; s[7] = 0x00u;
    s[8] = (uint8_t)(0xE0u | ((video_pid >> 8) & 0x1Fu));
    s[9] = (uint8_t)(video_pid & 0xFFu);
    s[10] = 0xF0u; s[11] = 0x00u;
    s[12] = video_stream_type;
    s[13] = (uint8_t)(0xE0u | ((video_pid >> 8) & 0x1Fu));
    s[14] = (uint8_t)(video_pid & 0xFFu);
    s[15] = 0xF0u; s[16] = 0x00u;
    s[17] = audio_stream_type;
    s[18] = (uint8_t)(0xE0u | ((audio_pid >> 8) & 0x1Fu));
    s[19] = (uint8_t)(audio_pid & 0xFFu);
    s[20] = 0xF0u; s[21] = 0x00u;
    lume_mc_put_be32(s + 22u, lume_mc_mpeg_crc32(s, 22u));
}

static size_t build_ts_pes_single(uint8_t pkt[188],
                                  uint16_t pid,
                                  uint8_t stream_id,
                                  uint16_t pes_len,
                                  uint64_t pts90,
                                  const uint8_t *es_data,
                                  size_t es_len) {
    uint8_t pes[184];
    size_t pes_hdr = 14u;
    if (pes_hdr + es_len > sizeof(pes)) {
        return 0u;
    }
    pes[0] = 0x00u; pes[1] = 0x00u; pes[2] = 0x01u;
    pes[3] = stream_id;
    lume_mc_put_be16(pes + 4u, pes_len);
    pes[6] = 0x80u;
    pes[7] = 0x80u; /* PTS only */
    pes[8] = 0x05u;
    encode_pts_5bytes(0x02u, pts90, pes + 9u);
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
        pkt[3] = 0x30u;
        pkt[4] = (uint8_t)(pad - 1u);
        if (pad > 1u) {
            pkt[5] = 0x00u;
        }
        memcpy(pkt + 4u + pad, pes, total_pes);
    }
    return 188u;
}

static size_t wrap_rtp(uint8_t *out, uint16_t seq, const uint8_t *ts_data, size_t ts_len) {
    out[0] = 0x80u;
    out[1] = LUME_WFD_RTP_PT_MP2T;
    lume_mc_put_be16(out + 2u, seq);
    lume_mc_put_be32(out + 4u, (uint32_t)seq * 3000u);
    lume_mc_put_be32(out + 8u, 0x11223344u);
    memcpy(out + 12u, ts_data, ts_len);
    return 12u + ts_len;
}

static int push_lpcm_pes(LumeWfdMpegTsDemux *d, uint16_t seq, uint64_t now) {
    uint8_t pes[16u + 4u + 1920u] = {0u, 0u, 1u, 0xBDu, 0x07u, 0x8Eu, 0x80u, 0x80u, 7u};
    encode_pts_5bytes(2u, 90000u, pes + 9u);
    pes[14] = pes[15] = 0xFFu;
    pes[16] = 0xA0u;
    pes[17] = 6u;
    pes[19] = 0x11u;
    memset(pes + 20u, 0x11, 1920u);
    uint8_t ts[11u * 188u], rtp[sizeof(ts) + 12u];
    for (size_t i = 0, offset = 0; offset < sizeof(pes); ++i) {
        uint8_t *packet = ts + i * 188u;
        size_t n = sizeof(pes) - offset;
        if (n > 184u) n = 184u;
        size_t pad = 184u - n;
        memset(packet, 0xFF, 188u);
        packet[0] = 0x47u;
        packet[1] = i == 0u ? 0x41u : 0x01u;
        packet[2] = 0x02u;
        packet[3] = (uint8_t)((pad ? 0x30u : 0x10u) | i);
        if (pad) {
            packet[4] = (uint8_t)(pad - 1u);
            if (pad > 1u) packet[5] = 0u;
        }
        memcpy(packet + 4u + pad, pes + offset, n);
        offset += n;
    }
    size_t len = wrap_rtp(rtp, seq, ts, sizeof(ts));
    return lume_wfd_mpegts_push_rtp(d, rtp, len, now);
}

/* ---- Capture Contexts ---- */

typedef struct {
    uint32_t video_count;
    uint64_t last_video_pts;
    size_t last_video_len;
    uint8_t last_video_codec;
    uint32_t audio_count;
    uint64_t last_audio_pts;
} DemuxCapture;

static void capture_video(void *ctx, const LumeWfdVideoAu *au) {
    DemuxCapture *c = (DemuxCapture *)ctx;
    c->video_count++;
    c->last_video_pts = au->media_pts_us;
    c->last_video_len = au->len;
    c->last_video_codec = au->codec;
}

static void capture_audio(void *ctx, const LumeAudioFrame *f) {
    DemuxCapture *c = (DemuxCapture *)ctx;
    c->audio_count++;
    c->last_audio_pts = f->pts_us;
}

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

static int lau1_sink(void *ctx, uint64_t seq, uint64_t cap_ts, const uint8_t *au, size_t len) {
    return d2_pts_sink(ctx, seq, cap_ts, cap_ts, au, len);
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

/* ---- P1 & P2 Regression Tests: PES_packet_length, PTS/DTS, RTP Gap, Shared Anchor, PMT Change ---- */

static void test_pes_length_pts_dts_rtp_gap_shared_anchor_and_pmt_change(void) {
    DemuxCapture cap;
    memset(&cap, 0, sizeof(cap));
    LumeWfdMpegTsDemux *d = NULL;
    CHECK(lume_wfd_mpegts_create(1u, capture_video, capture_audio, &cap, &d) == 0);

    uint8_t pat_pmt[2 * 188];
    build_ts_pat(pat_pmt, 0x0100u);
    build_ts_pmt(pat_pmt + 188u, 0x0100u,
                 LUME_WFD_STREAM_TYPE_H264, 0x0101u,
                 LUME_WFD_STREAM_TYPE_WFD_LPCM, 0x0102u);
    uint8_t rtp[12 + 2 * 188];
    size_t rlen = wrap_rtp(rtp, 1u, pat_pmt, sizeof(pat_pmt));
    CHECK(lume_wfd_mpegts_push_rtp(d, rtp, rlen, 5000000u) == 0);

    /* 1. Bounded PES_packet_length flushes immediately AND clamps trailing stuffing bytes! */
    const uint8_t h264_idr[] = {0, 0, 0, 1, 0x67, 0x64, 0, 0, 0, 1, 0x68, 0xEE,
                                0, 0, 0, 1, 0x65, 0xAA};
    uint8_t stuffed_es[sizeof(h264_idr) + 8u];
    memcpy(stuffed_es, h264_idr, sizeof(h264_idr));
    memset(stuffed_es + sizeof(h264_idr), 0xFF, sizeof(stuffed_es) - sizeof(h264_idr));
    uint8_t ts[188];
    /* Bounded length excludes the eight trailing stuffing bytes. */
    build_ts_pes_single(ts, 0x0101u, 0xE0u, (uint16_t)(3u + 5u + sizeof(h264_idr)),
                        90000u, stuffed_es, sizeof(stuffed_es));
    rlen = wrap_rtp(rtp, 2u, ts, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(d, rtp, rlen, 5000000u) == 0);
    /* Declared length ends this PES before the next PUSI. */
    CHECK(cap.video_count == 1u && cap.last_video_len == sizeof(h264_idr));
    CHECK(cap.last_video_pts == 5000000u);

    /* 2. Shared program PTS anchor: LPCM audio at identical 90000 PTS gets identical 5000000 us! */

    CHECK(push_lpcm_pes(d, 3u, 5050000u) == 0);
    CHECK(cap.audio_count == 1u && cap.last_audio_pts == 5000000u);

    /* 3. Invalid PES_packet_length (< 3 + hdr_data_len) rejected cleanly. */
    build_ts_pes_single(ts, 0x0101u, 0xE0u, 4u /* < 3 + 5 */, 93000u, h264_idr, sizeof(h264_idr));
    rlen = wrap_rtp(rtp, 4u, ts, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(d, rtp, rlen, 5033333u) == 0);
    LumeWfdMpegTsStats st;
    lume_wfd_mpegts_get_stats(d, &st);
    CHECK(st.malformed_pes_dropped == 1u);

    /* 4. Forbidden PTS_DTS_flags == 0x01 rejected; PTS+DTS (0x03) with hdr_len < 10 rejected. */
    memset(ts, 0xFF, sizeof(ts));
    ts[0] = 0x47u; ts[1] = 0x41u; ts[2] = 0x01u; ts[3] = 0x10u;
    ts[4] = 0x00u; ts[5] = 0x00u; ts[6] = 0x01u; ts[7] = 0xE0u;
    ts[8] = 0x00u; ts[9] = 0x00u; ts[10] = 0x80u; ts[11] = 0x40u; /* pts_dts_flags = 01 (forbidden) */
    ts[12] = 0x05u;
    rlen = wrap_rtp(rtp, 5u, ts, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(d, rtp, rlen, 5040000u) == 0);
    ts[11] = 0xC0u; /* pts_dts_flags = 11 (PTS+DTS), but hdr_len = 5 (< 10) -> rejected! */
    rlen = wrap_rtp(rtp, 6u, ts, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(d, rtp, rlen, 5040000u) == 0);
    lume_wfd_mpegts_get_stats(d, &st);
    CHECK(st.malformed_pes_dropped == 3u);

    /* Valid PTS+DTS (0x03, hdr_len=10, 0x3x PTS + 0x1x DTS) accepted. */
    ts[11] = 0xC0u;
    ts[12] = 0x0Au;
    encode_pts_5bytes(0x03u, 93000u, ts + 13u);
    encode_pts_5bytes(0x01u, 90000u, ts + 18u);
    lume_mc_put_be16(ts + 8u, (uint16_t)(3u + 10u + sizeof(h264_idr)));
    memcpy(ts + 23u, h264_idr, sizeof(h264_idr));
    rlen = wrap_rtp(rtp, 7u, ts, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(d, rtp, rlen, 5033333u) == 0);
    CHECK(cap.video_count == 2u);

    /* 5. RTP sequence gap aborts partial open PES (never emits half-frame!). */
    build_ts_pes_single(ts, 0x0101u, 0xE0u, 0u /* unbounded */, 96000u, h264_idr, sizeof(h264_idr));
    rlen = wrap_rtp(rtp, 8u, ts, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(d, rtp, rlen, 5066666u) == 0);
    /* Jump seq 8 -> 10 (gap!): open PES from seq 8 must be aborted! */
    uint8_t null_ts[188];
    memset(null_ts, 0xFF, sizeof(null_ts));
    null_ts[0] = 0x47u; null_ts[1] = 0x1Fu; null_ts[2] = 0xFFu; null_ts[3] = 0x10u;
    rlen = wrap_rtp(rtp, 10u, null_ts, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(d, rtp, rlen, 5100000u) == 0);
    lume_wfd_mpegts_flush(d, 5100000u);
    CHECK(cap.video_count == 2u); /* Partial PES was aborted cleanly! */
    lume_wfd_mpegts_get_stats(d, &st);
    CHECK(st.rtp_seq_gaps == 1u);

    /* 6. PMT switching H.264 -> H.265 clears cached H.264 SPS/PPS AND AAC audio increments drop counter. */
    uint8_t pmt2[188];
    build_ts_pmt(pmt2, 0x0100u, LUME_WFD_STREAM_TYPE_H265, 0x0201u,
                 LUME_WFD_STREAM_TYPE_AAC_ADTS, 0x0202u);
    rlen = wrap_rtp(rtp, 11u, pmt2, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(d, rtp, rlen, 5110000u) == 0);

    const uint8_t h265_idr_only[] = {0, 0, 0, 1, 0x26, 0x01, 0xAF, 0x55};
    build_ts_pes_single(ts, 0x0201u, 0xE0u, (uint16_t)(3u + 5u + sizeof(h265_idr_only)),
                        99000u, h265_idr_only, sizeof(h265_idr_only));
    rlen = wrap_rtp(rtp, 12u, ts, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(d, rtp, rlen, 5120000u) == 0);
    CHECK(cap.video_count == 2u); /* Existing H.264 parameter sets cannot prime H.265. */
    const uint8_t h265_irap[] = {0, 0, 0, 1, 0x40, 1, 0xAA, 0, 0, 0, 1, 0x42, 1, 0xBB,
                                 0, 0, 0, 1, 0x44, 1, 0xCC, 0, 0, 0, 1, 0x26, 1, 0x55};
    build_ts_pes_single(ts, 0x0201u, 0xE0u, (uint16_t)(8u + sizeof(h265_irap)),
                        99000u, h265_irap, sizeof(h265_irap));
    rlen = wrap_rtp(rtp, 13u, ts, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(d, rtp, rlen, 5120000u) == 0);
    CHECK(cap.video_count == 3u && cap.last_video_codec == LUME_WFD_VIDEO_CODEC_H265);
    CHECK(cap.last_video_len == sizeof(h265_irap));

    const uint8_t aac_stub[8] = {0xFF, 0xF1, 0x4C, 0x80, 0x01, 0x1F, 0xFC, 0x00};
    build_ts_pes_single(ts, 0x0202u, 0xC0u, (uint16_t)(3u + 5u + sizeof(aac_stub)),
                        99000u, aac_stub, sizeof(aac_stub));
    rlen = wrap_rtp(rtp, 14u, ts, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(d, rtp, rlen, 5120000u) == 0);
    lume_wfd_mpegts_get_stats(d, &st);
    CHECK(st.unsupported_audio_pes_dropped == 1u);

    lume_wfd_mpegts_destroy(d);
}

static void test_pts_wraparound_and_malformed_rtp(void) {
    LumeWfdPtsMapper m;
    lume_wfd_pts_mapper_reset(&m);

    const uint64_t base_mono = 5000000u;
    const uint64_t p0 = (UINT64_C(1) << 33) - UINT64_C(900);
    const uint64_t p1 = 2100u;

    uint64_t t0 = lume_wfd_pts_mapper_map(&m, p0, base_mono);
    uint64_t t1 = lume_wfd_pts_mapper_map(&m, p1, base_mono + 33333u);
    CHECK(t0 == base_mono && t1 == base_mono + 33333u && m.discontinuities == 0u);

    LumeWfdMpegTsDemux *d = NULL;
    CHECK(lume_wfd_mpegts_create(1u, NULL, NULL, NULL, &d) == 0);
    uint8_t bad_short[8] = {0x80, 33, 0, 1, 0, 0, 0, 0};
    CHECK(lume_wfd_mpegts_push_rtp(d, bad_short, sizeof(bad_short), 100u) == -EBADMSG);

    uint8_t bad_ext[24];
    memset(bad_ext, 0, sizeof(bad_ext));
    bad_ext[0] = 0x90u; bad_ext[1] = 33u;
    lume_mc_put_be16(bad_ext + 14u, 200u);
    CHECK(lume_wfd_mpegts_push_rtp(d, bad_ext, sizeof(bad_ext), 100u) == -EBADMSG);

    lume_wfd_mpegts_destroy(d);
}

static void test_d2_local_media_and_laf1_audio_loopback(void) {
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

    int afds[2] = {-1, -1};
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, afds) == 0);

    LumeAudioBus *audio_bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &audio_bus) == 0);
    CHECK(lume_audio_bus_attach_tile(audio_bus, 2u) == 0);
    CHECK(lume_audio_bus_set_focused_tile(audio_bus, 2u) == 0);

    /* Open Miracast egress with NO audio sink configured first -> verify -ENOTCONN on push_audio. */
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

    PipeCtx pctx;
    memset(&pctx, 0, sizeof(pctx));
    pctx.egress = eg;
    LumeWfdMpegTsDemux *demux = NULL;
    CHECK(lume_wfd_mpegts_create(2u, on_demux_video, on_demux_audio, &pctx, &demux) == 0);

    uint8_t ts_pat_pmt[2 * 188];
    build_ts_pat(ts_pat_pmt, 0x0100u);
    build_ts_pmt(ts_pat_pmt + 188u, 0x0100u,
                 LUME_WFD_STREAM_TYPE_H264, 0x0101u,
                 LUME_WFD_STREAM_TYPE_WFD_LPCM, 0x0102u);

    uint8_t rtp_buf[12 + 2 * 188];
    size_t rtp_len = wrap_rtp(rtp_buf, 1u, ts_pat_pmt, sizeof(ts_pat_pmt));
    CHECK(lume_wfd_mpegts_push_rtp(demux, rtp_buf, rtp_len, 1000000u) == 0);

    const uint8_t idr_sps[] = {
        0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28,
        0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80,
        0, 0, 0, 1, 0x65, 0x88, 0xAA, 0xBB
    };
    const uint8_t p_frame[] = {0, 0, 0, 1, 0x41, 0x9A, 0x11, 0x22, 0x33};
    const uint8_t idr_no_sps[] = {0, 0, 0, 1, 0x65, 0x88, 0xCC, 0xDD};
    uint8_t ts_pkt[188];

    /* Fail-closed before consent. */
    build_ts_pes_single(ts_pkt, 0x0101u, 0xE0u, 0u, 90000u, idr_sps, sizeof(idr_sps));
    rtp_len = wrap_rtp(rtp_buf, 2u, ts_pkt, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(demux, rtp_buf, rtp_len, 1000000u) == 0);
    lume_wfd_mpegts_flush(demux, 1000000u);
    CHECK(pctx.video_cb_count == 1u && pctx.last_video_rc == -EACCES);

    /* Approve consent. */
    lume_miracast_egress_set_consent(eg, true);

    /* Mismatched codec AU MUST be rejected with -EINVAL! */
    LumeWfdVideoAu wrong_codec = {
        .codec = LUME_WFD_VIDEO_CODEC_H265,
        .is_irap = true,
        .capture_ts_us = 1000000u,
        .media_pts_us = 1000000u,
        .data = p_frame,
        .len = sizeof(p_frame)
    };
    CHECK(lume_miracast_egress_push_video(eg, &wrong_codec) == -EINVAL);

    /* Unconfigured audio egress returns -ENOTCONN without bumping audio_frames_sent! */

    CHECK(push_lpcm_pes(demux, 3u, 1000000u) == 0);
    CHECK(pctx.audio_cb_count == 1u && pctx.last_audio_rc == -ENOTCONN);
    LumeMiracastEgressStats est;
    lume_miracast_egress_get_stats(eg, &est);
    CHECK(est.audio_frames_sent == 0u);

    /* Stream IDR + P-frame + IDR-without-SPS over real D2 SOCK_SEQPACKET+memfd / SOCK_STREAM+shm! */
    build_ts_pes_single(ts_pkt, 0x0101u, 0xE0u, 0u, 93000u, idr_sps, sizeof(idr_sps));
    rtp_len = wrap_rtp(rtp_buf, 4u, ts_pkt, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(demux, rtp_buf, rtp_len, 1033333u) == 0);

    build_ts_pes_single(ts_pkt, 0x0101u, 0xE0u, 0u, 96000u, p_frame, sizeof(p_frame));
    rtp_len = wrap_rtp(rtp_buf, 5u, ts_pkt, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(demux, rtp_buf, rtp_len, 1066666u) == 0);

    build_ts_pes_single(ts_pkt, 0x0101u, 0xE0u, 0u, 99000u, idr_no_sps, sizeof(idr_no_sps));
    rtp_len = wrap_rtp(rtp_buf, 6u, ts_pkt, 188u);
    CHECK(lume_wfd_mpegts_push_rtp(demux, rtp_buf, rtp_len, 1100000u) == 0);
    lume_wfd_mpegts_flush(demux, 1100000u);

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
        CHECK(vlog.lens[2] == 16u + sizeof(idr_no_sps));
        CHECK(vlog.first_bytes[2][4] == 0x67u);
        CHECK(vlog.media_pts[1] - vlog.media_pts[0] == 33333u);
        CHECK(vlog.media_pts[2] - vlog.media_pts[1] == 33334u);
    }
    pthread_mutex_unlock(&vlog.mu);

    /* Reverse key-request check. */
    lume_local_media_receiver_request_idr(rx, 2u, LUME_QOS_IDR_RESUME, 1u);
    LumeLocalMediaKeyRequest kr;
    memset(&kr, 0, sizeof(kr));
    CHECK(lume_miracast_egress_poll_key_request(eg, &kr, 500) == 1);
    CHECK(kr.tile_id == 2u && kr.reason == LUME_QOS_IDR_RESUME && kr.attempt == 1u);

    /* LAF1 Contract 5 local audio wire roundtrip into real box/audio LumeAudioBus. */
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
    /* LAF1 canonical 32-byte little-endian wire layout check (matches box/airplay & box/stream). */
    uint8_t raw_laf1[LUME_LAF1_WIRE_HEADER_BYTES];
    CHECK(lume_laf1_encode_header(&af, raw_laf1) == 0);
    CHECK(raw_laf1[0] == 'L' && raw_laf1[1] == 'A' && raw_laf1[2] == 'F' && raw_laf1[3] == '1');
    CHECK(lume_mc_get_le16(raw_laf1 + 4u) == 1u);
    CHECK(raw_laf1[6] == LUME_AUDIO_CODEC_PCM_S16);
    CHECK(raw_laf1[7] == LUME_AUDIO_CHANNELS);
    CHECK(lume_mc_get_le32(raw_laf1 + 8u) == LUME_AUDIO_SAMPLE_RATE);
    CHECK(lume_mc_get_le32(raw_laf1 + 12u) == 2u);
    CHECK(lume_mc_get_le32(raw_laf1 + 16u) == 32u);
    CHECK(lume_mc_get_le32(raw_laf1 + 20u) == sizeof(pcm_in));
    CHECK(lume_mc_get_le64(raw_laf1 + 24u) == 1300000u);

    CHECK(lume_laf1_send_frame(afds[0], &af) == 0);

    LumeLaf1Header rhdr;
    uint8_t rpay[256];
    CHECK(lume_laf1_recv_frame(afds[1], &rhdr, rpay, sizeof(rpay)) == 0);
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
    CHECK(lume_audio_bus_push_contract_frame(audio_bus, &rx_af, &written) == 0 && written == 32u);

    int16_t rendered[32 * 2];
    memset(rendered, 0, sizeof(rendered));
    CHECK(lume_audio_bus_render_s16(audio_bus, rendered, 32u) == 32u);
    CHECK(rendered[62] > 0 && rendered[63] < 0);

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

    LumeMiracastEgressConfig ecfg;
    memset(&ecfg, 0, sizeof(ecfg));
    ecfg.tile_id = 3u;
    ecfg.stream_id = 99u;
    ecfg.codec = LUME_WFD_VIDEO_CODEC_H265;
    char unavailable[96];
    make_sock_path(unavailable, "absent");
    ecfg.d2_unix_path = unavailable;
    ecfg.lau1_host = "127.0.0.1";
    ecfg.lau1_port = port;

    LumeMiracastEgress *eg = NULL;
    CHECK(lume_miracast_egress_open(&ecfg, &eg) == 0);
    lume_miracast_egress_set_consent(eg, true);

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
    build_ts_pes_single(ts_pkt, 0x0201u, 0xE0u, (uint16_t)(3u + 5u + sizeof(h265_idr)),
                        180000u, h265_idr, sizeof(h265_idr));
    CHECK(lume_wfd_mpegts_push_ts(demux, ts_pkt, 188u, 2000000u) == 0);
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
    test_pes_length_pts_dts_rtp_gap_shared_anchor_and_pmt_change();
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
