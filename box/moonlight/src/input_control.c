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

static uint8_t recompute_modifiers_from_held(const int16_t *held_keys, size_t count) {
    uint8_t mods = 0u;
    for (size_t i = 0u; i < count; i++) {
        mods = (uint8_t)(mods | modifier_bit_for_vk(held_keys[i]));
    }
    return mods;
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

/* Aligned with Contract 3 / hw/esp-hid / hub/internal/esphid button code convention:
 *   code 0 => Left, code 1 => Right, code 2 => Middle, code 3 => X1, code 4 => X2. */
static int map_mouse_button(uint32_t code, uint8_t *out_bit_idx) {
    switch (code) {
        case 0u: *out_bit_idx = 0u; return LUME_ML_BTN_LEFT;
        case 1u: *out_bit_idx = 1u; return LUME_ML_BTN_RIGHT;
        case 2u: *out_bit_idx = 2u; return LUME_ML_BTN_MIDDLE;
        case 3u: *out_bit_idx = 3u; return LUME_ML_BTN_X1;
        case 4u: *out_bit_idx = 4u; return LUME_ML_BTN_X2;
        default: return -EINVAL;
    }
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
    if (pthread_mutex_init(&tr->mu, NULL) != 0) return -ENOMEM;
    tr->mu_init = true;
    tr->tile_id = tile_id;
    tr->ref_width = ref_width;
    tr->ref_height = ref_height;
    tr->backend = backend;
    tr->on_release_all_flushed = on_flushed;
    tr->on_release_all_flushed_ctx = on_flushed_ctx;
    return 0;
}

void lume_ml_input_destroy(LumeMlInputTracker *tr) {
    if (!tr) return;
    if (tr->mu_init) {
        pthread_mutex_destroy(&tr->mu);
        tr->mu_init = false;
    }
}

int lume_ml_input_handle_event(LumeMlInputTracker *tr, const LumeMlInputEvent *ev) {
    if (!tr || !ev || !tr->backend) return -EINVAL;

    if (tr->mu_init) pthread_mutex_lock(&tr->mu);
    if (ev->tile_id != 0u && ev->tile_id != tr->tile_id) {
        if (tr->mu_init) pthread_mutex_unlock(&tr->mu);
        return -ENOENT;
    }

    int rc = 0;
    switch (ev->kind) {
        case LUME_ML_INPUT_POINTER_ABS: {
            if (!isfinite(ev->nx) || !isfinite(ev->ny)) {
                rc = -EINVAL;
                break;
            }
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
            if (ml_btn < 0) {
                rc = -EINVAL;
                break;
            }
            uint8_t prev_buttons = tr->held_mouse_buttons;
            uint8_t mask = (uint8_t)(1u << bit_idx);
            uint8_t next_buttons = ev->down ? (uint8_t)(prev_buttons | mask)
                                            : (uint8_t)(prev_buttons & (uint8_t)(~mask));
            if (tr->backend->send_mouse_button_event) {
                rc = tr->backend->send_mouse_button_event(
                    tr->backend->ctx,
                    ev->down ? LUME_ML_BTN_ACTION_PRESS : LUME_ML_BTN_ACTION_RELEASE,
                    ml_btn);
            }
            if (rc == 0) {
                tr->held_mouse_buttons = next_buttons;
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
            if (ev->code == 0u || ev->code > 0x7FFFu) {
                rc = -EINVAL;
                break;
            }
            int16_t vk = (int16_t)ev->code;
            int16_t next_keys[LUME_ML_MAX_HELD_KEYS];
            memcpy(next_keys, tr->held_keys, sizeof(next_keys));
            size_t next_count = tr->held_key_count;

            if (ev->down) {
                if (!key_is_held(tr, vk, NULL)) {
                    if (next_count >= LUME_ML_MAX_HELD_KEYS) {
                        rc = -ENOSPC;
                        break;
                    }
                    next_keys[next_count++] = vk;
                }
            } else {
                size_t idx = 0u;
                if (key_is_held(tr, vk, &idx)) {
                    for (size_t j = idx; j + 1u < next_count; j++) {
                        next_keys[j] = next_keys[j + 1u];
                    }
                    next_count--;
                    next_keys[next_count] = 0;
                }
            }

            uint8_t next_mods = recompute_modifiers_from_held(next_keys, next_count);
            if (tr->backend->send_keyboard_event) {
                rc = tr->backend->send_keyboard_event(
                    tr->backend->ctx,
                    vk,
                    ev->down ? LUME_ML_KEY_ACTION_DOWN : LUME_ML_KEY_ACTION_UP,
                    (int8_t)next_mods);
            }
            /* Commit updated held state ONLY if backend delivery succeeded (clean rollback on failure). */
            if (rc == 0) {
                memcpy(tr->held_keys, next_keys, sizeof(tr->held_keys));
                tr->held_key_count = next_count;
                tr->modifiers = next_mods;
            }
            break;
        }
        case LUME_ML_INPUT_TEXT: {
            size_t tlen = strlen(ev->text);
            if (tlen == 0u) {
                rc = -EINVAL;
                break;
            }
            if (tr->backend->send_utf8_text_event) {
                rc = tr->backend->send_utf8_text_event(tr->backend->ctx, ev->text, tlen);
            }
            break;
        }
        default:
            rc = -EINVAL;
            break;
    }

    if (rc == 0) {
        tr->events_processed++;
    }
    if (tr->mu_init) pthread_mutex_unlock(&tr->mu);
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
    if (tr->mu_init) pthread_mutex_lock(&tr->mu);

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
        tr->gamepad = *gp;
        tr->gamepad_active = gamepad_is_nonzero(gp);
        tr->events_processed++;
    }
    if (tr->mu_init) pthread_mutex_unlock(&tr->mu);
    return rc;
}

bool lume_ml_input_has_active_holds(const LumeMlInputTracker *tr) {
    if (!tr) return false;
    LumeMlInputTracker *mut = (LumeMlInputTracker *)(uintptr_t)tr;
    if (mut->mu_init) pthread_mutex_lock(&mut->mu);
    bool held = tr->held_key_count > 0u || tr->modifiers != 0u ||
                tr->held_mouse_buttons != 0u || tr->gamepad_active;
    if (mut->mu_init) pthread_mutex_unlock(&mut->mu);
    return held;
}

int lume_ml_input_release_all(LumeMlInputTracker *tr) {
    if (!tr || !tr->backend) return -EINVAL;

    if (tr->mu_init) pthread_mutex_lock(&tr->mu);

    uint32_t released = 0u;
    int first_err = 0;

    /* 1. Two-pass keyboard release:
     *    Pass 1: release all NON-modifier keys while keeping active modifiers accurate.
     *    Pass 2: release all modifier keys, recomputing remaining modifier mask after each. */
    int16_t rem_keys[LUME_ML_MAX_HELD_KEYS];
    memcpy(rem_keys, tr->held_keys, sizeof(rem_keys));
    size_t rem_count = tr->held_key_count;

    for (int pass = 0; pass < 2; pass++) {
        bool want_mod = (pass == 1);
        for (size_t i = rem_count; i > 0u; i--) {
            int16_t vk = rem_keys[i - 1u];
            bool is_mod = (modifier_bit_for_vk(vk) != 0u);
            if (is_mod != want_mod) continue;

            /* Remove vk from rem_keys and recompute modifier mask from remaining held keys. */
            for (size_t j = i - 1u; j + 1u < rem_count; j++) {
                rem_keys[j] = rem_keys[j + 1u];
            }
            rem_count--;
            rem_keys[rem_count] = 0;
            uint8_t next_mods = recompute_modifiers_from_held(rem_keys, rem_count);

            if (tr->backend->send_keyboard_event) {
                int rc = tr->backend->send_keyboard_event(
                    tr->backend->ctx, vk, LUME_ML_KEY_ACTION_UP, (int8_t)next_mods);
                if (rc != 0 && first_err == 0) first_err = rc;
            }
            tr->keys_force_released++;
            released++;
        }
    }
    tr->held_key_count = 0u;
    memset(tr->held_keys, 0, sizeof(tr->held_keys));
    tr->modifiers = 0u;

    /* 2. Release every pressed mouse button (Contract 3 order: 0=LEFT, 1=RIGHT, 2=MIDDLE, 3=X1, 4=X2). */
    static const int k_btn_map[5] = {
        LUME_ML_BTN_LEFT,
        LUME_ML_BTN_RIGHT,
        LUME_ML_BTN_MIDDLE,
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
    LumeMlReleaseAllFlushedCb flushed_cb = tr->on_release_all_flushed;
    void *flushed_ctx = tr->on_release_all_flushed_ctx;
    uint32_t tile_id = tr->tile_id;
    if (tr->mu_init) pthread_mutex_unlock(&tr->mu);

    /* Invoke external callback strictly outside tr->mu to prevent lock-order deadlocks. */
    if (flushed_cb) {
        flushed_cb(flushed_ctx, tile_id, released);
    }
    return first_err;
}
