/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_BACKEND_H
#define LUME_ML_BACKEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mirrors moonlight-common-c Limelight.h constants cleanly so builds work
 * both with and without -DLUME_MOONLIGHT_COMMON_C_DIR=<path>. */
#define LUME_ML_DR_OK 0
#define LUME_ML_DR_NEED_IDR (-1)

#define LUME_ML_FRAME_TYPE_PFRAME 0x00
#define LUME_ML_FRAME_TYPE_IDR 0x01

#define LUME_ML_BUFFER_TYPE_PICDATA 0x00
#define LUME_ML_BUFFER_TYPE_SPS 0x01
#define LUME_ML_BUFFER_TYPE_PPS 0x02
#define LUME_ML_BUFFER_TYPE_VPS 0x03

#define LUME_ML_KEY_ACTION_DOWN 0x03
#define LUME_ML_KEY_ACTION_UP 0x04
#define LUME_ML_MOD_SHIFT 0x01
#define LUME_ML_MOD_CTRL 0x02
#define LUME_ML_MOD_ALT 0x04
#define LUME_ML_MOD_META 0x08

#define LUME_ML_BTN_ACTION_PRESS 0x07
#define LUME_ML_BTN_ACTION_RELEASE 0x08
#define LUME_ML_BTN_LEFT 0x01
#define LUME_ML_BTN_MIDDLE 0x02
#define LUME_ML_BTN_RIGHT 0x03
#define LUME_ML_BTN_X1 0x04
#define LUME_ML_BTN_X2 0x05

typedef enum LumeMlVideoCodec {
    LUME_ML_CODEC_H264 = 1,
    LUME_ML_CODEC_H265 = 2,
    LUME_ML_CODEC_AV1 = 3
} LumeMlVideoCodec;

typedef struct LumeMlBufferEntry {
    const uint8_t *data;
    size_t length;
    int buffer_type;
    const struct LumeMlBufferEntry *next;
} LumeMlBufferEntry;

typedef struct LumeMlDecodeUnit {
    int frame_number;
    int frame_type; /* LUME_ML_FRAME_TYPE_PFRAME or LUME_ML_FRAME_TYPE_IDR */
    uint64_t receive_time_us;
    uint64_t enqueue_time_us;
    uint64_t presentation_time_us;
    size_t full_length;
    const LumeMlBufferEntry *buffer_list;
} LumeMlDecodeUnit;

typedef struct LumeMlStreamConfig {
    const char *server_address;
    const char *rtsp_session_url;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t bitrate_kbps;
    LumeMlVideoCodec codec;
    uint8_t aes_key[16];
    uint8_t aes_iv[16];
} LumeMlStreamConfig;

typedef struct LumeMlStreamCallbacks {
    void *ctx;
    int (*on_video_setup)(void *ctx, LumeMlVideoCodec codec, uint32_t width, uint32_t height, uint32_t fps);
    int (*on_video_decode_unit)(void *ctx, const LumeMlDecodeUnit *du);
    void (*on_video_cleanup)(void *ctx);

    int (*on_audio_init)(void *ctx, uint32_t sample_rate_hz, uint16_t channels, uint32_t samples_per_frame);
    void (*on_audio_packet)(void *ctx, const uint8_t *data, size_t len, bool is_opus);
    void (*on_audio_cleanup)(void *ctx);

    void (*on_connection_started)(void *ctx);
    void (*on_connection_terminated)(void *ctx, int error_code);
} LumeMlStreamCallbacks;

typedef struct LumeMlBackendOps {
    const char *name;
    void *ctx;
    int (*start_connection)(void *ctx, const LumeMlStreamConfig *cfg, const LumeMlStreamCallbacks *cbs);
    void (*stop_connection)(void *ctx);
    int (*send_keyboard_event)(void *ctx, int16_t key_code, int8_t action, int8_t modifiers);
    int (*send_mouse_move_event)(void *ctx, int16_t dx, int16_t dy);
    int (*send_mouse_position_event)(void *ctx, int16_t x, int16_t y, int16_t ref_w, int16_t ref_h);
    int (*send_mouse_button_event)(void *ctx, int8_t action, int button);
    int (*send_scroll_event)(void *ctx, int8_t scroll_clicks);
    int (*send_utf8_text_event)(void *ctx, const char *text, size_t len);
    int (*send_controller_event)(void *ctx,
                                 int32_t button_flags,
                                 uint8_t left_trigger,
                                 uint8_t right_trigger,
                                 int16_t left_stick_x,
                                 int16_t left_stick_y,
                                 int16_t right_stick_x,
                                 int16_t right_stick_y);
} LumeMlBackendOps;

/* ---- Built-in Mock / Loopback Backend (Zero-Network CI & ASan/UBSan) ---- */

typedef enum LumeMlMockEventKind {
    LUME_ML_MOCK_EV_START = 1,
    LUME_ML_MOCK_EV_STOP = 2,
    LUME_ML_MOCK_EV_KEY = 3,
    LUME_ML_MOCK_EV_MOUSE_MOVE = 4,
    LUME_ML_MOCK_EV_MOUSE_POS = 5,
    LUME_ML_MOCK_EV_MOUSE_BTN = 6,
    LUME_ML_MOCK_EV_SCROLL = 7,
    LUME_ML_MOCK_EV_TEXT = 8,
    LUME_ML_MOCK_EV_CONTROLLER = 9
} LumeMlMockEventKind;

typedef struct LumeMlMockEvent {
    uint64_t seq;
    LumeMlMockEventKind kind;
    int32_t a;
    int32_t b;
    int32_t c;
    int32_t d;
    int32_t e;
    int32_t f;
    int32_t g;
    char text[64];
} LumeMlMockEvent;

#define LUME_ML_MOCK_MAX_EVENTS 256u

typedef struct LumeMlMockBackend {
    bool connected;
    LumeMlStreamCallbacks cbs;
    LumeMlStreamConfig last_cfg;
    uint64_t *shared_seq_counter; /* Optional external monotonic sequence counter */
    uint64_t local_seq_counter;
    LumeMlMockEvent events[LUME_ML_MOCK_MAX_EVENTS];
    size_t event_count;
    int last_decode_unit_rc;
    uint32_t idr_requests_observed;
} LumeMlMockBackend;

void lume_ml_mock_backend_init(LumeMlMockBackend *mock,
                               uint64_t *shared_seq_counter,
                               LumeMlBackendOps *out_ops);

/* Inject simulated Sunshine callbacks through the mock backend. */
int lume_ml_mock_inject_video(LumeMlMockBackend *mock, const LumeMlDecodeUnit *du);
int lume_ml_mock_inject_audio(LumeMlMockBackend *mock, const uint8_t *data, size_t len, bool is_opus);
void lume_ml_mock_inject_disconnect(LumeMlMockBackend *mock, int error_code);

/* Real upstream moonlight-common-c Limelight.h backend (available when built with
 * -DLUME_MOONLIGHT_COMMON_C_DIR=<path>; returns -ENOTSUP otherwise). */
bool lume_ml_has_limelight_backend(void);
int lume_ml_limelight_backend_init(LumeMlBackendOps *out_ops);

#ifdef __cplusplus
}
#endif

#endif /* LUME_ML_BACKEND_H */
