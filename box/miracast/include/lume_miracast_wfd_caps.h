/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Clean-room Wi-Fi Display (WFD) capability encoder & parser strictly derived
 * from the public Wi-Fi Display Technical Specification Table 6-1
 * (CEA Resolution / Refresh Rate Support Bitmap) and Section 6.1.2/6.1.3.
 *
 * ZERO opaque vendor hex blobs: every advertised bit is constructed from
 * explicit compile-time CEA / H.264 / LPCM / AAC specification bit constants,
 * offering ONLY clean 720p and 1080p standard profiles.
 */

#ifndef LUME_MIRACAST_WFD_CAPS_H
#define LUME_MIRACAST_WFD_CAPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Public Wi-Fi Display Specification Table 6-1 — CEA Resolution/Refresh Rate Bitmap:
 *   bit 4 (0x00000010): 1280x720 p30 — default RK3566 multi-tile single-VPU budget profile
 *   bit 5 (0x00000020): 1920x1080 p30
 *   bit 7 (0x00000080): 1920x1080 p60 — flagship NUC / RK3588 or single-screen zoom
 *
 * VESA and HH bitmaps are intentionally 0x00000000 so only clean standard
 * 720p/1080p CEA video timings are advertised or accepted.
 */
#define LUME_WFD_CEA_BIT_1280x720P30   4u
#define LUME_WFD_CEA_BIT_1920x1080P30  5u
#define LUME_WFD_CEA_BIT_1920x1080P60  7u

#define LUME_WFD_CEA_1280x720P30       (1u << LUME_WFD_CEA_BIT_1280x720P30)   /* 0x00000010 */
#define LUME_WFD_CEA_1920x1080P30      (1u << LUME_WFD_CEA_BIT_1920x1080P30)  /* 0x00000020 */
#define LUME_WFD_CEA_1920x1080P60      (1u << LUME_WFD_CEA_BIT_1920x1080P60)  /* 0x00000080 */

#define LUME_WFD_CEA_MASK_720P30       (LUME_WFD_CEA_1280x720P30)             /* 0x00000010 */
#define LUME_WFD_CEA_MASK_1080P        (LUME_WFD_CEA_1920x1080P60 | \
                                        LUME_WFD_CEA_1920x1080P30 | \
                                        LUME_WFD_CEA_1280x720P30)             /* 0x000000B0 */

/* Public WFD Spec Section 6.1.3 H.264 profile & level bitfields. */
#define LUME_WFD_H264_PROFILE_CBP      0x01u /* Constrained Baseline Profile */
#define LUME_WFD_H264_PROFILE_CHP      0x02u /* Constrained High Profile */

#define LUME_WFD_H264_LEVEL_3_1        0x01u /* H.264 Level 3.1 */
#define LUME_WFD_H264_LEVEL_3_2        0x02u /* H.264 Level 3.2 (720p30/60) */
#define LUME_WFD_H264_LEVEL_4_0        0x04u /* H.264 Level 4.0 (1080p30) */
#define LUME_WFD_H264_LEVEL_4_1        0x08u /* H.264 Level 4.1 */
#define LUME_WFD_H264_LEVEL_4_2        0x10u /* H.264 Level 4.2 (1080p60) */

/* Public WFD Spec Section 6.1.2 Audio Codec bitfields (aligned with Contract 5 48 kHz stereo). */
#define LUME_WFD_AUDIO_LPCM_48K_16B_2CH  (1u << 1) /* 0x00000002: 48 kHz, 16-bit, 2-ch LPCM */
#define LUME_WFD_AUDIO_AAC_48K_16B_2CH   (1u << 0) /* 0x00000001: 48 kHz, 16-bit, 2-ch AAC-LC */

typedef enum LumeWfdVideoProfile {
    LUME_WFD_PROFILE_720P30 = 0, /* RK3566 multi-tile single-VPU default (0x00000010) */
    LUME_WFD_PROFILE_1080P  = 1  /* NUC / RK3588 or single-screen zoom (0x000000B0) */
} LumeWfdVideoProfile;

typedef struct LumeWfdVideoFormatSpec {
    uint8_t native_resolution;
    uint8_t preferred_display_mode;
    uint8_t h264_profile;
    uint8_t h264_level;
    uint32_t cea_bitmap;
    uint32_t vesa_bitmap;
    uint32_t hh_bitmap;
    uint8_t latency_5ms;
    uint16_t min_slice_size;
    uint16_t slice_enc_params;
    uint8_t frame_rate_control;
} LumeWfdVideoFormatSpec;

typedef struct LumeWfdNegotiatedVideo {
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t cea_bit;
    uint8_t h264_profile;
    uint8_t h264_level;
} LumeWfdNegotiatedVideo;

/* Populates a clean-room Table 6-1 LumeWfdVideoFormatSpec for profile. */
int lume_wfd_profile_spec(LumeWfdVideoProfile profile, LumeWfdVideoFormatSpec *out);

/* Encodes the value of `wfd_video_formats` (without the "wfd_video_formats: " prefix). */
int lume_wfd_format_video_caps(LumeWfdVideoProfile profile,
                               char *out,
                               size_t out_cap,
                               size_t *out_len);

/* Encodes the value of `wfd_audio_codecs` (48 kHz stereo LPCM + AAC-LC). */
int lume_wfd_format_audio_caps(char *out, size_t out_cap, size_t *out_len);

/* Parses a `wfd_video_formats` value (e.g., from M4 SET_PARAMETER) into raw spec fields. */
int lume_wfd_parse_video_formats(const char *value, LumeWfdVideoFormatSpec *out);

/* Validates a negotiated M4 `wfd_video_formats` selection against the sink's allowed profile.
 * Requires exactly one supported CEA bit within the allowed profile mask, zero VESA/HH bits,
 * and valid H.264 profile/level; outputs width, height, and fps. */
int lume_wfd_validate_negotiated_video(LumeWfdVideoProfile sink_profile,
                                       const char *m4_value,
                                       LumeWfdNegotiatedVideo *out);

/* Maps a single supported CEA bit mask to (width, height, fps). Returns 0 or -EINVAL. */
int lume_wfd_cea_bit_to_mode(uint32_t cea_bit_mask,
                             uint32_t *out_width,
                             uint32_t *out_height,
                             uint32_t *out_fps);

#ifdef __cplusplus
}
#endif

#endif /* LUME_MIRACAST_WFD_CAPS_H */
