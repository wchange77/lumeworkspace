/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Virtual-hardware box/capture pipeline feeder & verifier linked directly against
 * box/capture's liblume_capture.a (zero duplicated protocol code).
 *
 * Modes:
 *   --synthetic-h264 <FILE.h264> --unix-sock <SOCK>
 *       Splits an ffmpeg-generated Annex-B H.264 stream into access units,
 *       pushes them through LUME_CAPTURE_BACKEND_VIRTUAL -> AF_UNIX SOCK_SEQPACKET
 *       + memfd (LumeLocalMediaReceiver), verifies intact payload/PTS delivery,
 *       and exercises raw NV12 HDMI-RX hotplug + D2 dual-fence reclamation.
 *   --v4l2 <DEV_PATH> --width W --height H --frames N
 *       Opens a real Linux V4L2 device (e.g. v4l2loopback /dev/video42 fed by
 *       ffmpeg YUYV) via LUME_CAPTURE_BACKEND_V4L2_UVC, consumes N live NV12
 *       frames from LumeFramePool, verifies non-uniform Y pixels + monotonic PTS,
 *       and proves D2 dual-fence reclamation (BUS_EVICTED && RENDER_FRAMES_RELEASED).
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

#include "lume_capture_backend.h"
#include "lume_capture_esp_hid.h"
#include "lume_frame_ingress.h"
#include "lume_local_media_transport.h"
#include "lume_rtc_wire.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static void sleep_ms(unsigned ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

typedef struct AuSinkRecorder {
    pthread_mutex_t mu;
    size_t count;
    size_t total_bytes;
    uint64_t last_pts_us;
    bool pts_monotonic;
} AuSinkRecorder;

static int on_local_media_au(void* ctx,
                             uint64_t seq,
                             uint64_t capture_ts_us,
                             uint64_t media_pts_us,
                             const uint8_t* au,
                             size_t len) {
    (void)seq;
    (void)capture_ts_us;
    AuSinkRecorder* rec = (AuSinkRecorder*)ctx;
    if (!au || len < 4u) {
        return -EINVAL;
    }
    pthread_mutex_lock(&rec->mu);
    if (rec->count > 0u && media_pts_us <= rec->last_pts_us) {
        rec->pts_monotonic = false;
    }
    rec->last_pts_us = media_pts_us;
    rec->total_bytes += len;
    rec->count++;
    pthread_mutex_unlock(&rec->mu);
    return 0;
}

typedef struct AuSlice {
    size_t off;
    size_t len;
    bool is_key;
} AuSlice;

static size_t find_next_start_code(const uint8_t* data, size_t len, size_t from, size_t* sc_len) {
    for (size_t i = from; i + 3u < len; ++i) {
        if (data[i] == 0u && data[i + 1u] == 0u) {
            if (data[i + 2u] == 1u) {
                *sc_len = 3u;
                return i;
            }
            if (data[i + 2u] == 0u && data[i + 3u] == 1u) {
                *sc_len = 4u;
                return i;
            }
        }
    }
    *sc_len = 0u;
    return len;
}

/* Splits a flat Annex-B H.264 bitstream into access units (grouping SPS/PPS/AUD with the
 * following IDR or non-IDR VCL slice). */
static size_t split_annexb_aus(const uint8_t* data, size_t len, AuSlice* out, size_t cap) {
    size_t count = 0u;
    size_t sc_len = 0u;
    size_t pos = find_next_start_code(data, len, 0u, &sc_len);
    size_t au_start = pos;
    bool au_has_vcl = false;
    bool au_is_key = false;

    while (pos < len && count < cap) {
        size_t nal_hdr = pos + sc_len;
        if (nal_hdr >= len) {
            break;
        }
        uint8_t nal_type = (uint8_t)(data[nal_hdr] & 0x1Fu);
        bool is_vcl = (nal_type >= 1u && nal_type <= 5u);
        bool starts_new_au = au_has_vcl && (nal_type == 9u || nal_type == 7u || nal_type == 8u ||
                                            nal_type == 5u || nal_type == 1u);
        if (starts_new_au && pos > au_start) {
            out[count].off = au_start;
            out[count].len = pos - au_start;
            out[count].is_key = au_is_key;
            count++;
            au_start = pos;
            au_has_vcl = false;
            au_is_key = false;
        }
        if (is_vcl) {
            au_has_vcl = true;
            if (nal_type == 5u) {
                au_is_key = true;
            }
        }
        pos = find_next_start_code(data, len, nal_hdr + 1u, &sc_len);
    }

    if (au_has_vcl && len > au_start && count < cap) {
        out[count].off = au_start;
        out[count].len = len - au_start;
        out[count].is_key = au_is_key;
        count++;
    }
    return count;
}

