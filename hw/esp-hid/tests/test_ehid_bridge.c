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

int main(void)
{
    test_frame_roundtrip_and_corruption();
    test_pointer_and_mouse_roundtrip();
    test_keyboard_rollover_and_focus_lost_release();
    test_boundary_rejections();
    printf("[hw/esp-hid] ALL 4 test suites passed.\n");
    return 0;
}
