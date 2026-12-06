/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_stream_ffmpeg.h"
#include "stream_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

const char *lume_stream_hwaccel_name(LumeStreamHwAccel accel) {
    switch (accel) {
        case LUME_HWACCEL_RKMPP:      return "rkmpp";
        case LUME_HWACCEL_VAAPI:      return "vaapi";
        case LUME_HWACCEL_MEDIACODEC: return "mediacodec";
        case LUME_HWACCEL_SOFTWARE:   return "software";
        case LUME_HWACCEL_AUTO:
        default:                      return "auto";
    }
}

void lume_stream_probe_host_hw(LumeStreamHwProbe *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
#if defined(__ANDROID__)
    out->is_android = true;
#endif
#if defined(__x86_64__) || defined(_M_X64)
    out->is_x86_64 = true;
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    out->is_arm64 = true;
#endif
#if defined(__linux__)
    if (access("/dev/mpp_service", F_OK) == 0 || access("/dev/rkvdec", F_OK) == 0) {
        out->has_rkmpp_dev = true;
    }
    if (access("/dev/dri/renderD128", F_OK) == 0) {
        out->has_vaapi_render_node = true;
    }
#endif
}

LumeStreamHwAccel lume_stream_resolve_hwaccel(LumeStreamTargetHint target,
                                              LumeStreamHwAccel requested,
                                              const LumeStreamHwProbe *probe) {
    if (requested != LUME_HWACCEL_AUTO) {
        return requested;
    }
    switch (target) {
        case LUME_TARGET_RK3588: return LUME_HWACCEL_RKMPP;
        case LUME_TARGET_NUC:    return LUME_HWACCEL_VAAPI;
        case LUME_TARGET_RK3566: return LUME_HWACCEL_MEDIACODEC;
        case LUME_TARGET_HOST:   return LUME_HWACCEL_SOFTWARE;
        case LUME_TARGET_AUTO:
        default:
            break;
    }
    LumeStreamHwProbe local_probe;
    if (!probe) {
        lume_stream_probe_host_hw(&local_probe);
        probe = &local_probe;
    }
    if (probe->is_android) {
        return LUME_HWACCEL_MEDIACODEC;
    }
    if (probe->has_rkmpp_dev) {
        return LUME_HWACCEL_RKMPP;
    }
    if (probe->is_x86_64 && probe->has_vaapi_render_node) {
        return LUME_HWACCEL_VAAPI;
    }
    return LUME_HWACCEL_SOFTWARE;
}

static int push_arg(LumeFfmpegArgv *out, const char *arg) {
    if (!out || !arg || out->argc >= LUME_FFMPEG_MAX_ARGS) {
        return -ENOBUFS;
    }
    size_t len = strlen(arg) + 1u;
    if (out->storage_used + len > sizeof(out->storage)) {
        return -ENOBUFS;
    }
    char *dst = out->storage + out->storage_used;
    memcpy(dst, arg, len);
    out->storage_used += len;
    out->argv[out->argc++] = dst;
    out->argv[out->argc] = NULL;
    return 0;
}

static const char *protocol_whitelist_for_scheme(LumeStreamScheme scheme) {
    switch (scheme) {
        case LUME_STREAM_SCHEME_RTSP:   return "rtsp,rtp,udp,tcp";
        case LUME_STREAM_SCHEME_RTMP:   return "rtmp,tcp";
        case LUME_STREAM_SCHEME_SRT:    return "srt,udp";
        case LUME_STREAM_SCHEME_HTTP:   return "http,tcp,hls";
        case LUME_STREAM_SCHEME_HTTPS:  return "http,https,tcp,tls,hls";
        case LUME_STREAM_SCHEME_UDP:
        case LUME_STREAM_SCHEME_MPEGTS: return "udp,mpegts";
        default:                        return "";
    }
}

