/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_ehid_bridge.h"
#include "lume_ehid_frame.h"
#include "lume_ehid_hid.h"

#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static void parse_and_map(LumeEhidState* st,
                          const uint8_t* frame,
                          size_t frame_len,
                          LumeEhidUsbReport out[LUME_EHID_MAX_REPORTS_PER_FRAME],
                          int* out_count)
{
    uint8_t cmd = 0;
    const uint8_t* data = NULL;
    size_t dlen = 0;
    int consumed = lume_ehid_frame_parse(frame, frame_len, &cmd, &data, &dlen);
    assert(consumed == (int)frame_len);

    uint8_t nak = 0xFFu;
    bool handled = false;
    int n = lume_ehid_hid_map(st, cmd, data, dlen, out, &nak, &handled);
    assert(handled);
    assert(nak == LUME_EHID_NAK_OK);
    *out_count = n;
}

static void test_frame_roundtrip_and_corruption(void)
{
    uint8_t payload[3] = {0x11, 0x22, 0x33};
    uint8_t buf[32];
    size_t n = lume_ehid_frame_build(LUME_EHID_CMD_ECHO_REQ, payload, sizeof(payload), buf, sizeof(buf));
    assert(n == LUME_EHID_FRAME_OVERHEAD + sizeof(payload));

    uint8_t cmd = 0;
    const uint8_t* data = NULL;
    size_t dlen = 0;

    /* Partial stream returns 0 (need more bytes). */
    assert(lume_ehid_frame_parse(buf, n - 1u, &cmd, &data, &dlen) == 0);

    /* Complete valid frame parses cleanly. */
    assert(lume_ehid_frame_parse(buf, n, &cmd, &data, &dlen) == (int)n);
    assert(cmd == LUME_EHID_CMD_ECHO_REQ);
    assert(dlen == sizeof(payload));
    assert(memcmp(data, payload, sizeof(payload)) == 0);

    /* Corrupted checksum returns -1. */
    buf[n - 1u] ^= 0x01u;
    assert(lume_ehid_frame_parse(buf, n, &cmd, &data, &dlen) == -1);
}

static void test_frame_limits(void)
{
    const uint8_t heartbeat[] = {0x57u, 0xABu, 0u, 0x25u, 0u, 0x27u};
    uint8_t frame[LUME_EHID_MAX_FRAME];
    assert(lume_ehid_frame_build(LUME_EHID_CMD_HEARTBEAT, NULL, 0u, frame, sizeof frame) == sizeof heartbeat);
    assert(memcmp(frame, heartbeat, sizeof heartbeat) == 0);

    uint8_t cmd;
    const uint8_t* data;
    size_t len;
    assert(lume_ehid_frame_parse(frame, 0u, &cmd, &data, &len) == 0);
    frame[2] = 1u;
    assert(lume_ehid_frame_parse(frame, 3u, &cmd, &data, &len) == -1);
    assert(lume_ehid_frame_parse(NULL, sizeof heartbeat, &cmd, &data, &len) == -1);
    assert(lume_ehid_frame_build(0u, NULL, 1u, frame, sizeof frame) == 0u);

    memset(frame, 0x5Au, LUME_EHID_MAX_PAYLOAD);
    assert(lume_ehid_frame_build(0x23u, frame, LUME_EHID_MAX_PAYLOAD + 1u, frame, sizeof frame) == 0u);
    assert(lume_ehid_frame_build(0x23u, frame, LUME_EHID_MAX_PAYLOAD, frame, sizeof frame - 1u) == 0u);
    assert(lume_ehid_frame_build(0x23u, frame, LUME_EHID_MAX_PAYLOAD, frame, sizeof frame) == sizeof frame);
    LumeEhidStream stream = {0};
    for (size_t i = 0; i < sizeof frame - 1u; ++i) {
        assert(lume_ehid_stream_byte(&stream, frame[i], &cmd, &data, &len) == 0);
    }
    assert(lume_ehid_stream_byte(&stream, frame[sizeof frame - 1u], &cmd, &data, &len) == (int)sizeof frame);
    assert(cmd == 0x23u && len == LUME_EHID_MAX_PAYLOAD);
    for (size_t i = 0; i < len; ++i) {
        assert(data[i] == 0x5Au);
    }
}

