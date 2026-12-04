/* SPDX-License-Identifier: GPL-3.0-only */
/* Minimal H.264 / H.265 Annex-B access-unit helpers (portable C11). */

#ifndef LUME_ANNEXB_H
#define LUME_ANNEXB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lume_rtc_wire.h" /* LumeCodec */

typedef struct LumeAu {
    size_t off; /* first byte of the AU's first start code */
    size_t len;
    bool key;   /* first VCL NAL is IRAP (H.264 IDR; H.265 BLA/IDR/CRA) */
} LumeAu;

/*
 * Splits an Annex-B elementary stream into access units using the
 * first-NAL-of-AU rules (H.264 7.4.1.2.3, H.265 7.4.2.4.4): AUD, parameter
 * sets and prefix SEI after a VCL NAL, or a slice that starts a new picture,
 * open a new AU. Multi-slice pictures stay in one AU and parameter sets go
 * with the picture that follows them. Bytes before the first start code are
 * skipped. Returns the AU count, or -1 on allocation failure; the caller frees
 * *out.
 */
long lume_annexb_split(const uint8_t* buf, size_t len, uint32_t codec, LumeAu** out);

/* True if the AU's first VCL NAL is an IRAP picture. */
bool lume_annexb_is_key(const uint8_t* au, size_t len, uint32_t codec);

/* True if the AU contains VCL slices that are strictly non-reference
 * (H.264: nal_ref_idc == 0 on VCL slices 1..4; H.265: TRAIL_N=0, TSA_N=2,
 * STSA_N=4, RADL_N=6, RASL_N=8) and contains no parameter sets or IRAP/ref VCL. */
bool lume_annexb_is_nonref(const uint8_t* au, size_t len, uint32_t codec);

/* True if the AU contains parameter-set NALUs (H.264 SPS/PPS; H.265 VPS/SPS/PPS)
 * and no VCL slice NALUs. */
bool lume_annexb_is_param_only(const uint8_t* au, size_t len, uint32_t codec);

#endif /* LUME_ANNEXB_H */
