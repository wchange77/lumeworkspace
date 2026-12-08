/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_ehid_bridge.h"
#include "lume_ehid_hid.h"

#include <math.h>
#include <string.h>

void lume_ehid_bridge_init(LumeEhidBridge* bridge)
{
    if (bridge != NULL) {
        memset(bridge, 0, sizeof(*bridge));
    }
}

static LumeEhidBridgeStatus update_keyboard(LumeEhidBridge* next, const LumeBusInputEvent* ev)
{
    if (ev->code >= 0xE0u && ev->code <= 0xE7u) {
        uint8_t bit = (uint8_t)(1u << (ev->code - 0xE0u));
        next->modifiers = ev->down ? (uint8_t)(next->modifiers | bit)
                                   : (uint8_t)(next->modifiers & ~bit);
        return LUME_EHID_BRIDGE_OK;
    }
    if (!lume_ehid_key_usage_valid(ev->code)) {
        return LUME_EHID_BRIDGE_ERR_OUT_OF_RANGE;
    }

    uint8_t* free_key = NULL;
    for (size_t i = 0; i < sizeof next->keys; ++i) {
        if (next->keys[i] == ev->code) {
            if (!ev->down) {
                next->keys[i] = 0u;
            }
            return LUME_EHID_BRIDGE_OK;
        }
        if (next->keys[i] == 0u && free_key == NULL) {
            free_key = &next->keys[i];
        }
    }
    if (ev->down) {
        if (free_key == NULL) {
            return LUME_EHID_BRIDGE_ERR_KEY_ROLLOVER;
        }
        *free_key = (uint8_t)ev->code;
    }
    return LUME_EHID_BRIDGE_OK;
}

LumeEhidBridgeStatus lume_ehid_bridge_translate(LumeEhidBridge* bridge,
                                                const LumeBusInputEvent* ev,
                                                uint8_t* out_frame,
                                                size_t out_cap,
                                                size_t* out_len)
{
    if (out_len == NULL) {
        return LUME_EHID_BRIDGE_ERR_INVALID_ARG;
    }
    *out_len = 0u;
    if (bridge == NULL || ev == NULL || out_frame == NULL || ev->tile_id == 0u ||
        !isfinite(ev->nx) || !isfinite(ev->ny)) {
        return LUME_EHID_BRIDGE_ERR_INVALID_ARG;
    }
    if (bridge->tile_id != 0u && bridge->tile_id != ev->tile_id) {
        return LUME_EHID_BRIDGE_ERR_WRONG_TILE;
    }

    LumeEhidBridge next = *bridge;
    uint8_t cmd = LUME_EHID_CMD_HID_REPORT;
    uint8_t payload[8] = {0};
    size_t payload_len = 5u;

    switch (ev->kind) {
    case LUME_INPUT_POINTER_ABS:
        if (ev->nx < 0.0 || ev->nx > 1.0 || ev->ny < 0.0 || ev->ny > 1.0) {
            return LUME_EHID_BRIDGE_ERR_OUT_OF_RANGE;
        }
        next.abs_x = (uint16_t)lround(ev->nx * LUME_EHID_ABS_RANGE);
        next.abs_y = (uint16_t)lround(ev->ny * LUME_EHID_ABS_RANGE);
        next.abs_valid = true;
        break;
    case LUME_INPUT_POINTER_REL:
        if (fabs(ev->nx) > LUME_EHID_REL_MAX || fabs(ev->ny) > LUME_EHID_REL_MAX) {
            return LUME_EHID_BRIDGE_ERR_OUT_OF_RANGE;
        }
        next.abs_valid = false;
        payload[2] = (uint8_t)lround(ev->nx);
        payload[3] = (uint8_t)lround(ev->ny);
        break;
    case LUME_INPUT_MOUSE_BTN: {
        if (ev->code > 2u) {
            return LUME_EHID_BRIDGE_ERR_OUT_OF_RANGE;
        }
        uint8_t mask = (uint8_t)(1u << ev->code);
        next.mouse_buttons = ev->down ? (uint8_t)(next.mouse_buttons | mask)
                                       : (uint8_t)(next.mouse_buttons & ~mask);
        break;
    }
    case LUME_INPUT_WHEEL:
        if (fabs(ev->ny) > LUME_EHID_REL_MAX) {
            return LUME_EHID_BRIDGE_ERR_OUT_OF_RANGE;
        }
        payload[4] = (uint8_t)lround(ev->ny);
        // Zero wheel rounds to a no-op. Use the current pointer report in that case.
        break;
    case LUME_INPUT_KEY: {
        LumeEhidBridgeStatus status = update_keyboard(&next, ev);
        if (status != LUME_EHID_BRIDGE_OK) {
            return status;
        }
        cmd = LUME_EHID_CMD_KEYBOARD;
        payload[0] = next.modifiers;
        memcpy(payload + 2, next.keys, sizeof next.keys);
        payload_len = sizeof payload;
        break;
    }
    default:
        return LUME_EHID_BRIDGE_ERR_INVALID_ARG;
    }

    if (cmd == LUME_EHID_CMD_HID_REPORT) {
        if (next.abs_valid && (ev->kind != LUME_INPUT_WHEEL || payload[4] == 0u)) {
            payload[0] = LUME_EHID_REPORT_ABS;
            payload[1] = next.mouse_buttons;
            payload[2] = (uint8_t)next.abs_x;
            payload[3] = (uint8_t)(next.abs_x >> 8);
            payload[4] = (uint8_t)next.abs_y;
            payload[5] = (uint8_t)(next.abs_y >> 8);
            payload_len = 6u;
        } else {
            payload[0] = LUME_EHID_REPORT_REL;
            payload[1] = next.abs_valid ? 0u : next.mouse_buttons;
        }
    }

    *out_len = lume_ehid_frame_build(cmd, payload, payload_len, out_frame, out_cap);
    if (*out_len == 0u) {
        return LUME_EHID_BRIDGE_ERR_BUFFER_SMALL;
    }
    next.tile_id = ev->tile_id;
    *bridge = next;
    return LUME_EHID_BRIDGE_OK;
}

LumeEhidBridgeStatus lume_ehid_bridge_release_all(LumeEhidBridge* bridge,
                                                  uint32_t tile_id,
                                                  uint8_t* out_frame,
                                                  size_t out_cap,
                                                  size_t* out_len)
{
    if (out_len == NULL) {
        return LUME_EHID_BRIDGE_ERR_INVALID_ARG;
    }
    *out_len = 0u;
    if (bridge == NULL || out_frame == NULL) {
        return LUME_EHID_BRIDGE_ERR_INVALID_ARG;
    }
    if (tile_id != 0u && bridge->tile_id != 0u && bridge->tile_id != tile_id) {
        return LUME_EHID_BRIDGE_ERR_WRONG_TILE;
    }
    *out_len = lume_ehid_frame_build(LUME_EHID_CMD_RELEASE_ALL, NULL, 0u, out_frame, out_cap);
    if (*out_len == 0u) {
        return LUME_EHID_BRIDGE_ERR_BUFFER_SMALL;
    }

    lume_ehid_bridge_init(bridge);
    return LUME_EHID_BRIDGE_OK;
}

LumeEhidBridgeStatus lume_ehid_bridge_focus_lost(LumeEhidBridge* bridge,
                                                 uint8_t* out_frame,
                                                 size_t out_cap,
                                                 size_t* out_len)
{
    return lume_ehid_bridge_release_all(bridge, 0u, out_frame, out_cap, out_len);
}
