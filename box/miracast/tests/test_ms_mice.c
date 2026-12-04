/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_miracast_mice.h"
#include "miracast_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(expr)                                                           \
    do {                                                                      \
        if (!(expr)) {                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);   \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

static void test_roundtrip_all_commands(void) {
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

    /* Full SOURCE_READY with all TLVs including UTF-8 multibyte FriendlyName. */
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
    msg.has_pin_hash = true;
    memcpy(msg.pin_hash, pin_hash, sizeof(pin_hash));

    uint8_t wire[LUME_MICE_MAX_MSG_SIZE];
    size_t wlen = 0u;
    CHECK(lume_mice_build_message(&msg, wire, sizeof(wire), &wlen) == 0);
    CHECK(wlen > LUME_MICE_HEADER_SIZE);

    uint16_t peek_len = 0u;
    CHECK(lume_mice_peek_header(wire, wlen, &peek_len) == 0);
    CHECK(peek_len == wlen);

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
    CHECK(parsed.has_pin_hash && memcmp(parsed.pin_hash, pin_hash, 32u) == 0);
    CHECK(parsed.raw_tlv_count == 5u);

    /* Peer ID formatting. */
    char peer_id[64];
    CHECK(lume_mice_format_peer_id(src_id, 4u, peer_id, sizeof(peer_id)) == 0);
    CHECK(strcmp(peer_id, "mice-10213243") == 0);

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
        CHECK(len == LUME_MICE_HEADER_SIZE);
        CHECK(lume_mice_parse_message(wire, len, &parsed) == 0);
        CHECK(parsed.command == cmds[i]);
    }

    /* STOP_PROJECTION convenience helper. */
    size_t stop_len = 0u;
    CHECK(lume_mice_build_stop_projection(src_id, sizeof(src_id), wire, sizeof(wire), &stop_len) == 0);
    CHECK(lume_mice_parse_message(wire, stop_len, &parsed) == 0);
    CHECK(parsed.command == LUME_MICE_CMD_STOP_PROJECTION);
    CHECK(parsed.has_source_id && parsed.source_id_len == sizeof(src_id));
}

static void test_malformed_and_overflow_vectors(void) {
    LumeMiceMessage out;
    uint16_t sz = 0u;

    /* Too short for header. */
    uint8_t short3[3] = {0x00, 0x04, 0x01};
    CHECK(lume_mice_peek_header(short3, sizeof(short3), &sz) == -EAGAIN);
    CHECK(lume_mice_parse_message(short3, sizeof(short3), &out) == -EBADMSG);

    /* Declared size < 4. */
    uint8_t tiny[4] = {0x00, 0x03, 0x01, 0x01};
    CHECK(lume_mice_peek_header(tiny, sizeof(tiny), &sz) == -EBADMSG);
    CHECK(lume_mice_parse_message(tiny, sizeof(tiny), &out) == -EBADMSG);

    /* Declared size > LUME_MICE_MAX_MSG_SIZE (0xFFFF). */
    uint8_t huge[4] = {0xFF, 0xFF, 0x01, 0x01};
    CHECK(lume_mice_peek_header(huge, sizeof(huge), &sz) == -EMSGSIZE);
    CHECK(lume_mice_parse_message(huge, sizeof(huge), &out) == -EMSGSIZE);

    /* Bad version and unknown command. */
    uint8_t bad_ver[4] = {0x00, 0x04, 0x02, 0x01};
    CHECK(lume_mice_parse_message(bad_ver, sizeof(bad_ver), &out) == -EBADMSG);
    uint8_t bad_cmd[4] = {0x00, 0x04, 0x01, 0x07};
    CHECK(lume_mice_parse_message(bad_cmd, sizeof(bad_cmd), &out) == -EBADMSG);

    /* Truncated TLV header (only 2 trailing bytes). */
    uint8_t trunc_tlv[6] = {0x00, 0x06, 0x01, 0x01, 0x01, 0x00};
    CHECK(lume_mice_parse_message(trunc_tlv, sizeof(trunc_tlv), &out) == -EBADMSG);

    /* TLV length integer overflow (tlv_len = 0xFFFF in 9-byte packet). */
    uint8_t ovf_tlv[9] = {0x00, 0x09, 0x01, 0x01, 0x02, 0xFF, 0xFF, 0xAA, 0xBB};
    CHECK(lume_mice_parse_message(ovf_tlv, sizeof(ovf_tlv), &out) == -EBADMSG);

    /* TLV length off-by-one beyond packet end. */
    uint8_t obo_tlv[9] = {0x00, 0x09, 0x01, 0x01, 0x02, 0x00, 0x03, 0xAA, 0xBB};
    CHECK(lume_mice_parse_message(obo_tlv, sizeof(obo_tlv), &out) == -EBADMSG);

    /* RTSP port == 0 rejected; wrong length rejected. */
    uint8_t zero_port[9] = {0x00, 0x09, 0x01, 0x01, LUME_MICE_TLV_RTSP_PORT, 0x00, 0x02, 0x00, 0x00};
    CHECK(lume_mice_parse_message(zero_port, sizeof(zero_port), &out) == -EBADMSG);
    uint8_t bad_port_len[8] = {0x00, 0x08, 0x01, 0x01, LUME_MICE_TLV_RTSP_PORT, 0x00, 0x01, 0x50};
    CHECK(lume_mice_parse_message(bad_port_len, sizeof(bad_port_len), &out) == -EBADMSG);

    /* Duplicate RTSP_PORT TLV rejected. */
    uint8_t dup_port[14] = {
        0x00, 0x0E, 0x01, 0x01,
        LUME_MICE_TLV_RTSP_PORT, 0x00, 0x02, 0x1C, 0x44,
        LUME_MICE_TLV_RTSP_PORT, 0x00, 0x02, 0x1C, 0x45
    };
    CHECK(lume_mice_parse_message(dup_port, sizeof(dup_port), &out) == -EBADMSG);

    /* Odd-length UTF-16LE FriendlyName rejected; unpaired surrogate rejected; CR/LF rejected. */
    uint8_t odd_u16[10] = {0x00, 0x0A, 0x01, 0x01, LUME_MICE_TLV_FRIENDLY_NAME, 0x00, 0x03, 'A', 0x00, 'B'};
    CHECK(lume_mice_parse_message(odd_u16, sizeof(odd_u16), &out) == -EBADMSG);

    uint8_t bad_surr[9] = {0x00, 0x09, 0x01, 0x01, LUME_MICE_TLV_FRIENDLY_NAME, 0x00, 0x02, 0x00, 0xD8};
    CHECK(lume_mice_parse_message(bad_surr, sizeof(bad_surr), &out) == -EBADMSG);

    uint8_t ctrl_name[11] = {
        0x00, 0x0B, 0x01, 0x01, LUME_MICE_TLV_FRIENDLY_NAME, 0x00, 0x04,
        'A', 0x00, '\n', 0x00
    };
    CHECK(lume_mice_parse_message(ctrl_name, sizeof(ctrl_name), &out) == -EBADMSG);

    /* Wrong PIN_HASH length (31 bytes instead of 32) rejected. */
    uint8_t bad_pin[4 + 3 + 31];
    memset(bad_pin, 0x55, sizeof(bad_pin));
    lume_mc_put_be16(bad_pin, (uint16_t)sizeof(bad_pin));
    bad_pin[2] = LUME_MICE_VERSION_1;
    bad_pin[3] = LUME_MICE_CMD_PIN_RESPONSE;
    bad_pin[4] = LUME_MICE_TLV_PIN_HASH;
    lume_mc_put_be16(bad_pin + 5, 31u);
    CHECK(lume_mice_parse_message(bad_pin, sizeof(bad_pin), &out) == -EBADMSG);

    /* Too many TLVs (> LUME_MICE_MAX_TLVS = 16) rejected with -E2BIG. */
    uint8_t many_tlvs[4 + 17 * 4];
    lume_mc_put_be16(many_tlvs, (uint16_t)sizeof(many_tlvs));
    many_tlvs[2] = LUME_MICE_VERSION_1;
    many_tlvs[3] = LUME_MICE_CMD_SESSION_REQUEST;
    for (size_t i = 0u; i < 17u; i++) {
        size_t off = 4u + i * 4u;
        many_tlvs[off] = (uint8_t)(0x40u + i);
        lume_mc_put_be16(many_tlvs + off + 1u, 1u);
        many_tlvs[off + 3u] = (uint8_t)i;
    }
    CHECK(lume_mice_parse_message(many_tlvs, sizeof(many_tlvs), &out) == -E2BIG);
}