int lume_ffmpeg_build_pull_argv(const LumeFfmpegPullSpec *spec,
                                const LumeStreamHwProbe *probe_override,
                                LumeFfmpegArgv *out) {
    if (!spec || !spec->url || !out) return -EINVAL;
    if (spec->codec != LUME_STREAM_CODEC_H264 && spec->codec != LUME_STREAM_CODEC_H265) {
        return -EINVAL;
    }
    if (!isfinite(spec->start_pos_sec) || spec->start_pos_sec < 0.0 ||
        spec->start_pos_sec > (86400.0 * 365.0)) {
        return -EINVAL;
    }
    double rate = (spec->playback_rate == 0.0) ? 1.0 : spec->playback_rate;
    if (!isfinite(rate) || rate < 0.25 || rate > 4.0) {
        return -EINVAL;
    }
    if (spec->enable_audio_pcm && spec->audio_pipe_fd < 3) {
        return -EINVAL;
    }

    uint32_t mask = (spec->url_allowed_mask == 0u) ? LUME_URL_MASK_ALL_PULL : spec->url_allowed_mask;
    LumeStreamParsedUrl parsed;
    int rc = lume_stream_validate_url(spec->url, mask, spec->url_flags, LUME_STREAM_URL_MAX, &parsed);
    if (rc != 0) return rc;

    const char *bin = (spec->ffmpeg_bin && spec->ffmpeg_bin[0] != '\0') ? spec->ffmpeg_bin : "ffmpeg";
    for (size_t i = 0u; bin[i] != '\0'; i++) {
        unsigned char c = (unsigned char)bin[i];
        if (c <= 0x20u || c == 0x7Fu) return -EINVAL;
    }

    memset(out, 0, sizeof(*out));
    out->resolved_scheme = parsed.scheme;
    out->resolved_hwaccel = lume_stream_resolve_hwaccel(spec->target, spec->hwaccel, probe_override);

    if (push_arg(out, bin) != 0 ||
        push_arg(out, "-nostdin") != 0 ||
        push_arg(out, "-hide_banner") != 0 ||
        push_arg(out, "-loglevel") != 0 ||
        push_arg(out, "warning") != 0 ||
        push_arg(out, "-protocol_whitelist") != 0 ||
        push_arg(out, protocol_whitelist_for_scheme(parsed.scheme)) != 0 ||
        push_arg(out, "-fflags") != 0 ||
        push_arg(out, "nobuffer") != 0 ||
        push_arg(out, "-flags") != 0 ||
        push_arg(out, "low_delay") != 0) {
        return -ENOBUFS;
    }

    if (parsed.scheme == LUME_STREAM_SCHEME_RTSP) {
        if (push_arg(out, "-rtsp_transport") != 0 ||
            push_arg(out, spec->rtsp_tcp ? "tcp" : "udp") != 0) {
            return -ENOBUFS;
        }
    }

    if (parsed.scheme == LUME_STREAM_SCHEME_HTTP ||
        parsed.scheme == LUME_STREAM_SCHEME_HTTPS ||
        parsed.scheme == LUME_STREAM_SCHEME_RTMP) {
        uint32_t rw_us = spec->rw_timeout_us > 0u ? spec->rw_timeout_us : 5000000u;
        char rw_buf[32];
        snprintf(rw_buf, sizeof(rw_buf), "%u", rw_us);
        if (push_arg(out, "-rw_timeout") != 0 || push_arg(out, rw_buf) != 0) {
            return -ENOBUFS;
        }
    }

    if (spec->start_pos_sec > 0.0) {
        char ss_buf[32];
        snprintf(ss_buf, sizeof(ss_buf), "%.3f", spec->start_pos_sec);
        if (push_arg(out, "-ss") != 0 || push_arg(out, ss_buf) != 0) {
            return -ENOBUFS;
        }
    }

    if (!spec->copy_video_bitstream && out->resolved_hwaccel != LUME_HWACCEL_SOFTWARE) {
        if (push_arg(out, "-hwaccel") != 0 ||
            push_arg(out, lume_stream_hwaccel_name(out->resolved_hwaccel)) != 0) {
            return -ENOBUFS;
        }
        if (out->resolved_hwaccel == LUME_HWACCEL_VAAPI) {
            if (push_arg(out, "-vaapi_device") != 0 ||
                push_arg(out, "/dev/dri/renderD128") != 0) {
                return -ENOBUFS;
            }
        }
    }

    char effective_url[LUME_STREAM_URL_MAX + 1u];
    if (parsed.scheme == LUME_STREAM_SCHEME_MPEGTS) {
        /* Normalize mpegts://host:port to FFmpeg -f mpegts -i udp://host:port */
        if (push_arg(out, "-probesize") != 0 || push_arg(out, "65536") != 0 ||
            push_arg(out, "-analyzeduration") != 0 || push_arg(out, "500000") != 0 ||
            push_arg(out, "-f") != 0 || push_arg(out, "mpegts") != 0) {
            return -ENOBUFS;
        }
        snprintf(effective_url, sizeof(effective_url), "udp://%s", parsed.normalized + 9);
    } else if (parsed.scheme == LUME_STREAM_SCHEME_UDP || parsed.scheme == LUME_STREAM_SCHEME_SRT) {
        /* MediaMTX / OBS SRT & UDP carry MPEG-TS; bounding probe/analyze avoids a 5s startup stall. */
        if (push_arg(out, "-probesize") != 0 || push_arg(out, "65536") != 0 ||
            push_arg(out, "-analyzeduration") != 0 || push_arg(out, "500000") != 0 ||
            push_arg(out, "-f") != 0 || push_arg(out, "mpegts") != 0) {
            return -ENOBUFS;
        }
        snprintf(effective_url, sizeof(effective_url), "%s", parsed.normalized);
    } else {
        snprintf(effective_url, sizeof(effective_url), "%s", parsed.normalized);
    }

    if (push_arg(out, "-i") != 0 || push_arg(out, effective_url) != 0) {
        return -ENOBUFS;
    }

    /* Video output: Annex-B elementary stream to stdout (pipe:1). */
    const char *bsf = (spec->codec == LUME_STREAM_CODEC_H265) ? "hevc_mp4toannexb" : "h264_mp4toannexb";
    const char *vfmt = (spec->codec == LUME_STREAM_CODEC_H265) ? "hevc" : "h264";

    if (push_arg(out, "-map") != 0 || push_arg(out, "0:v:0") != 0 ||
        push_arg(out, "-an") != 0) {
        return -ENOBUFS;
    }
    if (spec->copy_video_bitstream) {
        if (push_arg(out, "-c:v") != 0 || push_arg(out, "copy") != 0 ||
            push_arg(out, "-bsf:v") != 0 || push_arg(out, bsf) != 0) {
            return -ENOBUFS;
        }
    } else {
        const char *venc = (spec->codec == LUME_STREAM_CODEC_H265) ? "libx265" : "libx264";
        if (out->resolved_hwaccel == LUME_HWACCEL_RKMPP) {
            venc = (spec->codec == LUME_STREAM_CODEC_H265) ? "hevc_rkmpp" : "h264_rkmpp";
        } else if (out->resolved_hwaccel == LUME_HWACCEL_VAAPI) {
            venc = (spec->codec == LUME_STREAM_CODEC_H265) ? "hevc_vaapi" : "h264_vaapi";
        } else if (out->resolved_hwaccel == LUME_HWACCEL_MEDIACODEC) {
            venc = (spec->codec == LUME_STREAM_CODEC_H265) ? "hevc_mediacodec" : "h264_mediacodec";
        }
        if (push_arg(out, "-c:v") != 0 || push_arg(out, venc) != 0) {
            return -ENOBUFS;
        }
    }
    if (push_arg(out, "-f") != 0 || push_arg(out, vfmt) != 0 || push_arg(out, "pipe:1") != 0) {
        return -ENOBUFS;
    }

    /* Optional Contract 5 audio output: 48 kHz stereo PCM on dedicated pipe fd. */
    if (spec->enable_audio_pcm) {
        char pipe_arg[32];
        snprintf(pipe_arg, sizeof(pipe_arg), "pipe:%d", spec->audio_pipe_fd);
        if (push_arg(out, "-map") != 0 || push_arg(out, "0:a:0?") != 0 ||
            push_arg(out, "-vn") != 0 ||
            push_arg(out, "-ac") != 0 || push_arg(out, "2") != 0 ||
            push_arg(out, "-ar") != 0 || push_arg(out, "48000") != 0) {
            return -ENOBUFS;
        }
        if (fabs(rate - 1.0) > 0.001) {
            char af_buf[64];
            if (rate < 0.5) {
                snprintf(af_buf, sizeof(af_buf), "atempo=0.5,atempo=%.3f", rate / 0.5);
            } else if (rate > 2.0) {
                snprintf(af_buf, sizeof(af_buf), "atempo=2.0,atempo=%.3f", rate / 2.0);
            } else {
                snprintf(af_buf, sizeof(af_buf), "atempo=%.3f", rate);
            }
            if (push_arg(out, "-af") != 0 || push_arg(out, af_buf) != 0) {
                return -ENOBUFS;
            }
        }
        if (push_arg(out, "-f") != 0 ||
            push_arg(out, spec->audio_pcm_f32 ? "f32le" : "s16le") != 0 ||
            push_arg(out, pipe_arg) != 0) {
            return -ENOBUFS;
        }
    }

    return 0;
}