static void test_pointer_and_mouse_roundtrip(void)
{
    LumeEhidBridge bridge;
    LumeEhidState hid;
    lume_ehid_bridge_init(&bridge);
    lume_ehid_hid_init(&hid);

    uint8_t frame[LUME_EHID_MAX_FRAME];
    size_t flen = 0;
    LumeEhidUsbReport reports[LUME_EHID_MAX_REPORTS_PER_FRAME];
    int nrep = 0;

    /* Move absolute pointer to center (0.5, 0.5) -> ~16384 */
    LumeBusInputEvent ev = {
        .tile_id = 2,
        .kind = LUME_INPUT_POINTER_ABS,
        .nx = 0.5,
        .ny = 1.0,
        .code = 0,
        .down = false,
    };
    assert(lume_ehid_bridge_translate(&bridge, &ev, frame, sizeof(frame), &flen) == LUME_EHID_BRIDGE_OK);
    parse_and_map(&hid, frame, flen, reports, &nrep);
    assert(nrep == 1);
    assert(reports[0].itf == LUME_EHID_ITF_MOUSE);
    assert(reports[0].id == LUME_EHID_REPORT_ABS);
    assert(reports[0].len == 5);
    uint16_t x = (uint16_t)(reports[0].data[1] | ((uint16_t)reports[0].data[2] << 8));
    uint16_t y = (uint16_t)(reports[0].data[3] | ((uint16_t)reports[0].data[4] << 8));
    assert(x == 16384u);
    assert(y == LUME_EHID_ABS_RANGE);

    /* Press left mouse button -> keeps abs coordinates and sets bit 0. */
    LumeBusInputEvent click = {
        .tile_id = 2,
        .kind = LUME_INPUT_MOUSE_BTN,
        .nx = 0.0,
        .ny = 0.0,
        .code = 0,
        .down = true,
    };
    assert(lume_ehid_bridge_translate(&bridge, &click, frame, sizeof(frame), &flen) == LUME_EHID_BRIDGE_OK);
    parse_and_map(&hid, frame, flen, reports, &nrep);
    assert(nrep == 1);
    assert(reports[0].id == LUME_EHID_REPORT_ABS);
    assert(reports[0].data[0] == 0x01u);

    LumeBusInputEvent wheel = {.tile_id = 2, .kind = LUME_INPUT_WHEEL, .ny = -1};
    assert(lume_ehid_bridge_translate(&bridge, &wheel, frame, sizeof frame, &flen) == LUME_EHID_BRIDGE_OK);
    parse_and_map(&hid, frame, flen, reports, &nrep);
    const uint8_t scroll[] = {0u, 0u, 0u, 0xFFu};
    assert(nrep == 1 && reports[0].id == LUME_EHID_REPORT_REL);
    assert(memcmp(reports[0].data, scroll, sizeof scroll) == 0);

    /* Switch to the iOS relative path while dragging. Old ABS must go up first. */
    LumeBusInputEvent rel = {.tile_id = 2, .kind = LUME_INPUT_POINTER_REL, .nx = -127, .ny = 127};
    assert(lume_ehid_bridge_translate(&bridge, &rel, frame, sizeof frame, &flen) == LUME_EHID_BRIDGE_OK);
    parse_and_map(&hid, frame, flen, reports, &nrep);
    const uint8_t abs_up[] = {0u, 0u, 0x40u, 0xFFu, 0x7Fu};
    const uint8_t rel_drag[] = {1u, 0x81u, 0x7Fu, 0u};
    assert(nrep == 2 && reports[0].id == LUME_EHID_REPORT_ABS && reports[1].id == LUME_EHID_REPORT_REL);
    assert(memcmp(reports[0].data, abs_up, sizeof abs_up) == 0);
    assert(memcmp(reports[1].data, rel_drag, sizeof rel_drag) == 0);
    click.down = false;
    assert(lume_ehid_bridge_translate(&bridge, &click, frame, sizeof frame, &flen) == LUME_EHID_BRIDGE_OK);
    parse_and_map(&hid, frame, flen, reports, &nrep);
    const uint8_t rel_up[] = {0u, 0u, 0u, 0u};
    assert(nrep == 1 && reports[0].id == LUME_EHID_REPORT_REL);
    assert(memcmp(reports[0].data, rel_up, sizeof rel_up) == 0);
}

