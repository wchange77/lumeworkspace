/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_scrcpy_adapter.h"
#include "lume_scrcpy_uhid.h"
#include "scrcpy_internal.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            abort();                                                                        \
        }                                                                                   \
    } while (0)

typedef struct CapturedMsg {
    uint8_t bytes[LUME_SCRCPY_CTRL_MAX_MSG_SIZE];
    size_t len;
} CapturedMsg;

typedef struct CaptureLog {
    CapturedMsg msgs[64];
    size_t count;
} CaptureLog;

static int capture_write_cb(void *ctx, const uint8_t *data, size_t len) {
    CaptureLog *log = (CaptureLog *)ctx;
    CHECK(log->count < 64u);
    CHECK(len <= LUME_SCRCPY_CTRL_MAX_MSG_SIZE);
    memcpy(log->msgs[log->count].bytes, data, len);
    log->msgs[log->count].len = len;
    log->count++;
    return 0;
}

static void test_uhid_encoders(void) {
    uint8_t buf[LUME_SCRCPY_CTRL_MAX_MSG_SIZE];
    size_t len = 0u;

    size_t kdesc_len = 0u;
    const uint8_t *kdesc = lume_scrcpy_uhid_keyboard_report_desc(&kdesc_len);
    CHECK(kdesc != NULL && kdesc_len > 20u && kdesc[kdesc_len - 1u] == 0xC0u);

    CHECK(lume_scrcpy_ctrl_encode_uhid_create_keyboard("LumeKbd", buf, sizeof(buf), &len) == 0);
    CHECK(buf[0] == LUME_SCRCPY_CTRL_UHID_CREATE);
    CHECK(lume_scrcpy_get_be16(buf + 1) == LUME_SCRCPY_UHID_ID_KEYBOARD);
    CHECK(lume_scrcpy_get_be16(buf + 3) == 0x0000u); /* generic VID */
    CHECK(lume_scrcpy_get_be16(buf + 5) == 0x0000u); /* generic PID */
    CHECK(buf[7] == 7u);
    CHECK(memcmp(buf + 8, "LumeKbd", 7u) == 0);
    CHECK(lume_scrcpy_get_be16(buf + 15) == (uint16_t)kdesc_len);
    CHECK(memcmp(buf + 17, kdesc, kdesc_len) == 0);
    CHECK(len == 17u + kdesc_len);

    size_t mdesc_len = 0u;
    const uint8_t *mdesc = lume_scrcpy_uhid_mouse_report_desc(&mdesc_len);
    CHECK(mdesc != NULL && mdesc_len > 20u && mdesc[mdesc_len - 1u] == 0xC0u);
    CHECK(lume_scrcpy_ctrl_encode_uhid_create_mouse(NULL, buf, sizeof(buf), &len) == 0);
    CHECK(buf[0] == LUME_SCRCPY_CTRL_UHID_CREATE);
    CHECK(lume_scrcpy_get_be16(buf + 1) == LUME_SCRCPY_UHID_ID_MOUSE);

    /* Reject overlong name (> 127) and small output buffer */
    char long_name[130];
    memset(long_name, 'x', 128);
    long_name[128] = '\0';
    CHECK(lume_scrcpy_ctrl_encode_uhid_create_keyboard(long_name, buf, sizeof(buf), &len) == -EINVAL);
    CHECK(lume_scrcpy_ctrl_encode_uhid_create_keyboard("k", buf, 8u, &len) == -ENOBUFS);

    /* UHID_INPUT, UHID_DESTROY, SET_DISPLAY_POWER, BACK_OR_SCREEN_ON */
    const uint8_t sample_rep[4] = {0x01u, 0x0Au, 0xF6u, 0x00u};
    CHECK(lume_scrcpy_ctrl_encode_uhid_input(LUME_SCRCPY_UHID_ID_MOUSE, sample_rep, 4u, buf, sizeof(buf), &len) == 0);
    CHECK(len == 9u && buf[0] == LUME_SCRCPY_CTRL_UHID_INPUT);
    CHECK(lume_scrcpy_get_be16(buf + 1) == LUME_SCRCPY_UHID_ID_MOUSE);
    CHECK(lume_scrcpy_get_be16(buf + 3) == 4u);
    CHECK(memcmp(buf + 5, sample_rep, 4u) == 0);

    CHECK(lume_scrcpy_ctrl_encode_uhid_destroy(LUME_SCRCPY_UHID_ID_KEYBOARD, buf, sizeof(buf), &len) == 0);
    CHECK(len == 3u && buf[0] == LUME_SCRCPY_CTRL_UHID_DESTROY && lume_scrcpy_get_be16(buf + 1) == 1u);

    CHECK(lume_scrcpy_ctrl_encode_set_display_power(false, buf, sizeof(buf), &len) == 0);
    CHECK(len == 2u && buf[0] == LUME_SCRCPY_CTRL_SET_DISPLAY_POWER && buf[1] == 0u);
    CHECK(lume_scrcpy_ctrl_encode_set_display_power(true, buf, sizeof(buf), &len) == 0);
    CHECK(len == 2u && buf[0] == LUME_SCRCPY_CTRL_SET_DISPLAY_POWER && buf[1] == 1u);

    CHECK(lume_scrcpy_ctrl_encode_back_or_screen_on(true, buf, sizeof(buf), &len) == 0);
    CHECK(len == 2u && buf[0] == LUME_SCRCPY_CTRL_BACK_OR_SCREEN_ON && buf[1] == 0u);
    CHECK(lume_scrcpy_ctrl_encode_back_or_screen_on(false, buf, sizeof(buf), &len) == 0);
    CHECK(len == 2u && buf[0] == LUME_SCRCPY_CTRL_BACK_OR_SCREEN_ON && buf[1] == 1u);

    /* START_APP (type 16, u8 len + UTF-8 package name) */
    CHECK(lume_scrcpy_ctrl_encode_start_app("com.android.settings", buf, sizeof(buf), &len) == 0);
    CHECK(len == 22u && buf[0] == LUME_SCRCPY_CTRL_START_APP && buf[1] == 20u);
    CHECK(memcmp(buf + 2, "com.android.settings", 20u) == 0);
    CHECK(lume_scrcpy_ctrl_encode_start_app("", buf, sizeof(buf), &len) == -EINVAL);
    CHECK(lume_scrcpy_ctrl_encode_start_app("com.android.settings", buf, 10u, &len) == -ENOBUFS);

    /* RESET_VIDEO (type 17, 1 byte) */
    CHECK(lume_scrcpy_ctrl_encode_reset_video(buf, sizeof(buf), &len) == 0);
    CHECK(len == 1u && buf[0] == LUME_SCRCPY_CTRL_RESET_VIDEO);
    CHECK(lume_scrcpy_ctrl_encode_reset_video(buf, 0u, &len) == -ENOBUFS);
}

