/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * End-to-end loopback tests for:
 *   1. D2 same-host SOCK_SEQPACKET+memfd (macOS SOCK_STREAM+shm) video egress
 *      against the REAL rtc/src/local_media_transport.c LumeLocalMediaReceiver.
 *   2. LAU1 44-byte big-endian TCP fallback verified against rtc/src/au_wire.c
 *      lume_au_header_decode() + bidirectional KEY_REQUEST.
 *   3. Contract 5 48 kHz stereo PCM LumeAudioFrame + "LAF1" 32-byte Unix socket
 *      packet loopback + direct push into REAL box/audio LumeAudioBus with PTS sync.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_audio_bus.h"
#include "lume_au_receiver.h"
#include "lume_local_media_transport.h"
#include "lume_rtc_wire.h"
#include "lume_stream_audio_egress.h"
#include "lume_stream_video_egress.h"
#include "stream_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(expr)                                                               \
    do {                                                                          \
        if (!(expr)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
            g_failures++;                                                         \
        }                                                                         \
    } while (0)

typedef struct D2RecvState {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint32_t count;
    uint64_t seqs[8];
    uint64_t cap_ts[8];
    uint64_t media_pts[8];
    size_t lens[8];
    uint8_t first[8];
} D2RecvState;

static int d2_sink_cb(void *ctx,
                      uint64_t seq,
                      uint64_t capture_ts_us,
                      uint64_t media_pts_us,
                      const uint8_t *au,
                      size_t len) {
    D2RecvState *st = (D2RecvState *)ctx;
    pthread_mutex_lock(&st->mu);
    if (st->count < 8u) {
        uint32_t idx = st->count;
        st->seqs[idx] = seq;
        st->cap_ts[idx] = capture_ts_us;
        st->media_pts[idx] = media_pts_us;
        st->lens[idx] = len;
        st->first[idx] = (len > 4u) ? au[4] : 0u;
    }
    st->count++;
    pthread_cond_broadcast(&st->cv);
    pthread_mutex_unlock(&st->mu);
    return 0;
}

static void test_d2_local_media_transport_loopback(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || tmp[0] == '\0' || strlen(tmp) > 48u) tmp = "/tmp";
    char sock_path[96];
    snprintf(sock_path, sizeof(sock_path), "%s/lume_d2_%u.sock", tmp, (unsigned)(getpid() & 0xFFFFu));
    (void)unlink(sock_path);

    LumeLocalMediaReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.socket_path = sock_path;
    rcfg.tile_id = 7u;
    rcfg.codec = LUME_CODEC_H264;
    rcfg.ring_slots = 4u;

    LumeLocalMediaReceiver *rx = NULL;
    CHECK(lume_local_media_receiver_create(&rcfg, &rx) == 0);

    D2RecvState st;
    memset(&st, 0, sizeof(st));
    pthread_mutex_init(&st.mu, NULL);
    pthread_cond_init(&st.cv, NULL);
    CHECK(lume_local_media_receiver_start_pts(rx, d2_sink_cb, &st) == 0);

    LumeVideoEgressConfig ecfg;
    memset(&ecfg, 0, sizeof(ecfg));
    ecfg.mode = LUME_VIDEO_EGRESS_LOCAL_SHM;
    ecfg.unix_socket_path = sock_path;
    ecfg.tile_id = 7u;
    ecfg.codec = LUME_CODEC_H264;
    ecfg.ring_slots = 4u;

    LumeVideoEgress *eg = NULL;
    CHECK(lume_stream_video_egress_open(&ecfg, &eg) == 0);

    const uint8_t h264_idr[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0, 0, 1, 0x68, 0xEE, 0, 0, 1, 0x65, 0x88};
    const uint8_t h264_p[]   = {0, 0, 0, 1, 0x41, 0x9A, 0xBB, 0xCC};

    CHECK(lume_stream_video_egress_send_au(eg, 1u, 1000100u, 2000000u, h264_idr, sizeof(h264_idr), true) == 0);
    CHECK(lume_stream_video_egress_send_au(eg, 2u, 1033433u, 2033333u, h264_p, sizeof(h264_p), false) == 0);

    uint64_t deadline = lume_stream_mono_ms() + 2000u;
    pthread_mutex_lock(&st.mu);
    while (st.count < 2u && lume_stream_mono_ms() < deadline) {
        pthread_mutex_unlock(&st.mu);
        lume_stream_sleep_ms(10u);
        pthread_mutex_lock(&st.mu);
    }
    uint32_t got = st.count;
    pthread_mutex_unlock(&st.mu);

    CHECK(got == 2u);
    CHECK(st.seqs[0] == 1u);
    CHECK(st.cap_ts[0] == 1000100u);
    CHECK(st.media_pts[0] == 2000000u);
    CHECK(st.lens[0] == sizeof(h264_idr));
    CHECK(st.first[0] == 0x67u);
    CHECK(st.seqs[1] == 2u);
    CHECK(st.media_pts[1] == 2033333u);

    /* Verify receiver -> sender IDR key request across D2 backplane. */
    lume_local_media_receiver_request_idr(rx, 7u, LUME_QOS_IDR_GAP, 2u);
    LumeVideoKeyRequest kr;
    memset(&kr, 0, sizeof(kr));
    CHECK(lume_stream_video_egress_poll_key_request(eg, &kr, 1500) == 1);
    CHECK(kr.tile_id == 7u);
    CHECK(kr.reason == LUME_QOS_IDR_GAP);
    CHECK(kr.attempt == 2u);

    LumeVideoEgressStats stats;
    lume_stream_video_egress_get_stats(eg, &stats);
    CHECK(stats.aus_sent == 2u);
    CHECK(stats.keyframes_sent == 1u);
    CHECK(stats.key_requests_received == 1u);

    lume_stream_video_egress_close(eg);
    lume_local_media_receiver_stop(rx);
    lume_local_media_receiver_destroy(rx);
    pthread_cond_destroy(&st.cv);
    pthread_mutex_destroy(&st.mu);
    (void)unlink(sock_path);
}

