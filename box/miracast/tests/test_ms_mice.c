/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_miracast_mice.h"
#include "miracast_internal.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(expr)                                                           \
    do {                                                                      \
        if (!(expr)) {                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);   \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

static void test_roundtrip_all_commands_and_spec_tlvs(void) {
    /* Verify exact [MS-MICE] Section 2.2.7 TLV tag numbers (0x01 reserved). */
    CHECK(LUME_MICE_TLV_FRIENDLY_NAME == 0x00u);
    CHECK(LUME_MICE_TLV_RTSP_PORT == 0x02u);
    CHECK(LUME_MICE_TLV_SOURCE_ID == 0x03u);
    CHECK(LUME_MICE_TLV_SECURITY_TOKEN == 0x04u);
    CHECK(LUME_MICE_TLV_SECURITY_OPTIONS == 0x05u);
    CHECK(LUME_MICE_TLV_PIN_CHALLENGE == 0x06u);
    CHECK(LUME_MICE_TLV_PIN_RESPONSE_REASON == 0x07u);

    const uint8_t src_id[16] = {
        0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87,
        0x98, 0xA9, 0xBA, 0xCB, 0xDC, 0xED, 0xFE, 0x0F
    };
    const uint8_t sec_tok[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    const uint8_t nonce[LUME_MICE_PIN_NONCE_BYTES] = {
        0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7,
        0xA8, 0xA9, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF
    };
    uint8_t pin_hash[LUME_MICE_PIN_HASH_BYTES];
    CHECK(lume_mice_compute_pin_hash(nonce, "482910", pin_hash) == 0);
    CHECK(lume_mice_verify_pin_hash(nonce, "482910", pin_hash));
    CHECK(!lume_mice_verify_pin_hash(nonce, "482911", pin_hash));

    uint8_t flipped[LUME_MICE_PIN_HASH_BYTES];
    memcpy(flipped, pin_hash, sizeof(flipped));
    flipped[15] ^= 0x01u;
    CHECK(!lume_mice_verify_pin_hash(nonce, "482910", flipped));

    /* Full SOURCE_READY with all 7 §2.2.7 TLVs including UTF-8 multibyte FriendlyName. */
    LumeMiceMessage msg;
    memset(&msg, 0, sizeof(msg));
    msg.version = LUME_MICE_VERSION_1;
    msg.command = LUME_MICE_CMD_SOURCE_READY;
    msg.has_friendly_name = true;
    snprintf(msg.friendly_name_utf8, sizeof(msg.friendly_name_utf8),
             "Workstation \xE4\xB8\xAD\xE6\x96\x87");
    msg.has_rtsp_port = true;
    msg.rtsp_port = 7236u;
    msg.has_source_id = true;
    memcpy(msg.source_id, src_id, sizeof(src_id));
    msg.source_id_len = sizeof(src_id);
    msg.has_security_token = true;
    memcpy(msg.security_token, sec_tok, sizeof(sec_tok));
    msg.security_token_len = sizeof(sec_tok);
    msg.has_security_options = true;
    msg.security_options = LUME_MICE_SEC_OPT_PIN_REQUIRED;
    msg.has_pin_challenge = true;
    memcpy(msg.pin_challenge, pin_hash, sizeof(pin_hash));
    msg.pin_challenge_len = sizeof(pin_hash);
    msg.has_pin_response_reason = true;
    msg.pin_response_reason = LUME_MICE_PIN_REASON_OK;

    uint8_t wire[LUME_MICE_MAX_MSG_SIZE];
    size_t wlen = 0u;
    CHECK(lume_mice_build_message(&msg, wire, sizeof(wire), &wlen) == 0);
    CHECK(wlen > LUME_MICE_HEADER_SIZE);

    LumeMiceMessage parsed;
    CHECK(lume_mice_parse_message(wire, wlen, &parsed) == 0);
    CHECK(parsed.version == LUME_MICE_VERSION_1);
    CHECK(parsed.command == LUME_MICE_CMD_SOURCE_READY);
    CHECK(parsed.has_friendly_name);
    CHECK(strcmp(parsed.friendly_name_utf8, "Workstation \xE4\xB8\xAD\xE6\x96\x87") == 0);
    CHECK(parsed.has_rtsp_port && parsed.rtsp_port == 7236u);
    CHECK(parsed.has_source_id && parsed.source_id_len == 16u &&
          memcmp(parsed.source_id, src_id, 16u) == 0);
    CHECK(parsed.has_security_token && parsed.security_token_len == 12u &&
          memcmp(parsed.security_token, sec_tok, 12u) == 0);
    CHECK(parsed.has_security_options && parsed.security_options == LUME_MICE_SEC_OPT_PIN_REQUIRED);
    CHECK(parsed.has_pin_challenge && parsed.pin_challenge_len == 32u &&
          memcmp(parsed.pin_challenge, pin_hash, 32u) == 0);
    CHECK(parsed.has_pin_response_reason && parsed.pin_response_reason == LUME_MICE_PIN_REASON_OK);
    CHECK(parsed.raw_tlv_count == 7u);

    /* Peer ID formatting: short source_id direct hex, 64-byte source_id SHA-256 <= 128 chars. */
    char peer_id[129];
    CHECK(lume_mice_format_peer_id(src_id, 4u, peer_id, sizeof(peer_id)) == 0);
    CHECK(strcmp(peer_id, "mice-10213243") == 0);

    uint8_t max_sid[64];
    for (size_t i = 0u; i < sizeof(max_sid); i++) max_sid[i] = (uint8_t)i;
    CHECK(lume_mice_format_peer_id(max_sid, sizeof(max_sid), peer_id, sizeof(peer_id)) == 0);
    CHECK(strncmp(peer_id, "mice-", 5) == 0);
    CHECK(strlen(peer_id) == 5u + 64u); /* "mice-" + 64 hex chars (<= 128 limit!) */

    /* All 6 commands roundtrip. */
    const uint8_t cmds[6] = {
        LUME_MICE_CMD_SOURCE_READY,
        LUME_MICE_CMD_STOP_PROJECTION,
        LUME_MICE_CMD_SECURITY_HANDSHAKE,
        LUME_MICE_CMD_SESSION_REQUEST,
        LUME_MICE_CMD_PIN_CHALLENGE,
        LUME_MICE_CMD_PIN_RESPONSE
    };
    for (size_t i = 0u; i < 6u; i++) {
        LumeMiceMessage m;
        memset(&m, 0, sizeof(m));
        m.version = LUME_MICE_VERSION_1;
        m.command = cmds[i];
        size_t len = 0u;
        CHECK(lume_mice_build_message(&m, wire, sizeof(wire), &len) == 0);
        CHECK(lume_mice_parse_message(wire, len, &parsed) == 0);
        CHECK(parsed.command == cmds[i]);
    }
}

static void test_malformed_and_overflow_vectors(void) {
    LumeMiceMessage out;
    uint16_t sz = 0u;

    uint8_t short3[3] = {0x00, 0x04, 0x01};
    CHECK(lume_mice_peek_header(short3, sizeof(short3), &sz) == -EAGAIN);
    CHECK(lume_mice_parse_message(short3, sizeof(short3), &out) == -EBADMSG);

    uint8_t tiny[4] = {0x00, 0x03, 0x01, 0x01};
    CHECK(lume_mice_parse_message(tiny, sizeof(tiny), &out) == -EBADMSG);

    uint8_t huge[4] = {0xFF, 0xFF, 0x01, 0x01};
    CHECK(lume_mice_parse_message(huge, sizeof(huge), &out) == -EMSGSIZE);

    uint8_t bad_ver[4] = {0x00, 0x04, 0x02, 0x01};
    CHECK(lume_mice_parse_message(bad_ver, sizeof(bad_ver), &out) == -EBADMSG);
    uint8_t bad_cmd[4] = {0x00, 0x04, 0x01, 0x07};
    CHECK(lume_mice_parse_message(bad_cmd, sizeof(bad_cmd), &out) == -EBADMSG);

    /* Reserved TLV tag 0x01 MUST be rejected per [MS-MICE] Section 2.2.7. */
    uint8_t res_tag[9] = {0x00, 0x09, 0x01, 0x01, 0x01, 0x00, 0x02, 0x1C, 0x44};
    CHECK(lume_mice_parse_message(res_tag, sizeof(res_tag), &out) == -EBADMSG);

    /* Truncated TLV & integer overflow. */
    uint8_t trunc_tlv[6] = {0x00, 0x06, 0x01, 0x01, LUME_MICE_TLV_RTSP_PORT, 0x00};
    CHECK(lume_mice_parse_message(trunc_tlv, sizeof(trunc_tlv), &out) == -EBADMSG);

    uint8_t ovf_tlv[9] = {0x00, 0x09, 0x01, 0x01, LUME_MICE_TLV_SOURCE_ID, 0xFF, 0xFF, 0xAA, 0xBB};
    CHECK(lume_mice_parse_message(ovf_tlv, sizeof(ovf_tlv), &out) == -EBADMSG);

    /* RTSP port zero and empty Security Options are malformed. */
    uint8_t zero_port[9] = {0x00, 0x09, 0x01, 0x01, LUME_MICE_TLV_RTSP_PORT, 0x00, 0x02, 0x00, 0x00};
    CHECK(lume_mice_parse_message(zero_port, sizeof(zero_port), &out) == -EBADMSG);

    uint8_t empty_sec_opt[7] = {0x00, 0x07, 0x01, 0x04, LUME_MICE_TLV_SECURITY_OPTIONS, 0x00, 0x00};
    CHECK(lume_mice_parse_message(empty_sec_opt, sizeof(empty_sec_opt), &out) == -EBADMSG);

    /* Per §2.2.7.5 the receiver ignores extra bytes. */
    uint8_t future_sec_opt[9] = {0x00, 0x09, 0x01, 0x04, LUME_MICE_TLV_SECURITY_OPTIONS, 0x00, 0x02, 0x03, 0xff};
    CHECK(lume_mice_parse_message(future_sec_opt, sizeof(future_sec_opt), &out) == 0);
    CHECK(out.has_security_options && out.security_options == 0x03u);

    /* Duplicate RTSP_PORT TLV rejected. */
    uint8_t dup_port[14] = {
        0x00, 0x0E, 0x01, 0x01,
        LUME_MICE_TLV_RTSP_PORT, 0x00, 0x02, 0x1C, 0x44,
        LUME_MICE_TLV_RTSP_PORT, 0x00, 0x02, 0x1C, 0x45
    };
    CHECK(lume_mice_parse_message(dup_port, sizeof(dup_port), &out) == -EBADMSG);

    /* Odd UTF-16LE, unpaired surrogate, control char in FriendlyName rejected. */
    uint8_t odd_u16[10] = {0x00, 0x0A, 0x01, 0x01, LUME_MICE_TLV_FRIENDLY_NAME, 0x00, 0x03, 'A', 0x00, 'B'};
    CHECK(lume_mice_parse_message(odd_u16, sizeof(odd_u16), &out) == -EBADMSG);
    uint8_t bad_surr[9] = {0x00, 0x09, 0x01, 0x01, LUME_MICE_TLV_FRIENDLY_NAME, 0x00, 0x02, 0x00, 0xD8};
    CHECK(lume_mice_parse_message(bad_surr, sizeof(bad_surr), &out) == -EBADMSG);
    uint8_t ctrl_name[11] = {0x00, 0x0B, 0x01, 0x01, LUME_MICE_TLV_FRIENDLY_NAME, 0x00, 0x04, 'A', 0x00, '\n', 0x00};
    CHECK(lume_mice_parse_message(ctrl_name, sizeof(ctrl_name), &out) == -EBADMSG);

    /* Invalid PIN_CHALLENGE length (31 bytes; only 16 or 32 allowed) rejected. */
    uint8_t bad_pin[4 + 3 + 31];
    memset(bad_pin, 0x55, sizeof(bad_pin));
    lume_mc_put_be16(bad_pin, (uint16_t)sizeof(bad_pin));
    bad_pin[2] = LUME_MICE_VERSION_1;
    bad_pin[3] = LUME_MICE_CMD_PIN_RESPONSE;
    bad_pin[4] = LUME_MICE_TLV_PIN_CHALLENGE;
    lume_mc_put_be16(bad_pin + 5, 31u);
    CHECK(lume_mice_parse_message(bad_pin, sizeof(bad_pin), &out) == -EBADMSG);
}

/* ---- P0 / P1 Regression Tests: Real Framed PIN Handshake & Rejection ---- */

typedef struct {
    int fd;
    const char *pin;
    int rc;
    LumeMiceSessionResult res;
} ServerConnArg;

static void *server_conn_thread(void *p) {
    ServerConnArg *a = (ServerConnArg *)p;
    a->rc = lume_mice_server_handle_conn(a->fd, a->pin, 500, &a->res);
    return NULL;
}

static void send_msg_helper(int fd, const LumeMiceMessage *m) {
    uint8_t wire[512];
    size_t wlen = 0u;
    CHECK(lume_mice_build_message(m, wire, sizeof(wire), &wlen) == 0);
    CHECK(lume_mice_write_frame_fd(fd, wire, wlen, 500) == 0);
}

static void test_server_pin_handshake_and_rejection(void) {
    /* 1. Valid PIN handshake: SESSION_REQUEST -> PIN_CHALLENGE -> PIN_RESPONSE(valid) -> SOURCE_READY. */
    {
        int sp[2] = {-1, -1};
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
        ServerConnArg arg = {.fd = sp[0], .pin = "739104", .rc = -999};
        pthread_t th;
        CHECK(pthread_create(&th, NULL, server_conn_thread, &arg) == 0);

        LumeMiceMessage req;
        memset(&req, 0, sizeof(req));
        req.version = LUME_MICE_VERSION_1;
        req.command = LUME_MICE_CMD_SESSION_REQUEST;
        send_msg_helper(sp[1], &req);

        uint8_t wire[512];
        size_t wlen = 0u;
        LumeMiceMessage ch;
        CHECK(lume_mice_read_frame_fd(sp[1], wire, sizeof(wire), &wlen, 500) == 0);
        CHECK(lume_mice_parse_message(wire, wlen, &ch) == 0);
        CHECK(ch.command == LUME_MICE_CMD_PIN_CHALLENGE &&
              ch.has_pin_challenge && ch.pin_challenge_len == LUME_MICE_PIN_NONCE_BYTES);

        LumeMiceMessage resp;
        memset(&resp, 0, sizeof(resp));
        resp.version = LUME_MICE_VERSION_1;
        resp.command = LUME_MICE_CMD_PIN_RESPONSE;
        resp.has_pin_challenge = true;
        resp.pin_challenge_len = LUME_MICE_PIN_HASH_BYTES;
        CHECK(lume_mice_compute_pin_hash(ch.pin_challenge, "739104", resp.pin_challenge) == 0);
        send_msg_helper(sp[1], &resp);

        LumeMiceMessage ack;
        CHECK(lume_mice_read_frame_fd(sp[1], wire, sizeof(wire), &wlen, 500) == 0);
        CHECK(lume_mice_parse_message(wire, wlen, &ack) == 0);
        CHECK(ack.command == LUME_MICE_CMD_PIN_RESPONSE &&
              ack.has_pin_response_reason && ack.pin_response_reason == LUME_MICE_PIN_REASON_OK);

        LumeMiceMessage sr;
        memset(&sr, 0, sizeof(sr));
        sr.version = LUME_MICE_VERSION_1;
        sr.command = LUME_MICE_CMD_SOURCE_READY;
        sr.has_friendly_name = true;
        snprintf(sr.friendly_name_utf8, sizeof(sr.friendly_name_utf8), "Verified Laptop");
        sr.has_rtsp_port = true;
        sr.rtsp_port = 7236u;
        sr.has_source_id = true;
        sr.source_id[0] = 0xDE; sr.source_id[1] = 0xAD;
        sr.source_id_len = 2u;
        send_msg_helper(sp[1], &sr);

        pthread_join(th, NULL);
        CHECK(arg.rc == 0);
        CHECK(arg.res.pin_verified);
        CHECK(strcmp(arg.res.friendly_name_utf8, "Verified Laptop") == 0);
        CHECK(strcmp(arg.res.peer_id, "mice-dead") == 0);
        close(sp[0]);
        close(sp[1]);
    }

    /* 2. P0 Regression: PIN enabled + peer sends SOURCE_READY directly -> MUST reject (-EACCES)! */
    {
        int sp[2] = {-1, -1};
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
        ServerConnArg arg = {.fd = sp[0], .pin = "739104", .rc = 0};
        pthread_t th;
        CHECK(pthread_create(&th, NULL, server_conn_thread, &arg) == 0);

        LumeMiceMessage sr;
        memset(&sr, 0, sizeof(sr));
        sr.version = LUME_MICE_VERSION_1;
        sr.command = LUME_MICE_CMD_SOURCE_READY;
        sr.has_friendly_name = true;
        snprintf(sr.friendly_name_utf8, sizeof(sr.friendly_name_utf8), "Unauth Spoofer");
        send_msg_helper(sp[1], &sr);

        uint8_t wire[512];
        size_t wlen = 0u;
        LumeMiceMessage rej;
        CHECK(lume_mice_read_frame_fd(sp[1], wire, sizeof(wire), &wlen, 500) == 0);
        CHECK(lume_mice_parse_message(wire, wlen, &rej) == 0);
        CHECK(rej.command == LUME_MICE_CMD_STOP_PROJECTION &&
              rej.has_pin_response_reason && rej.pin_response_reason == LUME_MICE_PIN_REASON_REJECTED);

        pthread_join(th, NULL);
        CHECK(arg.rc == -EACCES);
        CHECK(!arg.res.pin_verified);
        close(sp[0]);
        close(sp[1]);
    }

    /* 3. P0 Regression: PIN enabled + wrong PIN response -> MUST reject (-EACCES)! */
    {
        int sp[2] = {-1, -1};
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
        ServerConnArg arg = {.fd = sp[0], .pin = "739104", .rc = 0};
        pthread_t th;
        CHECK(pthread_create(&th, NULL, server_conn_thread, &arg) == 0);

        LumeMiceMessage req;
        memset(&req, 0, sizeof(req));
        req.version = LUME_MICE_VERSION_1;
        req.command = LUME_MICE_CMD_SESSION_REQUEST;
        send_msg_helper(sp[1], &req);

        uint8_t wire[512];
        size_t wlen = 0u;
        LumeMiceMessage ch;
        CHECK(lume_mice_read_frame_fd(sp[1], wire, sizeof(wire), &wlen, 500) == 0);
        CHECK(lume_mice_parse_message(wire, wlen, &ch) == 0);

        LumeMiceMessage resp;
        memset(&resp, 0, sizeof(resp));
        resp.version = LUME_MICE_VERSION_1;
        resp.command = LUME_MICE_CMD_PIN_RESPONSE;
        resp.has_pin_challenge = true;
        resp.pin_challenge_len = LUME_MICE_PIN_HASH_BYTES;
        CHECK(lume_mice_compute_pin_hash(ch.pin_challenge, "000000", resp.pin_challenge) == 0);
        send_msg_helper(sp[1], &resp);

        LumeMiceMessage rej;
        CHECK(lume_mice_read_frame_fd(sp[1], wire, sizeof(wire), &wlen, 500) == 0);
        CHECK(lume_mice_parse_message(wire, wlen, &rej) == 0);
        CHECK(rej.command == LUME_MICE_CMD_STOP_PROJECTION);

        pthread_join(th, NULL);
        CHECK(arg.rc == -EACCES);
        CHECK(!arg.res.pin_verified);
        close(sp[0]);
        close(sp[1]);
    }

    /* 4. Open mode (no PIN) -> SOURCE_READY succeeds with pin_verified == false. */
    {
        int sp[2] = {-1, -1};
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
        ServerConnArg arg = {.fd = sp[0], .pin = NULL, .rc = -1};
        pthread_t th;
        CHECK(pthread_create(&th, NULL, server_conn_thread, &arg) == 0);

        LumeMiceMessage sr;
        memset(&sr, 0, sizeof(sr));
        sr.version = LUME_MICE_VERSION_1;
        sr.command = LUME_MICE_CMD_SOURCE_READY;
        sr.has_friendly_name = true;
        snprintf(sr.friendly_name_utf8, sizeof(sr.friendly_name_utf8), "Open Peer");
        send_msg_helper(sp[1], &sr);

        pthread_join(th, NULL);
        CHECK(arg.rc == 0 && !arg.res.pin_verified);
        close(sp[0]);
        close(sp[1]);
    }

    /* 5. Stalled peer sends only 2 bytes -> times out cleanly (-ETIMEDOUT). */
    {
        int sp[2] = {-1, -1};
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
        uint8_t partial[2] = {0x00, 0x10};
        CHECK(send(sp[1], partial, sizeof(partial), 0) == 2);
        LumeMiceSessionResult res;
        CHECK(lume_mice_server_handle_conn(sp[0], NULL, 80, &res) == -ETIMEDOUT);
        close(sp[0]);
        close(sp[1]);
    }
}

static void test_mdns_descriptor_helper(void) {
    LumeMiceMdnsDescriptor d;
    memset(&d, 0, sizeof(d));
    /* Worst-case 63-char all-quote instance name verifying 384-byte XML escape buffer. */
    memset(d.instance_name, '"', 63u);
    d.instance_name[63] = '\0';
    snprintf(d.container_id, sizeof(d.container_id), "{00000000-0000-4000-8000-000000000001}");
    d.mice_port = 7250u;
    d.rtsp_port = 7236u;
    d.pin_required = true;

    char xml[2048];
    size_t xml_len = 0u;
    CHECK(lume_mice_mdns_render_avahi_xml(&d, xml, sizeof(xml), &xml_len) == 0);
    CHECK(strstr(xml, "<name replace-wildcards=\"no\">") != NULL);
    CHECK(strstr(xml, "&quot;&quot;&quot;") != NULL);
    CHECK(strstr(xml, "<type>_display._tcp</type>") != NULL);

    snprintf(d.instance_name, sizeof(d.instance_name), "Lume & <Box>");
    uint8_t txt[512];
    size_t txt_len = 0u;
    CHECK(lume_mice_mdns_build_txt_wire(&d, txt, sizeof(txt), &txt_len) == 0);
    CHECK(txt_len > 20u);

    snprintf(d.instance_name, sizeof(d.instance_name), "Bad\nName");
    CHECK(lume_mice_mdns_render_avahi_xml(&d, xml, sizeof(xml), &xml_len) == -EINVAL);
}

int main(void) {
    test_roundtrip_all_commands_and_spec_tlvs();
    test_malformed_and_overflow_vectors();
    test_server_pin_handshake_and_rejection();
    test_mdns_descriptor_helper();

    if (g_failures != 0) {
        fprintf(stderr, "test_ms_mice: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_ms_mice: PASS\n");
    return 0;
}