static void test_keyboard_6kro_and_mouse_clamping(void) {
    LumeScrcpyUhidKeyboardState kbd;
    lume_scrcpy_uhid_kbd_init(&kbd);
    uint8_t krep[LUME_SCRCPY_UHID_KBD_REPORT_SIZE];

    /* Invalid usages 0x00..0x03 rejected */
    CHECK(lume_scrcpy_uhid_kbd_key(&kbd, 0x00u, true, krep) == -EINVAL);
    CHECK(lume_scrcpy_uhid_kbd_key(&kbd, 0x03u, true, krep) == -EINVAL);

    /* Modifiers LCtrl (0xE0) + LShift (0xE1) */
    CHECK(lume_scrcpy_uhid_kbd_key(&kbd, 0xE0u, true, krep) == 0);
    CHECK(krep[0] == 0x01u && krep[1] == 0x00u);
    CHECK(lume_scrcpy_uhid_kbd_key(&kbd, 0xE1u, true, krep) == 0);
    CHECK(krep[0] == 0x03u);

    /* 6 distinct keys fill slots 0..5; duplicate press deduplicated */
    for (uint8_t u = 0x04u; u < 0x0Au; u++) {
        CHECK(lume_scrcpy_uhid_kbd_key(&kbd, u, true, krep) == 0);
    }
    CHECK(lume_scrcpy_uhid_kbd_key(&kbd, 0x04u, true, krep) == 0); /* duplicate */
    CHECK(krep[2] == 0x04u && krep[7] == 0x09u);

    /* 7th distinct key returns -ENOSPC without corrupting existing 6 keys */
    CHECK(lume_scrcpy_uhid_kbd_key(&kbd, 0x0Au, true, krep) == -ENOSPC);
    CHECK(krep[2] == 0x04u && krep[7] == 0x09u);

    /* Release middle key (0x06) compacts remaining keys left cleanly */
    CHECK(lume_scrcpy_uhid_kbd_key(&kbd, 0x06u, false, krep) == 0);
    CHECK(krep[2] == 0x04u && krep[3] == 0x05u && krep[4] == 0x07u &&
          krep[5] == 0x08u && krep[6] == 0x09u && krep[7] == 0x00u);

    /* Now 0x0A fits into freed 6th slot */
    CHECK(lume_scrcpy_uhid_kbd_key(&kbd, 0x0Au, true, krep) == 0);
    CHECK(krep[7] == 0x0Au);

    CHECK(lume_scrcpy_uhid_kbd_has_held(&kbd));
    CHECK(lume_scrcpy_uhid_kbd_release_all(&kbd, krep) == true);
    for (size_t i = 0u; i < sizeof(krep); i++) {
        CHECK(krep[i] == 0u);
    }
    CHECK(!lume_scrcpy_uhid_kbd_has_held(&kbd));
    CHECK(lume_scrcpy_uhid_kbd_release_all(&kbd, krep) == false);

    /* Mouse buttons + safe delta clamping */
    LumeScrcpyUhidMouseState mouse;
    lume_scrcpy_uhid_mouse_init(&mouse);
    uint8_t mrep[LUME_SCRCPY_UHID_MOUSE_REPORT_SIZE];

    CHECK(lume_scrcpy_uhid_mouse_button(&mouse, 5u, true, mrep) == -EINVAL);
    CHECK(lume_scrcpy_uhid_mouse_button(&mouse, 0u, true, mrep) == 0);
    CHECK(lume_scrcpy_uhid_mouse_button(&mouse, 2u, true, mrep) == 0);
    CHECK(mrep[0] == 0x05u && mrep[1] == 0u && mrep[2] == 0u && mrep[3] == 0u);

    CHECK(lume_scrcpy_uhid_mouse_move(&mouse, 500, -999, INT32_MIN, mrep) == 0);
    CHECK(mrep[0] == 0x05u);
    CHECK((int8_t)mrep[1] == 127);
    CHECK((int8_t)mrep[2] == -127);
    CHECK((int8_t)mrep[3] == -127);

    CHECK(lume_scrcpy_uhid_mouse_move(&mouse, INT32_MAX, -12, 3, mrep) == 0);
    CHECK((int8_t)mrep[1] == 127 && (int8_t)mrep[2] == -12 && (int8_t)mrep[3] == 3);

    CHECK(lume_scrcpy_uhid_mouse_release_all(&mouse, mrep) == true);
    CHECK(mrep[0] == 0u && mrep[1] == 0u && mrep[2] == 0u && mrep[3] == 0u);
    CHECK(!lume_scrcpy_uhid_mouse_has_held(&mouse));
}

