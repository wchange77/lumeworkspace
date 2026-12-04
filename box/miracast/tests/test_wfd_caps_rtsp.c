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

    /* Verify exact Table 6-1 CEA bitmaps and zero VESA/HH bits. */
    LumeWfdVideoFormatSpec s720, s1080;
    CHECK(lume_wfd_parse_video_formats(buf720, &s720) == 0);
    CHECK(s720.cea_bitmap == 0x00000010u);
    CHECK(s720.vesa_bitmap == 0u);
    CHECK(s720.hh_bitmap == 0u);

    CHECK(lume_wfd_parse_video_formats(buf1080, &s1080) == 0);
    CHECK(s1080.cea_bitmap == 0x000000B0u);
    CHECK(s1080.vesa_bitmap == 0u);
    CHECK(s1080.hh_bitmap == 0u);
    CHECK(strstr(abuf, "LPCM 00000002 00") != NULL);
    CHECK(strstr(abuf, "AAC 00000001 00") != NULL);

    /* M4 negotiation checks: 720p30 sink accepts 720p30 and rejects 1080p60/1080p30. */
    LumeWfdNegotiatedVideo neg;
    const char *m4_720p30 = "20 00 01 02 00000010 00000000 00000000 00 0000 0000 00 none none";
    const char *m4_1080p60 = "38 00 02 10 00000080 00000000 00000000 00 0000 0000 00 none none";
    const char *m4_1080p30 = "28 00 01 04 00000020 00000000 00000000 00 0000 0000 00 none none";
    const char *m4_multi = "38 00 01 10 00000030 00000000 00000000 00 0000 0000 00 none none";
    const char *m4_vesa = "20 00 01 02 00000010 00000001 00000000 00 0000 0000 00 none none";

    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_720P30, m4_720p30, &neg) == 0);
    CHECK(neg.width == 1280u && neg.height == 720u && neg.fps == 30u);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_720P30, m4_1080p60, &neg) == -ENOTSUP);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_720P30, m4_1080p30, &neg) == -ENOTSUP);

    /* 1080p sink accepts 1080p60, 1080p30, 720p30; rejects multi-bit and VESA/HH. */
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_1080P, m4_1080p60, &neg) == 0);
    CHECK(neg.width == 1920u && neg.height == 1080u && neg.fps == 60u);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_1080P, m4_1080p30, &neg) == 0);
    CHECK(neg.width == 1920u && neg.height == 1080u && neg.fps == 30u);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_1080P, m4_multi, &neg) == -EINVAL);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_1080P, m4_vesa, &neg) == -ENOTSUP);
    CHECK(lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_1080P, "zz 00 01", &neg) == -EBADMSG);
}

