/* SPDX-License-Identifier: GPL-3.0-only */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "lau1_frame.h"

static void test_lau1_header_layout(void) {
    uint8_t hdr[LUME_LAU1_HEADER_SIZE];
    assert(lume_lau1_build_header(
        hdr, 9001u, 0x41505901u, 42ull, 123456789ull,
        LUME_LAU1_CODEC_H264, LUME_LAU1_FLAG_IRAP, 8192u));

    assert(memcmp(hdr, "LAU1", 4) == 0);
    assert(hdr[4] == 1u);
    assert(hdr[5] == 1u);
    assert(hdr[6] == LUME_LAU1_CODEC_H264);
    assert(hdr[7] == LUME_LAU1_FLAG_IRAP);
    /* tile_id = 9001 = 0x00002329 */
    assert(hdr[8] == 0x00u && hdr[9] == 0x00u && hdr[10] == 0x23u && hdr[11] == 0x29u);
    /* stream_id = 0x41505901 */
    assert(hdr[12] == 0x41u && hdr[13] == 0x50u && hdr[14] == 0x59u && hdr[15] == 0x01u);
    /* seq = 42 */
    assert(hdr[23] == 42u && hdr[16] == 0u);
    /* payload_len = 8192 = 0x00002000 */
    assert(hdr[32] == 0x00u && hdr[33] == 0x00u && hdr[34] == 0x20u && hdr[35] == 0x00u);
    /* frag_index=0, frag_count=1, frag_size=0, reserved=0 */
    assert(hdr[36] == 0u && hdr[37] == 0u && hdr[38] == 0u && hdr[39] == 1u);
    assert(hdr[40] == 0u && hdr[41] == 0u && hdr[42] == 0u && hdr[43] == 0u);

    /* Reject invalid arguments */
    assert(!lume_lau1_build_header(hdr, 0u, 1u, 1u, 1u, LUME_LAU1_CODEC_H264, 0u, 10u));
    assert(!lume_lau1_build_header(hdr, 1u, 1u, 1u, 1u, LUME_LAU1_CODEC_H264, 0u, 0u));
    assert(!lume_lau1_build_header(hdr, 1u, 1u, 1u, 1u, 99u, 0u, 10u));
    assert(!lume_lau1_build_header(hdr, 1u, 1u, 1u, 1u, LUME_LAU1_CODEC_H264, 0x02u, 10u));
    assert(!lume_lau1_build_header(hdr, 1u, 1u, 1u, 1u, LUME_LAU1_CODEC_H264, 0u, LUME_LAU1_MAX_PAYLOAD + 1u));
}