static int relocate_fd_min(int *fd_ptr, int min_fd) {
    if (!fd_ptr || *fd_ptr < 0) return -EINVAL;
    if (*fd_ptr >= min_fd) return 0;
    int moved = fcntl(*fd_ptr, F_DUPFD_CLOEXEC, min_fd);
    if (moved < 0) return -errno;
    close(*fd_ptr);
    *fd_ptr = moved;
    return 0;
}

int lume_ffmpeg_pull_start(LumeFfmpegPullProc *proc, const LumeFfmpegPullSpec *spec) {
    if (!proc || !spec) return -EINVAL;
    if (proc->running && proc->pid > 0) return -EBUSY;

    int vpipe[2] = {-1, -1};
    int apipe[2] = {-1, -1};
    if (pipe(vpipe) != 0) return -errno;
    lume_stream_set_cloexec(vpipe[0]);
    lume_stream_set_cloexec(vpipe[1]);

    int rc = relocate_fd_min(&vpipe[0], 4);
    if (rc == 0) rc = relocate_fd_min(&vpipe[1], 4);
    if (rc != 0) {
        close(vpipe[0]);
        close(vpipe[1]);
        return rc;
    }

    LumeFfmpegPullSpec eff = *spec;
    if (eff.enable_audio_pcm) {
        if (pipe(apipe) != 0) {
            int err = errno;
            close(vpipe[0]);
            close(vpipe[1]);
            return -err;
        }
        lume_stream_set_cloexec(apipe[0]);
        lume_stream_set_cloexec(apipe[1]);
        rc = relocate_fd_min(&apipe[0], 4);
        if (rc == 0) rc = relocate_fd_min(&apipe[1], 4);
        if (rc != 0) {
            close(vpipe[0]);
            close(vpipe[1]);
            close(apipe[0]);
            close(apipe[1]);
            return rc;
        }
        eff.audio_pipe_fd = 3;
    }

    LumeFfmpegArgv cmd;
    rc = lume_ffmpeg_build_pull_argv(&eff, NULL, &cmd);
    if (rc != 0) {
        close(vpipe[0]);
        close(vpipe[1]);
        if (apipe[0] >= 0) close(apipe[0]);
        if (apipe[1] >= 0) close(apipe[1]);
        return rc;
    }

    posix_spawn_file_actions_t actions;
    int frc = posix_spawn_file_actions_init(&actions);
    if (frc != 0) {
        close(vpipe[0]);
        close(vpipe[1]);
        if (apipe[0] >= 0) close(apipe[0]);
        if (apipe[1] >= 0) close(apipe[1]);
        return -frc;
    }
    frc = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (frc == 0) frc = posix_spawn_file_actions_adddup2(&actions, vpipe[1], STDOUT_FILENO);
    if (frc == 0) frc = posix_spawn_file_actions_addclose(&actions, vpipe[0]);
    if (frc == 0) frc = posix_spawn_file_actions_addclose(&actions, vpipe[1]);
    if (frc == 0 && eff.enable_audio_pcm) {
        frc = posix_spawn_file_actions_adddup2(&actions, apipe[1], 3);
        if (frc == 0) frc = posix_spawn_file_actions_addclose(&actions, apipe[0]);
        if (frc == 0) frc = posix_spawn_file_actions_addclose(&actions, apipe[1]);
    }
    if (frc != 0) {
        (void)posix_spawn_file_actions_destroy(&actions);
        close(vpipe[0]);
        close(vpipe[1]);
        if (apipe[0] >= 0) close(apipe[0]);
        if (apipe[1] >= 0) close(apipe[1]);
        return -frc;
    }

    pid_t child = -1;
    rc = posix_spawnp(&child, cmd.argv[0], &actions, NULL, cmd.argv, environ);
    (void)posix_spawn_file_actions_destroy(&actions);

    close(vpipe[1]);
    if (apipe[1] >= 0) close(apipe[1]);

    if (rc != 0) {
        close(vpipe[0]);
        if (apipe[0] >= 0) close(apipe[0]);
        return -rc;
    }

    proc->pid = child;
    proc->video_fd = vpipe[0];
    proc->audio_fd = apipe[0];
    proc->running = true;
    return 0;
}