static void test_keyboard_rollover_and_focus_lost_release(void)
{
    LumeEhidBridge bridge;
    LumeEhidState hid;
    lume_ehid_bridge_init(&bridge);
    lume_ehid_hid_init(&hid);

    uint8_t frame[LUME_EHID_MAX_FRAME];
    size_t flen = 0;
    LumeEhidUsbReport reports[LUME_EHID_MAX_REPORTS_PER_FRAME];
    int nrep = 0;

    /* Hold Left GUI (0xE3) + 'A' (0x04) */
    LumeBusInputEvent mod_down = {
        .tile_id = 3, .kind = LUME_INPUT_KEY, .nx = 0, .ny = 0, .code = 0xE3u, .down = true
    };
    assert(lume_ehid_bridge_translate(&bridge, &mod_down, frame, sizeof(frame), &flen) == LUME_EHID_BRIDGE_OK);

    for (uint32_t k = 0x04u; k < 0x0Au; ++k) {
        LumeBusInputEvent kd = {
            .tile_id = 3, .kind = LUME_INPUT_KEY, .nx = 0, .ny = 0, .code = k, .down = true
        };
        assert(lume_ehid_bridge_translate(&bridge, &kd, frame, sizeof(frame), &flen) == LUME_EHID_BRIDGE_OK);
    }

    /* Verify wire report carries modifier bit 3 + 6 active keys. */
    parse_and_map(&hid, frame, flen, reports, &nrep);
    assert(nrep == 1);
    assert(reports[0].itf == LUME_EHID_ITF_KEYBOARD);
    assert(reports[0].data[0] == (1u << 3));
    assert(reports[0].data[2] == 0x04u);
    assert(reports[0].data[7] == 0x09u);

    LumeBusInputEvent k7 = {.tile_id = 3, .kind = LUME_INPUT_KEY, .code = 0x0Au, .down = true};
    assert(lume_ehid_bridge_translate(&bridge, &k7, frame, sizeof frame, &flen) ==
           LUME_EHID_BRIDGE_ERR_KEY_ROLLOVER);
    assert(flen == 0u);

    /* Right GUI is bit 7. Modifiers never consume the six ordinary key slots. */
    LumeBusInputEvent right_gui = {.tile_id = 3, .kind = LUME_INPUT_KEY, .code = 0xE7u, .down = true};
    assert(lume_ehid_bridge_translate(&bridge, &right_gui, frame, sizeof frame, &flen) == LUME_EHID_BRIDGE_OK);
    parse_and_map(&hid, frame, flen, reports, &nrep);
    assert(reports[0].data[0] == 0x88u && reports[0].data[7] == 0x09u);
    mod_down.down = false;
    assert(lume_ehid_bridge_translate(&bridge, &mod_down, frame, sizeof frame, &flen) == LUME_EHID_BRIDGE_OK);
    parse_and_map(&hid, frame, flen, reports, &nrep);
    assert(reports[0].data[0] == 0x80u && reports[0].data[2] == 0x04u);

    /* Focus loss emits RELEASE_ALL and clears all local state + dongle reports. */
    assert(lume_ehid_bridge_focus_lost(&bridge, frame, sizeof(frame), &flen) == LUME_EHID_BRIDGE_OK);
    assert(bridge.modifiers == 0u);
    assert(bridge.mouse_buttons == 0u);
    parse_and_map(&hid, frame, flen, reports, &nrep);
    assert(nrep == 3); /* keyboard + rel mouse + consumer (abs was never used on this hid) */
    uint8_t zero8[8] = {0};
    assert(memcmp(reports[0].data, zero8, 8) == 0);
}

static void test_boundary_rejections(void)
{
    LumeEhidBridge bridge;
    lume_ehid_bridge_init(&bridge);
    uint8_t frame[LUME_EHID_MAX_FRAME];
    size_t flen = 0;

    /* Out-of-bounds absolute pointer rejected. */
    LumeBusInputEvent bad_abs = {
        .tile_id = 1, .kind = LUME_INPUT_POINTER_ABS, .nx = 1.2, .ny = 0.5, .code = 0, .down = false
    };
    assert(lume_ehid_bridge_translate(&bridge, &bad_abs, frame, sizeof(frame), &flen) ==
           LUME_EHID_BRIDGE_ERR_OUT_OF_RANGE);

    /* NaN coordinate rejected. */
    LumeBusInputEvent bad_nan = {
        .tile_id = 1, .kind = LUME_INPUT_POINTER_REL, .nx = NAN, .ny = 0.0, .code = 0, .down = false
    };
    assert(lume_ehid_bridge_translate(&bridge, &bad_nan, frame, sizeof(frame), &flen) ==
           LUME_EHID_BRIDGE_ERR_INVALID_ARG);

    const LumeBusInputEvent oversize[] = {
        {.tile_id = 1, .kind = LUME_INPUT_POINTER_REL, .nx = 128},
        {.tile_id = 1, .kind = LUME_INPUT_POINTER_REL, .ny = -127.01},
        {.tile_id = 1, .kind = LUME_INPUT_WHEEL, .ny = 1e300},
        {.tile_id = 1, .kind = LUME_INPUT_MOUSE_BTN, .code = 3},
        {.tile_id = 1, .kind = LUME_INPUT_KEY, .code = 1},
        {.tile_id = 1, .kind = LUME_INPUT_KEY, .code = 0xA5},
        {.tile_id = 1, .kind = LUME_INPUT_KEY, .code = 0xE8},
        {.tile_id = 1, .kind = LUME_INPUT_KEY, .code = UINT32_MAX},
    };
    for (size_t i = 0; i < sizeof oversize / sizeof oversize[0]; ++i) {
        flen = 123u;
        assert(lume_ehid_bridge_translate(&bridge, &oversize[i], frame, sizeof frame, &flen) ==
               LUME_EHID_BRIDGE_ERR_OUT_OF_RANGE);
        assert(flen == 0u);
    }
    bad_nan.nx = INFINITY;
    assert(lume_ehid_bridge_translate(&bridge, &bad_nan, frame, sizeof frame, &flen) ==
           LUME_EHID_BRIDGE_ERR_INVALID_ARG);

    /* tile_id == 0 rejected per Contract 3. */
    LumeBusInputEvent bad_tile = {
        .tile_id = 0, .kind = LUME_INPUT_WHEEL, .nx = 0.0, .ny = 1.0, .code = 0, .down = false
    };
    assert(lume_ehid_bridge_translate(&bridge, &bad_tile, frame, sizeof(frame), &flen) ==
           LUME_EHID_BRIDGE_ERR_INVALID_ARG);
}

