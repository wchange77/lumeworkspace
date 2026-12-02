/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Rockchip MPP hardware decode backend (H.264 / H.265 -> linear NV12 DMA-BUF).
 *
 * Built only when the system provides librockchip_mpp (Apache-2.0) and its
 * headers; CMake links the shared library and refuses a static archive. Only
 * lume-decode-worker contains this file (ADR-001 A1), and there is no software
 * fallback: anything MPP cannot decode is reported as an error.
 *
 * Uses the public MPI API as in MPP's own mpi_dec_test: complete AUs in
 * (split_parse = 0), frames out in decode order (fast_out), and a bounded DRM
 * buffer group so the decoder never allocates past RKMPP_BUF_COUNT buffers.
 */

#define _GNU_SOURCE
#include "decode_backend.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <rockchip/rk_mpi.h>
#include <rockchip/rk_vdec_cfg.h>

#include "lume_frame_ingress.h"
#include "lume_rtc_wire.h"

/* shortcut: covers DPB <= 15 frames + 3 FrameIngress slots + 2 in decode;
 * size it from the SPS (max_dec_frame_buffering) if memory gets tight. */
#define RKMPP_BUF_COUNT 20

typedef struct RkDec {
    MppCtx ctx;
    MppApi* mpi;
    MppBufferGroup grp;
    bool warned_fmt;
} RkDec;

static void rk_close(void* p) {
    RkDec* d = p;
    if (d == NULL) {
        return;
    }
    if (d->ctx != NULL) {
        d->mpi->reset(d->ctx);
        mpp_destroy(d->ctx);
    }
    if (d->grp != NULL) {
        mpp_buffer_group_put(d->grp);
    }
    free(d);
}

static void rk_cfg_u32(MppDecCfg cfg, const char* key, RK_U32 val) {
    if (mpp_dec_cfg_set_u32(cfg, key, val) != MPP_OK) {
        fprintf(stderr, "lume-decode-worker: rkmpp: cfg %s not supported by this MPP\n", key);
    }
}

static int rk_open(const LumeDecOpts* o, void** out) {
    RkDec* d = calloc(1, sizeof *d);
    if (d == NULL) {
        return -ENOMEM;
    }
    if (mpp_create(&d->ctx, &d->mpi) != MPP_OK) {
        d->ctx = NULL;
        rk_close(d);
        return -ENODEV;
    }
    /* Blocking get_frame with a 20 ms timeout. MPP reads this as RK_S64 or as
     * a 32-bit MppPollType depending on version; an RK_S64 holding a small
     * value is correct for both on little-endian targets. */
    RK_S64 timeout_ms = 20;
    if (d->mpi->control(d->ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout_ms) != MPP_OK) {
        /* Without it get_frame blocks forever and the worker cannot shut down. */
        fprintf(stderr, "lume-decode-worker: rkmpp: MPP_SET_OUTPUT_TIMEOUT failed\n");
        rk_close(d);
        return -ENODEV;
    }

    MppCodingType type = (o->codec == LUME_CODEC_H265) ? MPP_VIDEO_CodingHEVC : MPP_VIDEO_CodingAVC;
    if (mpp_init(d->ctx, MPP_CTX_DEC, type) != MPP_OK) {
        rk_close(d);
        return -ENODEV;
    }

    MppDecCfg cfg = NULL;
    if (mpp_dec_cfg_init(&cfg) == MPP_OK) {
        d->mpi->control(d->ctx, MPP_DEC_GET_CFG, cfg);
        rk_cfg_u32(cfg, "base:split_parse", 0); /* we hand over complete AUs */
        rk_cfg_u32(cfg, "base:fast_out", 1);    /* output in decode order, no reorder wait */
        if (d->mpi->control(d->ctx, MPP_DEC_SET_CFG, cfg) != MPP_OK) {
            fprintf(stderr, "lume-decode-worker: rkmpp: MPP_DEC_SET_CFG failed\n");
        }
        mpp_dec_cfg_deinit(cfg);
    }
    *out = d;
    return 0;
}

static int rk_put_au(void* p, const uint8_t* au, size_t len, uint64_t seq) {
    RkDec* d = p;
    MppPacket pkt = NULL;
    /* MPP copies the packet into its own stream buffer before returning. */
    if (mpp_packet_init(&pkt, (void*)(uintptr_t)au, len) != MPP_OK) {
        return -ENOMEM;
    }
    mpp_packet_set_pts(pkt, (RK_S64)seq);
    MPP_RET r;
    /* Input queue full means the VPU is behind; wait a bounded time (this is
     * the isolated worker, never the RTC or render thread). */
    for (int tries = 0; (r = d->mpi->decode_put_packet(d->ctx, pkt)) == MPP_ERR_BUFFER_FULL && tries < 50;
         ++tries) {
        usleep(1000);
    }
    mpp_packet_deinit(&pkt);
    return r == MPP_OK ? 0 : -EIO;
}