int lume_ffmpeg_pull_stop(LumeFfmpegPullProc *proc, uint32_t grace_ms) {
    if (!proc) return -EINVAL;
    if (proc->video_fd >= 0) {
        close(proc->video_fd);
        proc->video_fd = -1;
    }
    if (proc->audio_fd >= 0) {
        close(proc->audio_fd);
        proc->audio_fd = -1;
    }
    if (!proc->running || proc->pid <= 0) {
        proc->running = false;
        proc->pid = -1;
        return 0;
    }
    (void)kill(proc->pid, SIGTERM);
    uint64_t deadline = lume_stream_mono_ms() + (uint64_t)(grace_ms > 0u ? grace_ms : 1000u);
    int status = 0;
    for (;;) {
        pid_t w = waitpid(proc->pid, &status, WNOHANG);
        if (w == proc->pid || (w < 0 && errno == ECHILD)) {
            proc->running = false;
            proc->pid = -1;
            return 0;
        }
        if (lume_stream_mono_ms() >= deadline) break;
        lume_stream_sleep_ms(10u);
    }
    (void)kill(proc->pid, SIGKILL);
    pid_t w;
    do {
        w = waitpid(proc->pid, &status, 0);
    } while (w < 0 && errno == EINTR);
    proc->running = false;
    proc->pid = -1;
    return 0;
}

