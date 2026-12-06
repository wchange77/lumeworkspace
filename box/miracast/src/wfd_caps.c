/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_miracast_wfd_caps.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

/* Compile-time assertions pinning exact public Wi-Fi Display Specification Table 6-1 CEA bits. */
_Static_assert(LUME_WFD_CEA_1280x720P30  == 0x00000020u, "WFD Table 6-1 CEA bit 5 = 1280x720p30");
_Static_assert(LUME_WFD_CEA_1280x720P60  == 0x00000040u, "WFD Table 6-1 CEA bit 6 = 1280x720p60");
_Static_assert(LUME_WFD_CEA_1920x1080P30 == 0x00000080u, "WFD Table 6-1 CEA bit 7 = 1920x1080p30");
_Static_assert(LUME_WFD_CEA_1920x1080P60 == 0x00000100u, "WFD Table 6-1 CEA bit 8 = 1920x1080p60");
_Static_assert(LUME_WFD_CEA_MASK_720P30  == 0x00000020u, "720p30 profile exposes strictly CEA bit 5");
_Static_assert(LUME_WFD_CEA_MASK_1080P   == 0x000001E0u, "1080p profile exposes CEA bits 8|7|6|5");

static bool is_single_bit_u8(uint8_t v) {
    return v != 0u && (uint8_t)(v & (uint8_t)(v - 1u)) == 0u;
}

int lume_wfd_profile_spec(LumeWfdVideoProfile profile, LumeWfdVideoFormatSpec *out) {
    if (!out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));

    /*
     * Native byte per public WFD Specification Section 6.1.3:
     *   bits 7..3: resolution index within table
     *   bits 2..0: table selector (0b000 = CEA Table 6-1)
     */
    if (profile == LUME_WFD_PROFILE_720P30) {
        out->native_resolution = (uint8_t)(LUME_WFD_CEA_BIT_1280x720P30 << 3); /* 0x28 */
        out->preferred_display_mode = 0x00u;
        out->h264_profile = LUME_WFD_H264_PROFILE_CBP;
        out->h264_level = LUME_WFD_H264_LEVEL_3_2;
        out->cea_bitmap = LUME_WFD_CEA_MASK_720P30;
        out->vesa_bitmap = 0x00000000u;
        out->hh_bitmap = 0x00000000u;
        return 0;
    }
    if (profile == LUME_WFD_PROFILE_1080P) {
        out->native_resolution = (uint8_t)(LUME_WFD_CEA_BIT_1920x1080P60 << 3); /* 0x40 */
        out->preferred_display_mode = 0x00u;
        out->h264_profile = (uint8_t)(LUME_WFD_H264_PROFILE_CBP | LUME_WFD_H264_PROFILE_CHP);
        out->h264_level = LUME_WFD_H264_LEVEL_4_2;
        out->cea_bitmap = LUME_WFD_CEA_MASK_1080P;
        out->vesa_bitmap = 0x00000000u;
        out->hh_bitmap = 0x00000000u;
        return 0;
    }
    return -EINVAL;
}

int lume_wfd_format_video_caps(LumeWfdVideoProfile profile,
                               char *out,
                               size_t out_cap,
                               size_t *out_len) {
    if (!out || out_cap == 0u) {
        return -EINVAL;
    }
    LumeWfdVideoFormatSpec spec;
    int rc = lume_wfd_profile_spec(profile, &spec);
    if (rc != 0) {
        return rc;
    }

    int n = snprintf(
        out, out_cap,
        "%02x %02x %02x %02x %08x %08x %08x %02x %04x %04x %02x none none",
        (unsigned)spec.native_resolution,
        (unsigned)spec.preferred_display_mode,
        (unsigned)spec.h264_profile,
        (unsigned)spec.h264_level,
        (unsigned)spec.cea_bitmap,
        (unsigned)spec.vesa_bitmap,
        (unsigned)spec.hh_bitmap,
        (unsigned)spec.latency_5ms,
        (unsigned)spec.min_slice_size,
        (unsigned)spec.slice_enc_params,
        (unsigned)spec.frame_rate_control);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) {
        *out_len = (size_t)n;
    }
    return 0;
}