static void test_rtsp_m1_to_m7_keepalive_and_teardown(void) {
    LumeWfdRtspSession s;
    CHECK(lume_wfd_rtsp_init(&s, LUME_WFD_PROFILE_1080P, 15550u) == 0);
    CHECK(s.state == LUME_WFD_RTSP_INIT);

    char reply[2048];
    char req[2048];
    size_t rlen = 0u, qlen = 0u;

    /* M1: Source OPTIONS -> Sink 200 OK. */
    const char *m1 =
        "OPTIONS * RTSP/1.0\r\n"
        "CSeq: 1\r\n"
        "Require: org.wfa.wfd1.0\r\n"
        "\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m1, strlen(m1), 1000u, reply, sizeof(reply), &rlen) == 0);
    CHECK(s.state == LUME_WFD_RTSP_M1_DONE);
    CHECK(strstr(reply, "RTSP/1.0 200 OK") != NULL);
    CHECK(strstr(reply, "org.wfa.wfd1.0") != NULL);

    /* M2: Sink OPTIONS -> Source 200 OK. */
    CHECK(lume_wfd_rtsp_build_next_request(&s, req, sizeof(req), &qlen) == 1);
    CHECK(s.state == LUME_WFD_RTSP_M2_SENT);
    CHECK(strstr(req, "OPTIONS * RTSP/1.0") != NULL);

    const char *m2_resp =
        "RTSP/1.0 200 OK\r\n"
        "CSeq: 1\r\n"
        "Public: org.wfa.wfd1.0, SETUP, TEARDOWN, PLAY, PAUSE, GET_PARAMETER, SET_PARAMETER\r\n"
        "\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m2_resp, strlen(m2_resp), 2000u,
                                        reply, sizeof(reply), &rlen) == 0);
    CHECK(s.state == LUME_WFD_RTSP_M2_DONE);
    CHECK(rlen == 0u);

    /* M3: Source GET_PARAMETER -> Sink 200 OK with Table 6-1 caps & uibc: none. */
    const char *m3_body =
        "wfd_video_formats\r\n"
        "wfd_audio_codecs\r\n"
        "wfd_client_rtp_ports\r\n"
        "wfd_uibc_capability\r\n"
        "wfd_content_protection\r\n";
    char m3[512];
    snprintf(m3, sizeof(m3),
             "GET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\n"
             "CSeq: 2\r\n"
             "Content-Type: text/parameters\r\n"
             "Content-Length: %zu\r\n"
             "\r\n%s",
             strlen(m3_body), m3_body);
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m3, strlen(m3), 3000u, reply, sizeof(reply), &rlen) == 0);
    CHECK(s.state == LUME_WFD_RTSP_M3_DONE);
    CHECK(strstr(reply, "wfd_video_formats: 38 00 03 10 000000b0 00000000 00000000") != NULL);
    CHECK(strstr(reply, "wfd_audio_codecs: LPCM 00000002 00, AAC 00000001 00") != NULL);
    CHECK(strstr(reply, "wfd_client_rtp_ports: RTP/AVP/UDP;unicast 15550 0 mode=play") != NULL);
    CHECK(strstr(reply, "wfd_uibc_capability: none") != NULL);

    /* M4: Source SET_PARAMETER choosing 1080p60 + LPCM + presentation URL. */
    const char *m4_body =
        "wfd_video_formats: 38 00 02 10 00000080 00000000 00000000 00 0000 0000 00 none none\r\n"
        "wfd_audio_codecs: LPCM 00000002 00\r\n"
        "wfd_presentation_URL: rtsp://127.0.0.1/wfd1.0/streamid=0 none\r\n"
        "wfd_client_rtp_ports: RTP/AVP/UDP;unicast 15550 0 mode=play\r\n";
    char m4[768];
    snprintf(m4, sizeof(m4),
             "SET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\n"
             "CSeq: 3\r\n"
             "Content-Type: text/parameters\r\n"
             "Content-Length: %zu\r\n"
             "\r\n%s",
             strlen(m4_body), m4_body);
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m4, strlen(m4), 4000u, reply, sizeof(reply), &rlen) == 0);
    CHECK(s.state == LUME_WFD_RTSP_M4_DONE);
    CHECK(s.has_negotiated_video && s.negotiated_video.width == 1920u &&
          s.negotiated_video.height == 1080u && s.negotiated_video.fps == 60u);
    CHECK(s.audio_lpcm_selected);

    /* M5: Source SET_PARAMETER wfd_trigger_method: SETUP. */
    const char *m5_body = "wfd_trigger_method: SETUP\r\n";
    char m5[256];
    snprintf(m5, sizeof(m5),
             "SET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\n"
             "CSeq: 4\r\n"
             "Content-Length: %zu\r\n"
             "\r\n%s",
             strlen(m5_body), m5_body);
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m5, strlen(m5), 5000u, reply, sizeof(reply), &rlen) == 0);
    CHECK(s.state == LUME_WFD_RTSP_M5_DONE);

    /* M6: Sink SETUP -> Source 200 OK with Session ID. */
    CHECK(lume_wfd_rtsp_build_next_request(&s, req, sizeof(req), &qlen) == 1);
    CHECK(s.state == LUME_WFD_RTSP_M6_SENT);
    CHECK(strstr(req, "SETUP rtsp://127.0.0.1/wfd1.0/streamid=0 RTSP/1.0") != NULL);
    CHECK(strstr(req, "client_port=15550") != NULL);

    const char *m6_resp =
        "RTSP/1.0 200 OK\r\n"
        "CSeq: 2\r\n"
        "Session: WFD-SESS-42;timeout=60\r\n"
        "Transport: RTP/AVP/UDP;unicast;client_port=15550;server_port=19000\r\n"
        "\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m6_resp, strlen(m6_resp), 6000u,
                                        reply, sizeof(reply), &rlen) == 0);
    CHECK(s.state == LUME_WFD_RTSP_M6_DONE);
    CHECK(strcmp(s.session_id, "WFD-SESS-42") == 0);

    /* M7: Sink PLAY -> Source 200 OK -> PLAYING. */
    CHECK(lume_wfd_rtsp_build_next_request(&s, req, sizeof(req), &qlen) == 1);
    CHECK(s.state == LUME_WFD_RTSP_M7_SENT);
    CHECK(strstr(req, "PLAY rtsp://127.0.0.1/wfd1.0/streamid=0 RTSP/1.0") != NULL);
    CHECK(strstr(req, "Session: WFD-SESS-42") != NULL);

    const char *m7_resp =
        "RTSP/1.0 200 OK\r\n"
        "CSeq: 3\r\n"
        "Session: WFD-SESS-42\r\n"
        "\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m7_resp, strlen(m7_resp), 7000u,
                                        reply, sizeof(reply), &rlen) == 0);
    CHECK(s.state == LUME_WFD_RTSP_PLAYING);

    /* M16: Keepalive GET_PARAMETER while PLAYING. */
    const char *m16 =
        "GET_PARAMETER rtsp://127.0.0.1/wfd1.0/streamid=0 RTSP/1.0\r\n"
        "CSeq: 5\r\n"
        "Session: WFD-SESS-42\r\n"
        "\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m16, strlen(m16), 37000u,
                                        reply, sizeof(reply), &rlen) == 0);
    CHECK(s.keepalive_count == 1u && s.last_keepalive_us == 37000u);
    CHECK(strstr(reply, "RTSP/1.0 200 OK") != NULL);

    /* M8: Sink-initiated TEARDOWN (e.g. on source.evict). */
    CHECK(lume_wfd_rtsp_build_teardown(&s, req, sizeof(req), &qlen) == 1);
    CHECK(s.state == LUME_WFD_RTSP_TEARDOWN_SENT);
    CHECK(strstr(req, "TEARDOWN rtsp://127.0.0.1/wfd1.0/streamid=0 RTSP/1.0") != NULL);

    const char *m8_resp =
        "RTSP/1.0 200 OK\r\n"
        "CSeq: 4\r\n"
        "Session: WFD-SESS-42\r\n"
        "\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, m8_resp, strlen(m8_resp), 38000u,
                                        reply, sizeof(reply), &rlen) == 0);
    CHECK(s.state == LUME_WFD_RTSP_CLOSED);
}

