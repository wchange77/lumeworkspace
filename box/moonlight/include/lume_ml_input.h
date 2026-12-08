/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_INPUT_H
#define LUME_ML_INPUT_H

#include "lume_ml_backend.h"

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_ML_MAX_HELD_KEYS 32u
#define LUME_ML_INPUT_TEXT_MAX 1024u

typedef enum LumeMlInputKind {
    LUME_ML_INPUT_POINTER_ABS = 1,
    LUME_ML_INPUT_POINTER_REL = 2,
    LUME_ML_INPUT_MOUSE_BTN = 3,
    LUME_ML_INPUT_WHEEL = 4,
    LUME_ML_INPUT_KEY = 5,
    LUME_ML_INPUT_TEXT = 6
} LumeMlInputKind;

typedef struct LumeMlInputEvent {
    uint32_t tile_id;
    LumeMlInputKind kind;
    double nx;
    double ny;
    uint32_t code;
    bool down;
    char text[LUME_ML_INPUT_TEXT_MAX + 1u];
} LumeMlInputEvent;

typedef struct LumeMlGamepadState {
    int32_t button_flags;
    uint8_t left_trigger;
    uint8_t right_trigger;
    int16_t left_stick_x;
    int16_t left_stick_y;
    int16_t right_stick_x;
    int16_t right_stick_y;
} LumeMlGamepadState;

typedef void (*LumeMlReleaseAllFlushedCb)(void *ctx, uint32_t tile_id, uint32_t released_items);

typedef struct LumeMlInputTracker {
    pthread_mutex_t mu;
    bool mu_init;
    uint32_t tile_id;
    uint32_t ref_width;
    uint32_t ref_height;
    const LumeMlBackendOps *backend;
    LumeMlReleaseAllFlushedCb on_release_all_flushed;
    void *on_release_all_flushed_ctx;

    int16_t held_keys[LUME_ML_MAX_HELD_KEYS];
    size_t held_key_count;
    uint8_t modifiers;
    uint8_t held_mouse_buttons; /* bits 0..4 => Contract 3 codes 0..4 (LEFT, RIGHT, MIDDLE, X1, X2) */
    LumeMlGamepadState gamepad;
    bool gamepad_active;

    uint64_t events_processed;
    uint64_t release_all_calls;
    uint64_t keys_force_released;
    uint64_t mouse_btns_force_released;
    uint64_t gamepad_force_resets;
} LumeMlInputTracker;

int lume_ml_input_init(LumeMlInputTracker *tr,
                       uint32_t tile_id,
                       uint32_t ref_width,
                       uint32_t ref_height,
                       const LumeMlBackendOps *backend,
                       LumeMlReleaseAllFlushedCb on_flushed,
                       void *on_flushed_ctx);
void lume_ml_input_destroy(LumeMlInputTracker *tr);

int lume_ml_input_handle_event(LumeMlInputTracker *tr, const LumeMlInputEvent *ev);
int lume_ml_input_handle_gamepad(LumeMlInputTracker *tr, const LumeMlGamepadState *gp);

bool lume_ml_input_has_active_holds(const LumeMlInputTracker *tr);

/* Releases all held keyboard keys, mouse buttons, and gamepad buttons/axes, then
 * invokes on_release_all_flushed. Always safe and idempotent. */
int lume_ml_input_release_all(LumeMlInputTracker *tr);

#ifdef __cplusplus
}
#endif

#endif /* LUME_ML_INPUT_H */
