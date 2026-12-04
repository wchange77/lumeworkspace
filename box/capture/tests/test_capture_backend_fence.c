/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Capture backend, Contract 1 v0.3 FrameIngress, HDMI-RX hotplug renegotiation,
 * D2 Dual-Condition Reclamation Fence (BUS_EVICTED && RENDER_FRAMES_RELEASED)
 * multi-threaded race, and encoded H.264 egress (SOCK_SEQPACKET+memfd & LAU1 TCP) tests.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_au_receiver.h"
#include "lume_capture_backend.h"
#include "lume_frame_ingress.h"
#include "lume_local_media_transport.h"
#include "lume_rtc_wire.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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

static bool fd_is_open(int fd) {
    return fd >= 0 && fcntl(fd, F_GETFD) != -1;
}

static void sleep_us(uint64_t us) {
    struct timespec ts;
    ts.tv_sec = (time_t)(us / 1000000u);
    ts.tv_nsec = (long)((us % 1000000u) * 1000u);
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static void test_contract1_abi_and_dev_path_validation(void) {
    CHECK(LUME_FRAME_INGRESS_ABI_VERSION == 2u);
    CHECK(LUME_FRAME_POOL_MAX_IN_FLIGHT == 3u);
    CHECK(sizeof(LumeFrameDescriptor) == 104u);
    CHECK(offsetof(LumeFrameDescriptor, media_pts_us) == 96u);

    CHECK(lume_capture_validate_video_dev_path("/dev/video0"));
    CHECK(lume_capture_validate_video_dev_path("/dev/video12"));
    CHECK(!lume_capture_validate_video_dev_path(NULL));
    CHECK(!lume_capture_validate_video_dev_path("/dev/video"));
    CHECK(!lume_capture_validate_video_dev_path("/dev/video0;rm"));
    CHECK(!lume_capture_validate_video_dev_path("/dev/../dev/video0"));
    CHECK(!lume_capture_validate_video_dev_path("/dev/sda1"));
}

typedef struct SourceChangeRecorder {
    uint32_t count;
    LumeCaptureSourceChangeEvent last;
} SourceChangeRecorder;

static void record_source_change(void* ctx, const LumeCaptureSourceChangeEvent* ev) {
    SourceChangeRecorder* r = (SourceChangeRecorder*)ctx;
    r->count++;
    r->last = *ev;
}

static void test_virtual_capture_backpressure_and_hdmirx_hotplug(void) {
    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(7u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);

    SourceChangeRecorder scr = {0};
    LumeCaptureSessionConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.tile_id = 7u;
    cfg.backend = LUME_CAPTURE_BACKEND_VIRTUAL;
    cfg.width = 1920u;
    cfg.height = 1080u;
    cfg.buffer_count = 4u;
    cfg.pixfmt = LUME_CAPTURE_PIXFMT_NV12;
    cfg.on_source_change = record_source_change;
    cfg.on_source_change_ctx = &scr;

    LumeCaptureSession* sess = NULL;
    CHECK(lume_capture_session_create(&cfg, pool, &sess) == 0);
    CHECK(lume_capture_session_start(sess) == 0);

    /* Produce & consume 3 frames simultaneously (max in-flight = 3), checking decoupled PTS & mmap. */
    LumeFrameDescriptor descs[3];
    LumeFrameToken toks[3];
    for (unsigned i = 0u; i < 3u; ++i) {
        uint64_t pts = 500000000ULL + (uint64_t)(i + 1u) * 16667ULL;
        CHECK(lume_capture_virtual_produce_frame(sess, pts) == 0);
        CHECK(lume_frame_pool_consume_latest(pool, &descs[i], &toks[i]) == LUME_POOL_OK);
        CHECK(descs[i].tile_id == 7u);
        CHECK(descs[i].frame_seq == (uint64_t)(i + 1u));
        CHECK(descs[i].media_pts_us == pts);
        CHECK(descs[i].media_pts_us != descs[i].frame_seq);
        CHECK(descs[i].format == LUME_FMT_NV12);
        CHECK(descs[i].handle_kind == LUME_HANDLE_DMABUF_FD);
        CHECK(fd_is_open((int)descs[i].native_handle));

        void* map = mmap(NULL, sizeof(LumeCaptureVirtualFrameHeader), PROT_READ, MAP_SHARED,
                         (int)descs[i].native_handle, 0);
        CHECK(map != MAP_FAILED);
        if (map != MAP_FAILED) {
            LumeCaptureVirtualFrameHeader hdr;
            memcpy(&hdr, map, sizeof(hdr));
            CHECK(hdr.magic == LUME_CAPTURE_VIRTUAL_FRAME_MAGIC);
            CHECK(hdr.frame_seq == descs[i].frame_seq);
            CHECK(hdr.media_pts_us == pts);
            CHECK(hdr.width == 1920u && hdr.height == 1080u && hdr.generation == 1u);
            munmap(map, sizeof(LumeCaptureVirtualFrameHeader));
        }
    }

    /* All 3 pool slots are CONSUMED -> next produce MUST backpressure with -EAGAIN! */
    CHECK(lume_capture_virtual_produce_frame(sess, 600000000ULL) == -EAGAIN);

    /* HDMI-RX SOURCE_CHANGE while frames are in flight MUST return -EBUSY & keep fds open! */
    CHECK(lume_capture_virtual_trigger_source_change(sess, 3840u, 2160u, true) == -EBUSY);
    for (unsigned i = 0u; i < 3u; ++i) {
        CHECK(fd_is_open((int)descs[i].native_handle));
    }

    /* Release all 3 renderer frames -> SOURCE_CHANGE resolution renegotiation succeeds! */
    for (unsigned i = 0u; i < 3u; ++i) {
        CHECK(lume_frame_pool_release(pool, toks[i]) == LUME_POOL_OK);
    }

    int old_fd = (int)descs[0].native_handle;
    CHECK(lume_capture_virtual_trigger_source_change(sess, 3840u, 2160u, true) == 0);
    CHECK(scr.count == 1u);
    CHECK(scr.last.signal_present && scr.last.width == 3840u && scr.last.height == 2160u);
    CHECK(scr.last.generation == 2u);
    (void)old_fd;

    /* Next frame carries 3840x2160 generation 2. */
    CHECK(lume_capture_virtual_produce_frame(sess, 700000000ULL) == 0);
    LumeFrameDescriptor d4k;
    LumeFrameToken tok4k = LUME_FRAME_TOKEN_INVALID;
    CHECK(lume_frame_pool_consume_latest(pool, &d4k, &tok4k) == LUME_POOL_OK);
    CHECK(d4k.width == 3840u && d4k.height == 2160u);
    CHECK(lume_frame_pool_release(pool, tok4k) == LUME_POOL_OK);

    /* Simulate HDMI cable unplug -> signal_present=false, produce rejected with -EPIPE. */
    CHECK(lume_capture_virtual_trigger_source_change(sess, 0u, 0u, false) == 0);
    CHECK(scr.count == 2u && !scr.last.signal_present);
    CHECK(lume_capture_virtual_produce_frame(sess, 800000000ULL) == -EPIPE);

    /* Re-plug HDMI cable -> recovers to 1280x720. */
    CHECK(lume_capture_virtual_trigger_source_change(sess, 1280u, 720u, true) == 0);
    CHECK(scr.count == 3u && scr.last.signal_present && scr.last.width == 1280u && scr.last.height == 720u);

    lume_capture_session_mark_bus_evicted(sess);
    CHECK(lume_capture_session_destroy(sess) == 0);
    lume_frame_pool_destroy(pool);
}

typedef struct ReclaimProbe {
    LumeCaptureSession* sess;
    atomic_uint calls;
    atomic_uint last_tile_id;
    atomic_bool handles_closed_before_cb;
} ReclaimProbe;

static void on_session_reclaimed(void* ctx, uint32_t tile_id) {
    ReclaimProbe* p = (ReclaimProbe*)ctx;
    LumeCaptureStats st;
    if (lume_capture_session_get_stats(p->sess, &st) == 0) {
        bool clean = st.handles_closed && st.open_handles == 0u && st.buffers_in_flight == 0u;
        atomic_store(&p->handles_closed_before_cb, clean);
    }
    atomic_store(&p->last_tile_id, tile_id);
    atomic_fetch_add(&p->calls, 1u);
}

static void test_dual_fence_order_a_and_order_b(void) {
    /* --- Order A: BUS_EVICTED arrives FIRST while renderer still holds a frame --- */
    {
        LumeFramePool* pool = NULL;
        CHECK(lume_frame_pool_create(11u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
        ReclaimProbe probe = {0};
        LumeCaptureSessionConfig cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.tile_id = 11u;
        cfg.backend = LUME_CAPTURE_BACKEND_VIRTUAL;
        cfg.width = 1280u;
        cfg.height = 720u;
        cfg.pixfmt = LUME_CAPTURE_PIXFMT_RGBA8;
        cfg.on_reclaimed = on_session_reclaimed;
        cfg.on_reclaimed_ctx = &probe;

        LumeCaptureSession* sess = NULL;
        CHECK(lume_capture_session_create(&cfg, pool, &sess) == 0);
        probe.sess = sess;
        CHECK(lume_capture_session_start(sess) == 0);

        CHECK(lume_capture_virtual_produce_frame(sess, 123456ULL) == 0);
        LumeFrameDescriptor d;
        LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
        CHECK(lume_frame_pool_consume_latest(pool, &d, &tok) == LUME_POOL_OK);
        int held_fd = (int)d.native_handle;
        CHECK(fd_is_open(held_fd));

        /* Hub evicts tile while renderer still holds frame! */
        uint32_t mask = lume_capture_session_mark_bus_evicted(sess);
        CHECK(mask == LUME_TILE_FENCE_BUS_EVICTED);
        CHECK(lume_capture_session_try_reclaim(sess) == -EBUSY);
        CHECK(lume_capture_session_destroy(sess) == -EBUSY);
        CHECK(fd_is_open(held_fd)); /* Native handle MUST remain open for renderer! */
        CHECK(atomic_load(&probe.calls) == 0u);

        LumeCaptureStats st;
        CHECK(lume_capture_session_get_stats(sess, &st) == 0);
        CHECK(!st.handles_closed && st.open_handles == 4u && st.buffers_in_flight == 1u);

        /* Renderer finishes scanout and releases frame -> dual fence now satisfied! */
        CHECK(lume_frame_pool_release(pool, tok) == LUME_POOL_OK);
        CHECK(lume_capture_session_try_reclaim(sess) == 0);
        CHECK(atomic_load(&probe.calls) == 1u);
        CHECK(atomic_load(&probe.last_tile_id) == 11u);
        CHECK(atomic_load(&probe.handles_closed_before_cb));
        CHECK(!fd_is_open(held_fd)); /* Closed cleanly after both fences! */

        /* Double reclaim MUST return -EALREADY and never double-close/double-callback! */
        CHECK(lume_capture_session_try_reclaim(sess) == -EALREADY);
        CHECK(atomic_load(&probe.calls) == 1u);

        CHECK(lume_capture_session_destroy(sess) == 0);
        lume_frame_pool_destroy(pool);
    }

    /* --- Order B: RENDER_FRAMES_RELEASED arrives FIRST before BUS_EVICTED --- */
    {
        LumeFramePool* pool = NULL;
        CHECK(lume_frame_pool_create(12u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
        ReclaimProbe probe = {0};
        LumeCaptureSessionConfig cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.tile_id = 12u;
        cfg.backend = LUME_CAPTURE_BACKEND_VIRTUAL;
        cfg.width = 640u;
        cfg.height = 360u;
        cfg.pixfmt = LUME_CAPTURE_PIXFMT_NV12;
        cfg.on_reclaimed = on_session_reclaimed;
        cfg.on_reclaimed_ctx = &probe;

        LumeCaptureSession* sess = NULL;
        CHECK(lume_capture_session_create(&cfg, pool, &sess) == 0);
        probe.sess = sess;
        CHECK(lume_capture_session_start(sess) == 0);

        CHECK(lume_capture_virtual_produce_frame(sess, 222222ULL) == 0);
        LumeFrameDescriptor d;
        LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
        CHECK(lume_frame_pool_consume_latest(pool, &d, &tok) == LUME_POOL_OK);
        int fd = (int)d.native_handle;
        CHECK(lume_frame_pool_release(pool, tok) == LUME_POOL_OK);

        /* Renderer releases everything & marks RENDER_FRAMES_RELEASED before BUS_EVICTED. */
        uint32_t mask = lume_capture_session_mark_render_released(sess);
        CHECK(mask == LUME_TILE_FENCE_RENDER_FRAMES_RELEASED);
        CHECK(lume_capture_session_try_reclaim(sess) == -EBUSY);
        CHECK(lume_capture_session_destroy(sess) == -EBUSY);
        CHECK(fd_is_open(fd)); /* Still open because BUS_EVICTED has not arrived! */
        CHECK(atomic_load(&probe.calls) == 0u);

        /* Now BUS_EVICTED arrives -> reclaim succeeds once! */
        CHECK(lume_capture_session_mark_bus_evicted(sess) == LUME_TILE_FENCE_ALL);
        CHECK(lume_capture_session_try_reclaim(sess) == 0);
        CHECK(atomic_load(&probe.calls) == 1u);
        CHECK(atomic_load(&probe.handles_closed_before_cb));
        CHECK(!fd_is_open(fd));
        CHECK(lume_capture_session_try_reclaim(sess) == -EALREADY);

        CHECK(lume_capture_session_destroy(sess) == 0);
        lume_frame_pool_destroy(pool);
    }
}

typedef struct MtFenceArgs {
    LumeCaptureSession* sess;
    LumeFramePool* pool;
    LumeFrameToken tok;
    int held_fd;
    int role;
    atomic_uint* wins;
    atomic_bool* fd_valid_while_held;
} MtFenceArgs;

static void* mt_fence_worker(void* arg) {
    MtFenceArgs* a = (MtFenceArgs*)arg;
    if (a->role == 0) {
        lume_capture_session_mark_bus_evicted(a->sess);
    } else if (a->role == 1) {
        sleep_us(200u);
        /* Native handle MUST still be open right before renderer releases it! */
        if (!fd_is_open(a->held_fd)) {
            atomic_store(a->fd_valid_while_held, false);
        }
        (void)lume_frame_pool_release(a->pool, a->tok);
        (void)lume_capture_session_mark_render_released(a->sess);
    }

    for (unsigned i = 0u; i < 32u; ++i) {
        int rc = lume_capture_session_try_reclaim(a->sess);
        if (rc == 0) {
            atomic_fetch_add(a->wins, 1u);
        } else {
            CHECK(rc == -EBUSY || rc == -EALREADY);
        }
        if (rc == -EBUSY) {
            sleep_us(50u);
        }
    }
    return NULL;
}

static void test_dual_fence_multithreaded_race(void) {
    for (unsigned iter = 0u; iter < 50u; ++iter) {
        LumeFramePool* pool = NULL;
        CHECK(lume_frame_pool_create(100u + iter, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
        ReclaimProbe probe = {0};
        LumeCaptureSessionConfig cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.tile_id = 100u + iter;
        cfg.backend = LUME_CAPTURE_BACKEND_VIRTUAL;
        cfg.width = 640u;
        cfg.height = 360u;
        cfg.pixfmt = LUME_CAPTURE_PIXFMT_NV12;
        cfg.on_reclaimed = on_session_reclaimed;
        cfg.on_reclaimed_ctx = &probe;

        LumeCaptureSession* sess = NULL;
        CHECK(lume_capture_session_create(&cfg, pool, &sess) == 0);
        probe.sess = sess;
        CHECK(lume_capture_session_start(sess) == 0);
        CHECK(lume_capture_virtual_produce_frame(sess, 900000ULL + iter) == 0);

        LumeFrameDescriptor d;
        LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
        CHECK(lume_frame_pool_consume_latest(pool, &d, &tok) == LUME_POOL_OK);

        atomic_uint wins = 0u;
        atomic_bool fd_ok = true;
        pthread_t th[4];
        MtFenceArgs args[4];
        for (int i = 0; i < 4; ++i) {
            args[i] = (MtFenceArgs){
                .sess = sess,
                .pool = pool,
                .tok = tok,
                .held_fd = (int)d.native_handle,
                .role = i,
                .wins = &wins,
                .fd_valid_while_held = &fd_ok,
            };
            CHECK(pthread_create(&th[i], NULL, mt_fence_worker, &args[i]) == 0);
        }
        for (int i = 0; i < 4; ++i) {
            pthread_join(th[i], NULL);
        }

        int final_rc = lume_capture_session_try_reclaim(sess);
        if (final_rc == 0) {
            atomic_fetch_add(&wins, 1u);
        } else {
            CHECK(final_rc == -EALREADY);
        }
        CHECK(atomic_load(&fd_ok));
        CHECK(atomic_load(&wins) == 1u);
        CHECK(atomic_load(&probe.calls) == 1u);
        CHECK(atomic_load(&probe.handles_closed_before_cb));
        CHECK(lume_capture_session_destroy(sess) == 0);
        lume_frame_pool_destroy(pool);
    }
}

typedef struct LocalRxCapture {
    pthread_mutex_t mu;
    uint32_t count;
    uint64_t last_pts;
    uint64_t last_cap_ts;
    size_t last_len;
    uint8_t last_au[64];
} LocalRxCapture;

static int on_local_rx_au(void* ctx,
                          uint64_t seq,
                          uint64_t capture_ts_us,
                          uint64_t media_pts_us,
                          const uint8_t* au,
                          size_t len) {
    (void)seq;
    LocalRxCapture* c = (LocalRxCapture*)ctx;
    pthread_mutex_lock(&c->mu);
    c->count++;
    c->last_cap_ts = capture_ts_us;
    c->last_pts = media_pts_us;
    c->last_len = len < sizeof(c->last_au) ? len : sizeof(c->last_au);
    memcpy(c->last_au, au, c->last_len);
    pthread_mutex_unlock(&c->mu);
    return 0;
}

static void test_encoded_egress_local_shm_and_lau1_tcp(void) {
    static const uint8_t k_h264_idr[] = {
        0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28,
        0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80,
        0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21
    };

    /* 1. D2 SOCK_SEQPACKET+memfd (macOS: SOCK_STREAM+shm) encoded H.264 egress */
    char sock_path[128];
    (void)snprintf(sock_path, sizeof(sock_path), "/tmp/lcap_local_%u.sock", (unsigned)getpid());
    (void)unlink(sock_path);

    LumeLocalMediaReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.socket_path = sock_path;
    rcfg.tile_id = 31u;
    rcfg.codec = LUME_CODEC_H264;
    LumeLocalMediaReceiver* rx = NULL;
    CHECK(lume_local_media_receiver_create(&rcfg, &rx) == 0);

    LocalRxCapture rxcap;
    memset(&rxcap, 0, sizeof(rxcap));
    pthread_mutex_init(&rxcap.mu, NULL);
    CHECK(lume_local_media_receiver_start_pts(rx, on_local_rx_au, &rxcap) == 0);

    LumeCaptureSessionConfig scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.tile_id = 31u;
    scfg.backend = LUME_CAPTURE_BACKEND_VIRTUAL;
    scfg.pixfmt = LUME_CAPTURE_PIXFMT_H264;
    scfg.local_media_unix_path = sock_path;

    LumeCaptureSession* sess = NULL;
    CHECK(lume_capture_session_create(&scfg, NULL, &sess) == 0);
    CHECK(lume_capture_session_start(sess) == 0);

    LumeCaptureStats st;
    CHECK(lume_capture_session_get_stats(sess, &st) == 0);
    CHECK(st.active_egress == LUME_CAPTURE_EGRESS_LOCAL_SHM);

    CHECK(lume_capture_virtual_produce_h264_au(sess, k_h264_idr, sizeof(k_h264_idr),
                                               1000001ULL, 999888777ULL, true) == 0);

    for (unsigned wait = 0u; wait < 200u; ++wait) {
        pthread_mutex_lock(&rxcap.mu);
        uint32_t cnt = rxcap.count;
        pthread_mutex_unlock(&rxcap.mu);
        if (cnt >= 1u) {
            break;
        }
        sleep_us(2000u);
    }

    pthread_mutex_lock(&rxcap.mu);
    CHECK(rxcap.count == 1u);
    CHECK(rxcap.last_cap_ts == 1000001ULL);
    CHECK(rxcap.last_pts == 999888777ULL);
    CHECK(rxcap.last_len == sizeof(k_h264_idr));
    CHECK(memcmp(rxcap.last_au, k_h264_idr, sizeof(k_h264_idr)) == 0);
    pthread_mutex_unlock(&rxcap.mu);

    lume_capture_session_mark_bus_evicted(sess);
    CHECK(lume_capture_session_destroy(sess) == 0);
    lume_local_media_receiver_destroy(rx);
    pthread_mutex_destroy(&rxcap.mu);
    (void)unlink(sock_path);

    /* 2. Automatic LAU1 TCP fallback when Unix socket is unavailable */
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(lfd >= 0);
    int one = 1;
    (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0u;
    CHECK(bind(lfd, (struct sockaddr*)&sin, sizeof(sin)) == 0);
    CHECK(listen(lfd, 2) == 0);
    socklen_t slen = sizeof(sin);
    CHECK(getsockname(lfd, (struct sockaddr*)&sin, &slen) == 0);
    uint16_t port = ntohs(sin.sin_port);

    LumeCaptureSessionConfig fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    fcfg.tile_id = 32u;
    fcfg.backend = LUME_CAPTURE_BACKEND_VIRTUAL;
    fcfg.pixfmt = LUME_CAPTURE_PIXFMT_H264;
    fcfg.local_media_unix_path = "/tmp/lcap_nonexistent_fallback_test.sock";
    fcfg.lau1_tcp_host = "127.0.0.1";
    fcfg.lau1_tcp_port = port;
    fcfg.lau1_stream_id = 0x55667788u;

    LumeCaptureSession* fsess = NULL;
    CHECK(lume_capture_session_create(&fcfg, NULL, &fsess) == 0);
    CHECK(lume_capture_session_start(fsess) == 0);
    CHECK(lume_capture_session_get_stats(fsess, &st) == 0);
    CHECK(st.active_egress == LUME_CAPTURE_EGRESS_LAU1_TCP);

    int cfd = accept(lfd, NULL, NULL);
    CHECK(cfd >= 0);

    CHECK(lume_capture_virtual_produce_h264_au(fsess, k_h264_idr, sizeof(k_h264_idr),
                                               424242ULL, 777777ULL, true) == 0);

    uint8_t wire[LUME_AU_HEADER_BYTES + sizeof(k_h264_idr)];
    size_t got = 0u;
    while (got < sizeof(wire)) {
        ssize_t n = recv(cfd, wire + got, sizeof(wire) - got, 0);
        CHECK(n > 0);
        if (n <= 0) {
            break;
        }
        got += (size_t)n;
    }
    LumeAuHeader hdr;
    CHECK(lume_au_header_decode(wire, LUME_AU_HEADER_BYTES, &hdr) == 0);
    CHECK(hdr.tile_id == 32u && hdr.stream_id == 0x55667788u && hdr.codec == LUME_CODEC_H264);
    CHECK(hdr.au_len == sizeof(k_h264_idr) && (hdr.flags & LUME_AU_FLAG_KEY) != 0u);
    CHECK(memcmp(wire + LUME_AU_HEADER_BYTES, k_h264_idr, sizeof(k_h264_idr)) == 0);

    close(cfd);
    close(lfd);
    lume_capture_session_mark_bus_evicted(fsess);
    CHECK(lume_capture_session_destroy(fsess) == 0);
}

/* ---- P0/P1/P2 Audit Regression Tests ---- */

typedef struct SlowReclaimCtx {
    LumeCaptureSession* sess;
    atomic_bool in_callback;
    atomic_bool allow_return;
    atomic_uint destroy_busy_observed;
    atomic_uint cb_calls;
} SlowReclaimCtx;

static void slow_on_reclaimed(void* ctx, uint32_t tile_id) {
    (void)tile_id;
    SlowReclaimCtx* c = (SlowReclaimCtx*)ctx;
    atomic_store(&c->in_callback, true);
    /* Wait briefly for destroy() probe thread to observe -EBUSY during reclaim_in_progress. */
    for (unsigned i = 0u; i < 500u && !atomic_load(&c->allow_return); ++i) {
        sleep_us(200u);
    }
    atomic_fetch_add(&c->cb_calls, 1u);
}

static void fast_on_reclaimed(void* ctx, uint32_t tile_id) {
    (void)tile_id;
    atomic_uint* calls = (atomic_uint*)ctx;
    atomic_fetch_add(calls, 1u);
}

typedef struct DestroyRaceArg {
    LumeCaptureSession* sess;
    SlowReclaimCtx* sctx;
    LumeFramePool* pool;
    LumeFrameToken tok;
    unsigned iter;
    int role;
} DestroyRaceArg;

static void* destroy_race_worker(void* arg) {
    DestroyRaceArg* a = (DestroyRaceArg*)arg;
    if (a->role == 0) {
        /* Evictor + reclaimer (sole thread calling try_reclaim in sub-test 1a) */
        lume_capture_session_mark_bus_evicted(a->sess);
        for (unsigned i = 0u; i < 2000u; ++i) {
            int rc = lume_capture_session_try_reclaim(a->sess);
            if (rc == 0 || rc == -EALREADY) {
                break;
            }
            sleep_us(100u);
        }
    } else if (a->role == 1) {
        /* Renderer releasing frame concurrently */
        sleep_us(300u);
        (void)lume_frame_pool_release(a->pool, a->tok);
    } else {
        /* Wait until role 0 enters slow_on_reclaimed (reclaim_in_progress == true),
         * then hammer destroy() and assert -EBUSY on every attempt (never UAF!). */
        while (!atomic_load(&a->sctx->in_callback)) {
            sleep_us(50u);
        }
        for (unsigned i = 0u; i < 5u; ++i) {
            int mid_rc = lume_capture_session_destroy(a->sess);
            CHECK(mid_rc == -EBUSY);
            if (mid_rc == -EBUSY) {
                atomic_fetch_add(&a->sctx->destroy_busy_observed, 1u);
            }
        }
        atomic_store(&a->sctx->allow_return, true);
    }
    return NULL;
}

static void* full_destroy_race_worker(void* arg) {
    DestroyRaceArg* a = (DestroyRaceArg*)arg;
    if (a->role == 0) {
        /* Evictor: sets BUS_EVICTED and never touches sess afterward. */
        sleep_us((a->iter % 3u) * 100u);
        lume_capture_session_mark_bus_evicted(a->sess);
    } else if (a->role == 1) {
        /* Renderer: releases last in-flight frame (invokes release_cb) and stops. */
        sleep_us(((a->iter + 1u) % 3u) * 100u);
        (void)lume_frame_pool_release(a->pool, a->tok);
    } else {
        /* Destroyer: races destroy() concurrently with mark_bus_evicted() and release_cb()
         * until destroy() legally claims reclaim and frees sess with zero UAF / mutex UB. */
        for (unsigned i = 0u; i < 5000u; ++i) {
            int rc = lume_capture_session_destroy(a->sess);
            if (rc == 0) {
                return NULL;
            }
            CHECK(rc == -EBUSY);
            sleep_us(50u);
        }
        CHECK(0 && "destroy() did not complete within timeout");
    }
    return NULL;
}

typedef struct SourceChangeRaceArg {
    LumeCaptureSession* sess;
    int role;
} SourceChangeRaceArg;

static void* source_change_evict_worker(void* arg) {
    SourceChangeRaceArg* a = (SourceChangeRaceArg*)arg;
    if (a->role == 0) {
        int rc = lume_capture_virtual_trigger_source_change(a->sess, 1280u, 720u, true);
        CHECK(rc == 0 || rc == -EPIPE || rc == -EBUSY);
    } else {
        sleep_us(50u);
        lume_capture_session_mark_bus_evicted(a->sess);
    }
    return NULL;
}

static void test_audit_regressions_p0_p1_p2(void) {
    /* 1a. P0 #1: destroy() MUST return -EBUSY while frames are in flight AND while finish_destroy runs */
    for (unsigned iter = 0u; iter < 20u; ++iter) {
        LumeFramePool* pool = NULL;
        CHECK(lume_frame_pool_create(300u + iter, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
        SlowReclaimCtx sctx;
        memset(&sctx, 0, sizeof(sctx));
        LumeCaptureSessionConfig cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.tile_id = 300u + iter;
        cfg.backend = LUME_CAPTURE_BACKEND_VIRTUAL;
        cfg.width = 640u;
        cfg.height = 360u;
        cfg.pixfmt = LUME_CAPTURE_PIXFMT_NV12;
        cfg.on_reclaimed = slow_on_reclaimed;
        cfg.on_reclaimed_ctx = &sctx;

        LumeCaptureSession* sess = NULL;
        CHECK(lume_capture_session_create(&cfg, pool, &sess) == 0);
        sctx.sess = sess;
        CHECK(lume_capture_session_start(sess) == 0);
        CHECK(lume_capture_virtual_produce_frame(sess, 1000u + iter) == 0);
        LumeFrameDescriptor d;
        LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
        CHECK(lume_frame_pool_consume_latest(pool, &d, &tok) == LUME_POOL_OK);

        /* While renderer holds a frame in flight, destroy() MUST fail with -EBUSY. */
        CHECK(lume_capture_session_destroy(sess) == -EBUSY);

        pthread_t th[3];
        DestroyRaceArg args[3];
        for (int i = 0; i < 3; ++i) {
            args[i] = (DestroyRaceArg){
                .sess = sess, .sctx = &sctx, .pool = pool, .tok = tok, .iter = iter, .role = i
            };
            CHECK(pthread_create(&th[i], NULL, destroy_race_worker, &args[i]) == 0);
        }
        for (int i = 0; i < 3; ++i) {
            pthread_join(th[i], NULL);
        }

        CHECK(atomic_load(&sctx.cb_calls) == 1u);
        CHECK(atomic_load(&sctx.destroy_busy_observed) == 5u);
        CHECK(lume_capture_session_destroy(sess) == 0);
        lume_frame_pool_destroy(pool);
    }

    /* 1b. P0 #1: Full concurrent race of mark_bus_evicted() + release_cb() + destroy() */
    for (unsigned iter = 0u; iter < 40u; ++iter) {
        LumeFramePool* pool = NULL;
        CHECK(lume_frame_pool_create(340u + iter, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
        atomic_uint cb_calls = 0u;
        LumeCaptureSessionConfig cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.tile_id = 340u + iter;
        cfg.backend = LUME_CAPTURE_BACKEND_VIRTUAL;
        cfg.width = 640u;
        cfg.height = 360u;
        cfg.pixfmt = LUME_CAPTURE_PIXFMT_NV12;
        cfg.on_reclaimed = fast_on_reclaimed;
        cfg.on_reclaimed_ctx = &cb_calls;

        LumeCaptureSession* sess = NULL;
        CHECK(lume_capture_session_create(&cfg, pool, &sess) == 0);
        CHECK(lume_capture_session_start(sess) == 0);
        CHECK(lume_capture_virtual_produce_frame(sess, 2000u + iter) == 0);
        LumeFrameDescriptor d;
        LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
        CHECK(lume_frame_pool_consume_latest(pool, &d, &tok) == LUME_POOL_OK);

        pthread_t th[3];
        DestroyRaceArg args[3];
        for (int i = 0; i < 3; ++i) {
            args[i] = (DestroyRaceArg){
                .sess = sess, .sctx = NULL, .pool = pool, .tok = tok, .iter = iter, .role = i
            };
            CHECK(pthread_create(&th[i], NULL, full_destroy_race_worker, &args[i]) == 0);
        }
        for (int i = 0; i < 3; ++i) {
            pthread_join(th[i], NULL);
        }
        CHECK(atomic_load(&cb_calls) == 1u);
        lume_frame_pool_destroy(pool);
    }

    /* 2. P0 #2 & P2 #13: Dimension bounds (<=8192, even NV12/YUYV) and pixfmt validation */
    {
        LumeFramePool* pool = NULL;
        CHECK(lume_frame_pool_create(400u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
        LumeCaptureSession* bad = NULL;
        LumeCaptureSessionConfig cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.tile_id = 400u;
        cfg.backend = LUME_CAPTURE_BACKEND_VIRTUAL;

        /* Odd height for NV12 rejected */
        cfg.width = 1920u; cfg.height = 1081u; cfg.pixfmt = LUME_CAPTURE_PIXFMT_NV12;
        CHECK(lume_capture_session_create(&cfg, pool, &bad) == -EINVAL && bad == NULL);
        /* Odd width for YUYV rejected */
        cfg.width = 1921u; cfg.height = 1080u; cfg.pixfmt = LUME_CAPTURE_PIXFMT_YUYV;
        CHECK(lume_capture_session_create(&cfg, pool, &bad) == -EINVAL && bad == NULL);
        /* Oversize > 8192 rejected */
        cfg.width = 8194u; cfg.height = 1080u; cfg.pixfmt = LUME_CAPTURE_PIXFMT_NV12;
        CHECK(lume_capture_session_create(&cfg, pool, &bad) == -EINVAL && bad == NULL);
        /* Invalid pixfmt enum rejected */
        cfg.width = 1920u; cfg.height = 1080u; cfg.pixfmt = (LumeCapturePixFmt)99;
        CHECK(lume_capture_session_create(&cfg, pool, &bad) == -EINVAL && bad == NULL);

        /* Valid NV12 session rejects odd/oversize SOURCE_CHANGE */
        cfg.width = 1920u; cfg.height = 1080u; cfg.pixfmt = LUME_CAPTURE_PIXFMT_NV12;
        LumeCaptureSession* sess = NULL;
        CHECK(lume_capture_session_create(&cfg, pool, &sess) == 0);
        CHECK(lume_capture_session_start(sess) == 0);
        CHECK(lume_capture_virtual_trigger_source_change(sess, 1920u, 1081u, true) == -EINVAL);
        CHECK(lume_capture_virtual_trigger_source_change(sess, 9000u, 1080u, true) == -EINVAL);

        /* P1 #5: Failed submit while paused/evicted must rollback cleanly & set fence */
        CHECK(lume_frame_pool_pause(pool, NULL) == LUME_POOL_OK);
        CHECK(lume_capture_virtual_produce_frame(sess, 5555u) == -EPIPE);
        lume_capture_session_mark_bus_evicted(sess);
        CHECK(lume_capture_session_try_reclaim(sess) == 0);
        CHECK(lume_capture_session_destroy(sess) == 0);
        lume_frame_pool_destroy(pool);
    }

    /* 3. P1 #4: Concurrent SOURCE_CHANGE vs BUS_EVICTED TOCTOU race */
    for (unsigned iter = 0u; iter < 20u; ++iter) {
        LumeFramePool* pool = NULL;
        CHECK(lume_frame_pool_create(450u + iter, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
        LumeCaptureSessionConfig cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.tile_id = 450u + iter;
        cfg.backend = LUME_CAPTURE_BACKEND_VIRTUAL;
        cfg.width = 1920u;
        cfg.height = 1080u;
        cfg.pixfmt = LUME_CAPTURE_PIXFMT_NV12;

        LumeCaptureSession* sess = NULL;
        CHECK(lume_capture_session_create(&cfg, pool, &sess) == 0);
        CHECK(lume_capture_session_start(sess) == 0);
        CHECK(lume_capture_virtual_produce_frame(sess, 7777u) == 0);

        pthread_t th[2];
        SourceChangeRaceArg args[2] = {{sess, 0}, {sess, 1}};
        CHECK(pthread_create(&th[0], NULL, source_change_evict_worker, &args[0]) == 0);
        CHECK(pthread_create(&th[1], NULL, source_change_evict_worker, &args[1]) == 0);
        pthread_join(th[0], NULL);
        pthread_join(th[1], NULL);

        /* Post-eviction SOURCE_CHANGE MUST return -EPIPE and allocate zero handles. */
        CHECK(lume_capture_virtual_trigger_source_change(sess, 640u, 360u, true) == -EPIPE);
        CHECK(lume_capture_session_try_reclaim(sess) == 0);
        LumeCaptureStats st;
        CHECK(lume_capture_session_get_stats(sess, &st) == 0);
        CHECK(st.open_handles == 0u && st.handles_closed);
        CHECK(lume_capture_session_destroy(sess) == 0);
        lume_frame_pool_destroy(pool);
    }
}

int main(void) {
    test_contract1_abi_and_dev_path_validation();
    test_virtual_capture_backpressure_and_hdmirx_hotplug();
    test_dual_fence_order_a_and_order_b();
    test_dual_fence_multithreaded_race();
    test_encoded_egress_local_shm_and_lau1_tcp();
    test_audit_regressions_p0_p1_p2();

    if (g_failures != 0) {
        fprintf(stderr, "test_capture_backend_fence: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_capture_backend_fence: ALL PASSED\n");
    return 0;
}