static int run_synthetic_h264(const char* h264_path, const char* unix_sock) {
    FILE* f = fopen(h264_path, "rb");
    if (!f) {
        fprintf(stderr, "failed to open %s: %s\n", h264_path, strerror(errno));
        return 1;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return 1;
    }
    long fsz = ftell(f);
    if (fsz <= 0 || fsz > 16 * 1024 * 1024) {
        fprintf(stderr, "invalid H.264 stream size %ld\n", fsz);
        fclose(f);
        return 1;
    }
    rewind(f);
    uint8_t* raw = (uint8_t*)malloc((size_t)fsz);
    if (!raw || fread(raw, 1u, (size_t)fsz, f) != (size_t)fsz) {
        free(raw);
        fclose(f);
        return 1;
    }
    fclose(f);

    AuSlice aus[128];
    size_t au_count = split_annexb_aus(raw, (size_t)fsz, aus, 128u);
    if (au_count < 3u) {
        fprintf(stderr, "expected >=3 Annex-B AUs in %s, found %zu\n", h264_path, au_count);
        free(raw);
        return 1;
    }

    (void)unlink(unix_sock);
    LumeLocalMediaReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.socket_path = unix_sock;
    rcfg.tile_id = 5u;
    rcfg.codec = LUME_CODEC_H264;
    rcfg.ring_slots = 8u;
    rcfg.max_au_bytes = 512u * 1024u;

    LumeLocalMediaReceiver* rx = NULL;
    if (lume_local_media_receiver_create(&rcfg, &rx) != 0) {
        fprintf(stderr, "receiver create failed\n");
        free(raw);
        return 1;
    }

    AuSinkRecorder sink;
    memset(&sink, 0, sizeof(sink));
    pthread_mutex_init(&sink.mu, NULL);
    sink.pts_monotonic = true;

    if (lume_local_media_receiver_start_pts(rx, on_local_media_au, &sink) != 0) {
        fprintf(stderr, "receiver start failed\n");
        lume_local_media_receiver_destroy(rx);
        pthread_mutex_destroy(&sink.mu);
        free(raw);
        return 1;
    }

    LumeCaptureSessionConfig scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.tile_id = 5u;
    scfg.backend = LUME_CAPTURE_BACKEND_VIRTUAL;
    scfg.width = 640u;
    scfg.height = 360u;
    scfg.pixfmt = LUME_CAPTURE_PIXFMT_H264;
    scfg.local_media_unix_path = unix_sock;

    LumeCaptureSession* sess = NULL;
    if (lume_capture_session_create(&scfg, NULL, &sess) != 0 ||
        lume_capture_session_start(sess) != 0) {
        fprintf(stderr, "capture virtual H.264 session start failed\n");
        if (sess) {
            lume_capture_session_mark_bus_evicted(sess);
            (void)lume_capture_session_destroy(sess);
        }
        lume_local_media_receiver_stop(rx);
        lume_local_media_receiver_destroy(rx);
        pthread_mutex_destroy(&sink.mu);
        free(raw);
        return 1;
    }

    size_t sent_keys = 0u;
    size_t sent_bytes = 0u;
    size_t limit = au_count < 16u ? au_count : 16u;
    for (size_t i = 0u; i < limit; ++i) {
        uint64_t pts = 1000000ULL + (uint64_t)(i + 1u) * 33333ULL;
        int rc = lume_capture_virtual_produce_h264_au(
            sess, raw + aus[i].off, aus[i].len, pts + 500ULL, pts, aus[i].is_key);
        if (rc != 0) {
            fprintf(stderr, "produce_h264_au[%zu] failed (%d)\n", i, rc);
            break;
        }
        if (aus[i].is_key) {
            sent_keys++;
        }
        sent_bytes += aus[i].len;
        sleep_ms(10u);
    }

    for (unsigned wait = 0u; wait < 100u; ++wait) {
        pthread_mutex_lock(&sink.mu);
        size_t got = sink.count;
        pthread_mutex_unlock(&sink.mu);
        if (got >= limit) {
            break;
        }
        sleep_ms(10u);
    }

    lume_capture_session_mark_bus_evicted(sess);
    int destroy_rc = lume_capture_session_destroy(sess);
    LumeLocalMediaReceiverStats rstats;
    lume_local_media_receiver_get_stats(rx, &rstats);
    lume_local_media_receiver_stop(rx);
    lume_local_media_receiver_destroy(rx);

    pthread_mutex_lock(&sink.mu);
    size_t delivered = sink.count;
    size_t delivered_bytes = sink.total_bytes;
    bool pts_ok = sink.pts_monotonic;
    pthread_mutex_unlock(&sink.mu);
    pthread_mutex_destroy(&sink.mu);
    free(raw);
    (void)unlink(unix_sock);

    /* Also exercise NV12 virtual pool + HDMI-RX hotplug + D2 dual-fence reclamation. */
    LumeFramePool* pool = NULL;
    if (lume_frame_pool_create(6u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) != LUME_POOL_OK) {
        return 1;
    }
    LumeCaptureSessionConfig vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.tile_id = 6u;
    vcfg.backend = LUME_CAPTURE_BACKEND_VIRTUAL;
    vcfg.width = 1920u;
    vcfg.height = 1080u;
    vcfg.pixfmt = LUME_CAPTURE_PIXFMT_NV12;
    LumeCaptureSession* vsess = NULL;
    if (lume_capture_session_create(&vcfg, pool, &vsess) != 0 ||
        lume_capture_session_start(vsess) != 0) {
        lume_frame_pool_destroy(pool);
        return 1;
    }
    if (lume_capture_virtual_produce_frame(vsess, 500000ULL) != 0) {
        return 1;
    }
    LumeFrameDescriptor fd;
    LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
    if (lume_frame_pool_consume_latest(pool, &fd, &tok) != LUME_POOL_OK) {
        return 1;
    }
    /* Dual fence: BUS_EVICTED while renderer still holds token MUST block reclaim (-EBUSY). */
    lume_capture_session_mark_bus_evicted(vsess);
    bool fence_held = (lume_capture_session_try_reclaim(vsess) == -EBUSY);
    (void)lume_frame_pool_release(pool, tok);
    bool fence_reclaimed = (lume_capture_session_destroy(vsess) == 0);
    lume_frame_pool_destroy(pool);

    bool passed = (destroy_rc == 0) && (delivered == limit) && (delivered_bytes == sent_bytes) &&
                  (sent_keys >= 1u) && pts_ok && (rstats.rejected_malformed == 0u) &&
                  fence_held && fence_reclaimed;

    printf("{\"mode\":\"synthetic_h264\",\"passed\":%s,\"h264_aus_sent\":%zu,"
           "\"h264_aus_delivered\":%zu,\"keyframes\":%zu,\"bytes\":%zu,"
           "\"pts_monotonic\":%s,\"dual_fence_ok\":%s}\n",
           passed ? "true" : "false",
           limit,
           delivered,
           sent_keys,
           delivered_bytes,
           pts_ok ? "true" : "false",
           (fence_held && fence_reclaimed) ? "true" : "false");
    return passed ? 0 : 1;
}