/* ---- Incremental Annex-B H.264 / H.265 AU framer ---- */

static size_t find_start_code(const uint8_t *buf, size_t len, size_t from, size_t *sc_len) {
    for (size_t i = from; i + 2u < len; i++) {
        if (buf[i] == 0x00u && buf[i + 1u] == 0x00u) {
            if (buf[i + 2u] == 0x01u) {
                *sc_len = 3u;
                return i;
            }
            if (i + 3u < len && buf[i + 2u] == 0x00u && buf[i + 3u] == 0x01u) {
                *sc_len = 4u;
                return i;
            }
        }
    }
    *sc_len = 0u;
    return len;
}

static void classify_nal(LumeStreamVideoCodec codec,
                         const uint8_t *nal,
                         size_t nal_len,
                         bool *is_param,
                         bool *is_vcl,
                         bool *is_key,
                         bool *is_aud,
                         bool *starts_new_pic) {
    *is_param = false;
    *is_vcl = false;
    *is_key = false;
    *is_aud = false;
    *starts_new_pic = false;
    if (nal_len == 0u) return;

    if (codec == LUME_STREAM_CODEC_H264) {
        uint8_t nt = nal[0] & 0x1Fu;
        if (nt == 7u || nt == 8u) *is_param = true;
        else if (nt == 9u) *is_aud = true;
        else if (nt >= 1u && nt <= 5u) {
            *is_vcl = true;
            if (nt == 5u) *is_key = true;
            /* first_mb_in_slice == 0 begins with leading '1' bit in Exp-Golomb */
            if (nal_len >= 2u && (nal[1] & 0x80u) != 0u) {
                *starts_new_pic = true;
            }
        }
    } else if (codec == LUME_STREAM_CODEC_H265) {
        uint8_t nt = (nal[0] >> 1) & 0x3Fu;
        if (nt == 32u || nt == 33u || nt == 34u) *is_param = true;
        else if (nt == 35u) *is_aud = true;
        else if (nt <= 31u) {
            *is_vcl = true;
            if (nt >= 16u && nt <= 21u) *is_key = true;
            /* first_slice_segment_in_pic_flag is MSB of byte 2 (after 2-byte NAL header) */
            if (nal_len >= 3u && (nal[2] & 0x80u) != 0u) {
                *starts_new_pic = true;
            }
        }
    }
}

