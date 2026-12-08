/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_BACKEND_H
#define LUME_ML_BACKEND_H

#include <pthread.h>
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

#define LUME_ML_DEFAULT_APP_VERSION "7.1.431.0"
#define LUME_ML_DEFAULT_PACKET_SIZE 1024u
#define LUME_ML_MIN_PACKET_SIZE 512u
#define LUME_ML_MAX_PACKET_SIZE 1472u
#define LUME_ML_MAX_DECODE_UNIT_ENTRIES 4096u

#define LUME_ML_STREAM_CFG_AUTO 0
#define LUME_ML_STREAM_CFG_LOCAL 1
#define LUME_ML_STREAM_CFG_REMOTE 2

#define LUME_ML_ENCFLG_NONE 0x00000000u
#define LUME_ML_ENCFLG_AUDIO 0x00000001u
#define LUME_ML_ENCFLG_VIDEO 0x00000002u
#define LUME_ML_ENCFLG_ALL 0xFFFFFFFFu

#define LUME_ML_SCM_H264 0x00000001u
#define LUME_ML_SCM_HEVC 0x00000100u
#define LUME_ML_SCM_AV1_MAIN8 0x00010000u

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
    const char *server_app_version;      /* Default "7.1.431.0" if NULL */
    const char *server_gfe_version;      /* <GfeVersion> from /serverinfo; NULL or "" if the host sent none */
    const char *rtsp_session_url;
    uint32_t server_codec_mode_support;  /* SCM_* bitmask; auto-populated from codec if 0 */
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t bitrate_kbps;
    uint32_t packet_size;                /* Default 1024 if 0; validated in [512, 1472] */
    uint32_t encryption_flags;           /* Default LUME_ML_ENCFLG_ALL if 0 */
    int streaming_remotely;              /* LUME_ML_STREAM_CFG_AUTO (default; resolved locally without DNS) / LOCAL / REMOTE */
    LumeMlVideoCodec codec;
    uint8_t aes_key[16];
    uint8_t aes_iv[16];
} LumeMlStreamConfig;

/* Populates safe defaults, resolves LUME_ML_STREAM_CFG_AUTO locally without DNS into LOCAL or
 * REMOTE (applying the remote MTU packet-size cap), and validates required fields (fail-closed). */
int lume_ml_stream_config_prepare(const LumeMlStreamConfig *in, LumeMlStreamConfig *out);

/* Translates an arbitrary-length slice array (including >64 slices via heap fallback,
 * capped at LUME_ML_MAX_DECODE_UNIT_ENTRIES) into a linked LumeMlDecodeUnit and invokes cb. */
int lume_ml_backend_dispatch_slices(int frame_number,
                                    int frame_type,
                                    uint64_t receive_time_us,
                                    uint64_t enqueue_time_us,
                                    uint64_t presentation_time_us,
                                    const uint8_t *const *slice_ptrs,
                                    const size_t *slice_lens,
                                    const int *slice_types,
                                    size_t slice_count,
                                    int (*submit_cb)(void *ctx, const LumeMlDecodeUnit *du),
                                    void *submit_ctx);

/* The host's Opus multistream layout, as negotiated for this stream (OPUS_MULTISTREAM_CONFIGURATION).
 * Sunshine stereo: 48000 Hz, 2 channels, 1 stream, 1 coupled stream, mapping {0,1}, 240 samples. */
#define LUME_ML_OPUS_MAX_CHANNELS 8u
typedef struct LumeMlOpusConfig {
    uint32_t sample_rate_hz;
    uint32_t channels;
    uint32_t streams;
    uint32_t coupled_streams;
    uint32_t samples_per_frame;
    uint8_t mapping[LUME_ML_OPUS_MAX_CHANNELS];
} LumeMlOpusConfig;

typedef struct LumeMlStreamCallbacks {
    void *ctx;
    int (*on_video_setup)(void *ctx, LumeMlVideoCodec codec, uint32_t width, uint32_t height, uint32_t fps);
    int (*on_video_decode_unit)(void *ctx, const LumeMlDecodeUnit *du);
    void (*on_video_cleanup)(void *ctx);

    int (*on_audio_init)(void *ctx, const LumeMlOpusConfig *cfg);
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
    /* Aborts a start_connection that is still running on another thread (it then returns an
     * error). Safe to call at any time; asynchronous, so join the starter before reusing. */
    void (*interrupt_connection)(void *ctx);
    /* Extra query string the /launch and /resume request must carry ("" or "&key=value..."),
     * owned by the backend. Valid until the next call. */
    const char *(*launch_url_query_params)(void *ctx);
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
    LUME_ML_MOCK_EV_CONTROLLER = 9,
    LUME_ML_MOCK_EV_INTERRUPT = 10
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
    pthread_mutex_t mu;
    bool mu_init;
    bool connected;
    int inject_send_error; /* Optional test seam: non-zero forces send_* to fail with this errno */
    LumeMlStreamCallbacks cbs;
    LumeMlStreamConfig last_cfg;
    uint64_t *shared_seq_counter; /* Optional external monotonic sequence counter */
    uint64_t local_seq_counter;
    LumeMlMockEvent events[LUME_ML_MOCK_MAX_EVENTS];
    size_t event_count;
    int last_decode_unit_rc;
    uint32_t idr_requests_observed;
    char launch_query[64];     /* what launch_url_query_params returns (test seam; default "") */
    uint32_t start_delay_ms;   /* test seam: start_connection blocks this long unless interrupted */
    bool interrupted;          /* set by interrupt_connection; start_connection then returns -ECANCELED */
    /* Copies of the strings the last start_connection was given (last_cfg's pointers are cleared). */
    char last_server_address[128];
    char last_rtsp_url[256];
    char last_gfe_version[32];
    char last_app_version[32];
} LumeMlMockBackend;

void lume_ml_mock_backend_init(LumeMlMockBackend *mock,
                               uint64_t *shared_seq_counter,
                               LumeMlBackendOps *out_ops);
void lume_ml_mock_backend_destroy(LumeMlMockBackend *mock);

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