static int count_open_fds(void) {
#if defined(__linux__)
    DIR* d = opendir("/proc/self/fd");
    if (!d) {
        return -1;
    }
    int count = 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] != '.') {
            count++;
        }
    }
    closedir(d);
    return count - 1; /* exclude the opendir() fd itself */
#else
    return 0;
#endif
}

static int run_v4l2_capture_once(const char* dev_path,
                                 uint32_t width,
                                 uint32_t height,
                                 unsigned target_frames,
                                 unsigned* out_consumed,
                                 unsigned* out_non_uniform,
                                 bool* out_pts_ok,
                                 bool* out_fence_ok) {
    LumeFramePool* pool = NULL;
    if (lume_frame_pool_create(2u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) != LUME_POOL_OK) {
        fprintf(stderr, "frame pool create failed\n");
        return 1;
    }

    LumeCaptureSessionConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.tile_id = 2u;
    cfg.backend = LUME_CAPTURE_BACKEND_V4L2_UVC;
    cfg.device_path = dev_path;
    cfg.width = width;
    cfg.height = height;
    cfg.pixfmt = LUME_CAPTURE_PIXFMT_YUYV;

    LumeCaptureSession* sess = NULL;
    int rc = lume_capture_session_create(&cfg, pool, &sess);
    if (rc == 0) {
        rc = lume_capture_session_start(sess);
    }
    if (rc != 0) {
        fprintf(stderr, "v4l2 session start failed on %s (%d: %s)\n", dev_path, rc, strerror(-rc));
        if (sess) {
            lume_capture_session_mark_bus_evicted(sess);
            (void)lume_capture_session_destroy(sess);
        }
        lume_frame_pool_destroy(pool);
        return 1;
    }

    unsigned consumed = 0u;
    unsigned non_uniform = 0u;
    uint64_t last_pts = 0u;
    bool pts_monotonic = true;
    LumeFrameToken held_tok = LUME_FRAME_TOKEN_INVALID;
    bool has_held = false;

    for (unsigned iter = 0u; iter < target_frames * 25u && consumed < target_frames; ++iter) {
        int prc = lume_capture_session_poll_once(sess, 200);
        if (prc < 0 && prc != -EAGAIN && prc != -EBUSY) {
            fprintf(stderr, "v4l2 poll_once failed (%d)\n", prc);
            break;
        }
        LumeFrameDescriptor fd;
        LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
        if (lume_frame_pool_consume_latest(pool, &fd, &tok) == LUME_POOL_OK) {
            if (consumed > 0u && fd.media_pts_us <= last_pts) {
                pts_monotonic = false;
            }
            last_pts = fd.media_pts_us;
            size_t y_bytes = (size_t)fd.width * (size_t)fd.height;
            if (fd.format == LUME_FMT_NV12 && fd.native_handle >= 0 && y_bytes > 0u) {
                void* map = mmap(NULL, y_bytes, PROT_READ, MAP_SHARED, (int)fd.native_handle, 0);
                if (map != MAP_FAILED) {
                    const uint8_t* y = (const uint8_t*)map;
                    uint8_t min_v = 255u;
                    uint8_t max_v = 0u;
                    for (size_t i = 0u; i < y_bytes; i += 17u) {
                        if (y[i] < min_v) min_v = y[i];
                        if (y[i] > max_v) max_v = y[i];
                    }
                    if (max_v > min_v + 16u) {
                        non_uniform++;
                    }
                    munmap(map, y_bytes);
                }
            }
            consumed++;
            if (consumed == target_frames) {
                /* Hold the final frame to prove D2 dual-fence blocks reclaim until release. */
                held_tok = tok;
                has_held = true;
            } else {
                (void)lume_frame_pool_release(pool, tok);
            }
        }
    }

    lume_capture_session_mark_bus_evicted(sess);
    bool fence_held = !has_held || (lume_capture_session_try_reclaim(sess) == -EBUSY);
    if (has_held) {
        (void)lume_frame_pool_release(pool, held_tok);
    }
    LumeCaptureStats st;
    memset(&st, 0, sizeof(st));
    bool reclaim_ok = (lume_capture_session_try_reclaim(sess) == 0);
    (void)lume_capture_session_get_stats(sess, &st);
    bool destroy_ok = (lume_capture_session_destroy(sess) == 0);
    lume_frame_pool_destroy(pool);

    *out_consumed = consumed;
    *out_non_uniform = non_uniform;
    *out_pts_ok = pts_monotonic;
    *out_fence_ok = fence_held && reclaim_ok && destroy_ok && st.handles_closed && st.open_handles == 0u;
    return (consumed == target_frames && non_uniform == target_frames && pts_monotonic && *out_fence_ok)
               ? 0
               : 1;
}

