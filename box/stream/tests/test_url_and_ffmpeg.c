/* SPDX-License-Identifier: GPL-3.0-only */
#include "lume_stream_ffmpeg.h"
#include "lume_stream_url.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(expr)                                                               \
    do {                                                                          \
        if (!(expr)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
            g_failures++;                                                         \
        }                                                                         \
    } while (0)

static bool argv_has_pair(const LumeFfmpegArgv *cmd, const char *flag, const char *val) {
    for (size_t i = 0u; i + 1u < cmd->argc; i++) {
        if (strcmp(cmd->argv[i], flag) == 0 && strcmp(cmd->argv[i + 1u], val) == 0) {
            return true;
        }
    }
    return false;
}

static void test_url_validation(void) {
    LumeStreamParsedUrl u;

    /* Valid schemes across pull whitelist (using RFC 5737 TEST-NET addresses & hostnames). */
    CHECK(lume_stream_validate_url("RTSP://stream.local:8554/cam1", LUME_URL_MASK_ALL_PULL, 0u, 0u, &u) == 0);
    CHECK(u.scheme == LUME_STREAM_SCHEME_RTSP);
    CHECK(strcmp(u.normalized, "rtsp://stream.local:8554/cam1") == 0);
    CHECK(u.port == 8554u);

    CHECK(lume_stream_validate_url("rtmp://198.51.100.10:1935/live/desk", LUME_URL_MASK_ALL_PULL, 0u, 0u, &u) == 0);
    CHECK(u.scheme == LUME_STREAM_SCHEME_RTMP);

    CHECK(lume_stream_validate_url("srt://203.0.113.5:8890?streamid=read:cam1&latency=50",
                                   LUME_URL_MASK_ALL_PULL, 0u, 0u, &u) == 0);
    CHECK(u.scheme == LUME_STREAM_SCHEME_SRT);

    CHECK(lume_stream_validate_url("https://media.example/video.m3u8?token=abc&v=2",
                                   LUME_URL_MASK_HTTP_ONLY, 0u, 0u, &u) == 0);
    CHECK(u.scheme == LUME_STREAM_SCHEME_HTTPS);

    CHECK(lume_stream_validate_url("mpegts://239.255.1.1:5004", LUME_URL_MASK_ALL_PULL, 0u, 0u, &u) == 0);
    CHECK(u.scheme == LUME_STREAM_SCHEME_MPEGTS);
    CHECK(u.port == 5004u);

    CHECK(lume_stream_validate_url("udp://192.0.2.50:9000", LUME_URL_MASK_ALL_PULL, 0u, 0u, &u) == 0);
    CHECK(u.scheme == LUME_STREAM_SCHEME_UDP);

    /* UDP / MPEG-TS without explicit port must be rejected. */
    CHECK(lume_stream_validate_url("udp://192.0.2.50", LUME_URL_MASK_ALL_PULL, 0u, 0u, &u) != 0);
    CHECK(lume_stream_validate_url("mpegts://192.0.2.50", LUME_URL_MASK_ALL_PULL, 0u, 0u, &u) != 0);

    /* Unconditionally reject dangerous protocols, shell injection, control chars, traversal. */
    static const char *const k_bad_urls[] = {
        "",
        "file:///etc/passwd",
        "FILE:///etc/shadow",
        "pipe:0",
        "pipe:///dev/stdin",
        "concat:http://media.example/a.ts|file:///etc/passwd",
        "http://media.example/a?x=file:///etc/passwd",
        "http://media.example/a?x=concat:foo",
        "http://media.example/a?x=pipe:0",
        "rtsp://stream.local:8554/live;id",
        "rtsp://stream.local:8554/live|cat",
        "rtsp://stream.local:8554/$(whoami)",
        "rtsp://stream.local:8554/`id`",
        "rtsp://stream.local:8554/a&&b",
        "rtsp://stream.local:8554/a&b",
        "http://media.example/a?x=1&&y=2",
        "rtsp://stream.local:8554/live with spaces",
        "rtsp://stream.local:8554/live\nInjected",
        "rtsp://stream.local:8554/live\r\n",
        "rtsp://stream.local:8554/../../etc/passwd",
        "-i http://media.example/a.mp4",
        "rtsp://:8554/cam1",
        "rtsp://stream.local:99999/cam1",
        "rtsp://stream.local:0/cam1",
        "javascript:alert(1)",
        "gopher://127.0.0.1:70/"
    };
    for (size_t i = 0u; i < sizeof(k_bad_urls) / sizeof(k_bad_urls[0]); i++) {
        CHECK(lume_stream_validate_url(k_bad_urls[i], LUME_URL_MASK_ALL_PULL, 0u, 0u, &u) != 0);
    }

    /* HTTP-only mask rejects RTSP/RTMP/UDP. */
    CHECK(lume_stream_validate_url("rtsp://stream.local:8554/cam1", LUME_URL_MASK_HTTP_ONLY, 0u, 0u, &u) != 0);

    /* SSRF flags: loopback, *.localhost, link-local 169.254/16, fe80::/10, fd00:ec2::254,
     * non-canonical numeric/octal/hex/shortened IPv4, and percent-encoded bypasses. */
    CHECK(lume_stream_validate_url("http://127.0.0.1:9997/v3/paths/list",
                                   LUME_URL_MASK_HTTP_ONLY, LUME_URL_FLAG_DENY_LOOPBACK, 0u, &u) == -EACCES);
    CHECK(lume_stream_validate_url("http://localhost:8080/secret",
                                   LUME_URL_MASK_HTTP_ONLY, LUME_URL_FLAG_DENY_LOOPBACK, 0u, &u) == -EACCES);
    CHECK(lume_stream_validate_url("http://sub.localhost:8080/secret",
                                   LUME_URL_MASK_HTTP_ONLY, LUME_URL_FLAG_DENY_LOOPBACK, 0u, &u) == -EACCES);
    CHECK(lume_stream_validate_url("http://[::1]:8080/secret",
                                   LUME_URL_MASK_HTTP_ONLY, LUME_URL_FLAG_DENY_LOOPBACK, 0u, &u) == -EACCES);
    CHECK(lume_stream_validate_url("http://169.254.169.254/latest/meta-data/",
                                   LUME_URL_MASK_HTTP_ONLY, LUME_URL_FLAG_DENY_METADATA, 0u, &u) == -EACCES);
    CHECK(lume_stream_validate_url("http://169.254.1.2/link-local",
                                   LUME_URL_MASK_HTTP_ONLY, LUME_URL_FLAG_DENY_METADATA, 0u, &u) == -EACCES);
    CHECK(lume_stream_validate_url("http://[fe80::1]:8080/link-local",
                                   LUME_URL_MASK_HTTP_ONLY, LUME_URL_FLAG_DENY_METADATA, 0u, &u) == -EACCES);
    CHECK(lume_stream_validate_url("http://[fd00:ec2::254]/latest/meta-data/",
                                   LUME_URL_MASK_HTTP_ONLY, LUME_URL_FLAG_DENY_METADATA, 0u, &u) == -EACCES);

    static const char *const k_ssrf_bypasses[] = {
        "http://127.1/a",
        "http://0/a",
        "http://2130706433/a",
        "http://0177.0.0.1/a",
        "http://0x7f000001/a",
        "http://2852039166/a",
        "http://0xa9fea9fe/a",
        "http://169.254.43518/a",
        "http://media.example/%2e%2e/etc/passwd",
        "http://media.example/%2E%2E/secret",
        "http://media.example/a%00b",
        "http://media.example/a%0d%0aHeader:x"
    };
    for (size_t i = 0u; i < sizeof(k_ssrf_bypasses) / sizeof(k_ssrf_bypasses[0]); i++) {
        CHECK(lume_stream_validate_url(k_ssrf_bypasses[i], LUME_URL_MASK_HTTP_ONLY,
                                       LUME_URL_FLAG_DENY_LOOPBACK | LUME_URL_FLAG_DENY_METADATA,
                                       0u, &u) != 0);
    }

    /* Oversize URL rejection. */
    char big[1100];
    memcpy(big, "https://media.example/", 22u);
    memset(big + 22u, 'a', sizeof(big) - 23u);
    big[sizeof(big) - 1u] = '\0';
    CHECK(lume_stream_validate_url(big, LUME_URL_MASK_HTTP_ONLY, 0u, LUME_STREAM_URL_MAX, &u) == -EMSGSIZE);

    /* Title derivation matches favorites.rs and respects UTF-8 code-point boundaries. */
    char title[64];
    CHECK(lume_stream_derive_title("rtsp://198.51.100.10:8554/live/cam1", title, sizeof(title)) == 0);
    CHECK(strcmp(title, "198.51.100.10:8554/cam1") == 0);

    char utf8_title[16];
    CHECK(lume_stream_derive_title("rtsp://cam.local/\xE4\xB8\xAD\xE6\x96\x87\xE8\xA7\x86\xE9\xA2\x91",
                                   utf8_title, sizeof(utf8_title)) == 0);
    CHECK(utf8_title[0] != '\0');
}

