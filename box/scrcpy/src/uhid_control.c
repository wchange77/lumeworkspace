/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_scrcpy_uhid.h"
#include "scrcpy_internal.h"

#include <errno.h>
#include <string.h>

/* Standard USB HID 1.11 Boot Keyboard Report Descriptor (8-byte Input Report):
 *   byte 0: modifier bitmask (LCtrl..RGui, usages 0xE0..0xE7)
 *   byte 1: reserved constant byte (0x00)
 *   bytes 2..7: 6-key rollover array (USB HID Usage Page 0x07, 0x00..0xFF)
 */
static const uint8_t k_hid_keyboard_report_desc[] = {
    0x05u, 0x01u,       /* Usage Page (Generic Desktop) */
    0x09u, 0x06u,       /* Usage (Keyboard) */
    0xA1u, 0x01u,       /* Collection (Application) */
    0x05u, 0x07u,       /*   Usage Page (Keyboard/Keypad) */
    0x19u, 0xE0u,       /*   Usage Minimum (Left Control, 224) */
    0x29u, 0xE7u,       /*   Usage Maximum (Right GUI, 231) */
    0x15u, 0x00u,       /*   Logical Minimum (0) */
    0x25u, 0x01u,       /*   Logical Maximum (1) */
    0x75u, 0x01u,       /*   Report Size (1) */
    0x95u, 0x08u,       /*   Report Count (8) */
    0x81u, 0x02u,       /*   Input (Data, Variable, Absolute) - Modifier byte */
    0x95u, 0x01u,       /*   Report Count (1) */
    0x75u, 0x08u,       /*   Report Size (8) */
    0x81u, 0x01u,       /*   Input (Constant) - Reserved byte */
    0x95u, 0x06u,       /*   Report Count (6) */
    0x75u, 0x08u,       /*   Report Size (8) */
    0x15u, 0x00u,       /*   Logical Minimum (0) */
    0x26u, 0xFFu, 0x00u,/*   Logical Maximum (255) */
    0x05u, 0x07u,       /*   Usage Page (Keyboard/Keypad) */
    0x19u, 0x00u,       /*   Usage Minimum (0) */
    0x2Au, 0xFFu, 0x00u,/*   Usage Maximum (255) */
    0x81u, 0x00u,       /*   Input (Data, Array, Absolute) - 6KRO keys */
    0xC0u               /* End Collection */
};

/* Standard USB HID 1.11 Relative Mouse Report Descriptor (4-byte Input Report):
 *   byte 0: 5 buttons (bits 0..4) + 3 padding bits
 *   byte 1: relative X delta (int8_t, -127..127)
 *   byte 2: relative Y delta (int8_t, -127..127)
 *   byte 3: relative wheel delta (int8_t, -127..127)
 */
static const uint8_t k_hid_mouse_report_desc[] = {
    0x05u, 0x01u,       /* Usage Page (Generic Desktop) */
    0x09u, 0x02u,       /* Usage (Mouse) */
    0xA1u, 0x01u,       /* Collection (Application) */
    0x09u, 0x01u,       /*   Usage (Pointer) */
    0xA1u, 0x00u,       /*   Collection (Physical) */
    0x05u, 0x09u,       /*     Usage Page (Button) */
    0x19u, 0x01u,       /*     Usage Minimum (Button 1) */
    0x29u, 0x05u,       /*     Usage Maximum (Button 5) */
    0x15u, 0x00u,       /*     Logical Minimum (0) */
    0x25u, 0x01u,       /*     Logical Maximum (1) */
    0x95u, 0x05u,       /*     Report Count (5) */
    0x75u, 0x01u,       /*     Report Size (1) */
    0x81u, 0x02u,       /*     Input (Data, Variable, Absolute) - Buttons */
    0x95u, 0x01u,       /*     Report Count (1) */
    0x75u, 0x03u,       /*     Report Size (3) */
    0x81u, 0x01u,       /*     Input (Constant) - 3-bit padding */
    0x05u, 0x01u,       /*     Usage Page (Generic Desktop) */
    0x09u, 0x30u,       /*     Usage (X) */
    0x09u, 0x31u,       /*     Usage (Y) */
    0x09u, 0x38u,       /*     Usage (Wheel) */
    0x15u, 0x81u,       /*     Logical Minimum (-127) */
    0x25u, 0x7Fu,       /*     Logical Maximum (127) */
    0x75u, 0x08u,       /*     Report Size (8) */
    0x95u, 0x03u,       /*     Report Count (3) */
    0x81u, 0x06u,       /*     Input (Data, Variable, Relative) - X, Y, Wheel */
    0xC0u,              /*   End Collection (Physical) */
    0xC0u               /* End Collection (Application) */
};