static int rk_info_change(RkDec* d, MppFrame f) {
    size_t buf_size = mpp_frame_get_buf_size(f);
    if (d->grp == NULL) {
        if (mpp_buffer_group_get_internal(&d->grp, MPP_BUFFER_TYPE_DRM) != MPP_OK) {
            d->grp = NULL;
            return -ENOMEM;
        }
        if (d->mpi->control(d->ctx, MPP_DEC_SET_EXT_BUF_GROUP, d->grp) != MPP_OK) {
            /* Not attached: drop it so the next info change starts over. */
            mpp_buffer_group_put(d->grp);
            d->grp = NULL;
            return -EIO;
        }
    } else {
        /* Buffers still held downstream stay valid; MPP frees them on release. */
        mpp_buffer_group_clear(d->grp);
    }
    if (mpp_buffer_group_limit_config(d->grp, buf_size, RKMPP_BUF_COUNT) != MPP_OK) {
        return -ENOMEM;
    }
    return d->mpi->control(d->ctx, MPP_DEC_SET_INFO_CHANGE_READY, NULL) == MPP_OK ? 0 : -EIO;
}

static int rk_get_frame(void* p, LumeDecFrame* out, int timeout_ms) {
    RkDec* d = p;
    (void)timeout_ms; /* fixed at open (MPP_SET_OUTPUT_TIMEOUT) */
    MppFrame f = NULL;
    MPP_RET r = d->mpi->decode_get_frame(d->ctx, &f);
    if (r == MPP_ERR_TIMEOUT || (r == MPP_OK && f == NULL)) {
        return 0;
    }
    if (r != MPP_OK) {
        return -EIO;
    }
    if (mpp_frame_get_info_change(f)) {
        int rc = rk_info_change(d, f);
        mpp_frame_deinit(&f);
        return rc == 0 ? 0 : rc;
    }
    MppBuffer buf = mpp_frame_get_buffer(f);
    if (buf == NULL) { /* EOS marker or empty frame */
        mpp_frame_deinit(&f);
        return 0;
    }
    if (mpp_frame_get_errinfo(f) != 0 || mpp_frame_get_discard(f) != 0) {
        mpp_frame_deinit(&f);
        return -EBADMSG;
    }
    MppFrameFormat fmt = mpp_frame_get_fmt(f);
#ifdef MPP_FRAME_FMT_IS_FBC
    bool fbc = MPP_FRAME_FMT_IS_FBC(fmt);
#else
    bool fbc = false; /* MPP without FBC support never emits it */
#endif
    if ((fmt & MPP_FRAME_FMT_MASK) != MPP_FMT_YUV420SP || fbc) {
        /* 10-bit (Rockchip compact, not P010) and AFBC are out of the v0.1
         * box profile (ADR-001 A2): reject instead of converting on the CPU. */
        if (!d->warned_fmt) {
            fprintf(stderr, "lume-decode-worker: rkmpp: unsupported output format 0x%x (8-bit NV12 only)\n",
                    (unsigned)fmt);
            d->warned_fmt = true;
        }
        mpp_frame_deinit(&f);
        return -ENOTSUP;
    }
    RK_U32 hor = mpp_frame_get_hor_stride(f);
    RK_U32 ver = mpp_frame_get_ver_stride(f);
    uint64_t uv_off = (uint64_t)hor * ver; /* the wire carries a 32-bit plane offset */
    int fd = mpp_buffer_get_fd(buf);
    if (fd < 0 || hor == 0 || ver == 0 || uv_off > UINT32_MAX) {
        mpp_frame_deinit(&f);
        return -EIO;
    }
    memset(out, 0, sizeof *out);
    out->seq = (uint64_t)mpp_frame_get_pts(f);
    out->fd = fd;
    out->width = mpp_frame_get_width(f);
    out->height = mpp_frame_get_height(f);
    out->stride[0] = out->stride[1] = hor;
    out->offset[0] = 0;
    out->offset[1] = (uint32_t)uv_off;
    out->modifier = 0; /* DRM_FORMAT_MOD_LINEAR */
    out->format = LUME_FMT_NV12;
    out->handle_kind = LUME_HANDLE_DMABUF_FD;
    out->priv = f; /* the MppFrame keeps its buffer referenced until release */
    return 1;
}

static void rk_release(void* p, void* priv) {
    (void)p;
    MppFrame f = priv;
    mpp_frame_deinit(&f);
}

const LumeDecBackend lume_backend_rkmpp = {
    "rkmpp", rk_open, rk_put_au, rk_get_frame, rk_release, rk_close,
};