static int run_v4l2_capture(const char* dev_path,
                            uint32_t width,
                            uint32_t height,
                            unsigned target_frames,
                            unsigned cycles) {
    if (cycles == 0u) {
        cycles = 1u;
    }
    int fds_before = count_open_fds();
    int max_fds_after_cycle = fds_before;
    unsigned total_consumed = 0u;
    unsigned total_non_uniform = 0u;
    bool all_pts_ok = true;
    bool all_fence_ok = true;
    unsigned completed_cycles = 0u;

    for (unsigned c = 0u; c < cycles; ++c) {
        unsigned consumed = 0u;
        unsigned non_uniform = 0u;
        bool pts_ok = false;
        bool fence_ok = false;
        int rc = run_v4l2_capture_once(
            dev_path, width, height, target_frames, &consumed, &non_uniform, &pts_ok, &fence_ok);
        total_consumed += consumed;
        total_non_uniform += non_uniform;
        all_pts_ok = all_pts_ok && pts_ok;
        all_fence_ok = all_fence_ok && fence_ok;
        int fds_now = count_open_fds();
        if (fds_now > max_fds_after_cycle) {
            max_fds_after_cycle = fds_now;
        }
        if (rc != 0) {
            break;
        }
        completed_cycles++;
    }

    int fds_after = count_open_fds();
    bool zero_fd_leak = (fds_before >= 0 && fds_after == fds_before && max_fds_after_cycle == fds_before);
    bool passed = (completed_cycles == cycles) && all_pts_ok && all_fence_ok && zero_fd_leak;
    printf("{\"mode\":\"v4l2_live\",\"passed\":%s,\"device\":\"%s\",\"width\":%u,\"height\":%u,"
           "\"cycles_completed\":%u,\"v4l2_frames_consumed\":%u,\"non_uniform_frames\":%u,"
           "\"pts_monotonic\":%s,\"dual_fence_ok\":%s,"
           "\"fds_before\":%d,\"fds_after\":%d,\"zero_fd_leak\":%s}\n",
           passed ? "true" : "false",
           dev_path,
           width,
           height,
           completed_cycles,
           total_consumed,
           total_non_uniform,
           all_pts_ok ? "true" : "false",
           all_fence_ok ? "true" : "false",
           fds_before,
           fds_after,
           zero_fd_leak ? "true" : "false");
    return passed ? 0 : 1;
}

