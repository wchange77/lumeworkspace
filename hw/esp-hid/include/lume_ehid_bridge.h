/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Contract 3 (TileControlBus input.event) -> ESP-HID wire frame translator.
 */

#ifndef LUME_EHID_BRIDGE_H
#define LUME_EHID_BRIDGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum LumeBusInputKind {
    LUME_INPUT_POINTER_ABS = 1,
    LUME_INPUT_POINTER_REL = 2,
    LUME_INPUT_MOUSE_BTN   = 3,
    LUME_INPUT_WHEEL       = 4,
    LUME_INPUT_KEY         = 5
} LumeBusInputKind;

typedef struct LumeBusInputEvent {
    uint32_t tile_id;
    LumeBusInputKind kind;
    double nx;      /* pointer_abs [0, 1], or pointer_rel dx */
    double ny;      /* pointer_abs [0, 1], or pointer_rel dy / wheel delta */
    uint32_t code;  /* mouse_btn: 0=left,1=right,2=middle; key: USB HID usage ID */
    bool down;
} LumeBusInputEvent;

typedef enum LumeEhidBridgeStatus {
    LUME_EHID_BRIDGE_OK = 0,
    LUME_EHID_BRIDGE_ERR_INVALID_ARG = -1,
    LUME_EHID_BRIDGE_ERR_OUT_OF_RANGE = -2,
    LUME_EHID_BRIDGE_ERR_KEY_ROLLOVER = -3,
    LUME_EHID_BRIDGE_ERR_BUFFER_SMALL = -4,
    LUME_EHID_BRIDGE_ERR_WRONG_TILE = -5
} LumeEhidBridgeStatus;

typedef struct LumeEhidBridge {
    uint8_t modifiers;
    uint8_t keys[6];
    uint8_t mouse_buttons;
    uint16_t abs_x;
    uint16_t abs_y;
    bool abs_valid;
    uint32_t tile_id;
} LumeEhidBridge;

void lume_ehid_bridge_init(LumeEhidBridge* bridge);

/*
 * Translates one Contract 3 input.event into a complete ESP-HID wire frame.
 * The first successful event binds the bridge to its tile until release.
 * Failed translations preserve state and set *out_len to zero when supplied.
 */
LumeEhidBridgeStatus lume_ehid_bridge_translate(LumeEhidBridge* bridge,
                                                const LumeBusInputEvent* ev,
                                                uint8_t* out_frame,
                                                size_t out_cap,
                                                size_t* out_len);

/*
 * Encode Contract 3 input.release_all for this tile (0 selects the bound tile).
 * State is reset only after a complete release frame has been built.
 */
LumeEhidBridgeStatus lume_ehid_bridge_release_all(LumeEhidBridge* bridge,
                                                  uint32_t tile_id,
                                                  uint8_t* out_frame,
                                                  size_t out_cap,
                                                  size_t* out_len);

/* Call and send the release before focus loss, eviction, or reusing the bridge. */
LumeEhidBridgeStatus lume_ehid_bridge_focus_lost(LumeEhidBridge* bridge,
                                                 uint8_t* out_frame,
                                                 size_t out_cap,
                                                 size_t* out_len);

#ifdef __cplusplus
}
#endif

#endif /* LUME_EHID_BRIDGE_H */
