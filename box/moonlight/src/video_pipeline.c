/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_ml_video.h"
#include "lume_annexb.h"
#include "lume_au_receiver.h"
#include "lume_rtc_wire.h"
#include "ml_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define ML_LAU1_KEY_REQ_BYTES (LUME_AU_HEADER_BYTES + 8u)
#define ML_PTS_REANCHOR_JUMP_US 5000000ULL /* Re-anchor on >5 s forward jump or backwards reset */

typedef struct MlQueuedAu {
    uint64_t seq;
    uint64_t capture_ts_us;
    uint64_t media_pts_us;
    bool is_key;
    uint8_t *data;
    size_t len;
} MlQueuedAu;

struct LumeMlVideoPipeline {
    /* Lock hierarchy: NEVER hold state_mu while acquiring io_mu or invoking sink_cb / socket I/O. */
    pthread_mutex_t state_mu;
    pthread_mutex_t io_mu;

    uint32_t tile_id;
    uint32_t stream_id;
    LumeMlVideoCodec codec;
    LumeMlVideoEgressMode egress_mode;
    size_t max_single_au_bytes;

    LumeLocalMediaSender *local_tx;
    int lau1_fd;
    uint8_t key_rx_buf[ML_LAU1_KEY_REQ_BYTES];
    size_t key_rx_used;

    LumeMlVideoAuSinkFn sink_cb;
    void *sink_ctx;

    uint32_t max_gop_frames;
    size_t max_gop_bytes;
    MlQueuedAu *ring;
    uint32_t ring_head;
    uint32_t ring_count;
    size_t ring_bytes;
    uint64_t next_seq;
    bool awaiting_idr;
    bool pending_idr_request;

    /* CLOCK_MONOTONIC anchor for Sunshine/Moonlight relative presentationTimeUs. */
    bool pts_anchored;
    uint64_t pts_src_origin_us;
    uint64_t pts_mono_origin_us;
    uint64_t pts_last_src_us;

    /* Cached codec parameter sets (Annex-B SPS/PPS/VPS or AV1 Sequence Header OBU). */
    uint8_t vps[LUME_ML_VIDEO_PARAM_MAX_BYTES];
    size_t vps_len;
    uint8_t sps[LUME_ML_VIDEO_PARAM_MAX_BYTES];
    size_t sps_len;
    uint8_t pps[LUME_ML_VIDEO_PARAM_MAX_BYTES];
    size_t pps_len;
    uint8_t av1_seq_hdr[LUME_ML_VIDEO_PARAM_MAX_BYTES];
    size_t av1_seq_hdr_len;

    LumeMlVideoStats stats;
};

static int map_codec_to_rtc(LumeMlVideoCodec codec, uint32_t *out_rtc_codec) {
    if (codec == LUME_ML_CODEC_H264) {
        *out_rtc_codec = LUME_CODEC_H264;
        return 0;
    }
    if (codec == LUME_ML_CODEC_H265) {
        *out_rtc_codec = LUME_CODEC_H265;
        return 0;
    }
    /* shortcut: rtc/ wire v1 (LumeCodec) supports H.264 and H.265; AV1 decode units
     * use the sink callback path until LUME_CODEC_AV1 is added to Contract 1/rtc/. */
    return -ENOTSUP;
}

