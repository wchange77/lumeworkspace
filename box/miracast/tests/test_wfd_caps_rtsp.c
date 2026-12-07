/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_miracast_rtsp.h"
#include "lume_miracast_wfd_caps.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(expr)                                                           \
    do {                                                                      \
        if (!(expr)) {                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);   \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

static void test_wfd_table_6_1_profiles(void) {
    char buf720[160], buf1080[160], abuf[128];
    CHECK(lume_wfd_format_video_caps(LUME_WFD_PROFILE_720P30, buf720, sizeof(buf720), NULL) == 0);
    CHECK(lume_wfd_format_video_caps(LUME_WFD_PROFILE_1080P, buf1080, sizeof(buf1080), NULL) == 0);
    CHECK(lume_wfd_format_audio_caps(abuf, sizeof(abuf), NULL) == 0);

    /* Verify exact Table 6-1 CEA bitmaps (bit 5=720p30, bit 6=720p60, bit 7=1080p30, bit 8=1080p60). */
    LumeWfdVideoFormatSpec s720, s1080;
    CHECK(lume_wfd_parse_video_formats(buf720, &s720) == 0);
    CHECK(s720.native_resolution == 0x28u);
    CHECK(s720.cea_bitmap == 0x00000020u);
    CHECK(s720.vesa_bitmap == 0u && s720.hh_bitmap == 0u);

    CHECK(lume_wfd_parse_video_formats(buf1080, &s1080) == 0);
    CHECK(s1080.native_resolution == 0x40u);
    CHECK(s1080.cea_bitmap == 0x000001E0u);
    CHECK(s1080.vesa_bitmap == 0u && s1080.hh_bitmap == 0u);

    /* Only decoded 48 kHz stereo LPCM advertised (no unimplemented AAC claim). */
    CHECK(strcmp(abuf, "LPCM 00000002 00") == 0);

    /* M4 negotiation checks: 720p30 sink accepts bit 5 (0x20) and rejects 720p60/1080p30/1080p60. */
    LumeWfdNegotiatedVideo neg;
    const char *m4_720p30 = "28 00 01 02 00000020 00000000 00000000 00 0000 0000 00 none none";
    const char *m4_720p60 = "30 00 01 02 00000040 00000000 00000000 00 0000 0000 00 none none";
    const char *m4_1080p30 = "38 00 01 04 00000080 00000000 00000000 00 0000 0000 00 none none";
    const char *m4_1080p60 = "40 00 02 10 00000100 00000000 00000000 00 0000 0000 00 none none";
    const char *m4_old_bit4 = "20 00 01 02 00000010 00000000 00000000 00 0000 0000 00 none none";
    const char *m4_multi_cea = "40 00 01 10 00000060 00000000 00000000 00 0000 0000 00 none none";
    const char *m4_multi_prof = "40 00 03 10 00000100 00000000 00000000 00 0000 0000 00 none none";
    const char *m4_multi_lvl = "40 00 02 06 00000100 00000000 00000000 00 0000 0000 00 none none";
    const char *m4_vesa = "28 00 01 02 00000020 00000001 00000000 00 0000 0000 00 none none";

    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_720P30, m4_720p30, &neg) == 0);
    CHECK(neg.width == 1280u && neg.height == 720u && neg.fps == 30u);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_720P30, m4_old_bit4, &neg) == -ENOTSUP);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_720P30, m4_720p60, &neg) == -ENOTSUP);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_720P30, m4_1080p30, &neg) == -ENOTSUP);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_720P30, m4_1080p60, &neg) == -ENOTSUP);

    /* 1080p sink accepts 1080p60, 1080p30, 720p60, 720p30; rejects multi-bit profile/level/CEA & VESA. */
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_1080P, m4_1080p60, &neg) == 0);
    CHECK(neg.width == 1920u && neg.height == 1080u && neg.fps == 60u);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_1080P, m4_1080p30, &neg) == 0);
    CHECK(neg.width == 1920u && neg.height == 1080u && neg.fps == 30u);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_1080P, m4_720p60, &neg) == 0);
    CHECK(neg.width == 1280u && neg.height == 720u && neg.fps == 60u);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_1080P, m4_multi_cea, &neg) == -EINVAL);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_1080P, m4_multi_prof, &neg) == -ENOTSUP);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_1080P, m4_multi_lvl, &neg) == -ENOTSUP);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_1080P, m4_vesa, &neg) == -ENOTSUP);

    /* Audio validation: accepts 48 kHz LPCM bit 0x00000002 or none; rejects 44.1 kHz / AAC. */
    bool lpcm = false;
    CHECK(lume_wfd_validate_negotiated_audio("LPCM 00000002 00", &lpcm) == 0 && lpcm);
    CHECK(lume_wfd_validate_negotiated_audio("none", &lpcm) == 0 && !lpcm);
    CHECK(lume_wfd_validate_negotiated_audio("LPCM 00000001 00", &lpcm) == -ENOTSUP);
    CHECK(lume_wfd_validate_negotiated_audio("AAC 00000001 00", &lpcm) == -ENOTSUP);
}

