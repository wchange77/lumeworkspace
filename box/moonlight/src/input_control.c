/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_ml_input.h"

#include <errno.h>
#include <math.h>
#include <string.h>

static uint8_t modifier_bit_for_vk(int16_t vk) {
    switch (vk) {
        case 0x10: /* VK_SHIFT */
        case 0xA0: /* VK_LSHIFT */
        case 0xA1: /* VK_RSHIFT */
            return LUME_ML_MOD_SHIFT;
        case 0x11: /* VK_CONTROL */
        case 0xA2: /* VK_LCONTROL */
        case 0xA3: /* VK_RCONTROL */
            return LUME_ML_MOD_CTRL;
        case 0x12: /* VK_MENU / ALT */
        case 0xA4: /* VK_LMENU */
        case 0xA5: /* VK_RMENU */
            return LUME_ML_MOD_ALT;
        case 0x5B: /* VK_LWIN */
        case 0x5C: /* VK_RWIN */
            return LUME_ML_MOD_META;
        default:
            return 0u;
    }
}

static int16_t clamp_i16(double v) {
    if (!isfinite(v)) return 0;
    if (v < -32767.0) return -32767;
    if (v > 32767.0) return 32767;
    return (int16_t)llround(v);
}

static int8_t clamp_i8(double v) {
    if (!isfinite(v)) return 0;
    if (v < -127.0) return -127;
    if (v > 127.0) return 127;
    return (int8_t)llround(v);
}

static int map_mouse_button(uint32_t code, uint8_t *out_bit_idx) {
    switch (code) {
        case 0u:
        case 1u:
            *out_bit_idx = 0u;
            return LUME_ML_BTN_LEFT;
        case 2u:
            *out_bit_idx = 1u;
            return LUME_ML_BTN_MIDDLE;
        case 3u:
            *out_bit_idx = 2u;
            return LUME_ML_BTN_RIGHT;
        case 4u:
            *out_bit_idx = 3u;
            return LUME_ML_BTN_X1;
        case 5u:
            *out_bit_idx = 4u;
            return LUME_ML_BTN_X2;
        default:
            return -EINVAL;
    }
}

int lume_ml_input_init(LumeMlInputTracker *tr,
                       uint32_t tile_id,
                       uint32_t ref_width,
                       uint32_t ref_height,
                       const LumeMlBackendOps *backend,
                       LumeMlReleaseAllFlushedCb on_flushed,
                       void *on_flushed_ctx) {
    if (!tr || tile_id == 0u || ref_width == 0u || ref_height == 0u || !backend) {
        return -EINVAL;
    }
    memset(tr, 0, sizeof(*tr));
    tr->tile_id = tile_id;
    tr->ref_width = ref_width;
    tr->ref_height = ref_height;
    tr->backend = backend;
    tr->on_release_all_flushed = on_flushed;
    tr->on_release_all_flushed_ctx = on_flushed_ctx;
    return 0;
}

static bool key_is_held(const LumeMlInputTracker *tr, int16_t vk, size_t *idx_out) {
    for (size_t i = 0u; i < tr->held_key_count; i++) {
        if (tr->held_keys[i] == vk) {
            if (idx_out) *idx_out = i;
            return true;
        }
    }
    return false;
}