int lume_wfd_format_audio_caps(char *out, size_t out_cap, size_t *out_len) {
    if (!out || out_cap == 0u) {
        return -EINVAL;
    }
    /* Public WFD Spec Section 6.1.2: advertise strictly decoded 48 kHz 16-bit 2ch LPCM
     * (matching Contract 5 LumeAudioFrame without unimplemented AAC decode claims). */
    int n = snprintf(out, out_cap, "LPCM %08x 00", (unsigned)LUME_WFD_AUDIO_LPCM_48K_16B_2CH);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) {
        *out_len = (size_t)n;
    }
    return 0;
}

static int parse_fixed_hex(const char **pp, size_t digits, uint32_t *out) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    uint32_t acc = 0u;
    for (size_t i = 0u; i < digits; i++) {
        unsigned char c = (unsigned char)p[i];
        uint32_t nib;
        if (c >= '0' && c <= '9') {
            nib = (uint32_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            nib = (uint32_t)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            nib = (uint32_t)(c - 'A' + 10);
        } else {
            return -EBADMSG;
        }
        acc = (acc << 4) | nib;
    }
    char sep = p[digits];
    if (sep != ' ' && sep != '\t' && sep != '\0' && sep != '\r' && sep != '\n') {
        return -EBADMSG;
    }
    *out = acc;
    *pp = p + digits;
    return 0;
}

static int parse_res_token(const char **pp) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (strncmp(p, "none", 4) == 0 &&
        (p[4] == ' ' || p[4] == '\t' || p[4] == '\0' || p[4] == '\r' || p[4] == '\n')) {
        *pp = p + 4;
        return 0;
    }
    uint32_t tmp = 0u;
    return parse_fixed_hex(pp, 4u, &tmp);
}

int lume_wfd_parse_video_formats(const char *value, LumeWfdVideoFormatSpec *out) {
    if (!value || !out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    const char *p = value;
    uint32_t v = 0u;

    if (parse_fixed_hex(&p, 2u, &v) != 0) return -EBADMSG;
    out->native_resolution = (uint8_t)v;
    if (parse_fixed_hex(&p, 2u, &v) != 0) return -EBADMSG;
    out->preferred_display_mode = (uint8_t)v;
    if (parse_fixed_hex(&p, 2u, &v) != 0) return -EBADMSG;
    out->h264_profile = (uint8_t)v;
    if (parse_fixed_hex(&p, 2u, &v) != 0) return -EBADMSG;
    out->h264_level = (uint8_t)v;
    if (parse_fixed_hex(&p, 8u, &out->cea_bitmap) != 0) return -EBADMSG;
    if (parse_fixed_hex(&p, 8u, &out->vesa_bitmap) != 0) return -EBADMSG;
    if (parse_fixed_hex(&p, 8u, &out->hh_bitmap) != 0) return -EBADMSG;
    if (parse_fixed_hex(&p, 2u, &v) != 0) return -EBADMSG;
    out->latency_5ms = (uint8_t)v;
    if (parse_fixed_hex(&p, 4u, &v) != 0) return -EBADMSG;
    out->min_slice_size = (uint16_t)v;
    if (parse_fixed_hex(&p, 4u, &v) != 0) return -EBADMSG;
    out->slice_enc_params = (uint16_t)v;
    if (parse_fixed_hex(&p, 2u, &v) != 0) return -EBADMSG;
    out->frame_rate_control = (uint8_t)v;
    if (parse_res_token(&p) != 0) return -EBADMSG;
    if (parse_res_token(&p) != 0) return -EBADMSG;

    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p != '\0') {
        return -EBADMSG;
    }
    return 0;
}