static void test_contract3_builders_and_fifo_eviction(void) {
    char json[512];
    size_t jlen = 0u;

    CHECK(lume_scrcpy_bus_build_source_request("req-42", "pixel-usb-1", "Notes \"App\"", json, sizeof(json), &jlen) == 0);
    CHECK(strcmp(json,
                 "{\"v\":1,\"type\":\"source.request\",\"req_id\":\"req-42\",\"protocol\":\"scrcpy\","
                 "\"peer_id\":\"pixel-usb-1\",\"label\":\"Notes \\\"App\\\"\",\"auth_strength\":\"none\"}") == 0);

    CHECK(lume_scrcpy_bus_build_tile_upsert(1u, "Notes App", 1920u, 1080u, true, true, json, sizeof(json), &jlen) == 0);
    CHECK(strcmp(json,
                 "{\"v\":1,\"type\":\"tile.upsert\",\"tile_id\":1,\"kind\":\"scrcpy\","
                 "\"label\":\"Notes App\",\"width\":1920,\"height\":1080,\"online\":true,"
                 "\"audio_active\":true,\"single_window\":true}") == 0);

    /* P0-2: UTF-8 JSON breakout injection must NEVER swallow quotes or backslashes */
    char esc[128];
    const char *breakout = "\xC0\",\"online\":false";
    (void)lume_scrcpy_json_escape(esc, sizeof(esc), breakout, strlen(breakout));
    CHECK(strcmp(esc, "\\\",\\\"online\\\":false") == 0);

    const char *overlong = "\xE0\x80\"";
    (void)lume_scrcpy_json_escape(esc, sizeof(esc), overlong, strlen(overlong));
    CHECK(strcmp(esc, "\\\"") == 0);

    /* Builders reject invalid UTF-8 text fields */
    CHECK(lume_scrcpy_bus_build_tile_upsert(1u, breakout, 1920u, 1080u, true, false, json, sizeof(json), &jlen) == -EINVAL);
    CHECK(lume_scrcpy_bus_build_source_request("req-1", "peer-1", breakout, json, sizeof(json), &jlen) == -EINVAL);

    /* Reject malformed Contract 3 inputs; accept Go-style \u0026 escapes cleanly */
    LumeScrcpyBusMsg parsed;
    CHECK(lume_scrcpy_bus_parse_line(
              "{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"text\",\"nx\":0,\"ny\":0,\"code\":0,\"down\":false,\"text\":\"A\\u0026B\"}",
              &parsed) == 0);
    CHECK(parsed.type == LUME_SCRCPY_BUS_MSG_INPUT_EVENT && parsed.data.input_event.kind == LUME_SCRCPY_INPUT_TEXT);
    /* 1024 JSON-escaped bytes (~6.2 KiB wire frame) must fit within LUME_SCRCPY_BUS_LINE_MAX (8192). */
    {
        char big_text[LUME_SCRCPY_BUS_LINE_MAX];
        const char *prefix = "{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"text\",\"nx\":0,\"ny\":0,\"code\":0,\"down\":false,\"text\":\"";
        const char *suffix = "\"}";
        size_t pos = strlen(prefix);
        memcpy(big_text, prefix, pos);
        for (size_t i = 0u; i < 1024u; i++) {
            memcpy(big_text + pos, "\\u0026", 6u);
            pos += 6u;
        }
        memcpy(big_text + pos, suffix, strlen(suffix) + 1u);
        CHECK(strlen(big_text) > 4096u && strlen(big_text) < LUME_SCRCPY_BUS_LINE_MAX);
        CHECK(lume_scrcpy_bus_parse_line(big_text, &parsed) == 0);
        CHECK(parsed.type == LUME_SCRCPY_BUS_MSG_INPUT_EVENT && parsed.data.input_event.kind == LUME_SCRCPY_INPUT_TEXT);
    }
    /* P1-4: truncated JSON objects ending in comma or missing '}' must fail */
    CHECK(lume_scrcpy_bus_parse_line("{\"v\":1,\"type\":\"input.release_all\",\"tile_id\":1,", &parsed) == -EBADMSG);
    CHECK(lume_scrcpy_bus_parse_line("{\"v\":1,\"type\":\"source.evict\",\"tile_id\":1,\"reason\":\"fifo_capacity\",", &parsed) == -EBADMSG);
    CHECK(lume_scrcpy_bus_parse_line("{\"v\":1,\"type\":\"input.release_all\",\"tile_id\":1", &parsed) == -EBADMSG);
    /* P2-2: reject \u0000 and missing/empty text for kind=text */
    CHECK(lume_scrcpy_bus_parse_line("{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"a\\u0000b\",\"action\":\"allow\"}", &parsed) == -EBADMSG);
    CHECK(lume_scrcpy_bus_parse_line("{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"text\",\"nx\":0,\"ny\":0,\"code\":0,\"down\":false}", &parsed) == -EBADMSG);
    CHECK(lume_scrcpy_bus_parse_line("{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"text\",\"nx\":0,\"ny\":0,\"code\":0,\"down\":false,\"text\":\"\"}", &parsed) == -EBADMSG);
    CHECK(lume_scrcpy_bus_parse_line("{\"v\":2,\"type\":\"input.release_all\",\"tile_id\":1}", &parsed) == -EBADMSG);
    CHECK(lume_scrcpy_bus_parse_line("{\"v\":1,\"type\":\"source.evict\",\"tile_id\":1,\"reason\":\"fifo_capacity\",\"replaced_by_tile_id\":1}", &parsed) == -EBADMSG);
    CHECK(lume_scrcpy_bus_parse_line("{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"pointer_abs\",\"nx\":1.5,\"ny\":0.5,\"code\":0,\"down\":false}", &parsed) == -EBADMSG);
    CHECK(lume_scrcpy_bus_parse_line("{\"v\":1,\"type\":\"input.release_all\",\"tile_id\":1} trailing", &parsed) == -EBADMSG);

    /* Full consent -> active -> hold keys & mouse -> release_all -> hold again -> FIFO evict */
    CaptureLog cap;
    memset(&cap, 0, sizeof(cap));

    LumeScrcpyAdapter ad;
    CHECK(lume_scrcpy_adapter_init(&ad, 1u, "req-42", true, capture_write_cb, &cap) == 0);
    CHECK(ad.state == LUME_SCRCPY_ADAPTER_CONSENT_PENDING);

    /* Input while pending consent is ignored */
    CHECK(lume_scrcpy_adapter_handle_line(
              &ad, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":4,\"down\":true}") == 0);
    CHECK(cap.count == 0u);

    /* Mismatched req_id rejected */
    CHECK(lume_scrcpy_adapter_handle_line(
              &ad, "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-99\",\"action\":\"allow\"}") == -ENOENT);
    CHECK(ad.state == LUME_SCRCPY_ADAPTER_CONSENT_PENDING);

    /* Allow transitions to ACTIVE; duplicate decision rejected with -EALREADY (P2-2) */
    CHECK(lume_scrcpy_adapter_handle_line(
              &ad, "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-42\",\"action\":\"allow_remember\"}") == 0);
    CHECK(ad.state == LUME_SCRCPY_ADAPTER_ACTIVE);
    CHECK(lume_scrcpy_adapter_handle_line(
              &ad, "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-42\",\"action\":\"allow\"}") == -EALREADY);

    /* Reset video control message emits 1-byte 0x11 */
    CHECK(lume_scrcpy_adapter_reset_video(&ad) == 0);
    CHECK(cap.count == 1u && cap.msgs[0].len == 1u && cap.msgs[0].bytes[0] == LUME_SCRCPY_CTRL_RESET_VIDEO);
    cap.count = 0u;

    CHECK(lume_scrcpy_adapter_open_uhid(&ad) == 0);
    CHECK(cap.count == 2u);
    CHECK(cap.msgs[0].bytes[0] == LUME_SCRCPY_CTRL_UHID_CREATE && lume_scrcpy_get_be16(cap.msgs[0].bytes + 1) == 1u);
    CHECK(cap.msgs[1].bytes[0] == LUME_SCRCPY_CTRL_UHID_CREATE && lume_scrcpy_get_be16(cap.msgs[1].bytes + 1) == 2u);

    /* Hold LCtrl (0xE0=224), 'A' (0x04=4), and Left Mouse button (0) */
    CHECK(lume_scrcpy_adapter_handle_line(
              &ad, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":224,\"down\":true}") == 0);
    CHECK(lume_scrcpy_adapter_handle_line(
              &ad, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":4,\"down\":true}") == 0);
    CHECK(lume_scrcpy_adapter_handle_line(
              &ad, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"mouse_btn\",\"nx\":0,\"ny\":0,\"code\":0,\"down\":true}") == 0);
    CHECK(lume_scrcpy_uhid_kbd_has_held(&ad.kbd));
    CHECK(lume_scrcpy_uhid_mouse_has_held(&ad.mouse));

    /* input.release_all immediately zeroes both held keyboard and mouse */
    size_t before_rel = cap.count;
    CHECK(lume_scrcpy_adapter_handle_line(
              &ad, "{\"v\":1,\"type\":\"input.release_all\",\"tile_id\":1}") == 0);
    CHECK(cap.count == before_rel + 2u);
    CHECK(cap.msgs[before_rel].bytes[0] == LUME_SCRCPY_CTRL_UHID_INPUT &&
          lume_scrcpy_get_be16(cap.msgs[before_rel].bytes + 1) == 1u);
    for (size_t i = 5u; i < 13u; i++) {
        CHECK(cap.msgs[before_rel].bytes[i] == 0u);
    }
    CHECK(cap.msgs[before_rel + 1u].bytes[0] == LUME_SCRCPY_CTRL_UHID_INPUT &&
          lume_scrcpy_get_be16(cap.msgs[before_rel + 1u].bytes + 1) == 2u);
    for (size_t i = 5u; i < 9u; i++) {
        CHECK(cap.msgs[before_rel + 1u].bytes[i] == 0u);
    }
    CHECK(!lume_scrcpy_uhid_kbd_has_held(&ad.kbd));
    CHECK(!lume_scrcpy_uhid_mouse_has_held(&ad.mouse));

    /* Hold 'B' (5) and Right Mouse (1), then trigger FIFO source.evict directly */
    CHECK(lume_scrcpy_adapter_handle_line(
              &ad, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":5,\"down\":true}") == 0);
    CHECK(lume_scrcpy_adapter_handle_line(
              &ad, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"mouse_btn\",\"nx\":0,\"ny\":0,\"code\":1,\"down\":true}") == 0);

    size_t before_evict = cap.count;
    CHECK(lume_scrcpy_adapter_handle_line(
              &ad, "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":1,\"reason\":\"fifo_capacity\",\"replaced_by_tile_id\":4}") == 0);
    CHECK(ad.state == LUME_SCRCPY_ADAPTER_EVICTED);
    CHECK(ad.last_evict_reason == LUME_SCRCPY_EVICT_FIFO_CAPACITY);
    CHECK(ad.replaced_by_tile_id == 4u);

    /* Exact eviction sequence: zeroed KBD -> zeroed MOUSE -> DESTROY(1) -> DESTROY(2) */
    CHECK(cap.count == before_evict + 4u);
    CHECK(cap.msgs[before_evict + 0u].bytes[0] == LUME_SCRCPY_CTRL_UHID_INPUT &&
          lume_scrcpy_get_be16(cap.msgs[before_evict + 0u].bytes + 1) == 1u);
    CHECK(cap.msgs[before_evict + 1u].bytes[0] == LUME_SCRCPY_CTRL_UHID_INPUT &&
          lume_scrcpy_get_be16(cap.msgs[before_evict + 1u].bytes + 1) == 2u);
    CHECK(cap.msgs[before_evict + 2u].bytes[0] == LUME_SCRCPY_CTRL_UHID_DESTROY &&
          lume_scrcpy_get_be16(cap.msgs[before_evict + 2u].bytes + 1) == 1u);
    CHECK(cap.msgs[before_evict + 3u].bytes[0] == LUME_SCRCPY_CTRL_UHID_DESTROY &&
          lume_scrcpy_get_be16(cap.msgs[before_evict + 3u].bytes + 1) == 2u);

    /* Subsequent inputs after EVICTED are ignored */
    size_t after_evict = cap.count;
    CHECK(lume_scrcpy_adapter_handle_line(
              &ad, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":6,\"down\":true}") == 0);
    CHECK(cap.count == after_evict);
}