static void test_hwaccel_and_ffmpeg_argv(void) {
    LumeStreamHwProbe p_rk3588 = { true, false, false, false, true };
    LumeStreamHwProbe p_nuc    = { false, true, false, true, false };
    LumeStreamHwProbe p_rk3566 = { false, false, true, false, true };
    LumeStreamHwProbe p_sw     = { false, false, false, true, false };

    CHECK(lume_stream_resolve_hwaccel(LUME_TARGET_AUTO, LUME_HWACCEL_AUTO, &p_rk3588) == LUME_HWACCEL_RKMPP);
    CHECK(lume_stream_resolve_hwaccel(LUME_TARGET_AUTO, LUME_HWACCEL_AUTO, &p_nuc) == LUME_HWACCEL_VAAPI);
    CHECK(lume_stream_resolve_hwaccel(LUME_TARGET_AUTO, LUME_HWACCEL_AUTO, &p_rk3566) == LUME_HWACCEL_MEDIACODEC);
    CHECK(lume_stream_resolve_hwaccel(LUME_TARGET_AUTO, LUME_HWACCEL_AUTO, &p_sw) == LUME_HWACCEL_SOFTWARE);

    CHECK(lume_stream_resolve_hwaccel(LUME_TARGET_RK3588, LUME_HWACCEL_AUTO, &p_sw) == LUME_HWACCEL_RKMPP);
    CHECK(lume_stream_resolve_hwaccel(LUME_TARGET_NUC, LUME_HWACCEL_AUTO, &p_sw) == LUME_HWACCEL_VAAPI);
    CHECK(lume_stream_resolve_hwaccel(LUME_TARGET_RK3566, LUME_HWACCEL_AUTO, &p_sw) == LUME_HWACCEL_MEDIACODEC);

    /* RTSP demux copy + 48 kHz stereo PCM audio output */
    LumeFfmpegPullSpec spec;
    memset(&spec, 0, sizeof(spec));
    spec.url = "rtsp://198.51.100.10:8554/cam1";
    spec.codec = LUME_STREAM_CODEC_H264;
    spec.copy_video_bitstream = true;
    spec.enable_audio_pcm = true;
    spec.audio_pipe_fd = 3;
    spec.rtsp_tcp = true;
    spec.target = LUME_TARGET_RK3588;

    LumeFfmpegArgv cmd;
    CHECK(lume_ffmpeg_build_pull_argv(&spec, &p_rk3588, &cmd) == 0);
    CHECK(cmd.resolved_hwaccel == LUME_HWACCEL_RKMPP);
    CHECK(argv_has_pair(&cmd, "-protocol_whitelist", "rtsp,rtp,udp,tcp"));
    CHECK(argv_has_pair(&cmd, "-rtsp_transport", "tcp"));
    CHECK(argv_has_pair(&cmd, "-c:v", "copy"));
    CHECK(argv_has_pair(&cmd, "-bsf:v", "h264_mp4toannexb"));
    CHECK(argv_has_pair(&cmd, "-ar", "48000"));
    CHECK(argv_has_pair(&cmd, "-ac", "2"));
    CHECK(argv_has_pair(&cmd, "-f", "s16le"));

    /* NUC VAAPI decode/transcode mode + seek + rate */
    spec.url = "https://media.example/movie.m3u8?k=1&t=2";
    spec.codec = LUME_STREAM_CODEC_H265;
    spec.copy_video_bitstream = false;
    spec.target = LUME_TARGET_NUC;
    spec.start_pos_sec = 42.5;
    spec.playback_rate = 1.5;
    spec.audio_pcm_f32 = true;
    CHECK(lume_ffmpeg_build_pull_argv(&spec, &p_nuc, &cmd) == 0);
    CHECK(cmd.resolved_hwaccel == LUME_HWACCEL_VAAPI);
    CHECK(argv_has_pair(&cmd, "-hwaccel", "vaapi"));
    CHECK(argv_has_pair(&cmd, "-vaapi_device", "/dev/dri/renderD128"));
    CHECK(argv_has_pair(&cmd, "-protocol_whitelist", "http,https,tcp,tls,hls"));
    CHECK(argv_has_pair(&cmd, "-ss", "42.500"));
    CHECK(argv_has_pair(&cmd, "-af", "atempo=1.500"));
    CHECK(argv_has_pair(&cmd, "-f", "f32le"));

    /* MPEG-TS URL normalization to -f mpegts -i udp://... */
    memset(&spec, 0, sizeof(spec));
    spec.url = "mpegts://239.255.1.1:5004";
    spec.codec = LUME_STREAM_CODEC_H264;
    spec.copy_video_bitstream = true;
    CHECK(lume_ffmpeg_build_pull_argv(&spec, &p_sw, &cmd) == 0);
    CHECK(argv_has_pair(&cmd, "-protocol_whitelist", "udp,mpegts"));
    CHECK(argv_has_pair(&cmd, "-probesize", "65536"));
    CHECK(argv_has_pair(&cmd, "-analyzeduration", "500000"));
    CHECK(argv_has_pair(&cmd, "-f", "mpegts"));
    CHECK(argv_has_pair(&cmd, "-i", "udp://239.255.1.1:5004"));

    /* SRT pull carries MPEG-TS and bounds probe/analyze to prevent 5s FFmpeg startup stall. */
    memset(&spec, 0, sizeof(spec));
    spec.url = "srt://198.51.100.10:8890?streamid=read:live/srt_cam";
    spec.codec = LUME_STREAM_CODEC_H264;
    spec.copy_video_bitstream = true;
    spec.enable_audio_pcm = true;
    spec.audio_pipe_fd = 3;
    CHECK(lume_ffmpeg_build_pull_argv(&spec, &p_sw, &cmd) == 0);
    CHECK(argv_has_pair(&cmd, "-protocol_whitelist", "srt,udp"));
    CHECK(argv_has_pair(&cmd, "-probesize", "65536"));
    CHECK(argv_has_pair(&cmd, "-analyzeduration", "500000"));
    CHECK(argv_has_pair(&cmd, "-f", "mpegts"));
    CHECK(argv_has_pair(&cmd, "-i", "srt://198.51.100.10:8890?streamid=read:live/srt_cam"));

    /* Injection URL & extreme seek offset rejected before argv build */
    spec.url = "file:///etc/passwd";
    CHECK(lume_ffmpeg_build_pull_argv(&spec, &p_sw, &cmd) != 0);

    spec.url = "https://media.example/movie.m3u8";
    spec.start_pos_sec = 86400.0 * 400.0;
    CHECK(lume_ffmpeg_build_pull_argv(&spec, &p_sw, &cmd) != 0);
}