typedef struct UsbFixture {
    LumeEhidUsbReport reports[32];
    size_t count;
    size_t budget;
} UsbFixture;

static bool send_report(void* ctx, const LumeEhidUsbReport* r)
{
    UsbFixture* usb = ctx;
    if (usb->budget == 0u) {
        return false;
    }
    assert(usb->count < sizeof usb->reports / sizeof usb->reports[0]);
    usb->budget--;
    usb->reports[usb->count++] = *r;
    return true;
}

static void test_session_watchdog(void)
{
    LumeEhidSession session = {0};
    UsbFixture usb = {.budget = 8u};
    uint8_t nak;
    uint32_t now = UINT32_MAX - 100;
    const uint8_t keys[8] = {8u, 0u, 4u};
    const uint8_t consumer[] = {LUME_EHID_REPORT_CONSUMER, 0xFFu, 0x03u};
    const uint8_t abs[] = {LUME_EHID_REPORT_ABS, 2u, 0x34u, 0x12u, 0x78u, 0x56u};

    assert(!lume_ehid_session_poll(&session, now, send_report, &usb));
    assert(usb.count == 0u); /* No active UART session at boot. */
    assert(lume_ehid_session_frame(&session, now, LUME_EHID_CMD_KEYBOARD, keys, sizeof keys, send_report, &usb, &nak));
    assert(lume_ehid_session_frame(&session, now, LUME_EHID_CMD_HID_REPORT, consumer, sizeof consumer, send_report, &usb, &nak));
    assert(lume_ehid_session_frame(&session, now, LUME_EHID_CMD_HID_REPORT, abs, sizeof abs, send_report, &usb, &nak));
    assert(usb.count == 3u && usb.reports[0].data[0] == 8u && usb.reports[0].data[2] == 4u);
    assert(usb.reports[1].id == LUME_EHID_REPORT_CONSUMER && usb.reports[1].data[0] == 0xFFu);
    assert(usb.reports[2].id == LUME_EHID_REPORT_ABS && usb.reports[2].data[0] == 2u);
    for (int i = 0; i < 8; ++i) {
        now += 250u; /* also exercises the monotonic counter wrapping */
        assert(!lume_ehid_session_frame(&session, now, LUME_EHID_CMD_HEARTBEAT, NULL, 0u, send_report, &usb, &nak));
        assert(nak == LUME_EHID_NAK_OK && usb.count == 3u);
    }

    now += LUME_EHID_HOST_TIMEOUT_MS - 1u;
    assert(lume_ehid_session_frame(&session, now, LUME_EHID_CMD_KEYBOARD, keys, 1u, send_report, &usb, &nak));
    assert(nak == LUME_EHID_NAK_BAD_LENGTH && usb.count == 3u);
    assert(!lume_ehid_session_frame(&session, now, LUME_EHID_CMD_HEARTBEAT, keys, 1u, send_report, &usb, &nak));
    assert(nak == LUME_EHID_NAK_BAD_LENGTH);
    usb.budget = 1u; /* only the keyboard release can be accepted on this poll */
    assert(lume_ehid_session_poll(&session, ++now, send_report, &usb));
    assert(usb.count == 4u && usb.reports[3].itf == LUME_EHID_ITF_KEYBOARD);
    const uint8_t zero[8] = {0};
    assert(memcmp(usb.reports[3].data, zero, sizeof zero) == 0);
    assert(!lume_ehid_session_poll(&session, ++now, send_report, &usb));
    assert(usb.count == 4u);
    assert(lume_ehid_session_frame(&session, now, LUME_EHID_CMD_KEYBOARD, keys, sizeof keys, send_report, &usb, &nak));
    assert(nak == LUME_EHID_NAK_NOT_READY && usb.count == 4u);
    usb.budget = 3u;
    lume_ehid_session_poll(&session, ++now, send_report, &usb);
    assert(usb.count == 7u && usb.reports[4].id == LUME_EHID_REPORT_REL);
    assert(memcmp(usb.reports[4].data, zero, 4) == 0);
    assert(usb.reports[5].id == LUME_EHID_REPORT_ABS && usb.reports[5].data[0] == 0u);
    assert(memcmp(usb.reports[5].data + 1, abs + 2, 4) == 0);
    assert(usb.reports[6].id == LUME_EHID_REPORT_CONSUMER && usb.reports[6].data[0] == 0u);

    usb.budget = 8u;
    now += 2u * LUME_EHID_HOST_TIMEOUT_MS;
    lume_ehid_session_poll(&session, now, send_report, &usb);
    assert(usb.count == 7u); /* A lost session releases only once. */
    assert(!lume_ehid_session_frame(&session, now, LUME_EHID_CMD_HEARTBEAT, NULL, 0u, send_report, &usb, &nak));
    assert(lume_ehid_session_frame(&session, now, LUME_EHID_CMD_KEYBOARD, keys, sizeof keys, send_report, &usb, &nak));
    assert(nak == LUME_EHID_NAK_NOT_READY && usb.count == 7u);
    assert(lume_ehid_session_frame(&session, now, LUME_EHID_CMD_RELEASE_ALL, NULL, 0u, send_report, &usb, &nak));
    assert(!lume_ehid_session_frame(&session, ++now, LUME_EHID_CMD_HEARTBEAT, NULL, 0u, send_report, &usb, &nak));
    assert(usb.count == 11u); /* Only the reconnect's neutral reports, no old key. */
    assert(usb.reports[7].itf == LUME_EHID_ITF_KEYBOARD && memcmp(usb.reports[7].data, zero, sizeof zero) == 0);
    const uint8_t fresh_key[8] = {0u, 0u, 5u};
    assert(lume_ehid_session_frame(&session, ++now, LUME_EHID_CMD_KEYBOARD, fresh_key, sizeof fresh_key, send_report, &usb, &nak));
    assert(usb.count == 12u && memcmp(usb.reports[11].data, fresh_key, sizeof fresh_key) == 0);
}