static void test_rtsp_m1_to_m7_keepalive_and_session_enforcement(void) {
    LumeWfdRtspSession s;
    CHECK(lume_wfd_rtsp_init(&s, LUME_WFD_PROFILE_1080P, 15550u) == 0);

    char reply[2048];
    char req[2048];
    size_t rlen = 0u, qlen = 0u;

    /* M1 -> M2 -> M3 */
    const char *m1 = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nRequire: org.wfa.wfd1.0\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m1, strlen(m1), 1000u, reply, sizeof(reply), &rlen) == 0);
    CHECK(lume_wfd_rtsp_build_next_request(&s, req, sizeof(req), &qlen) == 1);

    const char *m2_resp = "RTSP/1.0 200 OK\r\nCSeq: 1\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m2_resp, strlen(m2_resp), 2000u, reply, sizeof(reply), &rlen) == 0);

    const char *m3_body = "wfd_video_formats\r\nwfd_audio_codecs\r\nwfd_client_rtp_ports\r\nwfd_uibc_capability\r\n";
    char m3[512];
    snprintf(m3, sizeof(m3),
             "GET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\n"
             "CSeq: 2\r\nContent-Length: %zu\r\n\r\n%s",
             strlen(m3_body), m3_body);
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m3, strlen(m3), 3000u, reply, sizeof(reply), &rlen) == 0);
    CHECK(strstr(reply, "wfd_video_formats: 40 00 03 10 000001e0 00000000 00000000") != NULL);
    CHECK(strstr(reply, "wfd_audio_codecs: LPCM 00000002 00") != NULL);

    /* M4 with bad audio codec rejected cleanly (state stays M3_DONE). */
    const char *m4_bad_aud =
        "wfd_video_formats: 40 00 02 10 00000100 00000000 00000000 00 0000 0000 00 none none\r\n"
        "wfd_audio_codecs: AAC 00000001 00\r\n"
        "wfd_presentation_URL: rtsp://127.0.0.1/wfd1.0/streamid=0 none\r\n";
    char m4[768];
    snprintf(m4, sizeof(m4),
             "SET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 3\r\nContent-Length: %zu\r\n\r\n%s",
             strlen(m4_bad_aud), m4_bad_aud);
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m4, strlen(m4), 3500u, reply, sizeof(reply), &rlen) == -ENOTSUP);
    CHECK(s.state == LUME_WFD_RTSP_M3_DONE);

    /* Valid M4 (1080p60 + LPCM 48 kHz stereo). */
    const char *m4_body =
        "wfd_video_formats: 40 00 02 10 00000100 00000000 00000000 00 0000 0000 00 none none\r\n"
        "wfd_audio_codecs: LPCM 00000002 00\r\n"
        "wfd_presentation_URL: rtsp://127.0.0.1/wfd1.0/streamid=0 none\r\n"
        "wfd_client_rtp_ports: RTP/AVP/UDP;unicast 15550 0 mode=play\r\n";
    snprintf(m4, sizeof(m4),
             "SET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 4\r\nContent-Length: %zu\r\n\r\n%s",
             strlen(m4_body), m4_body);
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m4, strlen(m4), 4000u, reply, sizeof(reply), &rlen) == 0);
    CHECK(s.state == LUME_WFD_RTSP_M4_DONE);
    CHECK(s.has_negotiated_video && s.negotiated_video.width == 1920u &&
          s.negotiated_video.height == 1080u && s.negotiated_video.fps == 60u);
    CHECK(s.audio_lpcm_selected);

    /* M5 -> M6 -> M7 -> PLAYING. */
    const char *m5_body = "wfd_trigger_method: SETUP\r\n";
    char m5[256];
    snprintf(m5, sizeof(m5),
             "SET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: 5\r\nContent-Length: %zu\r\n\r\n%s",
             strlen(m5_body), m5_body);
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m5, strlen(m5), 5000u, reply, sizeof(reply), &rlen) == 0);
    CHECK(lume_wfd_rtsp_build_next_request(&s, req, sizeof(req), &qlen) == 1);

    const char *m6_resp = "RTSP/1.0 200 OK\r\nCSeq: 2\r\nSession: WFD-SESS-42;timeout=60\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m6_resp, strlen(m6_resp), 6000u, reply, sizeof(reply), &rlen) == 0);
    CHECK(lume_wfd_rtsp_build_next_request(&s, req, sizeof(req), &qlen) == 1);

    const char *m7_resp = "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: WFD-SESS-42\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m7_resp, strlen(m7_resp), 7000u, reply, sizeof(reply), &rlen) == 0);
    CHECK(s.state == LUME_WFD_RTSP_PLAYING);

    /* WFD Appendix E permits M16 without Session on the bound RTSP connection. */
    const char *m16_no_sess = "GET_PARAMETER rtsp://127.0.0.1/wfd1.0/streamid=0 RTSP/1.0\r\nCSeq: 6\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m16_no_sess, strlen(m16_no_sess), 8000u,
                                        reply, sizeof(reply), &rlen) == 0);
    CHECK(strstr(reply, "200 OK") != NULL);
    const char *m16_wrong = "GET_PARAMETER * RTSP/1.0\r\nCSeq: 6\r\nSession: WRONG\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m16_wrong, strlen(m16_wrong), 8000u,
                                        reply, sizeof(reply), &rlen) == -ENOENT);

    /* M5 TEARDOWN trigger without Session header -> 454 Session Not Found (stays PLAYING)! */
    const char *td_body = "wfd_trigger_method: TEARDOWN\r\n";
    char m5_td[256];
    snprintf(m5_td, sizeof(m5_td),
             "SET_PARAMETER rtsp://127.0.0.1/wfd1.0/streamid=0 RTSP/1.0\r\nCSeq: 7\r\nContent-Length: %zu\r\n\r\n%s",
             strlen(td_body), td_body);
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m5_td, strlen(m5_td), 9000u, reply, sizeof(reply), &rlen) == -ENOENT);
    CHECK(s.state == LUME_WFD_RTSP_PLAYING);

    /* Source TEARDOWN with wrong Session -> 454 Session Not Found! */
    const char *bad_td =
        "TEARDOWN rtsp://127.0.0.1/wfd1.0/streamid=0 RTSP/1.0\r\nCSeq: 8\r\nSession: WRONG\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, bad_td, strlen(bad_td), 10000u, reply, sizeof(reply), &rlen) == -ENOENT);
    CHECK(s.state == LUME_WFD_RTSP_PLAYING);

    /* M16 with matching Session -> 200 OK. */
    const char *m16_ok =
        "GET_PARAMETER rtsp://127.0.0.1/wfd1.0/streamid=0 RTSP/1.0\r\nCSeq: 9\r\nSession: WFD-SESS-42\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m16_ok, strlen(m16_ok), 37000u, reply, sizeof(reply), &rlen) == 0);
    CHECK(s.keepalive_count == 2u);

    /* Sink-initiated M8 TEARDOWN -> CLOSED. */
    CHECK(lume_wfd_rtsp_build_teardown(&s, req, sizeof(req), &qlen) == 1);
    const char *m8_resp = "RTSP/1.0 200 OK\r\nCSeq: 4\r\nSession: WFD-SESS-42\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m8_resp, strlen(m8_resp), 38000u, reply, sizeof(reply), &rlen) == 0);
    CHECK(s.state == LUME_WFD_RTSP_CLOSED);
}