int lume_wfd_cea_bit_to_mode(uint32_t cea_bit_mask,
                             uint32_t *out_width,
                             uint32_t *out_height,
                             uint32_t *out_fps) {
    if (!out_width || !out_height || !out_fps) {
        return -EINVAL;
    }
    switch (cea_bit_mask) {
        case LUME_WFD_CEA_1280x720P30:
            *out_width = 1280u;
            *out_height = 720u;
            *out_fps = 30u;
            return 0;
        case LUME_WFD_CEA_1280x720P60:
            *out_width = 1280u;
            *out_height = 720u;
            *out_fps = 60u;
            return 0;
        case LUME_WFD_CEA_1920x1080P30:
            *out_width = 1920u;
            *out_height = 1080u;
            *out_fps = 30u;
            return 0;
        case LUME_WFD_CEA_1920x1080P60:
            *out_width = 1920u;
            *out_height = 1080u;
            *out_fps = 60u;
            return 0;
        default:
            return -EINVAL;
    }
}

int lume_wfd_validate_negotiated_video(LumeWfdVideoProfile sink_profile,
                                       const char *m4_value,
                                       LumeWfdNegotiatedVideo *out) {
    if (!m4_value || !out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));

    LumeWfdVideoFormatSpec sink_spec;
    int rc = lume_wfd_profile_spec(sink_profile, &sink_spec);
    if (rc != 0) {
        return rc;
    }

    LumeWfdVideoFormatSpec sel;
    rc = lume_wfd_parse_video_formats(m4_value, &sel);
    if (rc != 0) {
        return rc;
    }

    /* Strictly disallow VESA/HH formats and require a single selected CEA bit within sink mask. */
    if (sel.vesa_bitmap != 0u || sel.hh_bitmap != 0u) {
        return -ENOTSUP;
    }
    if (sel.cea_bitmap == 0u || (sel.cea_bitmap & (sel.cea_bitmap - 1u)) != 0u) {
        return -EINVAL;
    }
    if ((sel.cea_bitmap & ~sink_spec.cea_bitmap) != 0u) {
        return -ENOTSUP;
    }
    /* M4 MUST negotiate exactly one H.264 profile bit and one H.264 level bit. */
    if (!is_single_bit_u8(sel.h264_profile) || (sel.h264_profile & ~sink_spec.h264_profile) != 0u) {
        return -ENOTSUP;
    }
    if (!is_single_bit_u8(sel.h264_level) || sel.h264_level > sink_spec.h264_level) {
        return -ENOTSUP;
    }

    uint32_t w = 0u, h = 0u, fps = 0u;
    rc = lume_wfd_cea_bit_to_mode(sel.cea_bitmap, &w, &h, &fps);
    if (rc != 0) {
        return rc;
    }

    out->width = w;
    out->height = h;
    out->fps = fps;
    out->cea_bit = sel.cea_bitmap;
    out->h264_profile = sel.h264_profile;
    out->h264_level = sel.h264_level;
    return 0;
}

int lume_wfd_validate_negotiated_audio(const char *m4_value, bool *out_lpcm_selected) {
    if (!m4_value || !out_lpcm_selected) {
        return -EINVAL;
    }
    *out_lpcm_selected = false;
    const char *p = m4_value;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (strncmp(p, "none", 4) == 0) {
        p += 4;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
        }
        return (*p == '\0') ? 0 : -EBADMSG;
    }
    if (strncmp(p, "LPCM", 4) != 0 || (p[4] != ' ' && p[4] != '\t')) {
        return -ENOTSUP;
    }
    p += 4;
    uint32_t modes = 0u;
    uint32_t latency = 0u;
    if (parse_fixed_hex(&p, 8u, &modes) != 0 || parse_fixed_hex(&p, 2u, &latency) != 0) {
        return -EBADMSG;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p != '\0') {
        return -EBADMSG;
    }
    if (modes != LUME_WFD_AUDIO_LPCM_48K_16B_2CH) {
        return -ENOTSUP;
    }
    *out_lpcm_selected = true;
    return 0;
}
