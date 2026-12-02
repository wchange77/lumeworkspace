/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Contract 3 normalized pointer/wheel/button -> rotated mobile touch & system
 * action state machine (shared C11 core for Android JNI & iOS Swift interop).
 */

#ifndef LUME_MOBILE_TOUCH_H
#define LUME_MOBILE_TOUCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_MOBILE_MAX_CLIPBOARD_BYTES (64u * 1024u)
#define LUME_MOBILE_SCROLL_CLAMP        12.0

typedef enum LumeMobileRotation {
    LUME_ROT_0 = 0,
    LUME_ROT_90 = 90,
    LUME_ROT_180 = 180,
    LUME_ROT_270 = 270
} LumeMobileRotation;

typedef enum LumeMobileTouchStatus {
    LUME_MOBILE_OK = 0,
    LUME_MOBILE_ERR_INVALID_ARG = -1,
    LUME_MOBILE_ERR_OUT_OF_RANGE = -2
} LumeMobileTouchStatus;

typedef enum LumeMobileTouchAction {
    LUME_TOUCH_NONE = 0,
    LUME_TOUCH_DOWN = 1,
    LUME_TOUCH_MOVE = 2,
    LUME_TOUCH_UP = 3,
    LUME_TOUCH_CANCEL = 4,
    LUME_TOUCH_SCROLL = 5,
    LUME_TOUCH_SYS_ACTION = 6
} LumeMobileTouchAction;

typedef enum LumeMobileSysAction {
    LUME_SYS_NONE = 0,
    LUME_SYS_BACK = 1,
    LUME_SYS_HOME = 2,
    LUME_SYS_RECENTS = 3,
    LUME_SYS_NOTIFICATIONS = 4
} LumeMobileSysAction;

/*
 * Describes the physical display size, active orientation, and active video
 * sub-rectangle inside the tile (normalized [0,1]) for letterbox un-mapping.
 */
typedef struct LumeMobileViewport {
    uint32_t display_width;
    uint32_t display_height;
    LumeMobileRotation rotation;
    double content_x0;
    double content_y0;
    double content_x1;
    double content_y1;
} LumeMobileViewport;

typedef struct LumeMobileTouchEvent {
    LumeMobileTouchAction action;
    double px;
    double py;
    double scroll_dy;
    LumeMobileSysAction sys_action;
} LumeMobileTouchEvent;

typedef struct LumeMobileTouchMachine {
    LumeMobileViewport viewport;
    bool has_cursor;
    bool touch_down;
    double cursor_px;
    double cursor_py;
} LumeMobileTouchMachine;

LumeMobileTouchStatus lume_mobile_viewport_default(uint32_t display_width,
                                                   uint32_t display_height,
                                                   LumeMobileRotation rotation,
                                                   LumeMobileViewport* out_vp);

LumeMobileTouchStatus lume_mobile_map_point(const LumeMobileViewport* vp,
                                            double nx,
                                            double ny,
                                            double* out_px,
                                            double* out_py);

LumeMobileTouchStatus lume_mobile_touch_init(LumeMobileTouchMachine* m,
                                             const LumeMobileViewport* vp);

/*
 * Updates display size/rotation; if a touch stroke is active mid-rotation,
 * emits LUME_TOUCH_CANCEL to avoid skewed phantom drags.
 */
LumeMobileTouchStatus lume_mobile_touch_set_viewport(LumeMobileTouchMachine* m,
                                                     const LumeMobileViewport* vp,
                                                     LumeMobileTouchEvent* out_ev);

LumeMobileTouchStatus lume_mobile_touch_on_pointer_abs(LumeMobileTouchMachine* m,
                                                       double nx,
                                                       double ny,
                                                       LumeMobileTouchEvent* out_ev);

/* button: 0 = left (touch down/up), 1 = right (Android BACK on press) */
LumeMobileTouchStatus lume_mobile_touch_on_button(LumeMobileTouchMachine* m,
                                                  uint32_t button,
                                                  bool down,
                                                  LumeMobileTouchEvent* out_ev);

LumeMobileTouchStatus lume_mobile_touch_on_wheel(LumeMobileTouchMachine* m,
                                                 double dy,
                                                 LumeMobileTouchEvent* out_ev);

LumeMobileTouchStatus lume_mobile_touch_cancel(LumeMobileTouchMachine* m,
                                               LumeMobileTouchEvent* out_ev);

LumeMobileTouchStatus lume_mobile_validate_clipboard(const char* text,
                                                     size_t text_len,
                                                     bool sensitive);

#ifdef __cplusplus
}
#endif

#endif /* LUME_MOBILE_TOUCH_H */
