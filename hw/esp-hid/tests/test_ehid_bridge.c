/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_ehid_bridge.h"
#include "lume_ehid_frame.h"
#include "lume_ehid_hid.h"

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

    /* Extreme negative relative movement clamps to -127 (0x81), never -128 (0x80). */
    LumeBusInputEvent rel = {
        .tile_id = 2,
        .kind = LUME_INPUT_POINTER_REL,
        .nx = -999.0,
        .ny = 300.0,
        .code = 0,
        .down = false,
    };
    assert(lume_ehid_bridge_translate(&bridge, &rel, frame, sizeof(frame), &flen) == LUME_EHID_BRIDGE_OK);
    parse_and_map(&hid, frame, flen, reports, &nrep);
    assert(nrep == 1);
    assert(reports[0].id == LUME_EHID_REPORT_REL);
    assert((int8_t)reports[0].data[1] == -127);
    assert((int8_t)reports[0].data[2] == 127);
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

    /* 7th simultaneous non-modifier key returns rollover error cleanly. */
    LumeBusInputEvent k7 = {
        .tile_id = 3, .kind = LUME_INPUT_KEY, .nx = 0, .ny = 0, .code = 0x0Au, .down = true
    };
    assert(lume_ehid_bridge_translate(&bridge, &k7, frame, sizeof(frame), &flen) ==
           LUME_EHID_BRIDGE_ERR_KEY_ROLLOVER);

    /* Verify wire report carries modifier bit 3 + 6 active keys. */
    parse_and_map(&hid, frame, flen, reports, &nrep);
    assert(nrep == 1);
    assert(reports[0].itf == LUME_EHID_ITF_KEYBOARD);
    assert(reports[0].data[0] == (1u << 3));
    assert(reports[0].data[2] == 0x04u);
    assert(reports[0].data[7] == 0x09u);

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

    /* tile_id == 0 rejected per Contract 3. */
    LumeBusInputEvent bad_tile = {
        .tile_id = 0, .kind = LUME_INPUT_WHEEL, .nx = 0.0, .ny = 1.0, .code = 0, .down = false
    };
    assert(lume_ehid_bridge_translate(&bridge, &bad_tile, frame, sizeof(frame), &flen) ==
           LUME_EHID_BRIDGE_ERR_INVALID_ARG);
}

typedef struct UsbFixture {
    LumeEhidUsbReport reports[16];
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
    const uint8_t rel[] = {LUME_EHID_REPORT_REL, 1u, 0u, 0u, 0u};
    const uint8_t abs[] = {LUME_EHID_REPORT_ABS, 2u, 0x34u, 0x12u, 0x78u, 0x56u};

    assert(!lume_ehid_session_poll(&session, now, send_report, &usb));
    assert(usb.count == 0u); /* No active UART session at boot. */
    assert(lume_ehid_session_frame(&session, now, LUME_EHID_CMD_KEYBOARD, keys, sizeof keys, send_report, &usb, &nak));
    assert(lume_ehid_session_frame(&session, now, LUME_EHID_CMD_HID_REPORT, rel, sizeof rel, send_report, &usb, &nak));
    assert(lume_ehid_session_frame(&session, now, LUME_EHID_CMD_HID_REPORT, abs, sizeof abs, send_report, &usb, &nak));
    assert(usb.count == 3u && usb.reports[0].data[0] == 8u && usb.reports[0].data[2] == 4u);
    assert(usb.reports[1].data[0] == 1u && usb.reports[2].data[0] == 2u);
    for (int i = 0; i < 8; ++i) {
        now += 250u; /* also exercises the monotonic counter wrapping */
        assert(!lume_ehid_session_frame(&session, now, LUME_EHID_CMD_HEARTBEAT, NULL, 0u, send_report, &usb, &nak));
        assert(nak == LUME_EHID_NAK_OK && usb.count == 3u);
    }

    now += LUME_EHID_HOST_TIMEOUT_MS - 1u;
    assert(lume_ehid_session_frame(&session, now, LUME_EHID_CMD_KEYBOARD, keys, 1u, send_report, &usb, &nak));
    assert(nak == LUME_EHID_NAK_BAD_LENGTH && usb.count == 3u);
    usb.budget = 1u; /* only the keyboard release can be accepted on this poll */
    assert(lume_ehid_session_poll(&session, ++now, send_report, &usb));
    assert(usb.count == 4u && usb.reports[3].itf == LUME_EHID_ITF_KEYBOARD);
    const uint8_t zero[8] = {0};
    assert(memcmp(usb.reports[3].data, zero, sizeof zero) == 0);
    assert(!lume_ehid_session_poll(&session, ++now, send_report, &usb));
    assert(usb.count == 4u);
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
    assert(lume_ehid_session_frame(&session, now, LUME_EHID_CMD_RELEASE_ALL, NULL, 0u, send_report, &usb, &nak));
    assert(!lume_ehid_session_frame(&session, ++now, LUME_EHID_CMD_HEARTBEAT, NULL, 0u, send_report, &usb, &nak));
    assert(usb.count == 11u); /* Only the reconnect's neutral reports, no old key. */
    assert(usb.reports[7].itf == LUME_EHID_ITF_KEYBOARD && memcmp(usb.reports[7].data, zero, sizeof zero) == 0);
    const uint8_t fresh_key[8] = {0u, 0u, 5u};
    assert(lume_ehid_session_frame(&session, ++now, LUME_EHID_CMD_KEYBOARD, fresh_key, sizeof fresh_key, send_report, &usb, &nak));
    assert(usb.count == 12u && memcmp(usb.reports[11].data, fresh_key, sizeof fresh_key) == 0);
}

int main(void)
{
    test_frame_roundtrip_and_corruption();
    test_pointer_and_mouse_roundtrip();
    test_keyboard_rollover_and_focus_lost_release();
    test_boundary_rejections();
    test_session_watchdog();
    printf("[hw/esp-hid] ALL 5 test suites passed.\n");
    return 0;
}