static int8_t clamp_hid_delta(int32_t v) {
    if (v < -127) {
        return -127;
    }
    if (v > 127) {
        return 127;
    }
    return (int8_t)v;
}

static void write_kbd_report(const LumeScrcpyUhidKeyboardState *st,
                             uint8_t out_report[LUME_SCRCPY_UHID_KBD_REPORT_SIZE]) {
    out_report[0] = st->modifiers;
    out_report[1] = 0x00u;
    memcpy(out_report + 2, st->keys, LUME_SCRCPY_UHID_MAX_KEYS);
}

const uint8_t *lume_scrcpy_uhid_keyboard_report_desc(size_t *out_len) {
    if (out_len) {
        *out_len = sizeof(k_hid_keyboard_report_desc);
    }
    return k_hid_keyboard_report_desc;
}

const uint8_t *lume_scrcpy_uhid_mouse_report_desc(size_t *out_len) {
    if (out_len) {
        *out_len = sizeof(k_hid_mouse_report_desc);
    }
    return k_hid_mouse_report_desc;
}

void lume_scrcpy_uhid_kbd_init(LumeScrcpyUhidKeyboardState *st) {
    if (!st) {
        return;
    }
    memset(st, 0, sizeof(*st));
}

int lume_scrcpy_uhid_kbd_key(LumeScrcpyUhidKeyboardState *st,
                             uint8_t hid_usage,
                             bool down,
                             uint8_t out_report[LUME_SCRCPY_UHID_KBD_REPORT_SIZE]) {
    if (!st || !out_report || hid_usage < 0x04u) {
        return -EINVAL;
    }

    if (hid_usage >= 0xE0u && hid_usage <= 0xE7u) {
        uint8_t mask = (uint8_t)(1u << (hid_usage - 0xE0u));
        if (down) {
            st->modifiers = (uint8_t)(st->modifiers | mask);
        } else {
            st->modifiers = (uint8_t)(st->modifiers & (uint8_t)(~mask));
        }
        write_kbd_report(st, out_report);
        return 0;
    }

    if (down) {
        /* Deduplicate if already held. */
        for (size_t i = 0u; i < LUME_SCRCPY_UHID_MAX_KEYS; i++) {
            if (st->keys[i] == hid_usage) {
                write_kbd_report(st, out_report);
                return 0;
            }
        }
        /* Insert into first empty rollover slot. */
        for (size_t i = 0u; i < LUME_SCRCPY_UHID_MAX_KEYS; i++) {
            if (st->keys[i] == 0u) {
                st->keys[i] = hid_usage;
                write_kbd_report(st, out_report);
                return 0;
            }
        }
        /* 6-key rollover full: preserve current valid report and report -ENOSPC. */
        write_kbd_report(st, out_report);
        return -ENOSPC;
    }

    /* Key-up: remove and compact left so active keys remain packed. */
    for (size_t i = 0u; i < LUME_SCRCPY_UHID_MAX_KEYS; i++) {
        if (st->keys[i] == hid_usage) {
            for (size_t j = i; j + 1u < LUME_SCRCPY_UHID_MAX_KEYS; j++) {
                st->keys[j] = st->keys[j + 1u];
            }
            st->keys[LUME_SCRCPY_UHID_MAX_KEYS - 1u] = 0u;
            break;
        }
    }
    write_kbd_report(st, out_report);
    return 0;
}

bool lume_scrcpy_uhid_kbd_has_held(const LumeScrcpyUhidKeyboardState *st) {
    if (!st) {
        return false;
    }
    if (st->modifiers != 0u) {
        return true;
    }
    for (size_t i = 0u; i < LUME_SCRCPY_UHID_MAX_KEYS; i++) {
        if (st->keys[i] != 0u) {
            return true;
        }
    }
    return false;
}

bool lume_scrcpy_uhid_kbd_release_all(LumeScrcpyUhidKeyboardState *st,
                                      uint8_t out_report[LUME_SCRCPY_UHID_KBD_REPORT_SIZE]) {
    if (!st || !out_report) {
        return false;
    }
    bool had_held = lume_scrcpy_uhid_kbd_has_held(st);
    st->modifiers = 0u;
    memset(st->keys, 0, sizeof(st->keys));
    memset(out_report, 0, LUME_SCRCPY_UHID_KBD_REPORT_SIZE);
    return had_held;
}

void lume_scrcpy_uhid_mouse_init(LumeScrcpyUhidMouseState *st) {
    if (!st) {
        return;
    }
    memset(st, 0, sizeof(*st));
}