typedef struct AuCapture {
    size_t count;
    bool keys[8];
    size_t lens[8];
    uint8_t first_nal[8];
} AuCapture;

static void on_au(void *ctx, const uint8_t *au, size_t au_len, bool is_key, uint64_t seq) {
    (void)seq;
    AuCapture *cap = (AuCapture *)ctx;
    if (cap->count < 8u) {
        cap->keys[cap->count] = is_key;
        cap->lens[cap->count] = au_len;
        cap->first_nal[cap->count] = (au_len > 4u) ? au[4] : 0u;
    }
    cap->count++;
}

static void test_annexb_framer(void) {
    /* H.264 SPS + PPS + IDR, then P-frame, then bare IDR (must auto-prepend cached SPS+PPS). */
    const uint8_t stream[] = {
        0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28,             /* SPS */
        0, 0, 0, 1, 0x68, 0xEE, 0x3C,                   /* PPS */
        0, 0, 0, 1, 0x65, 0x88, 0x84, 0x11, 0x22,       /* IDR */
        0, 0, 0, 1, 0x41, 0x9A, 0x33, 0x44,             /* P-frame */
        0, 0, 0, 1, 0x65, 0x88, 0x99, 0xAA              /* Bare IDR */
    };

    LumeStreamAnnexbFramer f;
    CHECK(lume_stream_annexb_framer_init(&f, LUME_STREAM_CODEC_H264) == 0);
    AuCapture cap;
    memset(&cap, 0, sizeof(cap));

    /* Feed byte-by-byte to stress incremental buffering. */
    for (size_t i = 0u; i < sizeof(stream); i++) {
        CHECK(lume_stream_annexb_framer_feed(&f, stream + i, 1u, on_au, &cap) == 0);
    }
    CHECK(lume_stream_annexb_framer_flush(&f, on_au, &cap) == 0);

    CHECK(cap.count == 3u);
    CHECK(cap.keys[0] == true);
    CHECK(cap.first_nal[0] == 0x67u);
    CHECK(cap.keys[1] == false);
    CHECK(cap.first_nal[1] == 0x41u);
    CHECK(cap.keys[2] == true);
    /* Third AU was bare IDR; framer must have prepended cached SPS+PPS (first NAL 0x67). */
    CHECK(cap.first_nal[2] == 0x67u);
    CHECK(cap.lens[2] == 15u + 8u);

    lume_stream_annexb_framer_destroy(&f);
}

int main(void) {
    test_url_validation();
    test_hwaccel_and_ffmpeg_argv();
    test_annexb_framer();
    if (g_failures != 0) {
        fprintf(stderr, "test_url_and_ffmpeg: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_url_and_ffmpeg: OK\n");
    return 0;
}
