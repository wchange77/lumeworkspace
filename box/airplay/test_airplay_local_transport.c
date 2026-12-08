/* SPDX-License-Identifier: GPL-3.0-only */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lume_local_media_transport.h"
#include "lume_rtc_wire.h"
#include "airplay_local_transport.h"

/* Compile-time wire parity assertions between box/airplay and rtc/include/lume_local_media_transport.h */
_Static_assert(sizeof(lume_airplay_lmt_slot_hdr_t) == sizeof(LumeLocalMediaSlotHdr), "slot hdr size");
_Static_assert(sizeof(lume_airplay_lmt_msg_t) == sizeof(LumeLocalMediaMsg), "msg size");
_Static_assert(offsetof(lume_airplay_lmt_msg_t, capture_ts_us) == offsetof(LumeLocalMediaMsg, capture_ts_us), "capture_ts_us offset");
_Static_assert(offsetof(lume_airplay_lmt_msg_t, media_pts_us) == offsetof(LumeLocalMediaMsg, media_pts_us), "media_pts_us offset");
_Static_assert(offsetof(lume_airplay_lmt_msg_t, shm_offset) == offsetof(LumeLocalMediaMsg, shm_offset), "shm_offset offset");
_Static_assert(offsetof(lume_airplay_lmt_msg_t, expected_gen) == offsetof(LumeLocalMediaMsg, expected_gen), "expected_gen offset");
_Static_assert(LUME_AIRPLAY_LMT_MAGIC == LUME_LOCAL_MEDIA_MAGIC, "magic parity");
_Static_assert(LUME_AIRPLAY_LMT_CODEC_H264 == LUME_CODEC_H264, "h264 codec parity");
_Static_assert(LUME_AIRPLAY_LMT_CODEC_H265 == LUME_CODEC_H265, "h265 codec parity");

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    size_t count;
    uint64_t seqs[32];
    uint64_t cap_ts[32];
    uint64_t media_pts[32];
    size_t lens[32];
    uint8_t first_bytes[32][8];
} rx_record_t;

static int on_pts_au(void *ctx, uint64_t seq, uint64_t capture_ts_us,
                     uint64_t media_pts_us, const uint8_t *au, size_t len) {
    rx_record_t *rec = (rx_record_t *)ctx;
    pthread_mutex_lock(&rec->mu);
    if (rec->count < 32u) {
        size_t idx = rec->count++;
        rec->seqs[idx] = seq;
        rec->cap_ts[idx] = capture_ts_us;
        rec->media_pts[idx] = media_pts_us;
        rec->lens[idx] = len;
        size_t cpy = len < 8u ? len : 8u;
        memcpy(rec->first_bytes[idx], au, cpy);
    }
    pthread_cond_broadcast(&rec->cv);
    pthread_mutex_unlock(&rec->mu);
    return 0;
}

static bool wait_for_count(rx_record_t *rec, size_t target, int timeout_ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&rec->mu);
    while (rec->count < target) {
        if (pthread_cond_timedwait(&rec->cv, &rec->mu, &ts) == ETIMEDOUT) break;
    }
    bool ok = rec->count >= target;
    pthread_mutex_unlock(&rec->mu);
    return ok;
}

static void test_media_sock_cmd_parse(void) {
    char path[128];
    assert(lume_airplay_parse_media_sock_cmd("MEDIA_SOCK /var/run/airplay_media.sock\n", path, sizeof(path)));
    assert(strcmp(path, "/var/run/airplay_media.sock") == 0);
    assert(lume_airplay_parse_media_sock_cmd("MEDIA_SOCK -\r\n", path, sizeof(path)));
    assert(path[0] == '\0');
    assert(lume_airplay_parse_media_sock_cmd("MEDIA_SOCK\n", path, sizeof(path)));
    assert(path[0] == '\0');
    assert(!lume_airplay_parse_media_sock_cmd("PORT 1234\n", path, sizeof(path)));
}