int lume_scrcpy_uhid_mouse_button(LumeScrcpyUhidMouseState *st,
                                  uint8_t button_idx,
                                  bool down,
                                  uint8_t out_report[LUME_SCRCPY_UHID_MOUSE_REPORT_SIZE]) {
    if (!st || !out_report || button_idx >= LUME_SCRCPY_UHID_MAX_MOUSE_BUTTONS) {
        return -EINVAL;
    }
    uint8_t mask = (uint8_t)(1u << button_idx);
    if (down) {
        st->buttons = (uint8_t)(st->buttons | mask);
    } else {
        st->buttons = (uint8_t)(st->buttons & (uint8_t)(~mask));
    }
    out_report[0] = st->buttons;
    out_report[1] = 0u;
    out_report[2] = 0u;
    out_report[3] = 0u;
    return 0;
}

int lume_scrcpy_uhid_mouse_move(const LumeScrcpyUhidMouseState *st,
                                int32_t dx,
                                int32_t dy,
                                int32_t wheel,
                                uint8_t out_report[LUME_SCRCPY_UHID_MOUSE_REPORT_SIZE]) {
    if (!st || !out_report) {
        return -EINVAL;
    }
    out_report[0] = st->buttons;
    out_report[1] = (uint8_t)clamp_hid_delta(dx);
    out_report[2] = (uint8_t)clamp_hid_delta(dy);
    out_report[3] = (uint8_t)clamp_hid_delta(wheel);
    return 0;
}

bool lume_scrcpy_uhid_mouse_has_held(const LumeScrcpyUhidMouseState *st) {
    return st != NULL && st->buttons != 0u;
}

bool lume_scrcpy_uhid_mouse_release_all(LumeScrcpyUhidMouseState *st,
                                        uint8_t out_report[LUME_SCRCPY_UHID_MOUSE_REPORT_SIZE]) {
    if (!st || !out_report) {
        return false;
    }
    bool had_held = st->buttons != 0u;
    st->buttons = 0u;
    memset(out_report, 0, LUME_SCRCPY_UHID_MOUSE_REPORT_SIZE);
    return had_held;
}

int lume_scrcpy_ctrl_encode_uhid_create(uint16_t id,
                                        uint16_t vendor_id,
                                        uint16_t product_id,
                                        const char *name,
                                        const uint8_t *report_desc,
                                        uint16_t report_desc_size,
                                        uint8_t *out,
                                        size_t out_cap,
                                        size_t *out_len) {
    if (!report_desc || report_desc_size == 0u || !out || !out_len) {
        return -EINVAL;
    }
    size_t name_len = 0u;
    if (name) {
        name_len = strlen(name);
        if (name_len > LUME_SCRCPY_UHID_MAX_NAME_LEN) {
            return -EINVAL;
        }
    }

    /* Wire format (upstream scrcpy v3.x):
     *   [0]     type = 12 (u8)
     *   [1..2]  id (u16 BE)
     *   [3..4]  vendor_id (u16 BE)
     *   [5..6]  product_id (u16 BE)
     *   [7]     name_len (u8, 0..127)
     *   [8..]   name bytes (name_len)
     *   [..]    report_desc_size (u16 BE)
     *   [..]    report_desc bytes (report_desc_size)
     */
    size_t total = 10u + name_len + (size_t)report_desc_size;
    if (total > out_cap) {
        return -ENOBUFS;
    }

    size_t off = 0u;
    out[off++] = (uint8_t)LUME_SCRCPY_CTRL_UHID_CREATE;
    lume_scrcpy_put_be16(out + off, id);
    off += 2u;
    lume_scrcpy_put_be16(out + off, vendor_id);
    off += 2u;
    lume_scrcpy_put_be16(out + off, product_id);
    off += 2u;
    out[off++] = (uint8_t)name_len;
    if (name_len > 0u) {
        memcpy(out + off, name, name_len);
        off += name_len;
    }
    lume_scrcpy_put_be16(out + off, report_desc_size);
    off += 2u;
    memcpy(out + off, report_desc, (size_t)report_desc_size);
    off += (size_t)report_desc_size;

    *out_len = off;
    return 0;
}

int lume_scrcpy_ctrl_encode_uhid_create_keyboard(const char *name,
                                                 uint8_t *out,
                                                 size_t out_cap,
                                                 size_t *out_len) {
    size_t desc_len = 0u;
    const uint8_t *desc = lume_scrcpy_uhid_keyboard_report_desc(&desc_len);
    const char *label = name ? name : "LumeWorkspace Keyboard";
    return lume_scrcpy_ctrl_encode_uhid_create(LUME_SCRCPY_UHID_ID_KEYBOARD,
                                               LUME_SCRCPY_UHID_VENDOR_ID,
                                               LUME_SCRCPY_UHID_PRODUCT_ID,
                                               label,
                                               desc,
                                               (uint16_t)desc_len,
                                               out,
                                               out_cap,
                                               out_len);
}