static void test_irap_detection(void) {
    const uint8_t h264_sps_pps_idr[] = {0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 1, 0x68, 0xce, 0, 0, 0, 1, 0x65, 0x88};
    const uint8_t h264_sps_only[]    = {0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 1, 0x68, 0xce};
    const uint8_t h264_pframe[]      = {0, 0, 0, 1, 0x41, 0x9a, 0x24, 0x6c};
    const uint8_t h264_3byte[]       = {0, 0, 1, 0x65, 0x88};
    const uint8_t h265_bla[]         = {0, 0, 0, 1, (16u << 1), 0x01};
    const uint8_t h265_idr[]         = {0, 0, 0, 1, (19u << 1), 0x01};
    const uint8_t h265_sps_only[]    = {0, 0, 0, 1, (33u << 1), 0x01};
    const uint8_t h265_trail[]       = {0, 0, 0, 1, (1u << 1), 0x01};
    const uint8_t short_buf[]        = {0, 0, 1};

    assert(lume_lau1_detect_irap(LUME_LAU1_CODEC_H264, h264_sps_pps_idr, sizeof(h264_sps_pps_idr)));
    assert(lume_lau1_has_vcl(LUME_LAU1_CODEC_H264, h264_sps_pps_idr, sizeof(h264_sps_pps_idr)));
    assert(!lume_lau1_detect_irap(LUME_LAU1_CODEC_H264, h264_sps_only, sizeof(h264_sps_only)));
    assert(!lume_lau1_has_vcl(LUME_LAU1_CODEC_H264, h264_sps_only, sizeof(h264_sps_only)));
    assert(lume_lau1_has_param_sets(LUME_LAU1_CODEC_H264, h264_sps_only, sizeof(h264_sps_only)));
    assert(!lume_lau1_detect_irap(LUME_LAU1_CODEC_H264, h264_pframe, sizeof(h264_pframe)));
    assert(lume_lau1_has_vcl(LUME_LAU1_CODEC_H264, h264_pframe, sizeof(h264_pframe)));
    const uint8_t h264_sps_with_pframe[] = {0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 1, 0x41, 0x9a};
    assert(lume_lau1_has_param_sets(LUME_LAU1_CODEC_H264, h264_sps_with_pframe, sizeof(h264_sps_with_pframe)));
    assert(lume_lau1_has_vcl(LUME_LAU1_CODEC_H264, h264_sps_with_pframe, sizeof(h264_sps_with_pframe)));
    assert(!lume_lau1_detect_irap(LUME_LAU1_CODEC_H264, h264_sps_with_pframe, sizeof(h264_sps_with_pframe)));
    assert(lume_lau1_detect_irap(LUME_LAU1_CODEC_H264, h264_3byte, sizeof(h264_3byte)));
    assert(!lume_lau1_has_param_sets(LUME_LAU1_CODEC_H264, h264_3byte, sizeof(h264_3byte)));
    assert(lume_lau1_detect_irap(LUME_LAU1_CODEC_H265, h265_bla, sizeof(h265_bla)));
    assert(lume_lau1_detect_irap(LUME_LAU1_CODEC_H265, h265_idr, sizeof(h265_idr)));
    assert(lume_lau1_has_vcl(LUME_LAU1_CODEC_H265, h265_idr, sizeof(h265_idr)));
    assert(!lume_lau1_detect_irap(LUME_LAU1_CODEC_H265, h265_sps_only, sizeof(h265_sps_only)));
    assert(!lume_lau1_has_vcl(LUME_LAU1_CODEC_H265, h265_sps_only, sizeof(h265_sps_only)));
    assert(lume_lau1_has_param_sets(LUME_LAU1_CODEC_H265, h265_sps_only, sizeof(h265_sps_only)));
    assert(!lume_lau1_detect_irap(LUME_LAU1_CODEC_H265, h265_trail, sizeof(h265_trail)));
    assert(lume_lau1_has_vcl(LUME_LAU1_CODEC_H265, h265_trail, sizeof(h265_trail)));
    assert(!lume_lau1_detect_irap(LUME_LAU1_CODEC_H264, short_buf, sizeof(short_buf)));
    assert(!lume_lau1_has_vcl(LUME_LAU1_CODEC_H264, short_buf, sizeof(short_buf)));

    uint8_t extracted[32];
    size_t extracted_len = 0;
    assert(lume_lau1_extract_param_sets(LUME_LAU1_CODEC_H264, h264_sps_pps_idr, sizeof(h264_sps_pps_idr),
                                        extracted, sizeof(extracted), &extracted_len));
    assert(extracted_len == sizeof(h264_sps_only));
    assert(memcmp(extracted, h264_sps_only, extracted_len) == 0);
}

static void test_json_escape_and_port_parse(void) {
    char out[64];
    const char *raw = "Bob's \"Phone\"\\1\n\x07";
    lume_airplay_json_escape(out, sizeof(out), raw, strlen(raw));
    assert(strcmp(out, "Bob's \\\"Phone\\\"\\\\1\\n\\u0007") == 0);

    /* Multibyte UTF-8 must never be truncated mid-codepoint. */
    char tiny[4];
    const char *utf8 = "a\xE4\xB8\xAD"; /* "a中" (1 + 3 bytes) */
    size_t written = lume_airplay_json_escape(tiny, sizeof(tiny), utf8, strlen(utf8));
    assert(written == 1u && strcmp(tiny, "a") == 0);

    uint16_t port = 999u;
    assert(lume_airplay_parse_port_cmd("PORT 0\n", &port) && port == 0u);
    assert(lume_airplay_parse_port_cmd("PORT 45123\r\n", &port) && port == 45123u);
    assert(lume_airplay_parse_port_cmd("PORT 65535", &port) && port == 65535u);
    assert(!lume_airplay_parse_port_cmd("PORT 65536\n", &port));
    assert(!lume_airplay_parse_port_cmd("PORT -1\n", &port));
    assert(!lume_airplay_parse_port_cmd("PORT abc\n", &port));
    assert(!lume_airplay_parse_port_cmd("PORT 1234 extra\n", &port));
    assert(!lume_airplay_parse_port_cmd("QUIT\n", &port));
}