static void test_mdns_descriptor_helper(void) {
    LumeMiceMdnsDescriptor d;
    memset(&d, 0, sizeof(d));
    snprintf(d.instance_name, sizeof(d.instance_name), "Lume & <Box>");
    snprintf(d.container_id, sizeof(d.container_id), "{00000000-0000-4000-8000-000000000001}");
    d.mice_port = 7250u;
    d.rtsp_port = 7236u;
    d.pin_required = true;

    uint8_t txt[512];
    size_t txt_len = 0u;
    CHECK(lume_mice_mdns_build_txt_wire(&d, txt, sizeof(txt), &txt_len) == 0);
    CHECK(txt_len > 20u);

    /* Walk RFC 6763 length-prefixed TXT records and confirm auth=1 and version=1 exist. */
    bool saw_auth1 = false;
    bool saw_ver1 = false;
    bool saw_cid = false;
    size_t pos = 0u;
    while (pos < txt_len) {
        uint8_t l = txt[pos++];
        CHECK(pos + (size_t)l <= txt_len);
        if (l == 6u && memcmp(txt + pos, "auth=1", 6) == 0) saw_auth1 = true;
        if (l == 9u && memcmp(txt + pos, "version=1", 9) == 0) saw_ver1 = true;
        if (l > 13u && memcmp(txt + pos, "container_id=", 13) == 0) saw_cid = true;
        pos += (size_t)l;
    }
    CHECK(pos == txt_len);
    CHECK(saw_auth1 && saw_ver1 && saw_cid);

    char xml[2048];
    size_t xml_len = 0u;
    CHECK(lume_mice_mdns_render_avahi_xml(&d, xml, sizeof(xml), &xml_len) == 0);
    CHECK(strstr(xml, "<type>_display._tcp</type>") != NULL);
    CHECK(strstr(xml, "<port>7250</port>") != NULL);
    CHECK(strstr(xml, "Lume &amp; &lt;Box&gt;") != NULL);
    CHECK(strstr(xml, "<txt-record>auth=1</txt-record>") != NULL);

    /* Reject control characters in instance name. */
    snprintf(d.instance_name, sizeof(d.instance_name), "Bad\nName");
    CHECK(lume_mice_mdns_render_avahi_xml(&d, xml, sizeof(xml), &xml_len) == -EINVAL);
}

int main(void) {
    test_roundtrip_all_commands();
    test_malformed_and_overflow_vectors();
    test_mdns_descriptor_helper();

    if (g_failures != 0) {
        fprintf(stderr, "test_ms_mice: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_ms_mice: PASS\n");
    return 0;
}
