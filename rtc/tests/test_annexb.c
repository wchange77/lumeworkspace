/* SPDX-License-Identifier: GPL-3.0-only */
/* Unit tests for the Annex-B access-unit splitter (portable C11). */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lume_annexb.h"

static int failures = 0;

#define EXPECT(cond)                                                     \
    do {                                                                 \
        if (!(cond)) {                                                   \
            fprintf(stderr, "%s:%d: EXPECT(%s)\n", __FILE__, __LINE__, #cond); \
            failures++;                                                  \
        }                                                                \
    } while (0)

typedef struct Buf {
    uint8_t b[4096];
    size_t n;
} Buf;

/* Appends a start code (3 or 4 bytes), a NAL header and nbody filler bytes. */
static void nal(Buf* s, int sc4, const uint8_t* hdr, size_t hlen, size_t nbody) {
    if (sc4) {
        s->b[s->n++] = 0;
    }
    s->b[s->n++] = 0;
    s->b[s->n++] = 0;
    s->b[s->n++] = 1;
    memcpy(s->b + s->n, hdr, hlen);
    s->n += hlen;
    memset(s->b + s->n, 0x5A, nbody);
    s->n += nbody;
}

static void check_tiling(const LumeAu* au, long n, size_t len) {
    for (long i = 0; i + 1 < n; ++i) {
        EXPECT(au[i].off + au[i].len == au[i + 1].off);
    }
    if (n > 0) {
        EXPECT(au[n - 1].off + au[n - 1].len == len);
    }
}

static void test_h264_aud_multislice_sei(void) {
    static const uint8_t aud[] = {0x09, 0xF0}, sps[] = {0x67, 0x64, 0x00, 0x28}, pps[] = {0x68, 0xEE},
                         idr0[] = {0x65, 0x88}, idr1[] = {0x65, 0x3C}, p0[] = {0x41, 0x9A}, p1[] = {0x41, 0x40},
                         sei[] = {0x06, 0x05};
    Buf s = {{0}, 0};
    nal(&s, 1, aud, 2, 0);
    nal(&s, 1, sps, 4, 3);
    nal(&s, 0, pps, 2, 1);
    nal(&s, 1, idr0, 2, 40);
    nal(&s, 0, idr1, 2, 40); /* second slice of the same picture */
    nal(&s, 1, aud, 2, 0);
    nal(&s, 1, p0, 2, 20);
    nal(&s, 1, p1, 2, 20);
    nal(&s, 1, sei, 2, 4); /* SEI after VCL opens the next AU */
    nal(&s, 1, p0, 2, 20);

    LumeAu* au = NULL;
    long n = lume_annexb_split(s.b, s.n, LUME_CODEC_H264, &au);
    EXPECT(n == 3);
    if (n == 3) {
        EXPECT(au[0].key && !au[1].key && !au[2].key);
        EXPECT(au[0].off == 0);
        check_tiling(au, n, s.n);
        EXPECT(lume_annexb_is_key(s.b + au[0].off, au[0].len, LUME_CODEC_H264));
        EXPECT(!lume_annexb_is_key(s.b + au[1].off, au[1].len, LUME_CODEC_H264));
    }
    free(au);
}

static void test_h264_no_aud(void) {
    static const uint8_t sps[] = {0x67, 0x42}, pps[] = {0x68, 0xCE}, idr[] = {0x65, 0xB8}, p[] = {0x41, 0xE0};
    Buf s = {{0}, 0};
    nal(&s, 1, sps, 2, 2);
    nal(&s, 1, pps, 2, 2);
    nal(&s, 1, idr, 2, 30);
    nal(&s, 1, p, 2, 10);
    nal(&s, 0, p, 2, 10);
    nal(&s, 1, sps, 2, 2); /* parameter sets belong to the following IDR */
    nal(&s, 1, pps, 2, 2);
    nal(&s, 1, idr, 2, 30);

    LumeAu* au = NULL;
    long n = lume_annexb_split(s.b, s.n, LUME_CODEC_H264, &au);
    EXPECT(n == 4);
    if (n == 4) {
        EXPECT(au[0].key && !au[1].key && !au[2].key && au[3].key);
        check_tiling(au, n, s.n);
        EXPECT(s.b[au[3].off + 4] == 0x67); /* AU 3 starts at its SPS */
    }
    free(au);
}

static void test_h265_irap_kinds(void) {
    static const uint8_t vps[] = {0x40, 0x01, 0x0C}, sps[] = {0x42, 0x01, 0x01}, pps[] = {0x44, 0x01, 0xC1},
                         idr0[] = {0x26, 0x01, 0xAF}, idr1[] = {0x26, 0x01, 0x2F}, trail[] = {0x02, 0x01, 0xD0},
                         cra[] = {0x2A, 0x01, 0xAF}, aud[] = {0x46, 0x01, 0x50};
    Buf s = {{0}, 0};
    nal(&s, 1, vps, 3, 2);
    nal(&s, 1, sps, 3, 2);
    nal(&s, 1, pps, 3, 2);
    nal(&s, 1, idr0, 3, 30);
    nal(&s, 1, idr1, 3, 30); /* dependent slice segment of the same picture */
    nal(&s, 1, trail, 3, 10);
    nal(&s, 1, aud, 3, 0);
    nal(&s, 1, cra, 3, 30); /* CRA (type 21) is IRAP */

    LumeAu* au = NULL;
    long n = lume_annexb_split(s.b, s.n, LUME_CODEC_H265, &au);
    EXPECT(n == 3);
    if (n == 3) {
        EXPECT(au[0].key && !au[1].key && au[2].key);
        check_tiling(au, n, s.n);
    }
    free(au);
}

static void test_degenerate_inputs(void) {
    LumeAu* au = NULL;
    static const uint8_t junk[] = {1, 2, 3, 0, 0, 2, 0xFF};
    EXPECT(lume_annexb_split(junk, sizeof junk, LUME_CODEC_H264, &au) == 0 && au == NULL);
    EXPECT(lume_annexb_split(NULL, 0, LUME_CODEC_H264, &au) == 0);
    static const uint8_t lone[] = {0, 0, 1};
    EXPECT(lume_annexb_split(lone, sizeof lone, LUME_CODEC_H265, &au) == 0);
    free(au);
    static const uint8_t trunc[] = {0x77, 0, 0, 0, 1, 0x65};
    long n = lume_annexb_split(trunc, sizeof trunc, LUME_CODEC_H264, &au);
    EXPECT(n == 1); /* leading garbage skipped; truncated slice still one AU */
    if (n == 1) {
        EXPECT(au[0].off == 1 && au[0].len == 5 && !au[0].key);
    }
    free(au);
    EXPECT(!lume_annexb_is_key(NULL, 0, LUME_CODEC_H264));
    EXPECT(!lume_annexb_is_key(junk, sizeof junk, LUME_CODEC_H265));
    static const uint8_t forbidden[] = {0, 0, 1, 0xE5, 0x88};
    static const uint8_t reserved_irap[] = {0, 0, 1, 0x2C, 0x01, 0x80};
    static const uint8_t invalid_temporal_id[] = {0, 0, 1, 0x26, 0, 0x80};
    EXPECT(!lume_annexb_is_key(forbidden, sizeof forbidden, LUME_CODEC_H264));
    EXPECT(!lume_annexb_is_key(reserved_irap, sizeof reserved_irap, LUME_CODEC_H265));
    EXPECT(!lume_annexb_is_key(invalid_temporal_id, sizeof invalid_temporal_id, LUME_CODEC_H265));
}

/* Random bytes with planted start codes must never crash or break tiling. */
static void test_random_streams(void) {
    uint32_t x = 0x12345678u;
    static uint8_t buf[8192];
    for (int iter = 0; iter < 2000; ++iter) {
        size_t len = 1 + (x % sizeof buf);
        for (size_t i = 0; i < len; ++i) {
            x = x * 1664525u + 1013904223u;
            uint8_t v = (uint8_t)(x >> 24);
            buf[i] = (v < 0x30) ? 0 : (v < 0x38 ? 1 : v);
        }
        /* An exact-sized allocation lets ASan catch even a one-byte overread. */
        uint8_t* input = malloc(len);
        EXPECT(input != NULL);
        if (input == NULL) {
            return;
        }
        memcpy(input, buf, len);
        for (uint32_t codec = LUME_CODEC_H264; codec <= LUME_CODEC_H265; ++codec) {
            LumeAu* au = NULL;
            long n = lume_annexb_split(input, len, codec, &au);
            EXPECT(n >= 0);
            check_tiling(au, n, len);
            for (long i = 0; i < n; ++i) {
                bool bounded = au[i].len > 0 && au[i].off < len && au[i].len <= len - au[i].off;
                EXPECT(bounded);
                if (bounded) {
                    EXPECT(lume_annexb_is_key(input + au[i].off, au[i].len, codec) == au[i].key);
                }
            }
            free(au);
        }
        free(input);
    }
}

static void test_nonref_and_param_detection(void) {
    /* H.264: nal_ref_idc == 0 on slice (type 1..4) is non-ref; IDR/SPS/PPS/ref slice are kept. */
    static const uint8_t h264_nonref_b[] = {0, 0, 0, 1, 0x01, 0x9A, 0x55};
    static const uint8_t h264_nonref_aud[] = {0, 0, 0, 1, 0x09, 0xF0, 0, 0, 1, 0x01, 0x9A};
    static const uint8_t h264_ref_p[] = {0, 0, 0, 1, 0x41, 0x9A, 0x55};
    static const uint8_t h264_idr[] = {0, 0, 0, 1, 0x65, 0x88, 0x55};
    static const uint8_t h264_sps_pps_nonref[] = {0, 0, 0, 1, 0x67, 0x64, 0, 0, 1, 0x68, 0xEE, 0, 0, 1, 0x01, 0x9A};
    static const uint8_t h264_param_only[] = {0, 0, 0, 1, 0x67, 0x64, 0, 0, 1, 0x68, 0xEE};
    static const uint8_t h264_forbidden[] = {0, 0, 0, 1, 0x81, 0x9A};

    EXPECT(lume_annexb_is_nonref(h264_nonref_b, sizeof h264_nonref_b, LUME_CODEC_H264));
    EXPECT(lume_annexb_is_nonref(h264_nonref_aud, sizeof h264_nonref_aud, LUME_CODEC_H264));
    EXPECT(!lume_annexb_is_nonref(h264_ref_p, sizeof h264_ref_p, LUME_CODEC_H264));
    EXPECT(!lume_annexb_is_nonref(h264_idr, sizeof h264_idr, LUME_CODEC_H264));
    EXPECT(!lume_annexb_is_nonref(h264_sps_pps_nonref, sizeof h264_sps_pps_nonref, LUME_CODEC_H264));
    EXPECT(!lume_annexb_is_nonref(h264_param_only, sizeof h264_param_only, LUME_CODEC_H264));
    EXPECT(!lume_annexb_is_nonref(h264_forbidden, sizeof h264_forbidden, LUME_CODEC_H264));
    EXPECT(lume_annexb_is_param_only(h264_param_only, sizeof h264_param_only, LUME_CODEC_H264));
    EXPECT(!lume_annexb_is_param_only(h264_idr, sizeof h264_idr, LUME_CODEC_H264));

    /* H.265: TRAIL_N=0, TSA_N=2, STSA_N=4, RADL_N=6, RASL_N=8 are non-ref; *_R, IRAP, VPS/SPS/PPS kept. */
    const uint8_t nonref_types[] = {0, 2, 4, 6, 8};
    for (size_t i = 0; i < sizeof nonref_types; ++i) {
        uint8_t au[] = {0, 0, 0, 1, (uint8_t)(nonref_types[i] << 1), 0x01, 0x80};
        EXPECT(lume_annexb_is_nonref(au, sizeof au, LUME_CODEC_H265));
    }
    const uint8_t ref_types[] = {1, 3, 5, 7, 9, 19, 20, 21};
    for (size_t i = 0; i < sizeof ref_types; ++i) {
        uint8_t au[] = {0, 0, 0, 1, (uint8_t)(ref_types[i] << 1), 0x01, 0x80};
        EXPECT(!lume_annexb_is_nonref(au, sizeof au, LUME_CODEC_H265));
    }
    static const uint8_t h265_param_only[] = {0, 0, 0, 1, 0x40, 0x01, 0x0C, 0, 0, 1, 0x42, 0x01, 0x01, 0, 0, 1, 0x44, 0x01, 0xC1};
    static const uint8_t h265_vps_plus_nonref[] = {0, 0, 0, 1, 0x40, 0x01, 0x0C, 0, 0, 1, 0x00, 0x01, 0x80};
    EXPECT(lume_annexb_is_param_only(h265_param_only, sizeof h265_param_only, LUME_CODEC_H265));
    EXPECT(!lume_annexb_is_nonref(h265_param_only, sizeof h265_param_only, LUME_CODEC_H265));
    EXPECT(!lume_annexb_is_nonref(h265_vps_plus_nonref, sizeof h265_vps_plus_nonref, LUME_CODEC_H265));
}

int main(void) {
    test_h264_aud_multislice_sei();
    test_h264_no_aud();
    test_h265_irap_kinds();
    test_degenerate_inputs();
    test_nonref_and_param_detection();
    test_random_streams();
    if (failures) {
        fprintf(stderr, "test_annexb: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_annexb: all tests passed\n");
    return 0;
}