static void emit_completed_au(LumeStreamAnnexbFramer *f,
                              const uint8_t *au,
                              size_t au_len,
                              bool is_key,
                              LumeStreamAuCallback cb,
                              void *ctx) {
    if (!cb || au_len == 0u) return;
    if (au_len > LUME_STREAM_MAX_AU_SIZE) {
        f->dropped_oversize++;
        return;
    }

    if (is_key && f->param_len > 0u) {
        bool already_has = (au_len >= f->param_len && memcmp(au, f->param_sets, f->param_len) == 0);
        if (!already_has) {
            if (f->param_len <= LUME_STREAM_MAX_AU_SIZE &&
                au_len <= LUME_STREAM_MAX_AU_SIZE - f->param_len) {
                uint8_t *merged = (uint8_t *)malloc(f->param_len + au_len);
                if (merged) {
                    memcpy(merged, f->param_sets, f->param_len);
                    memcpy(merged + f->param_len, au, au_len);
                    cb(ctx, merged, f->param_len + au_len, true, f->next_seq++);
                    free(merged);
                    return;
                }
            }
        }
    }
    cb(ctx, au, au_len, is_key, f->next_seq++);
}

int lume_stream_annexb_framer_init(LumeStreamAnnexbFramer *f, LumeStreamVideoCodec codec) {
    if (!f || (codec != LUME_STREAM_CODEC_H264 && codec != LUME_STREAM_CODEC_H265)) {
        return -EINVAL;
    }
    memset(f, 0, sizeof(*f));
    f->codec = codec;
    f->cap = 256u * 1024u;
    f->buf = (uint8_t *)malloc(f->cap);
    if (!f->buf) return -ENOMEM;
    f->next_seq = 1u;
    return 0;
}

void lume_stream_annexb_framer_reset(LumeStreamAnnexbFramer *f) {
    if (!f) return;
    f->len = 0u;
    f->param_len = 0u;
}

void lume_stream_annexb_framer_destroy(LumeStreamAnnexbFramer *f) {
    if (!f) return;
    free(f->buf);
    f->buf = NULL;
    f->len = 0u;
    f->cap = 0u;
}

static void cache_param_nal(LumeStreamAnnexbFramer *f,
                            const uint8_t *raw_nal_with_sc,
                            size_t full_len,
                            uint8_t nal_hdr) {
    bool reset_cache = (f->codec == LUME_STREAM_CODEC_H264 && (nal_hdr & 0x1Fu) == 7u) ||
                       (f->codec == LUME_STREAM_CODEC_H265 && ((nal_hdr >> 1) & 0x3Fu) == 32u);
    if (reset_cache) {
        f->param_len = 0u;
    } else if (f->param_len >= full_len &&
               memcmp(f->param_sets + (f->param_len - full_len), raw_nal_with_sc, full_len) == 0) {
        return; /* already cached */
    }
    if (f->param_len + full_len <= sizeof(f->param_sets)) {
        memcpy(f->param_sets + f->param_len, raw_nal_with_sc, full_len);
        f->param_len += full_len;
    }
}