static unsigned feed_wire(LumeEhidSession* session, UsbFixture* usb, uint32_t now,
                          const uint8_t* bytes, size_t len, LumeEhidReply* reply)
{
    unsigned replies = 0u;
    for (size_t i = 0; i < len; ++i) {
        if (lume_ehid_session_byte(session, now, bytes[i], true, send_report, usb, reply)) {
            replies++;
        }
    }
    return replies;
}

static void test_release_before_tile_handoff(void)
{
    LumeEhidBridge bridge = {0};
    LumeEhidSession session = {0};
    UsbFixture usb = {.budget = 16u};
    LumeEhidReply reply;
    uint8_t frame[LUME_EHID_MAX_FRAME];
    size_t len = 0u;

    LumeBusInputEvent event = {.tile_id = 7, .kind = LUME_INPUT_KEY, .code = 0xE3, .down = true};
    assert(lume_ehid_bridge_translate(&bridge, &event, frame, sizeof frame, &len) == LUME_EHID_BRIDGE_OK);
    assert(feed_wire(&session, &usb, 0u, frame, len, &reply) == 0u);
    assert(usb.count == 1u && usb.reports[0].data[0] == 8u);

    event.down = false;
    assert(lume_ehid_bridge_translate(&bridge, &event, frame, 1u, &len) == LUME_EHID_BRIDGE_ERR_BUFFER_SMALL);
    assert(len == 0u);
    assert(lume_ehid_bridge_release_all(&bridge, 7u, frame, 1u, &len) == LUME_EHID_BRIDGE_ERR_BUFFER_SMALL);
    assert(len == 0u);
    assert(lume_ehid_bridge_release_all(&bridge, 8u, frame, sizeof frame, &len) == LUME_EHID_BRIDGE_ERR_WRONG_TILE);
    assert(len == 0u);
    event.tile_id = 8u;
    assert(lume_ehid_bridge_translate(&bridge, &event, frame, sizeof frame, &len) == LUME_EHID_BRIDGE_ERR_WRONG_TILE);
    assert(len == 0u);
    event.tile_id = 7u;
    event.kind = LUME_INPUT_MOUSE_BTN;
    event.code = 0u;
    event.down = true;
    assert(lume_ehid_bridge_translate(&bridge, &event, frame, sizeof frame, &len) == LUME_EHID_BRIDGE_OK);
    assert(feed_wire(&session, &usb, 1u, frame, len, &reply) == 0u);
    assert(usb.count == 2u && usb.reports[1].data[0] == 1u);

    event.kind = LUME_INPUT_KEY;
    event.code = 4u;
    assert(lume_ehid_bridge_translate(&bridge, &event, frame, sizeof frame, &len) == LUME_EHID_BRIDGE_OK);
    assert(feed_wire(&session, &usb, 2u, frame, len, &reply) == 0u);
    assert(usb.count == 3u && usb.reports[2].data[0] == 8u && usb.reports[2].data[2] == 4u);

    /* Contract 3 substitutes the focused tile for tile_id 0. */
    assert(lume_ehid_bridge_release_all(&bridge, 0u, frame, sizeof frame, &len) == LUME_EHID_BRIDGE_OK);
    assert(feed_wire(&session, &usb, 3u, frame, len, &reply) == 0u);
    const uint8_t neutral[8] = {0};
    assert(usb.count == 6u);
    assert(usb.reports[3].id == 0u && memcmp(usb.reports[3].data, neutral, 8u) == 0);
    assert(usb.reports[4].id == 2u && memcmp(usb.reports[4].data, neutral, 4u) == 0);
    assert(usb.reports[5].id == 4u && memcmp(usb.reports[5].data, neutral, 2u) == 0);

    event.tile_id = 8u;
    event.code = 5u;
    assert(lume_ehid_bridge_translate(&bridge, &event, frame, sizeof frame, &len) == LUME_EHID_BRIDGE_OK);
    assert(feed_wire(&session, &usb, 4u, frame, len, &reply) == 0u);
    const uint8_t fresh_key[8] = {0u, 0u, 5u};
    assert(usb.count == 7u && memcmp(usb.reports[6].data, fresh_key, 8u) == 0);
}

