/* SPDX-License-Identifier: GPL-3.0-only */
#include "session.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <drm_fourcc.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>

#include "lume_rtc_wire.h"

struct LinuxDecoder {
    AVCodecContext *codec;
    AVPacket *packet;
    AVFrame *frame;
    enum AVPixelFormat format;
    uint64_t serial;
    bool warned_layout;
};

static enum AVPixelFormat gpu_format(AVCodecContext *ctx, const enum AVPixelFormat *formats) {
    LinuxDecoder *d = ctx->opaque;
    for (; *formats != AV_PIX_FMT_NONE; formats++)
        if (*formats == d->format)
            return *formats;
    return AV_PIX_FMT_NONE;
}

void linux_decoder_close(LinuxDecoder *d) {
    if (d) {
        av_frame_free(&d->frame);
        av_packet_free(&d->packet);
        avcodec_free_context(&d->codec);
        free(d);
    }
}

LinuxDecoder *linux_decoder_open(int target, const char *node, uint32_t video) {
    LinuxDecoder *d = calloc(1, sizeof(*d));
    if (!d)
        return NULL;
    bool hevc = video == LUME_CODEC_H265;
    const AVCodec *codec = target == 1
        ? avcodec_find_decoder(hevc ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264)
        : avcodec_find_decoder_by_name(hevc ? "hevc_rkmpp" : "h264_rkmpp");
    int rc = AVERROR_DECODER_NOT_FOUND;
    if (!codec)
        goto fail;
    d->codec = avcodec_alloc_context3(codec);
    d->packet = av_packet_alloc();
    d->frame = av_frame_alloc();
    rc = AVERROR(ENOMEM);
    if (!d->codec || !d->packet || !d->frame)
        goto fail;
    d->format = target == 1 ? AV_PIX_FMT_VAAPI : AV_PIX_FMT_DRM_PRIME;
    d->codec->get_format = gpu_format;
    d->codec->opaque = d;
    d->codec->max_pixels = 4096 * 2304;
    d->codec->thread_count = 1;
    d->codec->pkt_timebase = (AVRational){1, 1000000};
    if (target == 1) {
        rc = av_hwdevice_ctx_create(&d->codec->hw_device_ctx, AV_HWDEVICE_TYPE_VAAPI, node, NULL, 0);
        if (rc < 0)
            goto fail;
    }
    rc = avcodec_open2(d->codec, codec, NULL);
    if (rc >= 0)
        return d;
fail:
    char err[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(rc, err, sizeof(err));
    fprintf(stderr, "%s %s decoder: %s\n", target == 1 ? "VA-API" : "RKMPP",
            hevc ? "H.265" : "H.264", err);
    linux_decoder_close(d);
    return NULL;
}

void linux_decoder_reset(LinuxDecoder *d) { avcodec_flush_buffers(d->codec); }

int linux_decoder_push(LinuxDecoder *d, const uint8_t *au, size_t len, uint64_t capture) {
    if (len > LUME_AU_LIMIT_MAX_AU || capture > INT64_MAX)
        return AVERROR(EINVAL);
    int rc = av_new_packet(d->packet, (int)len);
    if (rc < 0)
        return rc;
    memcpy(d->packet->data, au, len);
    d->packet->pts = (int64_t)capture;
    rc = avcodec_send_packet(d->codec, d->packet);
    av_packet_unref(d->packet);
    return rc == AVERROR(EAGAIN) ? -EAGAIN : rc;
}

static void release_frame(void *ctx, uint64_t seq) {
    (void)seq;
    AVFrame *frame = ctx;
    av_frame_free(&frame);
}

static int describe(AVFrame *frame, LumeFrameDescriptor *out) {
    const AVDRMFrameDescriptor *drm = (const AVDRMFrameDescriptor *)frame->data[0];
    // shortcut: Contract 1 carries one fd and two planes, extend the descriptor
    // after HIL if a driver exports disjoint objects or auxiliary planes.
    if (!drm || drm->nb_objects != 1 || drm->objects[0].fd < 0 ||
        drm->objects[0].format_modifier == DRM_FORMAT_MOD_INVALID)
        return AVERROR(ENOTSUP);
    const AVDRMLayerDescriptor *l = drm->layers;
    const AVDRMPlaneDescriptor *y = &l->planes[0], *uv;
    LumePixelFormat format;
    if (drm->nb_layers == 1 && l->nb_planes == 2 &&
        (l->format == DRM_FORMAT_NV12 || l->format == DRM_FORMAT_P010)) {
        uv = &l->planes[1];
        format = l->format == DRM_FORMAT_NV12 ? LUME_FMT_NV12 : LUME_FMT_P010;
    } else if (drm->nb_layers == 2 && l[0].nb_planes == 1 && l[1].nb_planes == 1 &&
               ((l[0].format == DRM_FORMAT_R8 && l[1].format == DRM_FORMAT_GR88) ||
                (l[0].format == DRM_FORMAT_R16 && l[1].format == DRM_FORMAT_GR1616))) {
        uv = &l[1].planes[0];
        format = l->format == DRM_FORMAT_R8 ? LUME_FMT_NV12 : LUME_FMT_P010;
    } else {
        return AVERROR(ENOTSUP);
    }
    if (frame->width < 2 || frame->width > 4096 || frame->height < 2 || frame->height > 2304)
        return AVERROR(EINVAL);
    const AVDRMPlaneDescriptor *planes[] = {y, uv};
    for (unsigned i = 0; i < 2; ++i) {
        const AVDRMPlaneDescriptor *p = planes[i];
        if (p->object_index != 0 || p->pitch <= 0 || p->pitch > INT32_MAX ||
            p->offset < 0 || p->offset > INT32_MAX || (size_t)p->offset >= drm->objects[0].size)
            return AVERROR(EINVAL);
    }
    *out = (LumeFrameDescriptor){
        .width = (uint32_t)frame->width, .height = (uint32_t)frame->height,
        .stride = {(uint32_t)y->pitch, (uint32_t)uv->pitch},
        .offset = {(uint32_t)y->offset, (uint32_t)uv->offset},
        .modifier = drm->objects[0].format_modifier,
        .format = format, .handle_kind = LUME_HANDLE_DMABUF_FD, .native_handle = drm->objects[0].fd,
        .release_cb = release_frame, .release_ctx = frame,
    };
    return 0;
}

int linux_decoder_next(LinuxDecoder *d, LumeFrameDescriptor *out) {
    int rc = avcodec_receive_frame(d->codec, d->frame);
    if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF)
        return 0;
    if (rc < 0)
        return rc;
    AVFrame *prime = av_frame_alloc();
    if (!prime) {
        av_frame_unref(d->frame);
        return AVERROR(ENOMEM);
    }
    const int64_t capture = d->frame->pts;
    if (d->frame->format == AV_PIX_FMT_VAAPI) {
        prime->format = AV_PIX_FMT_DRM_PRIME;
        rc = av_hwframe_map(prime, d->frame, AV_HWFRAME_MAP_READ | AV_HWFRAME_MAP_DIRECT);
    } else if (d->frame->format == AV_PIX_FMT_DRM_PRIME) {
        av_frame_move_ref(prime, d->frame);
    } else {
        rc = AVERROR(ENOTSUP);
    }
    av_frame_unref(d->frame);
    if (rc >= 0)
        rc = describe(prime, out);
    if (rc < 0) {
        if (!d->warned_layout) {
            fprintf(stderr, "decoder could not export a supported NV12/P010 DMA-BUF (%d)\n", rc);
            d->warned_layout = true;
        }
        av_frame_free(&prime);
        return rc;
    }
    out->frame_seq = ++d->serial;
    out->capture_ts_us = capture > 0 ? (uint64_t)capture : 0;
    out->decode_done_ts_us = linux_box_clock_ns() / 1000;
    return 1;
}