int lume_ml_input_handle_event(LumeMlInputTracker *tr, const LumeMlInputEvent *ev) {
    if (!tr || !ev || !tr->backend) return -EINVAL;
    if (ev->tile_id != 0u && ev->tile_id != tr->tile_id) return -ENOENT;

    int rc = 0;
    switch (ev->kind) {
        case LUME_ML_INPUT_POINTER_ABS: {
            if (!isfinite(ev->nx) || !isfinite(ev->ny)) return -EINVAL;
            double nx = ev->nx < 0.0 ? 0.0 : (ev->nx > 1.0 ? 1.0 : ev->nx);
            double ny = ev->ny < 0.0 ? 0.0 : (ev->ny > 1.0 ? 1.0 : ev->ny);
            int16_t rw = (tr->ref_width > 32767u) ? 32767 : (int16_t)tr->ref_width;
            int16_t rh = (tr->ref_height > 32767u) ? 32767 : (int16_t)tr->ref_height;
            int16_t x = clamp_i16(nx * (double)(rw - 1));
            int16_t y = clamp_i16(ny * (double)(rh - 1));
            if (tr->backend->send_mouse_position_event) {
                rc = tr->backend->send_mouse_position_event(tr->backend->ctx, x, y, rw, rh);
            }
            break;
        }
        case LUME_ML_INPUT_POINTER_REL: {
            int16_t dx = clamp_i16(ev->nx);
            int16_t dy = clamp_i16(ev->ny);
            if (tr->backend->send_mouse_move_event) {
                rc = tr->backend->send_mouse_move_event(tr->backend->ctx, dx, dy);
            }
            break;
        }
        case LUME_ML_INPUT_MOUSE_BTN: {
            uint8_t bit_idx = 0u;
            int ml_btn = map_mouse_button(ev->code, &bit_idx);
            if (ml_btn < 0) return -EINVAL;
            uint8_t mask = (uint8_t)(1u << bit_idx);
            if (ev->down) {
                tr->held_mouse_buttons = (uint8_t)(tr->held_mouse_buttons | mask);
            } else {
                tr->held_mouse_buttons = (uint8_t)(tr->held_mouse_buttons & (uint8_t)(~mask));
            }
            if (tr->backend->send_mouse_button_event) {
                rc = tr->backend->send_mouse_button_event(
                    tr->backend->ctx,
                    ev->down ? LUME_ML_BTN_ACTION_PRESS : LUME_ML_BTN_ACTION_RELEASE,
                    ml_btn);
            }
            break;
        }
        case LUME_ML_INPUT_WHEEL: {
            int8_t clicks = clamp_i8(ev->ny != 0.0 ? ev->ny : ev->nx);
            if (clicks != 0 && tr->backend->send_scroll_event) {
                rc = tr->backend->send_scroll_event(tr->backend->ctx, clicks);
            }
            break;
        }
        case LUME_ML_INPUT_KEY: {
            if (ev->code == 0u || ev->code > 0x7FFFu) return -EINVAL;
            int16_t vk = (int16_t)ev->code;
            uint8_t mod = modifier_bit_for_vk(vk);
            if (ev->down) {
                if (mod != 0u) tr->modifiers = (uint8_t)(tr->modifiers | mod);
                if (!key_is_held(tr, vk, NULL)) {
                    if (tr->held_key_count >= LUME_ML_MAX_HELD_KEYS) return -ENOSPC;
                    tr->held_keys[tr->held_key_count++] = vk;
                }
            } else {
                if (mod != 0u) tr->modifiers = (uint8_t)(tr->modifiers & (uint8_t)(~mod));
                size_t idx = 0u;
                if (key_is_held(tr, vk, &idx)) {
                    for (size_t j = idx; j + 1u < tr->held_key_count; j++) {
                        tr->held_keys[j] = tr->held_keys[j + 1u];
                    }
                    tr->held_key_count--;
                    tr->held_keys[tr->held_key_count] = 0;
                }
            }
            if (tr->backend->send_keyboard_event) {
                rc = tr->backend->send_keyboard_event(
                    tr->backend->ctx,
                    vk,
                    ev->down ? LUME_ML_KEY_ACTION_DOWN : LUME_ML_KEY_ACTION_UP,
                    (int8_t)tr->modifiers);
            }
            break;
        }
        case LUME_ML_INPUT_TEXT: {
            size_t tlen = strlen(ev->text);
            if (tlen == 0u) return -EINVAL;
            if (tr->backend->send_utf8_text_event) {
                rc = tr->backend->send_utf8_text_event(tr->backend->ctx, ev->text, tlen);
            }
            break;
        }
        default:
            return -EINVAL;
    }

    if (rc == 0) {
        tr->events_processed++;
    }
    return rc;
}