static void test_dongle_rejects_bad_payloads(void)
{
    struct TestCase {
        uint8_t command;
        uint8_t reason;
        size_t len;
        uint8_t data[9];
    };
    const struct TestCase cases[] = {
        {0xFFu, LUME_EHID_NAK_UNKNOWN_CMD, 0u, {0}},
        {0x10u, LUME_EHID_NAK_BAD_REPORT_ID, 1u, {0xFFu}},
        {0x02u, LUME_EHID_NAK_BAD_LENGTH, 7u, {0}},
        {0x02u, LUME_EHID_NAK_BAD_VALUE, 8u, {0, 1}},
        {0x02u, LUME_EHID_NAK_BAD_VALUE, 8u, {0, 0, 0xE0}},
        {0x10u, LUME_EHID_NAK_BAD_VALUE, 9u, {1, 0, 0, 4, 4}},
        {0x10u, LUME_EHID_NAK_BAD_VALUE, 9u, {1, 0, 0, 1}},
        {0x05u, LUME_EHID_NAK_BAD_VALUE, 5u, {2, 0, 0, 0, 0}},
        {0x05u, LUME_EHID_NAK_BAD_VALUE, 5u, {1, 0, 0, 0x80, 0}},
        {0x10u, LUME_EHID_NAK_BAD_VALUE, 5u, {2, 0x08, 0, 0, 0}},
        {0x10u, LUME_EHID_NAK_BAD_VALUE, 5u, {2, 0, 0, 0, 0x80}},
        {0x10u, LUME_EHID_NAK_BAD_VALUE, 6u, {3, 0, 0, 0x80, 0, 0}},
        {0x04u, LUME_EHID_NAK_BAD_VALUE, 7u, {2, 0, 0, 0, 0, 0x10, 0}},
        {0x04u, LUME_EHID_NAK_BAD_VALUE, 7u, {2, 0, 0, 0, 0, 0, 0x80}},
        {0x10u, LUME_EHID_NAK_BAD_VALUE, 3u, {4, 0, 4}},
        {0x11u, LUME_EHID_NAK_BAD_LENGTH, 1u, {0}},
        {0x21u, LUME_EHID_NAK_BAD_LENGTH, 1u, {0}},
        {0x25u, LUME_EHID_NAK_BAD_LENGTH, 1u, {0}},
    };

    LumeEhidSession session = {0};
    UsbFixture usb = {.budget = 16u};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        uint8_t frame[LUME_EHID_MAX_FRAME];
        size_t len = lume_ehid_frame_build(cases[i].command, cases[i].data, cases[i].len, frame, sizeof frame);
        assert(len > 0u);
        LumeEhidReply reply;
        assert(feed_wire(&session, &usb, (uint32_t)i, frame, len, &reply) == 1u);
        assert(reply.cmd == LUME_EHID_CMD_NAK && reply.len == 2u);
        assert(reply.data[0] == cases[i].command && reply.data[1] == cases[i].reason && usb.count == 0u);
    }

    uint8_t echo[LUME_EHID_MAX_PAYLOAD] = {0};
    uint8_t frame[LUME_EHID_MAX_FRAME];
    LumeEhidReply reply;
    size_t len = lume_ehid_frame_build(LUME_EHID_CMD_ECHO_REQ, echo, sizeof echo, frame, sizeof frame);
    assert(feed_wire(&session, &usb, 99u, frame, len, &reply) == 1u);
    assert(reply.cmd == LUME_EHID_CMD_NAK && reply.len == 2u && reply.data[1] == LUME_EHID_NAK_BAD_LENGTH);
    len = lume_ehid_frame_build(LUME_EHID_CMD_ECHO_REQ, echo, LUME_EHID_MAX_ECHO, frame, sizeof frame);
    assert(feed_wire(&session, &usb, 100u, frame, len, &reply) == 1u);
    assert(reply.cmd == LUME_EHID_CMD_ECHO_REPLY && reply.len == 64u && usb.count == 0u);

    /* Wire selector 1 carries a keyboard report; USB interface 0 has no report ID. */
    const uint8_t keyboard[] = {1u, 0x88u, 0u, 4u, 0xB0u, 0u, 0u, 0u, 0u};
    len = lume_ehid_frame_build(LUME_EHID_CMD_HID_REPORT, keyboard, sizeof keyboard, frame, sizeof frame);
    assert(feed_wire(&session, &usb, 101u, frame, len, &reply) == 0u);
    assert(usb.count == 1u && usb.reports[0].itf == 0u && usb.reports[0].id == 0u);
    assert(usb.reports[0].len == 8u && memcmp(usb.reports[0].data, keyboard + 1, 8u) == 0);
}