static int tcp_connect_host(const char *host, uint16_t port) {
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        return -EINVAL;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    int fl = fcntl(fd, F_GETFD);
    if (fl >= 0) (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    if (connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    return fd;
}

static bool has_annexb_start_code(const uint8_t *buf, size_t len) {
    if (len >= 4u && buf[0] == 0u && buf[1] == 0u && buf[2] == 0u && buf[3] == 1u) return true;
    if (len >= 3u && buf[0] == 0u && buf[1] == 0u && buf[2] == 1u) return true;
    return false;
}

static bool entry_needs_start_code(LumeMlVideoCodec codec, const LumeMlBufferEntry *e) {
    if (codec == LUME_ML_CODEC_AV1 || !e || !e->data || e->length == 0u) return false;
    if (e->buffer_type == LUME_ML_BUFFER_TYPE_VPS ||
        e->buffer_type == LUME_ML_BUFFER_TYPE_SPS ||
        e->buffer_type == LUME_ML_BUFFER_TYPE_PPS) {
        return !has_annexb_start_code(e->data, e->length);
    }
    return false;
}

static void store_param_set(uint8_t dst[LUME_ML_VIDEO_PARAM_MAX_BYTES],
                            size_t *dst_len,
                            const uint8_t *src,
                            size_t src_len,
                            bool add_start_code,
                            uint64_t *cache_counter) {
    if (!src || src_len == 0u) return;
    size_t prefix = (add_start_code && !has_annexb_start_code(src, src_len)) ? 4u : 0u;
    if (prefix + src_len > LUME_ML_VIDEO_PARAM_MAX_BYTES) return;
    if (prefix == 4u) {
        dst[0] = 0u;
        dst[1] = 0u;
        dst[2] = 0u;
        dst[3] = 1u;
    }
    memcpy(dst + prefix, src, src_len);
    *dst_len = prefix + src_len;
    if (cache_counter) (*cache_counter)++;
}

static size_t find_start_code(const uint8_t *b, size_t len, size_t i, size_t *sc_off) {
    while (len - i >= 3u) {
        if (b[i + 2u] > 1u) {
            i += 3u;
            continue;
        }
        if (b[i] == 0u && b[i + 1u] == 0u && b[i + 2u] == 1u) {
            *sc_off = (i > 0u && b[i - 1u] == 0u) ? (i - 1u) : i;
            return i + 3u;
        }
        i++;
    }
    *sc_off = len;
    return len;
}

static void scan_annexb_params_locked(LumeMlVideoPipeline *vp,
                                      const uint8_t *buf,
                                      size_t len,
                                      bool *saw_vps,
                                      bool *saw_sps,
                                      bool *saw_pps,
                                      bool *saw_idr) {
    size_t sc = 0u;
    size_t p = find_start_code(buf, len, 0u, &sc);
    while (p < len) {
        size_t next_sc = 0u;
        size_t np = find_start_code(buf, len, p, &next_sc);
        size_t nal_full_len = next_sc - sc;
        size_t nal_pay_len = next_sc - p;
        const uint8_t *nal = buf + p;
        if (vp->codec == LUME_ML_CODEC_H264 && nal_pay_len >= 1u) {
            int t = nal[0] & 0x1F;
            if (t == 7) {
                store_param_set(vp->sps, &vp->sps_len, buf + sc, nal_full_len, false,
                                &vp->stats.param_sets_cached);
                if (saw_sps) *saw_sps = true;
            } else if (t == 8) {
                store_param_set(vp->pps, &vp->pps_len, buf + sc, nal_full_len, false,
                                &vp->stats.param_sets_cached);
                if (saw_pps) *saw_pps = true;
            } else if (t == 5) {
                if (saw_idr) *saw_idr = true;
            }
        } else if (vp->codec == LUME_ML_CODEC_H265 && nal_pay_len >= 2u) {
            int t = (nal[0] >> 1) & 0x3F;
            if (t == 32) {
                store_param_set(vp->vps, &vp->vps_len, buf + sc, nal_full_len, false,
                                &vp->stats.param_sets_cached);
                if (saw_vps) *saw_vps = true;
            } else if (t == 33) {
                store_param_set(vp->sps, &vp->sps_len, buf + sc, nal_full_len, false,
                                &vp->stats.param_sets_cached);
                if (saw_sps) *saw_sps = true;
            } else if (t == 34) {
                store_param_set(vp->pps, &vp->pps_len, buf + sc, nal_full_len, false,
                                &vp->stats.param_sets_cached);
                if (saw_pps) *saw_pps = true;
            } else if (t >= 16 && t <= 21) {
                if (saw_idr) *saw_idr = true;
            }
        }
        sc = next_sc;
        p = np;
    }
}

static bool read_leb128(const uint8_t *buf, size_t len, size_t *off, uint64_t *val_out) {
    uint64_t val = 0u;
    for (int i = 0; i < 8; i++) {
        if (*off >= len) return false;
        uint8_t byte = buf[(*off)++];
        val |= ((uint64_t)(byte & 0x7Fu)) << (unsigned)(i * 7);
        if ((byte & 0x80u) == 0u) {
            *val_out = val;
            return true;
        }
    }
    return false;
}

static void scan_av1_obus_locked(LumeMlVideoPipeline *vp,
                                 const uint8_t *buf,
                                 size_t len,
                                 bool *saw_seq_hdr,
                                 bool *saw_keyframe) {
    size_t off = 0u;
    while (off < len) {
        size_t obu_start = off;
        uint8_t hdr = buf[off++];
        if ((hdr & 0x80u) != 0u) break;
        uint8_t obu_type = (hdr >> 3) & 0x0Fu;
        bool has_ext = (hdr & 0x04u) != 0u;
        bool has_size = (hdr & 0x02u) != 0u;
        if (has_ext) {
            if (off >= len) break;
            off++;
        }
        size_t payload_len = len - off;
        if (has_size) {
            uint64_t sz = 0u;
            if (!read_leb128(buf, len, &off, &sz)) break;
            if (sz > (uint64_t)(len - off)) break;
            payload_len = (size_t)sz;
        }
        size_t obu_end = off + payload_len;
        if (obu_type == 1u) {
            store_param_set(vp->av1_seq_hdr, &vp->av1_seq_hdr_len,
                            buf + obu_start, obu_end - obu_start, false,
                            &vp->stats.param_sets_cached);
            if (saw_seq_hdr) *saw_seq_hdr = true;
        } else if ((obu_type == 3u || obu_type == 6u) && payload_len >= 1u) {
            uint8_t fb = buf[off];
            bool show_existing = (fb & 0x80u) != 0u;
            uint8_t ftype = (fb >> 5) & 0x03u;
            if (!show_existing && ftype == 0u) {
                if (saw_keyframe) *saw_keyframe = true;
            }
        }
        off = obu_end;
    }
}

static void gop_queue_clear_locked(LumeMlVideoPipeline *vp, bool count_evictions) {
    for (uint32_t i = 0u; i < vp->ring_count; i++) {
        uint32_t idx = (vp->ring_head + i) % vp->max_gop_frames;
        free(vp->ring[idx].data);
        vp->ring[idx].data = NULL;
        vp->ring[idx].len = 0u;
        if (count_evictions) {
            vp->stats.dropped_gop_evictions++;
        }
    }
    vp->ring_head = 0u;
    vp->ring_count = 0u;
    vp->ring_bytes = 0u;
    vp->stats.queued_frames = 0u;
    vp->stats.queued_bytes = 0u;
}

static uint64_t compute_monotonic_media_pts_locked(LumeMlVideoPipeline *vp,
                                                   uint64_t capture_ts_us,
                                                   uint64_t src_pts_us) {
    if (!vp->pts_anchored) {
        vp->pts_anchored = true;
        vp->pts_src_origin_us = src_pts_us;
        vp->pts_mono_origin_us = capture_ts_us;
        vp->pts_last_src_us = src_pts_us;
        return capture_ts_us;
    }

    /* If caller never populates presentation_time_us (repeatedly 0), follow capture_ts_us. */
    if (src_pts_us == 0u && vp->pts_last_src_us == 0u) {
        return capture_ts_us;
    }

    /* Backwards jump or >5s discontinuity => re-anchor cleanly into CLOCK_MONOTONIC domain. */
    if (src_pts_us < vp->pts_last_src_us ||
        (src_pts_us - vp->pts_last_src_us) > ML_PTS_REANCHOR_JUMP_US) {
        vp->pts_src_origin_us = src_pts_us;
        vp->pts_mono_origin_us = capture_ts_us;
        vp->pts_last_src_us = src_pts_us;
        return capture_ts_us;
    }

    vp->pts_last_src_us = src_pts_us;
    return vp->pts_mono_origin_us + (src_pts_us - vp->pts_src_origin_us);
}

int lume_ml_video_create(const LumeMlVideoConfig *cfg, LumeMlVideoPipeline **out) {
    if (!cfg || !out || cfg->tile_id == 0u) return -EINVAL;
    if (cfg->codec != LUME_ML_CODEC_H264 &&
        cfg->codec != LUME_ML_CODEC_H265 &&
        cfg->codec != LUME_ML_CODEC_AV1) {
        return -EINVAL;
    }

    uint32_t max_frames = cfg->max_gop_frames ? cfg->max_gop_frames : LUME_ML_VIDEO_DEFAULT_GOP_FRAMES;
    if (max_frames == 0u || max_frames > LUME_ML_VIDEO_MAX_GOP_FRAMES) return -EINVAL;
    size_t max_bytes = cfg->max_gop_bytes ? cfg->max_gop_bytes : LUME_ML_VIDEO_DEFAULT_GOP_BYTES;
    if (max_bytes < 1024u || max_bytes > 16u * 1024u * 1024u) return -EINVAL;

    LumeMlVideoPipeline *vp = (LumeMlVideoPipeline *)calloc(1u, sizeof(*vp));
    if (!vp) return -ENOMEM;

    (void)pthread_mutex_init(&vp->state_mu, NULL);
    (void)pthread_mutex_init(&vp->io_mu, NULL);

    vp->tile_id = cfg->tile_id;
    vp->stream_id = cfg->stream_id ? cfg->stream_id : 1u;
    vp->codec = cfg->codec;
    vp->egress_mode = cfg->egress_mode;
    vp->lau1_fd = -1;
    vp->sink_cb = cfg->sink_cb;
    vp->sink_ctx = cfg->sink_ctx;
    vp->max_gop_frames = max_frames;
    vp->max_gop_bytes = max_bytes;
    vp->max_single_au_bytes = LUME_ML_VIDEO_MAX_AU_BYTES;
    vp->ring = (MlQueuedAu *)calloc(max_frames, sizeof(*vp->ring));
    if (!vp->ring) {
        pthread_mutex_destroy(&vp->io_mu);
        pthread_mutex_destroy(&vp->state_mu);
        free(vp);
        return -ENOMEM;
    }

    if (cfg->egress_mode == LUME_ML_VIDEO_EGRESS_D2_LOCAL_SHM) {
        uint32_t rtc_codec = 0u;
        int rc = map_codec_to_rtc(cfg->codec, &rtc_codec);
        if (rc != 0) {
            lume_ml_video_destroy(vp);
            return rc;
        }
        if (!cfg->d2_unix_socket_path || cfg->d2_unix_socket_path[0] == '\0') {
            lume_ml_video_destroy(vp);
            return -EINVAL;
        }
        /* Default D2 slot size >= 1 MiB (LUME_LOCAL_MEDIA_DEFAULT_MAX_AU) so large IDRs never
         * hit -EMSGSIZE against the 256 KiB sender fallback. */
        uint32_t slot_bytes = cfg->d2_slot_bytes ? cfg->d2_slot_bytes : LUME_LOCAL_MEDIA_DEFAULT_MAX_AU;
        uint32_t ring_slots = cfg->d2_ring_slots ? cfg->d2_ring_slots : LUME_LOCAL_MEDIA_DEFAULT_SLOTS;
        if (slot_bytes > LUME_LOCAL_MEDIA_LIMIT_MAX_AU) {
            lume_ml_video_destroy(vp);
            return -EINVAL;
        }
        LumeLocalMediaSenderConfig scfg;
        memset(&scfg, 0, sizeof(scfg));
        scfg.socket_path = cfg->d2_unix_socket_path;
        scfg.tile_id = cfg->tile_id;
        scfg.codec = rtc_codec;
        scfg.ring_slots = ring_slots;
        scfg.slot_bytes = slot_bytes;
        rc = lume_local_media_sender_connect(&scfg, &vp->local_tx);
        if (rc != 0) {
            lume_ml_video_destroy(vp);
            return rc;
        }
        vp->max_single_au_bytes = slot_bytes;
    } else if (cfg->egress_mode == LUME_ML_VIDEO_EGRESS_LAU1_TCP) {
        uint32_t rtc_codec = 0u;
        int rc = map_codec_to_rtc(cfg->codec, &rtc_codec);
        if (rc != 0) {
            lume_ml_video_destroy(vp);
            return rc;
        }
        if (cfg->lau1_port == 0u) {
            lume_ml_video_destroy(vp);
            return -EINVAL;
        }
        const char *host = (cfg->lau1_host && cfg->lau1_host[0] != '\0') ? cfg->lau1_host : "127.0.0.1";
        int fd = tcp_connect_host(host, cfg->lau1_port);
        if (fd < 0) {
            lume_ml_video_destroy(vp);
            return fd;
        }
        vp->lau1_fd = fd;
        vp->max_single_au_bytes = LUME_AU_DEFAULT_MAX_AU;
    } else if (cfg->egress_mode != LUME_ML_VIDEO_EGRESS_SINK_ONLY) {
        lume_ml_video_destroy(vp);
        return -EINVAL;
    }

    *out = vp;
    return 0;
}

void lume_ml_video_destroy(LumeMlVideoPipeline *vp) {
    if (!vp) return;
    pthread_mutex_lock(&vp->io_mu);
    if (vp->local_tx) {
        lume_local_media_sender_close(vp->local_tx);
        vp->local_tx = NULL;
    }
    if (vp->lau1_fd >= 0) {
        close(vp->lau1_fd);
        vp->lau1_fd = -1;
    }
    pthread_mutex_unlock(&vp->io_mu);

    pthread_mutex_lock(&vp->state_mu);
    gop_queue_clear_locked(vp, false);
    free(vp->ring);
    vp->ring = NULL;
    pthread_mutex_unlock(&vp->state_mu);

    pthread_mutex_destroy(&vp->io_mu);
    pthread_mutex_destroy(&vp->state_mu);
    free(vp);
}

int lume_ml_video_submit_du(LumeMlVideoPipeline *vp, const LumeMlDecodeUnit *du) {
    if (!vp || !du || !du->buffer_list) return LUME_ML_DR_NEED_IDR;

    /* Non-blocking peer KEY_REQUEST poll BEFORE acquiring state_mu (strict lock ordering). */
    (void)lume_ml_video_poll_key_request(vp, 0);

    /* Step 1: Assemble raw decode-unit payload contiguously (adding Annex-B 00 00 00 01
     * prefix for any raw VPS/SPS/PPS entry without start code) so cross-entry start codes
     * and NAL headers are inspected accurately BEFORE awaiting_idr gating and GOP eviction. */
    size_t max_au = vp->max_single_au_bytes;
    if (vp->max_gop_bytes < max_au) max_au = vp->max_gop_bytes;

    size_t raw_total = 0u;
    size_t entry_count = 0u;
    for (const LumeMlBufferEntry *e = du->buffer_list; e != NULL; e = e->next) {
        entry_count++;
        if (entry_count > LUME_ML_MAX_DECODE_UNIT_ENTRIES) {
            pthread_mutex_lock(&vp->state_mu);
            vp->stats.decode_units_in++;
            vp->awaiting_idr = true;
            vp->stats.awaiting_idr = true;
            vp->stats.idr_requests_out++;
            pthread_mutex_unlock(&vp->state_mu);
            return LUME_ML_DR_NEED_IDR;
        }
        if (!e->data || e->length == 0u) continue;
        size_t add_prefix = entry_needs_start_code(vp->codec, e) ? 4u : 0u;
        if (e->length > max_au || add_prefix > max_au - e->length ||
            raw_total > max_au - (e->length + add_prefix)) {
            pthread_mutex_lock(&vp->state_mu);
            vp->stats.decode_units_in++;
            vp->awaiting_idr = true;
            vp->stats.awaiting_idr = true;
            vp->stats.idr_requests_out++;
            pthread_mutex_unlock(&vp->state_mu);
            return LUME_ML_DR_NEED_IDR;
        }
        raw_total += add_prefix + e->length;
    }

    if (raw_total == 0u) {
        pthread_mutex_lock(&vp->state_mu);
        vp->stats.decode_units_in++;
        pthread_mutex_unlock(&vp->state_mu);
        return LUME_ML_DR_OK;
    }

    uint8_t *assembled = (uint8_t *)malloc(raw_total);
    if (!assembled) {
        pthread_mutex_lock(&vp->state_mu);
        vp->stats.decode_units_in++;
        vp->awaiting_idr = true;
        vp->stats.awaiting_idr = true;
        vp->stats.idr_requests_out++;
        pthread_mutex_unlock(&vp->state_mu);
        return LUME_ML_DR_NEED_IDR;
    }

    size_t aoff = 0u;
    for (const LumeMlBufferEntry *e = du->buffer_list; e != NULL; e = e->next) {
        if (!e->data || e->length == 0u) continue;
        if (entry_needs_start_code(vp->codec, e)) {
            assembled[aoff++] = 0u;
            assembled[aoff++] = 0u;
            assembled[aoff++] = 0u;
            assembled[aoff++] = 1u;
        }
        memcpy(assembled + aoff, e->data, e->length);
        aoff += e->length;
    }

    /* Step 2: Inspect complete contiguous AU under state_mu (parameter caching + IDR detection
     * BEFORE awaiting_idr gate, parameter prepending, and old-GOP eviction). */
    pthread_mutex_lock(&vp->state_mu);
    vp->stats.decode_units_in++;

    bool saw_vps = false;
    bool saw_sps = false;
    bool saw_pps = false;
    bool saw_av1_seq = false;
    bool saw_idr = (du->frame_type == LUME_ML_FRAME_TYPE_IDR);

    if (vp->codec == LUME_ML_CODEC_AV1) {
        scan_av1_obus_locked(vp, assembled, aoff, &saw_av1_seq, &saw_idr);
    } else {
        scan_annexb_params_locked(vp, assembled, aoff, &saw_vps, &saw_sps, &saw_pps, &saw_idr);
        uint32_t rtc_c = (vp->codec == LUME_ML_CODEC_H265) ? LUME_CODEC_H265 : LUME_CODEC_H264;
        if (!saw_idr && lume_annexb_is_key(assembled, aoff, rtc_c)) {
            saw_idr = true;
        }
    }

    /* Compute parameter-set prepend size for IDR frames missing in-band headers. */
    size_t prepend_bytes = 0u;
    if (saw_idr) {
        if (vp->codec == LUME_ML_CODEC_H264) {
            if (!saw_sps && vp->sps_len > 0u) prepend_bytes += vp->sps_len;
            if (!saw_pps && vp->pps_len > 0u) prepend_bytes += vp->pps_len;
        } else if (vp->codec == LUME_ML_CODEC_H265) {
            if (!saw_vps && vp->vps_len > 0u) prepend_bytes += vp->vps_len;
            if (!saw_sps && vp->sps_len > 0u) prepend_bytes += vp->sps_len;
            if (!saw_pps && vp->pps_len > 0u) prepend_bytes += vp->pps_len;
        } else if (vp->codec == LUME_ML_CODEC_AV1) {
            if (!saw_av1_seq && vp->av1_seq_hdr_len > 0u) prepend_bytes += vp->av1_seq_hdr_len;
        }
    }

    size_t total_len = prepend_bytes + aoff;
    if (total_len > max_au) {
        vp->awaiting_idr = true;
        vp->stats.awaiting_idr = true;
        vp->stats.idr_requests_out++;
        pthread_mutex_unlock(&vp->state_mu);
        free(assembled);
        return LUME_ML_DR_NEED_IDR;
    }

    /* Awaiting-IDR gating: drop non-keyframes and keep returning DR_NEED_IDR. */
    if (!saw_idr && (vp->awaiting_idr || vp->pending_idr_request)) {
        vp->stats.dropped_non_key_backpressure++;
        vp->stats.idr_requests_out++;
        pthread_mutex_unlock(&vp->state_mu);
        free(assembled);
        return LUME_ML_DR_NEED_IDR;
    }

    if (saw_idr) {
        if (vp->ring_count > 0u) {
            gop_queue_clear_locked(vp, true);
        }
        vp->awaiting_idr = false;
        vp->pending_idr_request = false;
        vp->stats.awaiting_idr = false;
        vp->stats.keyframes_in++;
    } else {
        if (vp->ring_count >= vp->max_gop_frames ||
            vp->ring_bytes + total_len > vp->max_gop_bytes) {
            vp->stats.dropped_non_key_backpressure++;
            vp->awaiting_idr = true;
            vp->stats.awaiting_idr = true;
            vp->stats.idr_requests_out++;
            pthread_mutex_unlock(&vp->state_mu);
            free(assembled);
            return LUME_ML_DR_NEED_IDR;
        }
    }

    uint8_t *final_au = assembled;
    if (prepend_bytes > 0u) {
        final_au = (uint8_t *)malloc(total_len);
        if (!final_au) {
            vp->awaiting_idr = true;
            vp->stats.awaiting_idr = true;
            vp->stats.idr_requests_out++;
            pthread_mutex_unlock(&vp->state_mu);
            free(assembled);
            return LUME_ML_DR_NEED_IDR;
        }
        size_t off = 0u;
        vp->stats.param_sets_prepended++;
        if (vp->codec == LUME_ML_CODEC_H264) {
            if (!saw_sps && vp->sps_len > 0u) { memcpy(final_au + off, vp->sps, vp->sps_len); off += vp->sps_len; }
            if (!saw_pps && vp->pps_len > 0u) { memcpy(final_au + off, vp->pps, vp->pps_len); off += vp->pps_len; }
        } else if (vp->codec == LUME_ML_CODEC_H265) {
            if (!saw_vps && vp->vps_len > 0u) { memcpy(final_au + off, vp->vps, vp->vps_len); off += vp->vps_len; }
            if (!saw_sps && vp->sps_len > 0u) { memcpy(final_au + off, vp->sps, vp->sps_len); off += vp->sps_len; }
            if (!saw_pps && vp->pps_len > 0u) { memcpy(final_au + off, vp->pps, vp->pps_len); off += vp->pps_len; }
        } else if (vp->codec == LUME_ML_CODEC_AV1) {
            if (!saw_av1_seq && vp->av1_seq_hdr_len > 0u) {
                memcpy(final_au + off, vp->av1_seq_hdr, vp->av1_seq_hdr_len);
                off += vp->av1_seq_hdr_len;
            }
        }
        memcpy(final_au + off, assembled, aoff);
        free(assembled);
    }

    uint64_t capture_ts_us = du->receive_time_us ? du->receive_time_us : lume_ml_mono_us();
    uint64_t media_pts_us = compute_monotonic_media_pts_locked(vp, capture_ts_us, du->presentation_time_us);

    uint32_t tail = (vp->ring_head + vp->ring_count) % vp->max_gop_frames;
    MlQueuedAu *slot = &vp->ring[tail];
    slot->seq = ++vp->next_seq;
    slot->capture_ts_us = capture_ts_us;
    slot->media_pts_us = media_pts_us;
    slot->is_key = saw_idr;
    slot->data = final_au;
    slot->len = total_len;

    vp->ring_count++;
    vp->ring_bytes += total_len;
    vp->stats.aus_queued++;
    vp->stats.queued_frames = vp->ring_count;
    vp->stats.queued_bytes = vp->ring_bytes;
    pthread_mutex_unlock(&vp->state_mu);
    return LUME_ML_DR_OK;
}

int lume_ml_video_flush(LumeMlVideoPipeline *vp, uint32_t max_frames) {
    if (!vp) return -EINVAL;
    uint32_t flushed = 0u;

    for (;;) {
        if (max_frames != 0u && flushed >= max_frames) break;

        MlQueuedAu item;
        memset(&item, 0, sizeof(item));
        pthread_mutex_lock(&vp->state_mu);
        if (vp->ring_count == 0u) {
            pthread_mutex_unlock(&vp->state_mu);
            break;
        }
        item = vp->ring[vp->ring_head];
        vp->ring[vp->ring_head].data = NULL;
        vp->ring[vp->ring_head].len = 0u;
        vp->ring_bytes -= item.len;
        vp->ring_head = (vp->ring_head + 1u) % vp->max_gop_frames;
        vp->ring_count--;
        vp->stats.queued_frames = vp->ring_count;
        vp->stats.queued_bytes = vp->ring_bytes;
        LumeMlVideoAuSinkFn sink_cb = vp->sink_cb;
        void *sink_ctx = vp->sink_ctx;
        LumeMlVideoCodec codec = vp->codec;
        LumeMlVideoEgressMode mode = vp->egress_mode;
        uint32_t tile_id = vp->tile_id;
        uint32_t stream_id = vp->stream_id;
        pthread_mutex_unlock(&vp->state_mu);

        /* Perform I/O and external sink callback strictly WITHOUT holding state_mu. */
        int rc = 0;
        if (mode == LUME_ML_VIDEO_EGRESS_D2_LOCAL_SHM) {
            pthread_mutex_lock(&vp->io_mu);
            if (vp->local_tx) {
                uint32_t flags = item.is_key ? LUME_LOCAL_MEDIA_FLAG_KEY : 0u;
                rc = lume_local_media_sender_send_au(vp->local_tx, item.seq,
                                                     item.capture_ts_us, item.media_pts_us,
                                                     item.data, item.len, flags);
            } else {
                rc = -EPIPE;
            }
            pthread_mutex_unlock(&vp->io_mu);
        } else if (mode == LUME_ML_VIDEO_EGRESS_LAU1_TCP) {
            pthread_mutex_lock(&vp->io_mu);
            if (vp->lau1_fd >= 0) {
                LumeAuHeader hdr;
                memset(&hdr, 0, sizeof(hdr));
                hdr.type = LUME_AU_PKT_AU;
                hdr.codec = (codec == LUME_ML_CODEC_H265) ? (uint8_t)LUME_CODEC_H265 : (uint8_t)LUME_CODEC_H264;
                hdr.flags = item.is_key ? LUME_AU_FLAG_KEY : 0u;
                hdr.tile_id = tile_id;
                hdr.stream_id = stream_id;
                hdr.seq = item.seq;
                hdr.capture_ts_us = item.capture_ts_us;
                rc = lume_au_send(vp->lau1_fd, LUME_AU_TRANSPORT_TCP, &hdr, item.data, item.len, 0u);
            } else {
                rc = -EPIPE;
            }
            pthread_mutex_unlock(&vp->io_mu);
        }

        if (rc == 0 && sink_cb) {
            rc = sink_cb(sink_ctx, item.seq, item.capture_ts_us, item.media_pts_us,
                         codec, item.is_key, item.data, item.len);
        }

        free(item.data);

        if (rc != 0) {
            pthread_mutex_lock(&vp->state_mu);
            vp->stats.send_errors++;
            vp->awaiting_idr = true;
            vp->stats.awaiting_idr = true;
            pthread_mutex_unlock(&vp->state_mu);
            return rc;
        }

        pthread_mutex_lock(&vp->state_mu);
        vp->stats.aus_flushed++;
        pthread_mutex_unlock(&vp->state_mu);
        flushed++;
    }
    return (int)flushed;
}

int lume_ml_video_poll_key_request(LumeMlVideoPipeline *vp, int timeout_ms) {
    if (!vp) return -EINVAL;

    int got_kr = 0;
    if (vp->egress_mode == LUME_ML_VIDEO_EGRESS_D2_LOCAL_SHM) {
        pthread_mutex_lock(&vp->io_mu);
        if (vp->local_tx) {
            LumeLocalMediaKeyRequest kr;
            got_kr = lume_local_media_sender_poll_key_request(vp->local_tx, &kr, timeout_ms);
        }
        pthread_mutex_unlock(&vp->io_mu);
    } else if (vp->egress_mode == LUME_ML_VIDEO_EGRESS_LAU1_TCP) {
        pthread_mutex_lock(&vp->io_mu);
        if (vp->lau1_fd >= 0) {
            struct pollfd pfd;
            pfd.fd = vp->lau1_fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int pr;
            do {
                pr = poll(&pfd, 1, timeout_ms);
            } while (pr < 0 && errno == EINTR);
            if (pr < 0) {
                got_kr = -errno;
            } else if (pr > 0) {
                if ((pfd.revents & (POLLERR | POLLNVAL)) != 0) {
                    got_kr = -EIO;
                } else if ((pfd.revents & POLLIN) == 0) {
                    got_kr = ((pfd.revents & POLLHUP) != 0) ? -ECONNRESET : 0;
                } else {
                    while (vp->key_rx_used < ML_LAU1_KEY_REQ_BYTES) {
                        ssize_t n;
                        do {
                            n = recv(vp->lau1_fd,
                                     vp->key_rx_buf + vp->key_rx_used,
                                     ML_LAU1_KEY_REQ_BYTES - vp->key_rx_used,
                                     MSG_DONTWAIT);
                        } while (n < 0 && errno == EINTR);
                        if (n < 0) {
                            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                                got_kr = 0;
                                break;
                            }
                            vp->key_rx_used = 0u;
                            got_kr = -errno;
                            break;
                        }
                        if (n == 0) {
                            vp->key_rx_used = 0u;
                            got_kr = -ECONNRESET;
                            break;
                        }
                        vp->key_rx_used += (size_t)n;
                    }
                    if (vp->key_rx_used == ML_LAU1_KEY_REQ_BYTES) {
                        vp->key_rx_used = 0u;
                        LumeAuKeyRequest kr;
                        int prc = lume_au_parse_key_request(vp->key_rx_buf, ML_LAU1_KEY_REQ_BYTES, &kr);
                        got_kr = (prc == 0) ? 1 : prc;
                    }
                }
            }
        }
        pthread_mutex_unlock(&vp->io_mu);
    }

    if (got_kr == 1) {
        pthread_mutex_lock(&vp->state_mu);
        vp->pending_idr_request = true;
        vp->awaiting_idr = true;
        vp->stats.awaiting_idr = true;
        vp->stats.idr_requests_from_peer++;
        pthread_mutex_unlock(&vp->state_mu);
    }
    return got_kr;
}

bool lume_ml_video_has_cached_params(const LumeMlVideoPipeline *vp) {
    if (!vp) return false;
    LumeMlVideoPipeline *mut = (LumeMlVideoPipeline *)(uintptr_t)vp;
    pthread_mutex_lock(&mut->state_mu);
    bool ok = false;
    if (vp->codec == LUME_ML_CODEC_H264) {
        ok = vp->sps_len > 0u && vp->pps_len > 0u;
    } else if (vp->codec == LUME_ML_CODEC_H265) {
        ok = vp->vps_len > 0u && vp->sps_len > 0u && vp->pps_len > 0u;
    } else if (vp->codec == LUME_ML_CODEC_AV1) {
        ok = vp->av1_seq_hdr_len > 0u;
    }
    pthread_mutex_unlock(&mut->state_mu);
    return ok;
}

void lume_ml_video_get_stats(const LumeMlVideoPipeline *vp, LumeMlVideoStats *out) {
    if (!vp || !out) return;
    LumeMlVideoPipeline *mut = (LumeMlVideoPipeline *)(uintptr_t)vp;
    pthread_mutex_lock(&mut->state_mu);
    *out = vp->stats;
    pthread_mutex_unlock(&mut->state_mu);
}