static void test_gop_catchup_cache(void) {
    lume_gop_cache_t cache;
    memset(&cache, 0, sizeof(cache));

    const uint8_t sps_pps[] = {0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 1, 0x68, 0xce};
    const uint8_t idr[]     = {0, 0, 0, 1, 0x65, 0x88, 0x01};
    const uint8_t p1[]      = {0, 0, 0, 1, 0x41, 0x9a, 0x01};
    const uint8_t p2[]      = {0, 0, 0, 1, 0x41, 0x9a, 0x02};

    /* P-frames before any IRAP are ignored. */
    assert(!lume_gop_cache_append_pframe(&cache, LUME_LAU1_CODEC_H264, 10u, p1, sizeof(p1)));
    assert(cache.count == 0u);

    /* Null prefix with nonzero length must be rejected safely. */
    assert(!lume_gop_cache_set_irap(&cache, LUME_LAU1_CODEC_H264, 100u, NULL, 4u, idr, sizeof(idr)));
    assert(cache.count == 0u);

    /* Setting an IRAP prepends cached SPS/PPS and opens contiguous P-frame buffering. */
    assert(lume_gop_cache_set_irap(&cache, LUME_LAU1_CODEC_H264, 100u,
                                   sps_pps, sizeof(sps_pps), idr, sizeof(idr)));
    assert(cache.count == 1u);
    assert(cache.frames[0].irap);
    assert(cache.frames[0].len == sizeof(sps_pps) + sizeof(idr));
    assert(memcmp(cache.frames[0].data, sps_pps, sizeof(sps_pps)) == 0);
    assert(memcmp(cache.frames[0].data + sizeof(sps_pps), idr, sizeof(idr)) == 0);
    assert(!cache.tail_dropped);

    /* Startup P-frames append cleanly in arrival order. */
    assert(lume_gop_cache_append_pframe(&cache, LUME_LAU1_CODEC_H264, 116u, p1, sizeof(p1)));
    assert(lume_gop_cache_append_pframe(&cache, LUME_LAU1_CODEC_H264, 133u, p2, sizeof(p2)));
    assert(cache.count == 3u);
    assert(!cache.frames[1].irap && !cache.frames[2].irap);
    assert(cache.frames[2].data[6] == 0x02);

    /* Clearing tail keeps IRAP head intact for fallback reconnects. */
    lume_gop_cache_clear_tail(&cache);
    assert(cache.count == 1u);
    assert(cache.frames[0].irap);
    assert(cache.total_bytes == sizeof(sps_pps) + sizeof(idr));

    /* Frame-count overflow drops the P-frame tail while preserving IRAP head. */
    for (size_t i = 1u; i < LUME_AIRPLAY_MAX_GOP_FRAMES; i++) {
        assert(lume_gop_cache_append_pframe(&cache, LUME_LAU1_CODEC_H264, 200u + i, p1, sizeof(p1)));
    }
    assert(cache.count == LUME_AIRPLAY_MAX_GOP_FRAMES);
    assert(!cache.tail_dropped);
    assert(!lume_gop_cache_append_pframe(&cache, LUME_LAU1_CODEC_H264, 999u, p2, sizeof(p2)));
    assert(cache.tail_dropped);
    assert(cache.count == 1u && cache.frames[0].irap);

    /* A fresh IRAP resets tail_dropped and starts a new GOP cleanly. */
    assert(lume_gop_cache_set_irap(&cache, LUME_LAU1_CODEC_H264, 1000u, NULL, 0u, idr, sizeof(idr)));
    assert(!cache.tail_dropped && cache.count == 1u);
    assert(lume_gop_cache_append_pframe(&cache, LUME_LAU1_CODEC_H264, 1016u, p1, sizeof(p1)));
    assert(cache.count == 2u);

    lume_gop_cache_destroy(&cache);
    assert(cache.frames == NULL && cache.count == 0u && cache.cap == 0u);
}

int main(void) {
    test_lau1_header_layout();
    test_irap_detection();
    test_json_escape_and_port_parse();
    test_gop_catchup_cache();
    printf("[PASS] box/airplay lau1_frame unit tests\n");
    return 0;
}