static int run_esp_hid_pty(const char* pty_path) {
    LumeEspHidHooks hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.allow_pty_paths = true;

    LumeCaptureEspHidBinder binder;
    lume_capture_esp_hid_init(&binder, &hooks);
    int rc = lume_capture_esp_hid_auto_bind(&binder, 3u, pty_path);
    if (rc != 0) {
        fprintf(stderr, "esp_hid auto_bind failed on %s (%d)\n", pty_path, rc);
        return 1;
    }
    int r1 = lume_capture_esp_hid_handle_bus_line(
        &binder,
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":4,\"down\":true}");
    int r2 = lume_capture_esp_hid_on_capture_signal_lost(&binder);
    int r3 = lume_capture_esp_hid_handle_bus_line(
        &binder,
        "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":3,\"reason\":\"fifo_capacity\",\"replaced_by_tile_id\":8}");
    uint64_t frames = binder.frames_sent;
    uint64_t releases = binder.release_all_sent;
    lume_capture_esp_hid_close(&binder);

    bool ok = (r1 == 0 && r2 == 0 && r3 == 0 && frames >= 3u && releases >= 2u);
    printf("{\"mode\":\"esp_hid_pty\",\"passed\":%s,\"frames_sent\":%llu,\"release_all_sent\":%llu}\n",
           ok ? "true" : "false",
           (unsigned long long)frames,
           (unsigned long long)releases);
    return ok ? 0 : 1;
}

int main(int argc, char** argv) {
    const char* h264_path = NULL;
    const char* unix_sock = NULL;
    const char* v4l2_dev = NULL;
    const char* esp_pty = NULL;
    uint32_t width = 640u;
    uint32_t height = 480u;
    unsigned frames = 8u;
    unsigned cycles = 1u;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--synthetic-h264") == 0 && i + 1 < argc) {
            h264_path = argv[++i];
        } else if (strcmp(argv[i], "--unix-sock") == 0 && i + 1 < argc) {
            unix_sock = argv[++i];
        } else if (strcmp(argv[i], "--v4l2") == 0 && i + 1 < argc) {
            v4l2_dev = argv[++i];
        } else if (strcmp(argv[i], "--esp-hid-pty") == 0 && i + 1 < argc) {
            esp_pty = argv[++i];
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            frames = (unsigned)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--cycles") == 0 && i + 1 < argc) {
            cycles = (unsigned)strtoul(argv[++i], NULL, 10);
        } else {
            fprintf(stderr, "Usage: virt_capture_feeder --synthetic-h264 FILE --unix-sock SOCK | --v4l2 /dev/videoN [--cycles N] | --esp-hid-pty /dev/pts/N\n");
            return 2;
        }
    }

    if (h264_path && unix_sock) {
        return run_synthetic_h264(h264_path, unix_sock);
    }
    if (v4l2_dev) {
        return run_v4l2_capture(v4l2_dev, width, height, frames, cycles);
    }
    if (esp_pty) {
        return run_esp_hid_pty(esp_pty);
    }
    fprintf(stderr, "Expected --synthetic-h264 + --unix-sock, --v4l2, or --esp-hid-pty\n");
    return 2;
}