static void count_reclaim_cb(void *ctx) {
    int *counter = (int *)ctx;
    (*counter)++;
}

static void test_dual_condition_reclamation_fence(void) {
    /* Order A: BUS_EVICTED first (via source.evict), then RENDER_FRAMES_RELEASED */
    LumeScrcpyAdapter ad_a;
    int reclaim_a = 0;
    CHECK(lume_scrcpy_adapter_init(&ad_a, 10u, NULL, false, NULL, NULL) == 0);
    lume_scrcpy_adapter_set_reclaim_cb(&ad_a, count_reclaim_cb, &reclaim_a);
    CHECK(!lume_scrcpy_adapter_can_reclaim(&ad_a));
    CHECK(!lume_scrcpy_adapter_try_reclaim(&ad_a));

    CHECK(lume_scrcpy_adapter_handle_line(
              &ad_a, "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":10,\"reason\":\"fifo_capacity\",\"replaced_by_tile_id\":11}") == 0);
    CHECK(ad_a.bus_evicted && !ad_a.render_frames_released);
    CHECK(!lume_scrcpy_adapter_can_reclaim(&ad_a));
    CHECK(!lume_scrcpy_adapter_try_reclaim(&ad_a));
    CHECK(reclaim_a == 0);

    lume_scrcpy_adapter_mark_render_frames_released(&ad_a);
    CHECK(lume_scrcpy_adapter_can_reclaim(&ad_a));
    CHECK(lume_scrcpy_adapter_try_reclaim(&ad_a));
    CHECK(reclaim_a == 1 && ad_a.state == LUME_SCRCPY_ADAPTER_STOPPED);
    /* Second reclaim is a no-op */
    CHECK(!lume_scrcpy_adapter_can_reclaim(&ad_a));
    CHECK(!lume_scrcpy_adapter_try_reclaim(&ad_a));
    CHECK(reclaim_a == 1);

    /* Order B: RENDER_FRAMES_RELEASED first, then BUS_EVICTED */
    LumeScrcpyAdapter ad_b;
    int reclaim_b = 0;
    CHECK(lume_scrcpy_adapter_init(&ad_b, 12u, NULL, false, NULL, NULL) == 0);
    lume_scrcpy_adapter_set_reclaim_cb(&ad_b, count_reclaim_cb, &reclaim_b);

    lume_scrcpy_adapter_mark_render_frames_released(&ad_b);
    CHECK(!lume_scrcpy_adapter_can_reclaim(&ad_b));
    CHECK(!lume_scrcpy_adapter_try_reclaim(&ad_b));
    CHECK(reclaim_b == 0);

    lume_scrcpy_adapter_mark_bus_evicted(&ad_b);
    CHECK(lume_scrcpy_adapter_can_reclaim(&ad_b));
    CHECK(lume_scrcpy_adapter_try_reclaim(&ad_b));
    CHECK(reclaim_b == 1 && ad_b.state == LUME_SCRCPY_ADAPTER_STOPPED);
    CHECK(!lume_scrcpy_adapter_try_reclaim(&ad_b));
    CHECK(reclaim_b == 1);
}

int main(void) {
    test_uhid_encoders();
    test_keyboard_6kro_and_mouse_clamping();
    test_contract3_builders_and_fifo_eviction();
    test_dual_condition_reclamation_fence();
    printf("[PASS] test_uhid_control (4 test suites)\n");
    return 0;
}