int lume_scrcpy_ctrl_encode_uhid_create_mouse(const char *name,
                                              uint8_t *out,
                                              size_t out_cap,
                                              size_t *out_len) {
    size_t desc_len = 0u;
    const uint8_t *desc = lume_scrcpy_uhid_mouse_report_desc(&desc_len);
    const char *label = name ? name : "LumeWorkspace Mouse";
    return lume_scrcpy_ctrl_encode_uhid_create(LUME_SCRCPY_UHID_ID_MOUSE,
                                               LUME_SCRCPY_UHID_VENDOR_ID,
                                               LUME_SCRCPY_UHID_PRODUCT_ID,
                                               label,
                                               desc,
                                               (uint16_t)desc_len,
                                               out,
                                               out_cap,
                                               out_len);
}

int lume_scrcpy_ctrl_encode_uhid_input(uint16_t id,
                                       const uint8_t *report,
                                       uint16_t report_size,
                                       uint8_t *out,
                                       size_t out_cap,
                                       size_t *out_len) {
    if (!report || report_size == 0u || !out || !out_len) {
        return -EINVAL;
    }
    size_t total = 5u + (size_t)report_size;
    if (total > out_cap) {
        return -ENOBUFS;
    }
    out[0] = (uint8_t)LUME_SCRCPY_CTRL_UHID_INPUT;
    lume_scrcpy_put_be16(out + 1, id);
    lume_scrcpy_put_be16(out + 3, report_size);
    memcpy(out + 5, report, (size_t)report_size);
    *out_len = total;
    return 0;
}

int lume_scrcpy_ctrl_encode_uhid_destroy(uint16_t id,
                                         uint8_t *out,
                                         size_t out_cap,
                                         size_t *out_len) {
    if (!out || !out_len) {
        return -EINVAL;
    }
    if (out_cap < 3u) {
        return -ENOBUFS;
    }
    out[0] = (uint8_t)LUME_SCRCPY_CTRL_UHID_DESTROY;
    lume_scrcpy_put_be16(out + 1, id);
    *out_len = 3u;
    return 0;
}

int lume_scrcpy_ctrl_encode_set_display_power(bool on,
                                              uint8_t *out,
                                              size_t out_cap,
                                              size_t *out_len) {
    if (!out || !out_len) {
        return -EINVAL;
    }
    if (out_cap < 2u) {
        return -ENOBUFS;
    }
    out[0] = (uint8_t)LUME_SCRCPY_CTRL_SET_DISPLAY_POWER;
    out[1] = on ? 1u : 0u;
    *out_len = 2u;
    return 0;
}

int lume_scrcpy_ctrl_encode_back_or_screen_on(bool down,
                                              uint8_t *out,
                                              size_t out_cap,
                                              size_t *out_len) {
    if (!out || !out_len) {
        return -EINVAL;
    }
    if (out_cap < 2u) {
        return -ENOBUFS;
    }
    out[0] = (uint8_t)LUME_SCRCPY_CTRL_BACK_OR_SCREEN_ON;
    out[1] = down ? 0u : 1u; /* AKEY_EVENT_ACTION_DOWN = 0, AKEY_EVENT_ACTION_UP = 1 */
    *out_len = 2u;
    return 0;
}

int lume_scrcpy_ctrl_encode_start_app(const char *app_name,
                                      uint8_t *out,
                                      size_t out_cap,
                                      size_t *out_len) {
    if (!app_name || app_name[0] == '\0' || !out || !out_len) {
        return -EINVAL;
    }
    size_t name_len = strlen(app_name);
    if (name_len > 255u) {
        return -EINVAL;
    }
    if (out_cap < 2u + name_len) {
        return -ENOBUFS;
    }
    out[0] = (uint8_t)LUME_SCRCPY_CTRL_START_APP;
    out[1] = (uint8_t)name_len;
    memcpy(out + 2, app_name, name_len);
    *out_len = 2u + name_len;
    return 0;
}

int lume_scrcpy_ctrl_encode_reset_video(uint8_t *out,
                                        size_t out_cap,
                                        size_t *out_len) {
    if (!out || !out_len) {
        return -EINVAL;
    }
    if (out_cap < 1u) {
        return -ENOBUFS;
    }
    out[0] = (uint8_t)LUME_SCRCPY_CTRL_RESET_VIDEO;
    *out_len = 1u;
    return 0;
}
