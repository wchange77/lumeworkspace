/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Accessibility-free UHID keyboard & mouse reverse-control encoder and HID
 * report state tracker for upstream Genymobile/scrcpy v3.x control sockets.
 *
 * Uses standard USB HID 1.11 report descriptors with generic virtual IDs
 * (0x0000 / 0x0000), matching upstream scrcpy without any vendor-specific IDs.
 */

#ifndef LUME_SCRCPY_UHID_H
#define LUME_SCRCPY_UHID_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Upstream scrcpy v3.x control message type IDs (big-endian wire format). */
#define LUME_SCRCPY_CTRL_BACK_OR_SCREEN_ON  4u
#define LUME_SCRCPY_CTRL_SET_DISPLAY_POWER 10u
#define LUME_SCRCPY_CTRL_UHID_CREATE       12u
#define LUME_SCRCPY_CTRL_UHID_INPUT        13u
#define LUME_SCRCPY_CTRL_UHID_DESTROY      14u
#define LUME_SCRCPY_CTRL_START_APP         16u
#define LUME_SCRCPY_CTRL_RESET_VIDEO       17u

/* Virtual UHID device IDs. */
#define LUME_SCRCPY_UHID_ID_KEYBOARD 1u
#define LUME_SCRCPY_UHID_ID_MOUSE    2u

/* Generic virtual USB IDs (zero proprietary/NDA VID/PIDs). */
#define LUME_SCRCPY_UHID_VENDOR_ID  0x0000u
#define LUME_SCRCPY_UHID_PRODUCT_ID 0x0000u

#define LUME_SCRCPY_UHID_MAX_NAME_LEN 127u
#define LUME_SCRCPY_UHID_KBD_REPORT_SIZE 8u
#define LUME_SCRCPY_UHID_MOUSE_REPORT_SIZE 4u
#define LUME_SCRCPY_UHID_MAX_KEYS 6u
#define LUME_SCRCPY_UHID_MAX_MOUSE_BUTTONS 5u

/* Maximum encoded size of any UHID/power control message we emit. */
#define LUME_SCRCPY_CTRL_MAX_MSG_SIZE 512u

typedef struct LumeScrcpyUhidKeyboardState {
    uint8_t modifiers;
    uint8_t keys[LUME_SCRCPY_UHID_MAX_KEYS];
    bool created;
} LumeScrcpyUhidKeyboardState;

typedef struct LumeScrcpyUhidMouseState {
    uint8_t buttons;
    bool created;
} LumeScrcpyUhidMouseState;

/* Standard USB HID 1.11 report descriptors (Boot Keyboard & Relative Mouse). */
const uint8_t *lume_scrcpy_uhid_keyboard_report_desc(size_t *out_len);
const uint8_t *lume_scrcpy_uhid_mouse_report_desc(size_t *out_len);

/* ---- Stateful HID report builders ---- */

void lume_scrcpy_uhid_kbd_init(LumeScrcpyUhidKeyboardState *st);

/* Updates keyboard state for a USB HID Usage Page 0x07 keycode (0xE0..0xE7 =
 * modifiers, 0x04..0xDF / 0xE8..0xFF = 6-key rollover array) and writes the
 * 8-byte boot keyboard report [modifiers, 0x00, key0..key5].
 *
 * Returns 0 on success (including idempotent duplicate press or release of an
 * unheld key), -ENOSPC if all 6 rollover slots are full on a new key-down,
 * or -EINVAL on invalid arguments (e.g., usage 0x00..0x03). */
int lume_scrcpy_uhid_kbd_key(LumeScrcpyUhidKeyboardState *st,
                             uint8_t hid_usage,
                             bool down,
                             uint8_t out_report[LUME_SCRCPY_UHID_KBD_REPORT_SIZE]);

bool lume_scrcpy_uhid_kbd_has_held(const LumeScrcpyUhidKeyboardState *st);

/* Clears all held modifiers and keys, writing an all-zero 8-byte report.
 * Returns true if at least one key or modifier was held before clearing. */
