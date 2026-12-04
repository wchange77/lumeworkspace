/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * FFmpeg hardware demux/pull adaptation layer (argv-only posix_spawn, zero shell)
 * and incremental Annex-B H.264/H.265 AU framer.
 */
#ifndef LUME_STREAM_FFMPEG_H
#define LUME_STREAM_FFMPEG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "lume_stream_url.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_FFMPEG_MAX_ARGS        64u
#define LUME_FFMPEG_ARG_BUF_CAP     4096u
#define LUME_STREAM_MAX_CONFIG_SIZE (64u * 1024u)
#define LUME_STREAM_MAX_AU_SIZE     (1024u * 1024u)

typedef enum LumeStreamHwAccel {
    LUME_HWACCEL_AUTO       = 0,
    LUME_HWACCEL_RKMPP      = 1, /* RK3588 Linux */
    LUME_HWACCEL_VAAPI      = 2, /* NUC x86_64 Linux */
    LUME_HWACCEL_MEDIACODEC = 3, /* RK3566 Android */
    LUME_HWACCEL_SOFTWARE   = 4
} LumeStreamHwAccel;

typedef enum LumeStreamTargetHint {
    LUME_TARGET_AUTO   = 0,
    LUME_TARGET_RK3588 = 1,
    LUME_TARGET_NUC    = 2,
    LUME_TARGET_RK3566 = 3,
    LUME_TARGET_HOST   = 4
} LumeStreamTargetHint;

typedef enum LumeStreamVideoCodec {
    LUME_STREAM_CODEC_H264 = 1,
    LUME_STREAM_CODEC_H265 = 2
} LumeStreamVideoCodec;

typedef struct LumeStreamHwProbe {
    bool has_rkmpp_dev;
    bool has_vaapi_render_node;
    bool is_android;
    bool is_x86_64;
    bool is_arm64;
} LumeStreamHwProbe;

typedef struct LumeFfmpegPullSpec {
    const char *ffmpeg_bin;          /* NULL defaults to "ffmpeg" */
    const char *url;                 /* strictly validated stream URL */
    uint32_t url_allowed_mask;       /* 0 defaults to LUME_URL_MASK_ALL_PULL */
    uint32_t url_flags;              /* LUME_URL_FLAG_* */
    LumeStreamHwAccel hwaccel;       /* AUTO selects via platform probe */
    LumeStreamTargetHint target;     /* AUTO probes host */
    LumeStreamVideoCodec codec;      /* H264 or H265 */
    bool copy_video_bitstream;       /* true: zero-reencode Annex-B demux */
    bool enable_audio_pcm;           /* true: emit 48 kHz stereo PCM on audio_pipe_fd */
    bool audio_pcm_f32;              /* false: s16le (default), true: f32le */
    int audio_pipe_fd;               /* fd >= 3 for pipe:<fd> output when enable_audio_pcm */
    double start_pos_sec;            /* >= 0.0; >0 emits -ss */
    double playback_rate;            /* 0.0 -> default 1.0; allowed [0.25, 4.0] */
    bool rtsp_tcp;                   /* true: -rtsp_transport tcp */
    uint32_t rw_timeout_us;          /* 0 -> default 5000000 us */
} LumeFfmpegPullSpec;

typedef struct LumeFfmpegArgv {
    char *argv[LUME_FFMPEG_MAX_ARGS + 1u];
    size_t argc;
    char storage[LUME_FFMPEG_ARG_BUF_CAP];
    size_t storage_used;
    LumeStreamHwAccel resolved_hwaccel;
    LumeStreamScheme resolved_scheme;
} LumeFfmpegArgv;

typedef struct LumeFfmpegPullProc {
    pid_t pid;
    int video_fd;
    int audio_fd;
    bool running;
} LumeFfmpegPullProc;

typedef void (*LumeStreamAuCallback)(void *ctx,
                                     const uint8_t *au,
                                     size_t au_len,
                                     bool is_key,
                                     uint64_t seq);

typedef struct LumeStreamAnnexbFramer {
    LumeStreamVideoCodec codec;
    uint8_t *buf;
    size_t len;
    size_t cap;
    uint8_t param_sets[LUME_STREAM_MAX_CONFIG_SIZE];
    size_t param_len;
    uint64_t next_seq;
    uint64_t dropped_oversize;
    bool has_vcl_in_au;
    bool au_is_key;
} LumeStreamAnnexbFramer;

const char *lume_stream_hwaccel_name(LumeStreamHwAccel accel);

/* Probes current host capabilities without spawning external processes. */
void lume_stream_probe_host_hw(LumeStreamHwProbe *out);

/* Deterministic HW accel resolver (RK3588 -> rkmpp, NUC -> vaapi, RK3566 -> mediacodec, else software). */
LumeStreamHwAccel lume_stream_resolve_hwaccel(LumeStreamTargetHint target,
                                              LumeStreamHwAccel requested,
                                              const LumeStreamHwProbe *probe);

/* Builds argv-only FFmpeg pull/demux command with strict protocol_whitelist and URL validation. */
int lume_ffmpeg_build_pull_argv(const LumeFfmpegPullSpec *spec,
                                const LumeStreamHwProbe *probe_override,
                                LumeFfmpegArgv *out);

/* Spawns FFmpeg via posix_spawn with video stdout pipe and optional audio pipe (no shell). */
int lume_ffmpeg_pull_start(LumeFfmpegPullProc *proc, const LumeFfmpegPullSpec *spec);

/* Terminates FFmpeg cleanly (SIGTERM -> bounded wait -> SIGKILL -> waitpid) and closes pipes. */
int lume_ffmpeg_pull_stop(LumeFfmpegPullProc *proc, uint32_t grace_ms);

/* Incremental Annex-B H.264/H.265 AU framer for FFmpeg video pipe chunks. */
int lume_stream_annexb_framer_init(LumeStreamAnnexbFramer *f, LumeStreamVideoCodec codec);
void lume_stream_annexb_framer_reset(LumeStreamAnnexbFramer *f);
void lume_stream_annexb_framer_destroy(LumeStreamAnnexbFramer *f);
int lume_stream_annexb_framer_feed(LumeStreamAnnexbFramer *f,
                                   const uint8_t *data,
                                   size_t len,
                                   LumeStreamAuCallback cb,
                                   void *ctx);
int lume_stream_annexb_framer_flush(LumeStreamAnnexbFramer *f,
                                    LumeStreamAuCallback cb,
                                    void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* LUME_STREAM_FFMPEG_H */