static void test_rtsp_malformed_rejections(void) {
    LumeWfdRtspSession s;
    CHECK(lume_wfd_rtsp_init(&s, LUME_WFD_PROFILE_720P30, 15550u) == 0);

    char reply[512];
    size_t rlen = 0u;

    /* Missing CSeq. */
    const char *no_cseq = "OPTIONS * RTSP/1.0\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, no_cseq, strlen(no_cseq), 1u,
                                        reply, sizeof(reply), &rlen) == -EBADMSG);
    CHECK(strstr(reply, "400 Bad Request") != NULL);

    /* Bare LF smuggling. */
    const char *bare_lf = "OPTIONS * RTSP/1.0\nCSeq: 1\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, bare_lf, strlen(bare_lf), 1u,
                                        reply, sizeof(reply), &rlen) == -EBADMSG);

    /* Embedded NUL byte. */
    const char emb_nul[] = "OPTIONS * RTSP/1.0\r\nCSeq: 1\0\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, emb_nul, sizeof(emb_nul) - 1u, 1u,
                                        reply, sizeof(reply), &rlen) == -EBADMSG);

    /* Content-Length mismatch. */
    const char *cl_bad = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nContent-Length: 99\r\n\r\nabc";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, cl_bad, strlen(cl_bad), 1u,
                                        reply, sizeof(reply), &rlen) == -EBADMSG);

    /* Out-of-order M3 GET_PARAMETER before M1/M2. */
    const char *early_m3 = "GET_PARAMETER * RTSP/1.0\r\nCSeq: 1\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, early_m3, strlen(early_m3), 1u,
                                        reply, sizeof(reply), &rlen) == -EPROTO);
    CHECK(strstr(reply, "455 Method Not Valid In This State") != NULL);

    /* CSeq overflow (> uint32_max). */
    const char *cseq_ovf = "OPTIONS * RTSP/1.0\r\nCSeq: 999999999999\r\n\r\n";
    CHECK(lume_wfd_rtsp_handle_incoming(&s, cseq_ovf, strlen(cseq_ovf), 1u,
                                        reply, sizeof(reply), &rlen) == -EBADMSG);
}

int main(void) {
    test_wfd_table_6_1_profiles();
    test_rtsp_m1_to_m7_keepalive_and_teardown();
    test_rtsp_malformed_rejections();

    if (g_failures != 0) {
        fprintf(stderr, "test_wfd_caps_rtsp: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_wfd_caps_rtsp: PASS\n");
    return 0;
}
