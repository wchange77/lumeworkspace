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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define ML_LAU1_KEY_REQ_BYTES (LUME_AU_HEADER_BYTES + 8u)

typedef struct MlQueuedAu {
    uint64_t seq;
    uint64_t capture_ts_us;
    uint64_t media_pts_us;
    bool is_key;
    uint8_t *data;
    size_t len;
} MlQueuedAu;

struct LumeMlVideoPipeline {
    uint32_t tile_id;
    uint32_t stream_id;
    LumeMlVideoCodec codec;
    LumeMlVideoEgressMode egress_mode;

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

static void scan_annexb_params(LumeMlVideoPipeline *vp,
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

static void scan_av1_obus(LumeMlVideoPipeline *vp,
                          const uint8_t *buf,
                          size_t len,
                          bool *saw_seq_hdr,
                          bool *saw_keyframe) {
    size_t off = 0u;
    while (off < len) {
        size_t obu_start = off;
        uint8_t hdr = buf[off++];
        if ((hdr & 0x80u) != 0u) break; /* forbidden bit */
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
        if (obu_type == 1u) { /* OBU_SEQUENCE_HEADER */
            store_param_set(vp->av1_seq_hdr, &vp->av1_seq_hdr_len,
                            buf + obu_start, obu_end - obu_start, false,
                            &vp->stats.param_sets_cached);
            if (saw_seq_hdr) *saw_seq_hdr = true;
        } else if ((obu_type == 3u || obu_type == 6u) && payload_len >= 1u) {
            /* OBU_FRAME_HEADER (3) or OBU_FRAME (6):
             * bit 7 = show_existing_frame (0 => coded frame), bits 6..5 = frame_type (0 => KEY_FRAME). */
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

static void gop_queue_clear(LumeMlVideoPipeline *vp, bool count_evictions) {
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

    vp->tile_id = cfg->tile_id;
    vp->stream_id = cfg->stream_id ? cfg->stream_id : 1u;
    vp->codec = cfg->codec;
    vp->egress_mode = cfg->egress_mode;
    vp->lau1_fd = -1;
    vp->sink_cb = cfg->sink_cb;
    vp->sink_ctx = cfg->sink_ctx;
    vp->max_gop_frames = max_frames;
    vp->max_gop_bytes = max_bytes;
    vp->ring = (MlQueuedAu *)calloc(max_frames, sizeof(*vp->ring));
    if (!vp->ring) {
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
        LumeLocalMediaSenderConfig scfg;
        memset(&scfg, 0, sizeof(scfg));
        scfg.socket_path = cfg->d2_unix_socket_path;
        scfg.tile_id = cfg->tile_id;
        scfg.codec = rtc_codec;
        scfg.ring_slots = cfg->d2_ring_slots;
        scfg.slot_bytes = cfg->d2_slot_bytes;
        rc = lume_local_media_sender_connect(&scfg, &vp->local_tx);
        if (rc != 0) {
            lume_ml_video_destroy(vp);
            return rc;
        }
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
    } else if (cfg->egress_mode != LUME_ML_VIDEO_EGRESS_SINK_ONLY) {
        lume_ml_video_destroy(vp);
        return -EINVAL;
    }

    *out = vp;
    return 0;
}

void lume_ml_video_destroy(LumeMlVideoPipeline *vp) {
    if (!vp) return;
    gop_queue_clear(vp, false);
    free(vp->ring);
    vp->ring = NULL;
    if (vp->local_tx) {
        lume_local_media_sender_close(vp->local_tx);
        vp->local_tx = NULL;
    }
    if (vp->lau1_fd >= 0) {
        close(vp->lau1_fd);
        vp->lau1_fd = -1;
    }
    free(vp);
}

int lume_ml_video_submit_du(LumeMlVideoPipeline *vp, const LumeMlDecodeUnit *du) {
    if (!vp || !du || !du->buffer_list) return LUME_ML_DR_NEED_IDR;
    vp->stats.decode_units_in++;

    /* Check peer KEY_REQUEST backchannel non-blockingly. */
    (void)lume_ml_video_poll_key_request(vp, 0);

    bool saw_vps = false;
    bool saw_sps = false;
    bool saw_pps = false;
    bool saw_av1_seq = false;
    bool saw_idr = (du->frame_type == LUME_ML_FRAME_TYPE_IDR);
    size_t raw_total = 0u;

    for (const LumeMlBufferEntry *e = du->buffer_list; e != NULL; e = e->next) {
        if (!e->data || e->length == 0u) continue;
        if (e->length > LUME_ML_VIDEO_MAX_AU_BYTES || raw_total > LUME_ML_VIDEO_MAX_AU_BYTES - e->length) {
            vp->awaiting_idr = true;
            vp->stats.awaiting_idr = true;
            vp->stats.idr_requests_out++;
            return LUME_ML_DR_NEED_IDR;
        }
        raw_total += e->length;

        if (vp->codec == LUME_ML_CODEC_AV1) {
            scan_av1_obus(vp, e->data, e->length, &saw_av1_seq, &saw_idr);
        } else {
            if (e->buffer_type == LUME_ML_BUFFER_TYPE_VPS) {
                store_param_set(vp->vps, &vp->vps_len, e->data, e->length, true,
                                &vp->stats.param_sets_cached);
                saw_vps = true;
            } else if (e->buffer_type == LUME_ML_BUFFER_TYPE_SPS) {
                store_param_set(vp->sps, &vp->sps_len, e->data, e->length, true,
                                &vp->stats.param_sets_cached);
                saw_sps = true;
            } else if (e->buffer_type == LUME_ML_BUFFER_TYPE_PPS) {
                store_param_set(vp->pps, &vp->pps_len, e->data, e->length, true,
                                &vp->stats.param_sets_cached);
                saw_pps = true;
            } else {
                scan_annexb_params(vp, e->data, e->length, &saw_vps, &saw_sps, &saw_pps, &saw_idr);
            }
        }
    }

    if (raw_total == 0u) {
        return LUME_ML_DR_OK;
    }

    /* Compute extra parameter-set prepend bytes for IDR frames missing in-band headers. */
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

    size_t total_len = prepend_bytes + raw_total;
    if (total_len > LUME_ML_VIDEO_MAX_AU_BYTES || total_len > vp->max_gop_bytes) {
        vp->awaiting_idr = true;
        vp->stats.awaiting_idr = true;
        vp->stats.idr_requests_out++;
        return LUME_ML_DR_NEED_IDR;
    }

    /* If we are awaiting an IDR (after backpressure or peer KEY_REQUEST), safely drop
     * non-keyframes and keep signaling DR_NEED_IDR until a fresh keyframe arrives. */
    if (!saw_idr && (vp->awaiting_idr || vp->pending_idr_request)) {
        vp->stats.dropped_non_key_backpressure++;
        vp->stats.idr_requests_out++;
        return LUME_ML_DR_NEED_IDR;
    }

    if (saw_idr) {
        /* Latest-1-GOP invariant: a fresh IDR replaces any older queued GOP. */
        if (vp->ring_count > 0u) {
            gop_queue_clear(vp, true);
        }
        vp->awaiting_idr = false;
        vp->pending_idr_request = false;
        vp->stats.awaiting_idr = false;
        vp->stats.keyframes_in++;
    } else {
        /* Backpressure overflow on non-keyframe: drop stale non-keyframe(s), enter
         * awaiting_idr gate, and request IDR from Sunshine (DR_NEED_IDR). */
        if (vp->ring_count >= vp->max_gop_frames ||
            vp->ring_bytes + total_len > vp->max_gop_bytes) {
            vp->stats.dropped_non_key_backpressure++;
            vp->awaiting_idr = true;
            vp->stats.awaiting_idr = true;
            vp->stats.idr_requests_out++;
            return LUME_ML_DR_NEED_IDR;
        }
    }

    uint8_t *au = (uint8_t *)malloc(total_len);
    if (!au) {
        vp->awaiting_idr = true;
        vp->stats.awaiting_idr = true;
        vp->stats.idr_requests_out++;
        return LUME_ML_DR_NEED_IDR;
    }

    size_t off = 0u;
    if (prepend_bytes > 0u) {
        vp->stats.param_sets_prepended++;
        if (vp->codec == LUME_ML_CODEC_H264) {
            if (!saw_sps && vp->sps_len > 0u) {
                memcpy(au + off, vp->sps, vp->sps_len);
                off += vp->sps_len;
            }
            if (!saw_pps && vp->pps_len > 0u) {
                memcpy(au + off, vp->pps, vp->pps_len);
                off += vp->pps_len;
            }
        } else if (vp->codec == LUME_ML_CODEC_H265) {
            if (!saw_vps && vp->vps_len > 0u) {
                memcpy(au + off, vp->vps, vp->vps_len);
                off += vp->vps_len;
            }
            if (!saw_sps && vp->sps_len > 0u) {
                memcpy(au + off, vp->sps, vp->sps_len);
                off += vp->sps_len;
            }
            if (!saw_pps && vp->pps_len > 0u) {
                memcpy(au + off, vp->pps, vp->pps_len);
                off += vp->pps_len;
            }
        } else if (vp->codec == LUME_ML_CODEC_AV1) {
            if (!saw_av1_seq && vp->av1_seq_hdr_len > 0u) {
                memcpy(au + off, vp->av1_seq_hdr, vp->av1_seq_hdr_len);
                off += vp->av1_seq_hdr_len;
            }
        }
    }

    for (const LumeMlBufferEntry *e = du->buffer_list; e != NULL; e = e->next) {
        if (!e->data || e->length == 0u) continue;
        memcpy(au + off, e->data, e->length);
        off += e->length;
    }

    /* Double-check H.264/H.265 keyframe status with rtc/annexb.c. */
    if (!saw_idr && (vp->codec == LUME_ML_CODEC_H264 || vp->codec == LUME_ML_CODEC_H265)) {
        uint32_t rtc_c = (vp->codec == LUME_ML_CODEC_H265) ? LUME_CODEC_H265 : LUME_CODEC_H264;
        if (lume_annexb_is_key(au, off, rtc_c)) {
            saw_idr = true;
            vp->stats.keyframes_in++;
        }
    }

    uint32_t tail = (vp->ring_head + vp->ring_count) % vp->max_gop_frames;
    MlQueuedAu *slot = &vp->ring[tail];
    slot->seq = ++vp->next_seq;
    slot->capture_ts_us = du->receive_time_us ? du->receive_time_us : lume_ml_mono_us();
    slot->media_pts_us = du->presentation_time_us ? du->presentation_time_us : slot->capture_ts_us;
    slot->is_key = saw_idr;
    slot->data = au;
    slot->len = off;

    vp->ring_count++;
    vp->ring_bytes += off;
    vp->stats.aus_queued++;
    vp->stats.queued_frames = vp->ring_count;
    vp->stats.queued_bytes = vp->ring_bytes;
    return LUME_ML_DR_OK;
}

int lume_ml_video_flush(LumeMlVideoPipeline *vp, uint32_t max_frames) {
    if (!vp) return -EINVAL;
    uint32_t flushed = 0u;
    while (vp->ring_count > 0u && (max_frames == 0u || flushed < max_frames)) {
        MlQueuedAu *slot = &vp->ring[vp->ring_head];
        int rc = 0;

        if (vp->egress_mode == LUME_ML_VIDEO_EGRESS_D2_LOCAL_SHM && vp->local_tx) {
            uint32_t flags = slot->is_key ? LUME_LOCAL_MEDIA_FLAG_KEY : 0u;
            rc = lume_local_media_sender_send_au(vp->local_tx, slot->seq,
                                                 slot->capture_ts_us, slot->media_pts_us,
                                                 slot->data, slot->len, flags);
        } else if (vp->egress_mode == LUME_ML_VIDEO_EGRESS_LAU1_TCP && vp->lau1_fd >= 0) {
            LumeAuHeader hdr;
            memset(&hdr, 0, sizeof(hdr));
            hdr.type = LUME_AU_PKT_AU;
            hdr.codec = (vp->codec == LUME_ML_CODEC_H265) ? (uint8_t)LUME_CODEC_H265 : (uint8_t)LUME_CODEC_H264;
            hdr.flags = slot->is_key ? LUME_AU_FLAG_KEY : 0u;
            hdr.tile_id = vp->tile_id;
            hdr.stream_id = vp->stream_id;
            hdr.seq = slot->seq;
            hdr.capture_ts_us = slot->capture_ts_us;
            rc = lume_au_send(vp->lau1_fd, LUME_AU_TRANSPORT_TCP, &hdr, slot->data, slot->len, 0u);
        }

        if (rc == 0 && vp->sink_cb) {
            rc = vp->sink_cb(vp->sink_ctx, slot->seq, slot->capture_ts_us, slot->media_pts_us,
                             vp->codec, slot->is_key, slot->data, slot->len);
        }

        free(slot->data);
        slot->data = NULL;
        vp->ring_bytes -= slot->len;
        slot->len = 0u;
        vp->ring_head = (vp->ring_head + 1u) % vp->max_gop_frames;
        vp->ring_count--;
        vp->stats.queued_frames = vp->ring_count;
        vp->stats.queued_bytes = vp->ring_bytes;

        if (rc != 0) {
            vp->stats.send_errors++;
            vp->awaiting_idr = true;
            vp->stats.awaiting_idr = true;
            return rc;
        }
        vp->stats.aus_flushed++;
        flushed++;
    }
    return (int)flushed;
}

int lume_ml_video_poll_key_request(LumeMlVideoPipeline *vp, int timeout_ms) {
    if (!vp) return -EINVAL;

    if (vp->egress_mode == LUME_ML_VIDEO_EGRESS_D2_LOCAL_SHM && vp->local_tx) {
        LumeLocalMediaKeyRequest kr;
        int rc = lume_local_media_sender_poll_key_request(vp->local_tx, &kr, timeout_ms);
        if (rc == 1) {
            vp->pending_idr_request = true;
            vp->awaiting_idr = true;
            vp->stats.awaiting_idr = true;
            vp->stats.idr_requests_from_peer++;
        }
        return rc;
    }

    if (vp->egress_mode == LUME_ML_VIDEO_EGRESS_LAU1_TCP && vp->lau1_fd >= 0) {
        struct pollfd pfd;
        pfd.fd = vp->lau1_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr;
        do {
            pr = poll(&pfd, 1, timeout_ms);
        } while (pr < 0 && errno == EINTR);
        if (pr < 0) return -errno;
        if (pr == 0) return 0;
        if ((pfd.revents & (POLLERR | POLLNVAL)) != 0) return -EIO;
        if ((pfd.revents & POLLIN) == 0) {
            return ((pfd.revents & POLLHUP) != 0) ? -ECONNRESET : 0;
        }

        while (vp->key_rx_used < ML_LAU1_KEY_REQ_BYTES) {
            ssize_t n;
            do {
                n = recv(vp->lau1_fd,
                         vp->key_rx_buf + vp->key_rx_used,
                         ML_LAU1_KEY_REQ_BYTES - vp->key_rx_used,
                         MSG_DONTWAIT);
            } while (n < 0 && errno == EINTR);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
                vp->key_rx_used = 0u;
                return -errno;
            }
            if (n == 0) {
                vp->key_rx_used = 0u;
                return -ECONNRESET;
            }
            vp->key_rx_used += (size_t)n;
        }
        vp->key_rx_used = 0u;
        LumeAuKeyRequest kr;
        int rc = lume_au_parse_key_request(vp->key_rx_buf, ML_LAU1_KEY_REQ_BYTES, &kr);
        if (rc != 0) return rc;
        vp->pending_idr_request = true;
        vp->awaiting_idr = true;
        vp->stats.awaiting_idr = true;
        vp->stats.idr_requests_from_peer++;
        return 1;
    }

    return 0;
}

bool lume_ml_video_has_cached_params(const LumeMlVideoPipeline *vp) {
    if (!vp) return false;
    if (vp->codec == LUME_ML_CODEC_H264) {
        return vp->sps_len > 0u && vp->pps_len > 0u;
    }
    if (vp->codec == LUME_ML_CODEC_H265) {
        return vp->vps_len > 0u && vp->sps_len > 0u && vp->pps_len > 0u;
    }
    if (vp->codec == LUME_ML_CODEC_AV1) {
        return vp->av1_seq_hdr_len > 0u;
    }
    return false;
}

void lume_ml_video_get_stats(const LumeMlVideoPipeline *vp, LumeMlVideoStats *out) {
    if (!vp || !out) return;
    *out = vp->stats;
}