typedef struct Lau1Server {
    int listen_fd;
    uint16_t port;
    LumeAuHeader rx_hdr;
    uint8_t rx_payload[64];
    int rc;
} Lau1Server;

static void *lau1_tcp_server(void *arg) {
    Lau1Server *s = (Lau1Server *)arg;
    int cfd = accept(s->listen_fd, NULL, NULL);
    if (cfd < 0) {
        s->rc = -errno;
        return NULL;
    }
    uint8_t hdr_raw[LUME_AU_HEADER_BYTES];
    s->rc = lume_stream_read_exact(cfd, hdr_raw, sizeof(hdr_raw), 2000);
    if (s->rc == 0) {
        /* Validate exact wire compatibility using rtc/src/au_wire.c decoder! */
        s->rc = lume_au_header_decode(hdr_raw, sizeof(hdr_raw), &s->rx_hdr);
    }
    if (s->rc == 0 && s->rx_hdr.au_len <= sizeof(s->rx_payload)) {
        s->rc = lume_stream_read_exact(cfd, s->rx_payload, s->rx_hdr.au_len, 2000);
    }
    if (s->rc == 0) {
        /* Send back a 52-byte LAU1 KEY_REQUEST encoded by rtc/src/au_wire.c. */
        LumeAuHeader kh;
        memset(&kh, 0, sizeof(kh));
        kh.type = LUME_AU_PKT_KEY_REQUEST;
        kh.tile_id = s->rx_hdr.tile_id;
        kh.stream_id = s->rx_hdr.stream_id;
        kh.seq = s->rx_hdr.seq;
        kh.au_len = 8u;
        kh.frag_count = 1u;
        uint8_t kpkt[52];
        lume_au_header_encode(&kh, kpkt);
        lume_put_be32(kpkt + 44, LUME_QOS_IDR_RESUME);
        lume_put_be32(kpkt + 48, 3u);
        (void)lume_stream_write_all(cfd, kpkt, sizeof(kpkt));
    }
    close(cfd);
    return NULL;
}

static void test_lau1_tcp_fallback_loopback(void) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(lfd >= 0);
    int one = 1;
    (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    CHECK(inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr) == 1);
    sa.sin_port = 0;
    CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    CHECK(listen(lfd, 2) == 0);
    socklen_t slen = sizeof(sa);
    CHECK(getsockname(lfd, (struct sockaddr *)&sa, &slen) == 0);

    Lau1Server srv;
    memset(&srv, 0, sizeof(srv));
    srv.listen_fd = lfd;
    srv.port = ntohs(sa.sin_port);

    pthread_t th;
    CHECK(pthread_create(&th, NULL, lau1_tcp_server, &srv) == 0);

    LumeVideoEgressConfig ecfg;
    memset(&ecfg, 0, sizeof(ecfg));
    ecfg.mode = LUME_VIDEO_EGRESS_LAU1_TCP;
    ecfg.tcp_host = "127.0.0.1";
    ecfg.tcp_port = srv.port;
    ecfg.tile_id = 9u;
    ecfg.stream_id = 42u;
    ecfg.codec = LUME_CODEC_H265;

    LumeVideoEgress *eg = NULL;
    CHECK(lume_stream_video_egress_open(&ecfg, &eg) == 0);

    const uint8_t h265_idr[] = {0, 0, 0, 1, 0x26, 0x01, 0xAF, 0x55};
    CHECK(lume_stream_video_egress_send_au(eg, 11u, 555000u, 555000u, h265_idr, sizeof(h265_idr), true) == 0);

    LumeVideoKeyRequest kr;
    memset(&kr, 0, sizeof(kr));
    CHECK(lume_stream_video_egress_poll_key_request(eg, &kr, 2000) == 1);
    CHECK(kr.tile_id == 9u);
    CHECK(kr.reason == LUME_QOS_IDR_RESUME);
    CHECK(kr.attempt == 3u);

    pthread_join(th, NULL);
    CHECK(srv.rc == 0);
    CHECK(srv.rx_hdr.tile_id == 9u);
    CHECK(srv.rx_hdr.stream_id == 42u);
    CHECK(srv.rx_hdr.codec == LUME_CODEC_H265);
    CHECK(srv.rx_hdr.seq == 11u);
    CHECK(srv.rx_hdr.capture_ts_us == 555000u);
    CHECK((srv.rx_hdr.flags & LUME_AU_FLAG_KEY) != 0u);
    CHECK(srv.rx_hdr.au_len == sizeof(h265_idr));
    CHECK(memcmp(srv.rx_payload, h265_idr, sizeof(h265_idr)) == 0);

    lume_stream_video_egress_close(eg);
    close(lfd);
}