static void test_rtsp_malformed_rejections(void) {
    LumeWfdRtspSession s;
    CHECK(lume_wfd_rtsp_init(&s, LUME_WFD_PROFILE_720P30, 15550u) == 0);

    char reply[512];
    size_t rlen = 0u;

    const char *no_cseq = "OPTIONS * RTSP/1.0\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, no_cseq, strlen(no_cseq), 1u, reply, sizeof(reply), &rlen) == -EBADMSG);
    const char *bare_lf = "OPTIONS * RTSP/1.0\nCSeq: 1\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, bare_lf, strlen(bare_lf), 1u, reply, sizeof(reply), &rlen) == -EBADMSG);
    const char emb_nul[] = "OPTIONS * RTSP/1.0\r\nCSeq: 1\0\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, emb_nul, sizeof(emb_nul) - 1u, 1u, reply, sizeof(reply), &rlen) == -EBADMSG);
    const char *cl_bad = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nContent-Length: 99\r\n\r\nabc";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, cl_bad, strlen(cl_bad), 1u, reply, sizeof(reply), &rlen) == -EBADMSG);
    const char *early_m3 = "GET_PARAMETER * RTSP/1.0\r\nCSeq: 1\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, early_m3, strlen(early_m3), 1u, reply, sizeof(reply), &rlen) == -EPROTO);
    const char *cseq_ovf = "OPTIONS * RTSP/1.0\r\nCSeq: 999999999999\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, cseq_ovf, strlen(cseq_ovf), 1u, reply, sizeof(reply), &rlen) == -EBADMSG);
}

int main(void) {
    test_wfd_table_6_1_profiles();
    test_rtsp_m1_to_m7_keepalive_and_session_enforcement();
    test_rtsp_malformed_rejections();

    if (g_failures != 0) {
        fprintf(stderr, "test_wfd_caps_rtsp: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_wfd_caps_rtsp: PASS\n");
    return 0;
}