static bool gamepad_is_nonzero(const LumeMlGamepadState *gp) {
    return gp->button_flags != 0 ||
           gp->left_trigger != 0u || gp->right_trigger != 0u ||
           gp->left_stick_x != 0 || gp->left_stick_y != 0 ||
           gp->right_stick_x != 0 || gp->right_stick_y != 0;
}

int lume_ml_input_handle_gamepad(LumeMlInputTracker *tr, const LumeMlGamepadState *gp) {
    if (!tr || !gp || !tr->backend) return -EINVAL;
    tr->gamepad = *gp;
    tr->gamepad_active = gamepad_is_nonzero(gp);
    int rc = 0;
    if (tr->backend->send_controller_event) {
        rc = tr->backend->send_controller_event(
            tr->backend->ctx,
            gp->button_flags,
            gp->left_trigger,
            gp->right_trigger,
            gp->left_stick_x,
            gp->left_stick_y,
            gp->right_stick_x,
            gp->right_stick_y);
    }
    if (rc == 0) {
        tr->events_processed++;
    }
    return rc;
}

bool lume_ml_input_has_active_holds(const LumeMlInputTracker *tr) {
    if (!tr) return false;
    return tr->held_key_count > 0u || tr->modifiers != 0u ||
           tr->held_mouse_buttons != 0u || tr->gamepad_active;
}

int lume_ml_input_release_all(LumeMlInputTracker *tr) {
    if (!tr || !tr->backend) return -EINVAL;

    uint32_t released = 0u;
    int first_err = 0;

    /* 1. Release every held keyboard key (non-modifier keys first, then modifiers). */
    for (size_t i = tr->held_key_count; i > 0u; i--) {
        int16_t vk = tr->held_keys[i - 1u];
        uint8_t mod = modifier_bit_for_vk(vk);
        if (mod != 0u) {
            tr->modifiers = (uint8_t)(tr->modifiers & (uint8_t)(~mod));
        }
        if (tr->backend->send_keyboard_event) {
            int rc = tr->backend->send_keyboard_event(
                tr->backend->ctx, vk, LUME_ML_KEY_ACTION_UP, (int8_t)tr->modifiers);
            if (rc != 0 && first_err == 0) first_err = rc;
        }
        tr->keys_force_released++;
        released++;
    }
    tr->held_key_count = 0u;
    memset(tr->held_keys, 0, sizeof(tr->held_keys));
    tr->modifiers = 0u;

    /* 2. Release every pressed mouse button. */
    static const int k_btn_map[5] = {
        LUME_ML_BTN_LEFT,
        LUME_ML_BTN_MIDDLE,
        LUME_ML_BTN_RIGHT,
        LUME_ML_BTN_X1,
        LUME_ML_BTN_X2
    };
    for (uint8_t b = 0u; b < 5u; b++) {
        uint8_t mask = (uint8_t)(1u << b);
        if ((tr->held_mouse_buttons & mask) != 0u) {
            if (tr->backend->send_mouse_button_event) {
                int rc = tr->backend->send_mouse_button_event(
                    tr->backend->ctx, LUME_ML_BTN_ACTION_RELEASE, k_btn_map[b]);
                if (rc != 0 && first_err == 0) first_err = rc;
            }
            tr->mouse_btns_force_released++;
            released++;
        }
    }
    tr->held_mouse_buttons = 0u;

    /* 3. Neutralize any active gamepad buttons/triggers/sticks. */
    if (tr->gamepad_active) {
        if (tr->backend->send_controller_event) {
            int rc = tr->backend->send_controller_event(tr->backend->ctx, 0, 0u, 0u, 0, 0, 0, 0);
            if (rc != 0 && first_err == 0) first_err = rc;
        }
        memset(&tr->gamepad, 0, sizeof(tr->gamepad));
        tr->gamepad_active = false;
        tr->gamepad_force_resets++;
        released++;
    }

    tr->release_all_calls++;
    if (tr->on_release_all_flushed) {
        tr->on_release_all_flushed(tr->on_release_all_flushed_ctx, tr->tile_id, released);
    }
    return first_err;
}