static void test_contract5_audio_laf1_and_bus_loopback(void) {
    /* 1. Verify drift-free 48 kHz PTS clock & Contract 5 frame validation. */
    LumeStreamAudioClock clk;
    lume_stream_audio_clock_reset(&clk);
    uint64_t t0 = lume_stream_audio_clock_next_pts_us(&clk, 1000000u, 480u); /* 10 ms */
    uint64_t t1 = lume_stream_audio_clock_next_pts_us(&clk, 1000000u, 480u);
    CHECK(t0 == 1000000u);
    CHECK(t1 == 1010000u);

    int16_t pcm_s16[480 * 2];
    for (size_t i = 0u; i < 480u; i++) {
        pcm_s16[2u * i] = 16384;
        pcm_s16[2u * i + 1u] = -16384;
    }

    LumeAudioFrame frame;
    CHECK(lume_stream_audio_build_frame(3u, LUME_AUDIO_CODEC_PCM_S16, t0,
                                        pcm_s16, sizeof(pcm_s16), 480u, &frame) == 0);

    /* Reject mismatched byte size or tile_id == 0. */
    CHECK(lume_stream_audio_build_frame(0u, LUME_AUDIO_CODEC_PCM_S16, t0,
                                        pcm_s16, sizeof(pcm_s16), 480u, &frame) != 0);
    CHECK(lume_stream_audio_build_frame(3u, LUME_AUDIO_CODEC_PCM_S16, t0,
                                        pcm_s16, sizeof(pcm_s16) - 2u, 480u, &frame) != 0);

    /* 2. Loopback LAF1 32-byte framed packet over AF_UNIX socketpair. */
    int sv[2] = {-1, -1};
#if defined(__linux__)
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
#else
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
#endif
    CHECK(lume_stream_audio_send_laf1(sv[0], &frame) == 0);

    LumeLaf1Header rx_hdr;
    uint8_t rx_buf[sizeof(pcm_s16)];
    CHECK(lume_stream_audio_recv_laf1(sv[1], &rx_hdr, rx_buf, sizeof(rx_buf)) == 0);
    CHECK(rx_hdr.magic == LUME_LAF1_MAGIC);
    CHECK(rx_hdr.version == 1u);
    CHECK(rx_hdr.codec == LUME_AUDIO_CODEC_PCM_S16);
    CHECK(rx_hdr.channels == LUME_AUDIO_CHANNELS);
    CHECK(rx_hdr.sample_rate_hz == LUME_AUDIO_SAMPLE_RATE);
    CHECK(rx_hdr.tile_id == 3u);
    CHECK(rx_hdr.frames == 480u);
    CHECK(rx_hdr.data_bytes == sizeof(pcm_s16));
    CHECK(rx_hdr.pts_us == t0);
    CHECK(memcmp(rx_buf, pcm_s16, sizeof(pcm_s16)) == 0);
    close(sv[0]);
    close(sv[1]);

    /* 3. Push received Contract 5 LumeAudioFrame directly into REAL box/audio LumeAudioBus! */
    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == 0);
    CHECK(lume_audio_bus_attach_tile(bus, 3u) == 0);
    CHECK(lume_audio_bus_set_focused_tile(bus, 3u) == 0);

    LumeAudioFrame rx_frame;
    CHECK(lume_stream_audio_build_frame(rx_hdr.tile_id, (LumeAudioCodec)rx_hdr.codec, rx_hdr.pts_us,
                                        rx_buf, rx_hdr.data_bytes, rx_hdr.frames, &rx_frame) == 0);
    size_t written = 0u;
    CHECK(lume_stream_audio_push_to_bus(bus, &rx_frame, &written) == 0);
    CHECK(written == 480u);

    /* Render timed stereo output from LumeAudioBus and confirm non-silent finite samples. */
    float rendered[480 * 2];
    size_t got_frames = lume_audio_bus_render_at_f32(bus, rendered, 480u, t0);
    CHECK(got_frames == 480u);
    float peak = 0.0f;
    for (size_t i = 0u; i < 480u * 2u; i++) {
        CHECK(isfinite(rendered[i]));
        float a = fabsf(rendered[i]);
        if (a > peak) peak = a;
    }
    CHECK(peak > 0.05f);

    lume_audio_bus_destroy(bus);
}

int main(void) {
    test_d2_local_media_transport_loopback();
    test_lau1_tcp_fallback_loopback();
    test_contract5_audio_laf1_and_bus_loopback();
    if (g_failures != 0) {
        fprintf(stderr, "test_media_egress: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_media_egress: OK\n");
    return 0;
}
