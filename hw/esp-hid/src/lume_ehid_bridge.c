/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_ehid_bridge.h"
#include "lume_ehid_frame.h"
#include "lume_ehid_hid.h"

#include <math.h>
#include <string.h>

void lume_ehid_bridge_init(LumeEhidBridge* bridge)
{
    if (bridge != NULL) {
        memset(bridge, 0, sizeof(*bridge));
    }
}

static int8_t clamp_i8_delta(double v)
{
    if (v >= 127.0) {
        return 127;
    }
    if (v <= -127.0) {
        return -127;
    }
    long r = lround(v);
    if (r > 127) {
        return 127;
    }
    if (r < -127) {
        return -127;
    }
    return (int8_t)r;
}

static LumeEhidBridgeStatus build_checked(uint8_t cmd,
                                          const uint8_t* payload,
                                          size_t payload_len,
                                          uint8_t* out_frame,
                                          size_t out_cap,
                                          size_t* out_len)
{
    size_t n = lume_ehid_frame_build(cmd, payload, payload_len, out_frame, out_cap);
    if (n == 0u) {
        return LUME_EHID_BRIDGE_ERR_BUFFER_SMALL;
    }
    *out_len = n;
    return LUME_EHID_BRIDGE_OK;
}

LumeEhidBridgeStatus lume_ehid_bridge_translate(LumeEhidBridge* bridge,
                                                const LumeBusInputEvent* ev,
                                                uint8_t* out_frame,
                                                size_t out_cap,
                                                size_t* out_len)
{
    if (bridge == NULL || ev == NULL || out_frame == NULL || out_len == NULL) {
        return LUME_EHID_BRIDGE_ERR_INVALID_ARG;
    }
    if (ev->tile_id == 0u || !isfinite(ev->nx) || !isfinite(ev->ny)) {
        return LUME_EHID_BRIDGE_ERR_INVALID_ARG;
    }

    switch (ev->kind) {
    case LUME_INPUT_POINTER_ABS: {
        if (ev->nx < 0.0 || ev->nx > 1.0 || ev->ny < 0.0 || ev->ny > 1.0) {
            return LUME_EHID_BRIDGE_ERR_OUT_OF_RANGE;
        }
        uint16_t x = (uint16_t)lround(ev->nx * (double)LUME_EHID_ABS_RANGE);
        uint16_t y = (uint16_t)lround(ev->ny * (double)LUME_EHID_ABS_RANGE);
        if (x > LUME_EHID_ABS_RANGE) {
            x = LUME_EHID_ABS_RANGE;
        }
        if (y > LUME_EHID_ABS_RANGE) {
            y = LUME_EHID_ABS_RANGE;
        }
        bridge->abs_x = x;
        bridge->abs_y = y;
        bridge->abs_valid = true;

        uint8_t payload[6];
        payload[0] = LUME_EHID_REPORT_ABS;
        payload[1] = (uint8_t)(bridge->mouse_buttons & 0x07u);
        payload[2] = (uint8_t)(x & 0xFFu);
        payload[3] = (uint8_t)(x >> 8);
        payload[4] = (uint8_t)(y & 0xFFu);
        payload[5] = (uint8_t)(y >> 8);
        return build_checked(LUME_EHID_CMD_HID_REPORT, payload, sizeof(payload), out_frame, out_cap, out_len);
    }

    case LUME_INPUT_POINTER_REL: {
        int8_t dx = clamp_i8_delta(ev->nx);
        int8_t dy = clamp_i8_delta(ev->ny);
        uint8_t payload[5];
        payload[0] = LUME_EHID_REPORT_REL;
        payload[1] = (uint8_t)(bridge->mouse_buttons & 0x07u);
        payload[2] = (uint8_t)dx;
        payload[3] = (uint8_t)dy;
        payload[4] = 0u;
        return build_checked(LUME_EHID_CMD_HID_REPORT, payload, sizeof(payload), out_frame, out_cap, out_len);
    }

    case LUME_INPUT_MOUSE_BTN: {
        if (ev->code > 2u) {
            return LUME_EHID_BRIDGE_ERR_OUT_OF_RANGE;
        }
        uint8_t mask = (uint8_t)(1u << ev->code);
        if (ev->down) {
            bridge->mouse_buttons = (uint8_t)(bridge->mouse_buttons | mask);
        } else {
            bridge->mouse_buttons = (uint8_t)(bridge->mouse_buttons & (uint8_t)(~mask));
        }

        if (bridge->abs_valid) {
            uint8_t payload[6];
            payload[0] = LUME_EHID_REPORT_ABS;
            payload[1] = (uint8_t)(bridge->mouse_buttons & 0x07u);
            payload[2] = (uint8_t)(bridge->abs_x & 0xFFu);
            payload[3] = (uint8_t)(bridge->abs_x >> 8);
            payload[4] = (uint8_t)(bridge->abs_y & 0xFFu);
            payload[5] = (uint8_t)(bridge->abs_y >> 8);
            return build_checked(LUME_EHID_CMD_HID_REPORT, payload, sizeof(payload), out_frame, out_cap, out_len);
        }
        uint8_t payload[5];
        payload[0] = LUME_EHID_REPORT_REL;
        payload[1] = (uint8_t)(bridge->mouse_buttons & 0x07u);
        payload[2] = 0u;
        payload[3] = 0u;
        payload[4] = 0u;
        return build_checked(LUME_EHID_CMD_HID_REPORT, payload, sizeof(payload), out_frame, out_cap, out_len);
    }

    case LUME_INPUT_WHEEL: {
        int8_t wheel = clamp_i8_delta(ev->ny);
        uint8_t payload[5];
        payload[0] = LUME_EHID_REPORT_REL;
        payload[1] = (uint8_t)(bridge->mouse_buttons & 0x07u);
        payload[2] = 0u;
        payload[3] = 0u;
        payload[4] = (uint8_t)wheel;
        return build_checked(LUME_EHID_CMD_HID_REPORT, payload, sizeof(payload), out_frame, out_cap, out_len);
    }

    case LUME_INPUT_KEY: {
        if (ev->code >= 0xE0u && ev->code <= 0xE7u) {
            uint8_t bit = (uint8_t)(1u << (ev->code - 0xE0u));
            if (ev->down) {
                bridge->modifiers = (uint8_t)(bridge->modifiers | bit);
            } else {
                bridge->modifiers = (uint8_t)(bridge->modifiers & (uint8_t)(~bit));
            }
        } else if (ev->code >= 0x04u && ev->code <= 0xDFu) {
            uint8_t usage = (uint8_t)ev->code;
            if (ev->down) {
                bool present = false;
                size_t free_idx = 6u;
                for (size_t i = 0; i < 6u; ++i) {
                    if (bridge->keys[i] == usage) {
                        present = true;
                        break;
                    }
                    if (bridge->keys[i] == 0u && free_idx == 6u) {
                        free_idx = i;
                    }
                }
                if (!present) {
                    if (free_idx == 6u) {
                        return LUME_EHID_BRIDGE_ERR_KEY_ROLLOVER;
                    }
                    bridge->keys[free_idx] = usage;
                }
            } else {
                for (size_t i = 0; i < 6u; ++i) {
                    if (bridge->keys[i] == usage) {
                        bridge->keys[i] = 0u;
                    }
                }
            }
        } else {
            return LUME_EHID_BRIDGE_ERR_OUT_OF_RANGE;
        }

        uint8_t payload[8];
        payload[0] = bridge->modifiers;
        payload[1] = 0u;
        memcpy(payload + 2, bridge->keys, 6u);
        return build_checked(LUME_EHID_CMD_KEYBOARD, payload, sizeof(payload), out_frame, out_cap, out_len);
    }

    default:
        return LUME_EHID_BRIDGE_ERR_INVALID_ARG;
    }
}

LumeEhidBridgeStatus lume_ehid_bridge_focus_lost(LumeEhidBridge* bridge,
                                                 uint8_t* out_frame,
                                                 size_t out_cap,
                                                 size_t* out_len)
{
    if (bridge == NULL || out_frame == NULL || out_len == NULL) {
        return LUME_EHID_BRIDGE_ERR_INVALID_ARG;
    }
    memset(bridge, 0, sizeof(*bridge));
    return build_checked(LUME_EHID_CMD_RELEASE_ALL, NULL, 0u, out_frame, out_cap, out_len);
}