static void test_stream_disconnect_and_timeout(void)
{
    LumeEhidSession session = {0};
    UsbFixture usb = {.budget = 24u};
    LumeEhidReply reply;
    const uint8_t key[] = {0x57u, 0xABu, 0u, 2u, 8u, 8u, 0u, 4u, 0u, 0u, 0u, 0u, 0u, 0x18u};
    const uint8_t heartbeat[] = {0x57u, 0xABu, 0u, 0x25u, 0u, 0x27u};
    const uint8_t status[] = {0x57u, 0xABu, 0u, 0x21u, 0u, 0x23u};
    const uint8_t release[] = {0x57u, 0xABu, 0u, 0x11u, 0u, 0x13u};
    const uint8_t neutral[8] = {0};

    uint8_t train[64];
    size_t len = lume_ehid_frame_build(LUME_EHID_CMD_ECHO_REQ, key, sizeof key, train, sizeof train);
    train[len - 1u] ^= 0x01u;
    memcpy(train + len, status, sizeof status);
    assert(feed_wire(&session, &usb, 0u, train, len + sizeof status, &reply) == 1u);
    assert(reply.cmd == LUME_EHID_CMD_STATUS && reply.data[3] == 0u && usb.count == 0u);

    train[len - 1u] ^= 0x01u;
    train[2] = 1u;
    train[len - 1u]++; /* Checksum now valid, but the wrong address still rejects the whole frame. */
    assert(feed_wire(&session, &usb, 1u, train, len + sizeof status, &reply) == 1u);
    assert(reply.cmd == LUME_EHID_CMD_STATUS && reply.data[3] == 0u && usb.count == 0u);

    /* A frame split over reads is accepted and coalesced status stays ordered. */
    memcpy(train, key, sizeof key);
    memcpy(train + sizeof key, status, sizeof status);
    assert(feed_wire(&session, &usb, 2u, train, 4u, &reply) == 0u);
    assert(feed_wire(&session, &usb, 3u, train + 4u, sizeof key + sizeof status - 4u, &reply) == 1u);
    assert(reply.cmd == LUME_EHID_CMD_STATUS && reply.data[3] == 1u);
    assert(usb.count == 1u && usb.reports[0].data[0] == 8u);

    /* A partial candidate newer than the last valid frame must still die with the session. */
    assert(feed_wire(&session, &usb, 999u, key, 4u, &reply) == 0u);
    assert(feed_wire(&session, &usb, 1003u, key + 4u, sizeof key - 4u, &reply) == 0u);
    assert(feed_wire(&session, &usb, 1004u, heartbeat, sizeof heartbeat, &reply) == 1u);
    assert(reply.cmd == LUME_EHID_CMD_HEARTBEAT && usb.count == 4u);
    assert(memcmp(usb.reports[1].data, neutral, sizeof neutral) == 0);
    assert(feed_wire(&session, &usb, 1005u, key, sizeof key, &reply) == 1u);
    assert(reply.cmd == LUME_EHID_CMD_NAK && reply.data[1] == LUME_EHID_NAK_NOT_READY && usb.count == 4u);

    assert(feed_wire(&session, &usb, 1006u, release, sizeof release, &reply) == 0u);
    assert(feed_wire(&session, &usb, 1007u, key, 5u, &reply) == 0u);
    lume_ehid_session_disconnect(&session);
    assert(feed_wire(&session, &usb, 1008u, key + 5u, sizeof key - 5u, &reply) == 0u);
    assert(feed_wire(&session, &usb, 1008u, status, sizeof status, &reply) == 1u);
    assert(reply.cmd == LUME_EHID_CMD_STATUS && usb.count == 10u);
    assert(feed_wire(&session, &usb, 1009u, release, sizeof release, &reply) == 0u);
    assert(feed_wire(&session, &usb, 1010u, key, sizeof key, &reply) == 0u);
    assert(usb.count == 14u && usb.reports[13].data[0] == 8u);

    /* A truncated candidate also expires before any valid session exists. */
    LumeEhidSession fresh = {0};
    assert(feed_wire(&fresh, &usb, 0u, key, 5u, &reply) == 0u);
    assert(feed_wire(&fresh, &usb, LUME_EHID_HOST_TIMEOUT_MS, status, sizeof status, &reply) == 1u);
    assert(reply.cmd == LUME_EHID_CMD_STATUS && reply.data[3] == 0u);
}

