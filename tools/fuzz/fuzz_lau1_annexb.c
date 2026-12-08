/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * libFuzzer harness for LAU1 wire framing and Annex-B H.264/H.265 NAL/AU parsers:
 *   - rtc/src/au_wire.c: lume_au_header_decode, lume_au_parse_key_request,
 *     lume_au_fragment_len, lume_au_header_encode round-trip
 *   - rtc/src/annexb.c: lume_annexb_split, is_key, is_nonref, is_param_only
 *   - box/airplay/lau1_frame.h: lume_lau1_detect_irap, has_param_sets, has_vcl,
 *     extract_param_sets
 */
#define _POSIX_C_SOURCE 200809L

#include "au_wire.h"
#include "lau1_frame.h"
#include "lume_annexb.h"
#include "lume_au_receiver.h"
#include "lume_rtc_wire.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static void fuzz_annexb_codec(const uint8_t *buf, size_t len, uint32_t codec) {
    LumeAu *aus = NULL;
    long n = lume_annexb_split(buf, len, codec, &aus);
    if (n > 0 && aus != NULL) {
        for (long i = 0; i < n; ++i) {
            if (aus[i].off <= len && aus[i].len <= len - aus[i].off) {
                const uint8_t *au = buf + aus[i].off;
                (void)lume_annexb_is_key(au, aus[i].len, codec);
                (void)lume_annexb_is_nonref(au, aus[i].len, codec);
                (void)lume_annexb_is_param_only(au, aus[i].len, codec);
            }
        }
    }
    free(aus);

    (void)lume_annexb_is_key(buf, len, codec);
    (void)lume_annexb_is_nonref(buf, len, codec);
    (void)lume_annexb_is_param_only(buf, len, codec);

    uint8_t c8 = (uint8_t)codec;
    (void)lume_lau1_detect_irap(c8, buf, len);
    (void)lume_lau1_has_param_sets(c8, buf, len);
    (void)lume_lau1_has_vcl(c8, buf, len);
    uint8_t ps_out[1024];
    size_t ps_len = 0;
    (void)lume_lau1_extract_param_sets(c8, buf, len, ps_out, sizeof ps_out, &ps_len);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (data == NULL) {
        return 0;
    }

    LumeAuHeader hdr;
    if (lume_au_header_decode(data, size, &hdr) == 0) {
        (void)lume_au_fragment_len(&hdr);
        uint8_t reenc[LUME_AU_HEADER_BYTES];
        lume_au_header_encode(&hdr, reenc);
        LumeAuHeader hdr2;
        if (lume_au_header_decode(reenc, sizeof reenc, &hdr2) != 0) {
            abort();
        }
        if (size > LUME_AU_HEADER_BYTES) {
            fuzz_annexb_codec(data + LUME_AU_HEADER_BYTES, size - LUME_AU_HEADER_BYTES, hdr.codec);
        }
    }

    LumeAuKeyRequest kr;
    if (lume_au_parse_key_request(data, size, &kr) == 0) {
        uint8_t kr_wire[KEY_REQUEST_BYTES];
        lume_au_key_request_encode(&kr, kr_wire);
        LumeAuKeyRequest kr2;
        if (lume_au_parse_key_request(kr_wire, sizeof kr_wire, &kr2) != 0) {
            abort();
        }
    }

    /* Always exercise Annex-B splitting for both H.264 and H.265 on raw input. */
    fuzz_annexb_codec(data, size, LUME_CODEC_H264);
    fuzz_annexb_codec(data, size, LUME_CODEC_H265);

    return 0;
}