bool lume_scrcpy_uhid_kbd_release_all(LumeScrcpyUhidKeyboardState *st,
                                      uint8_t out_report[LUME_SCRCPY_UHID_KBD_REPORT_SIZE]);

void lume_scrcpy_uhid_mouse_init(LumeScrcpyUhidMouseState *st);

/* Updates button bitmask (button_idx 0..4: Left, Right, Middle, Back, Forward)
 * and writes a 4-byte mouse report [buttons, 0, 0, 0]. Returns 0 or -EINVAL. */
int lume_scrcpy_uhid_mouse_button(LumeScrcpyUhidMouseState *st,
                                  uint8_t button_idx,
                                  bool down,
                                  uint8_t out_report[LUME_SCRCPY_UHID_MOUSE_REPORT_SIZE]);

/* Clamps dx, dy, and wheel safely to [-127, 127] and writes [buttons, dx, dy, wheel]. */
int lume_scrcpy_uhid_mouse_move(const LumeScrcpyUhidMouseState *st,
                                int32_t dx,
                                int32_t dy,
                                int32_t wheel,
                                uint8_t out_report[LUME_SCRCPY_UHID_MOUSE_REPORT_SIZE]);

bool lume_scrcpy_uhid_mouse_has_held(const LumeScrcpyUhidMouseState *st);

/* Clears all held mouse buttons, writing an all-zero 4-byte report.
 * Returns true if at least one button was held before clearing. */
bool lume_scrcpy_uhid_mouse_release_all(LumeScrcpyUhidMouseState *st,
                                        uint8_t out_report[LUME_SCRCPY_UHID_MOUSE_REPORT_SIZE]);

/* ---- Big-endian upstream scrcpy v3.x control message encoders ---- */

int lume_scrcpy_ctrl_encode_uhid_create(uint16_t id,
                                        uint16_t vendor_id,
                                        uint16_t product_id,
                                        const char *name,
                                        const uint8_t *report_desc,
                                        uint16_t report_desc_size,
                                        uint8_t *out,
                                        size_t out_cap,
                                        size_t *out_len);

int lume_scrcpy_ctrl_encode_uhid_create_keyboard(const char *name,
                                                 uint8_t *out,
                                                 size_t out_cap,
                                                 size_t *out_len);

int lume_scrcpy_ctrl_encode_uhid_create_mouse(const char *name,
                                              uint8_t *out,
                                              size_t out_cap,
                                              size_t *out_len);

int lume_scrcpy_ctrl_encode_uhid_input(uint16_t id,
                                       const uint8_t *report,
                                       uint16_t report_size,
                                       uint8_t *out,
                                       size_t out_cap,
                                       size_t *out_len);

int lume_scrcpy_ctrl_encode_uhid_destroy(uint16_t id,
                                         uint8_t *out,
                                         size_t out_cap,
                                         size_t *out_len);

int lume_scrcpy_ctrl_encode_set_display_power(bool on,
                                              uint8_t *out,
                                              size_t out_cap,
                                              size_t *out_len);

int lume_scrcpy_ctrl_encode_back_or_screen_on(bool down,
                                              uint8_t *out,
                                              size_t out_cap,
                                              size_t *out_len);

/* Encodes upstream scrcpy v3.x SC_CONTROL_MSG_TYPE_START_APP (16):
 * [type=16 (u8), name_len (u8, 1..255), UTF-8 package/app name bytes]. */
int lume_scrcpy_ctrl_encode_start_app(const char *app_name,
                                      uint8_t *out,
                                      size_t out_cap,
                                      size_t *out_len);

/* Encodes upstream scrcpy v3.x SC_CONTROL_MSG_TYPE_RESET_VIDEO (17, 1 byte)
 * to force an immediate encoder reset / IDR keyframe on LAU1 KEY_REQUEST. */
int lume_scrcpy_ctrl_encode_reset_video(uint8_t *out,
                                        size_t out_cap,
                                        size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* LUME_SCRCPY_UHID_H */