static void test_hid_endpoint_rejection(void)
{
    LumeEhidSession session = {0};
    UsbFixture usb = {.budget = 1u};
    uint8_t nak;
    const uint8_t key[] = {0u, 0u, 4u, 0u, 0u, 0u, 0u, 0u};
    const uint8_t neutral[8] = {0};
    assert(lume_ehid_session_frame(&session, 0u, LUME_EHID_CMD_KEYBOARD,
                                  key, sizeof key, send_report, &usb, &nak));
    assert(nak == LUME_EHID_NAK_OK && usb.count == 1u);

    /* A failed key-up must force neutral output even if heartbeats keep arriving. */
    assert(lume_ehid_session_frame(&session, 1u, LUME_EHID_CMD_KEYBOARD,
                                  neutral, sizeof neutral, send_report, &usb, &nak));
    assert(nak == LUME_EHID_NAK_NOT_READY);
    usb.budget = 3u;
    assert(!lume_ehid_session_frame(&session, 2u, LUME_EHID_CMD_HEARTBEAT,
                                   NULL, 0u, send_report, &usb, &nak));
    assert(usb.count == 4u && memcmp(usb.reports[1].data, neutral, sizeof neutral) == 0);
    usb.budget = 12u;
    assert(lume_ehid_session_frame(&session, 3u, LUME_EHID_CMD_KEYBOARD,
                                  key, sizeof key, send_report, &usb, &nak));
    assert(nak == LUME_EHID_NAK_NOT_READY && usb.count == 4u);
    assert(lume_ehid_session_frame(&session, 4u, LUME_EHID_CMD_RELEASE_ALL,
                                  NULL, 0u, send_report, &usb, &nak));
    assert(nak == LUME_EHID_NAK_OK && usb.count == 7u);

    /* If the ABS4K position queues but its wheel fails, neutral stays at that position. */
    const uint8_t abs4k[] = {2u, 1u, 0xFFu, 0x0Fu, 0u, 0u, 0x7Fu};
    usb.budget = 1u;
    assert(lume_ehid_session_frame(&session, 5u, LUME_EHID_CMD_ABS4K,
                                  abs4k, sizeof abs4k, send_report, &usb, &nak));
    assert(nak == LUME_EHID_NAK_NOT_READY && usb.count == 8u);
    const uint8_t down[] = {1u, 0xFFu, 0x7Fu, 0u, 0u};
    assert(usb.reports[7].id == LUME_EHID_REPORT_ABS);
    assert(memcmp(usb.reports[7].data, down, sizeof down) == 0);
    usb.budget = 4u;
    (void)lume_ehid_session_poll(&session, 6u, send_report, &usb);
    const uint8_t up[] = {0u, 0xFFu, 0x7Fu, 0u, 0u};
    assert(usb.count == 12u && usb.reports[10].id == LUME_EHID_REPORT_ABS);
    assert(memcmp(usb.reports[10].data, up, sizeof up) == 0);
}

int main(void)
{
    test_frame_roundtrip_and_corruption();
    test_frame_limits();
    test_pointer_and_mouse_roundtrip();
    test_keyboard_rollover_and_focus_lost_release();
    test_boundary_rejections();
    test_session_watchdog();
    test_release_before_tile_handoff();
    test_dongle_rejects_bad_payloads();
    test_stream_disconnect_and_timeout();
    test_hid_endpoint_rejection();
    puts("[hw/esp-hid] C11 tests passed.");
    return 0;
}