int lume_stream_annexb_framer_feed(LumeStreamAnnexbFramer *f,
                                   const uint8_t *data,
                                   size_t len,
                                   LumeStreamAuCallback cb,
                                   void *ctx) {
    if (!f || !f->buf || (!data && len > 0u)) return -EINVAL;
    if (len == 0u) return 0;

    if (len > LUME_STREAM_MAX_AU_SIZE * 2u) {
        f->len = 0u;
        f->dropped_oversize++;
        return -EMSGSIZE;
    }

    if (f->len + len > f->cap) {
        size_t new_cap = f->cap;
        while (new_cap < f->len + len && new_cap < LUME_STREAM_MAX_AU_SIZE * 2u) {
            new_cap *= 2u;
        }
        if (new_cap < f->len + len) {
            f->len = 0u;
            f->dropped_oversize++;
            return -EMSGSIZE;
        }
        uint8_t *nb = (uint8_t *)realloc(f->buf, new_cap);
        if (!nb) return -ENOMEM;
        f->buf = nb;
        f->cap = new_cap;
    }
    memcpy(f->buf + f->len, data, len);
    f->len += len;

    size_t sc0 = 0u;
    size_t first = find_start_code(f->buf, f->len, 0u, &sc0);
    if (sc0 == 0u) {
        if (f->len > 4u) {
            memmove(f->buf, f->buf + f->len - 3u, 3u);
            f->len = 3u;
        }
        return 0;
    }
    if (first > 0u) {
        memmove(f->buf, f->buf + first, f->len - first);
        f->len -= first;
    }

    /* Scan NAL units that have a subsequent start code (guaranteed complete). */
    size_t au_start = 0u;
    size_t cur = 0u;
    size_t cur_sc = 0u;
    (void)find_start_code(f->buf, f->len, 0u, &cur_sc);
    bool has_vcl = false;
    bool au_key = false;

    while (cur + cur_sc < f->len) {
        size_t next_sc = 0u;
        size_t next = find_start_code(f->buf, f->len, cur + cur_sc, &next_sc);
        if (next_sc == 0u) {
            break; /* incomplete trailing NAL */
        }
        const uint8_t *nal = f->buf + cur + cur_sc;
        size_t nal_len = next - (cur + cur_sc);
        bool is_param = false, is_vcl = false, is_key = false, is_aud = false, new_pic = false;
        classify_nal(f->codec, nal, nal_len, &is_param, &is_vcl, &is_key, &is_aud, &new_pic);

        bool boundary = has_vcl && (is_aud || is_param || (is_vcl && new_pic));
        if (boundary) {
            emit_completed_au(f, f->buf + au_start, cur - au_start, au_key, cb, ctx);
            au_start = cur;
            has_vcl = false;
            au_key = false;
        }

        if (is_param && nal_len > 0u) {
            cache_param_nal(f, f->buf + cur, next - cur, nal[0]);
        }
        if (is_vcl) {
            has_vcl = true;
            if (is_key) au_key = true;
        }

        cur = next;
        cur_sc = next_sc;
    }

    if (au_start > 0u) {
        memmove(f->buf, f->buf + au_start, f->len - au_start);
        f->len -= au_start;
    }
    return 0;
}

int lume_stream_annexb_framer_flush(LumeStreamAnnexbFramer *f,
                                    LumeStreamAuCallback cb,
                                    void *ctx) {
    if (!f || !f->buf) return -EINVAL;
    if (f->len == 0u) return 0;

    size_t sc0 = 0u;
    size_t pos = find_start_code(f->buf, f->len, 0u, &sc0);
    if (sc0 == 0u) {
        f->len = 0u;
        return 0;
    }

    size_t au_start = pos;
    bool has_vcl = false;
    bool au_key = false;
    while (pos + sc0 < f->len) {
        size_t nsc = 0u;
        size_t next = find_start_code(f->buf, f->len, pos + sc0, &nsc);
        size_t end = (nsc > 0u) ? next : f->len;
        const uint8_t *nal = f->buf + pos + sc0;
        size_t nal_len = end - (pos + sc0);
        bool is_param = false, is_vcl = false, is_key = false, is_aud = false, new_pic = false;
        classify_nal(f->codec, nal, nal_len, &is_param, &is_vcl, &is_key, &is_aud, &new_pic);

        bool boundary = has_vcl && (is_aud || is_param || (is_vcl && new_pic));
        if (boundary) {
            emit_completed_au(f, f->buf + au_start, pos - au_start, au_key, cb, ctx);
            au_start = pos;
            has_vcl = false;
            au_key = false;
        }

        if (is_param && nal_len > 0u) {
            cache_param_nal(f, f->buf + pos, end - pos, nal[0]);
        }
        if (is_vcl) {
            has_vcl = true;
            if (is_key) au_key = true;
        }

        if (nsc == 0u) break;
        pos = next;
        sc0 = nsc;
    }

    if (has_vcl && au_start < f->len) {
        emit_completed_au(f, f->buf + au_start, f->len - au_start, au_key, cb, ctx);
    }
    f->len = 0u;
    return 0;
}