static void test_d2_interop_with_rtc_receiver(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || tmp[0] == '\0') tmp = "/tmp";
    char sock_path[104];
    snprintf(sock_path, sizeof(sock_path), "%s/lume_ap_d2_%ld.sock", tmp, (long)getpid());
    (void)unlink(sock_path);

    LumeLocalMediaReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.socket_path = sock_path;
    rcfg.tile_id = 9001u;
    rcfg.codec = LUME_CODEC_ANY;
    rcfg.ring_slots = 4u;
    rcfg.max_au_bytes = 256u * 1024u;

    LumeLocalMediaReceiver *rx = NULL;
    assert(lume_local_media_receiver_create(&rcfg, &rx) == 0);

    rx_record_t rec;
    memset(&rec, 0, sizeof(rec));
    pthread_mutex_init(&rec.mu, NULL);
    pthread_cond_init(&rec.cv, NULL);
    assert(lume_local_media_receiver_start_pts(rx, on_pts_au, &rec) == 0);

    /* Connect AirPlay D2 sender -> rtc LumeLocalMediaReceiver */
    lume_airplay_lmt_sender_t tx;
    lume_airplay_lmt_init(&tx);
    assert(lume_airplay_lmt_connect(&tx, sock_path, 9001u, LUME_AIRPLAY_LMT_CODEC_H264, 4u, 256u * 1024u) == 0);
    assert(lume_airplay_lmt_is_connected(&tx));

    /* Send H.264 IDR + 2 P-frames with strictly decoupled capture_ts_us and media_pts_us. */
    const uint8_t idr[] = {0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 1, 0x68, 0xce, 0, 0, 0, 1, 0x65, 0x88, 0xaa};
    const uint8_t p1[]  = {0, 0, 0, 1, 0x41, 0x9a, 0x01, 0xbb};
    const uint8_t p2[]  = {0, 0, 0, 1, 0x41, 0x9a, 0x02, 0xcc};

    assert(lume_airplay_lmt_send_au(&tx, 1ull, 1000100ull, 990000ull,
                                    LUME_AIRPLAY_LMT_CODEC_H264, true, idr, sizeof(idr)) == 0);
    assert(lume_airplay_lmt_send_au(&tx, 2ull, 1016766ull, 1006666ull,
                                    LUME_AIRPLAY_LMT_CODEC_H264, false, p1, sizeof(p1)) == 0);
    assert(lume_airplay_lmt_send_au(&tx, 3ull, 1033433ull, 1023333ull,
                                    LUME_AIRPLAY_LMT_CODEC_H264, false, p2, sizeof(p2)) == 0);

    assert(wait_for_count(&rec, 3u, 2000));
    pthread_mutex_lock(&rec.mu);
    assert(rec.seqs[0] == 1ull && rec.cap_ts[0] == 1000100ull && rec.media_pts[0] == 990000ull);
    assert(rec.lens[0] == sizeof(idr) && memcmp(rec.first_bytes[0], idr, 8u) == 0);
    assert(rec.seqs[1] == 2ull && rec.cap_ts[1] == 1016766ull && rec.media_pts[1] == 1006666ull);
    assert(rec.seqs[2] == 3ull && rec.cap_ts[2] == 1033433ull && rec.media_pts[2] == 1023333ull);
    pthread_mutex_unlock(&rec.mu);

    /* Codec mismatch on live connection must fail cleanly with -EPROTOTYPE. */
    assert(lume_airplay_lmt_send_au(&tx, 4ull, 1050000ull, 1040000ull,
                                    LUME_AIRPLAY_LMT_CODEC_H265, true, idr, sizeof(idr)) == -EPROTOTYPE);

    /* Verify KEY_REQUEST roundtrip from rtc receiver -> AirPlay D2 sender! */
    lume_local_media_receiver_request_idr(rx, 9001u, 7u, 2u);
    int got_kr = 0;
    uint32_t reason = 0u, attempt = 0u;
    for (int i = 0; i < 40; i++) {
        got_kr = lume_airplay_lmt_poll_incoming(&tx, &reason, &attempt);
        if (got_kr == 1) break;
        struct timespec sl = {0, 10000000L};
        nanosleep(&sl, NULL);
    }
    assert(got_kr == 1 && reason == 7u && attempt == 2u);

    /* Reconnect with H.265 codec and verify delivery. */
    assert(lume_airplay_lmt_connect(&tx, sock_path, 9001u, LUME_AIRPLAY_LMT_CODEC_H265, 4u, 256u * 1024u) == 0);
    const uint8_t hevc_idr[] = {0, 0, 0, 1, (19u << 1), 0x01, 0x55, 0x66};
    assert(lume_airplay_lmt_send_au(&tx, 10ull, 2000100ull, 1995000ull,
                                    LUME_AIRPLAY_LMT_CODEC_H265, true, hevc_idr, sizeof(hevc_idr)) == 0);
    assert(wait_for_count(&rec, 4u, 2000));
    pthread_mutex_lock(&rec.mu);
    assert(rec.seqs[3] == 10ull && rec.cap_ts[3] == 2000100ull && rec.media_pts[3] == 1995000ull);
    pthread_mutex_unlock(&rec.mu);

    LumeLocalMediaReceiverStats st;
    lume_local_media_receiver_get_stats(rx, &st);
    assert(st.aus_received == 4u && st.aus_delivered == 4u && st.rejected_malformed == 0u);

    lume_airplay_lmt_close(&tx);
    assert(!lume_airplay_lmt_is_connected(&tx));
    lume_local_media_receiver_destroy(rx);
    pthread_cond_destroy(&rec.cv);
    pthread_mutex_destroy(&rec.mu);

    /* Unavailable socket returns negative -errno cleanly (LAU1 fallback trigger). */
    assert(lume_airplay_lmt_connect(&tx, sock_path, 9001u, LUME_AIRPLAY_LMT_CODEC_H264, 4u, 256u * 1024u) < 0);
    assert(!lume_airplay_lmt_is_connected(&tx));
}

int main(void) {
    test_media_sock_cmd_parse();
    test_d2_interop_with_rtc_receiver();
    printf("[PASS] box/airplay airplay_local_transport + rtc D2 interop tests\n");
    return 0;
}
