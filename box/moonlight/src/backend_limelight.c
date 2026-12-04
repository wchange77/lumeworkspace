/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_ml_backend.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#ifdef LUME_HAVE_MOONLIGHT_COMMON_C
#include <Limelight.h>
#endif

/* ---- Built-in Mock / Loopback Backend ---- */

static uint64_t mock_next_seq(LumeMlMockBackend *m) {
    if (m->shared_seq_counter) {
        return ++(*m->shared_seq_counter);
    }
    return ++m->local_seq_counter;
}

static void mock_record(LumeMlMockBackend *m,
                        LumeMlMockEventKind kind,
                        int32_t a, int32_t b, int32_t c, int32_t d,
                        int32_t e, int32_t f, int32_t g,
                        const char *text, size_t text_len) {
    if (!m || m->event_count >= LUME_ML_MOCK_MAX_EVENTS) return;
    LumeMlMockEvent *ev = &m->events[m->event_count++];
    memset(ev, 0, sizeof(*ev));
    ev->seq = mock_next_seq(m);
    ev->kind = kind;
    ev->a = a;
    ev->b = b;
    ev->c = c;
    ev->d = d;
    ev->e = e;
    ev->f = f;
    ev->g = g;
    if (text && text_len > 0u) {
        size_t cp = text_len < (sizeof(ev->text) - 1u) ? text_len : (sizeof(ev->text) - 1u);
        memcpy(ev->text, text, cp);
        ev->text[cp] = '\0';
    }
}

static int mock_start(void *ctx, const LumeMlStreamConfig *cfg, const LumeMlStreamCallbacks *cbs) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m || !cfg || !cbs) return -EINVAL;
    m->last_cfg = *cfg;
    m->cbs = *cbs;
    m->connected = true;
    mock_record(m, LUME_ML_MOCK_EV_START, (int32_t)cfg->width, (int32_t)cfg->height,
                (int32_t)cfg->fps, (int32_t)cfg->codec, 0, 0, 0, NULL, 0u);
    if (m->cbs.on_video_setup) {
        int rc = m->cbs.on_video_setup(m->cbs.ctx, cfg->codec, cfg->width, cfg->height, cfg->fps);
        if (rc != 0) {
            m->connected = false;
            return rc;
        }
    }
    if (m->cbs.on_audio_init) {
        int rc = m->cbs.on_audio_init(m->cbs.ctx, 48000u, 2u, 240u);
        if (rc != 0) {
            m->connected = false;
            return rc;
        }
    }
    if (m->cbs.on_connection_started) {
        m->cbs.on_connection_started(m->cbs.ctx);
    }
    return 0;
}

static void mock_stop(void *ctx) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m) return;
    mock_record(m, LUME_ML_MOCK_EV_STOP, 0, 0, 0, 0, 0, 0, 0, NULL, 0u);
    if (m->connected) {
        m->connected = false;
        if (m->cbs.on_video_cleanup) m->cbs.on_video_cleanup(m->cbs.ctx);
        if (m->cbs.on_audio_cleanup) m->cbs.on_audio_cleanup(m->cbs.ctx);
    }
}

static int mock_send_key(void *ctx, int16_t key_code, int8_t action, int8_t modifiers) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m || !m->connected) return -ENOTCONN;
    mock_record(m, LUME_ML_MOCK_EV_KEY, key_code, action, modifiers, 0, 0, 0, 0, NULL, 0u);
    return 0;
}

static int mock_send_mouse_move(void *ctx, int16_t dx, int16_t dy) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m || !m->connected) return -ENOTCONN;
    mock_record(m, LUME_ML_MOCK_EV_MOUSE_MOVE, dx, dy, 0, 0, 0, 0, 0, NULL, 0u);
    return 0;
}

static int mock_send_mouse_pos(void *ctx, int16_t x, int16_t y, int16_t ref_w, int16_t ref_h) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m || !m->connected) return -ENOTCONN;
    mock_record(m, LUME_ML_MOCK_EV_MOUSE_POS, x, y, ref_w, ref_h, 0, 0, 0, NULL, 0u);
    return 0;
}

static int mock_send_mouse_btn(void *ctx, int8_t action, int button) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m || !m->connected) return -ENOTCONN;
    mock_record(m, LUME_ML_MOCK_EV_MOUSE_BTN, action, button, 0, 0, 0, 0, 0, NULL, 0u);
    return 0;
}

static int mock_send_scroll(void *ctx, int8_t scroll_clicks) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m || !m->connected) return -ENOTCONN;
    mock_record(m, LUME_ML_MOCK_EV_SCROLL, scroll_clicks, 0, 0, 0, 0, 0, 0, NULL, 0u);
    return 0;
}

static int mock_send_text(void *ctx, const char *text, size_t len) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m || !m->connected || !text) return -ENOTCONN;
    mock_record(m, LUME_ML_MOCK_EV_TEXT, (int32_t)len, 0, 0, 0, 0, 0, 0, text, len);
    return 0;
}

static int mock_send_controller(void *ctx,
                                int32_t button_flags,
                                uint8_t left_trigger,
                                uint8_t right_trigger,
                                int16_t left_stick_x,
                                int16_t left_stick_y,
                                int16_t right_stick_x,
                                int16_t right_stick_y) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m || !m->connected) return -ENOTCONN;
    mock_record(m, LUME_ML_MOCK_EV_CONTROLLER, button_flags, (int32_t)left_trigger,
                (int32_t)right_trigger, left_stick_x, left_stick_y,
                right_stick_x, right_stick_y, NULL, 0u);
    return 0;
}

void lume_ml_mock_backend_init(LumeMlMockBackend *mock,
                               uint64_t *shared_seq_counter,
                               LumeMlBackendOps *out_ops) {
    if (!mock || !out_ops) return;
    memset(mock, 0, sizeof(*mock));
    mock->shared_seq_counter = shared_seq_counter;
    out_ops->name = "mock-loopback";
    out_ops->ctx = mock;
    out_ops->start_connection = mock_start;
    out_ops->stop_connection = mock_stop;
    out_ops->send_keyboard_event = mock_send_key;
    out_ops->send_mouse_move_event = mock_send_mouse_move;
    out_ops->send_mouse_position_event = mock_send_mouse_pos;
    out_ops->send_mouse_button_event = mock_send_mouse_btn;
    out_ops->send_scroll_event = mock_send_scroll;
    out_ops->send_utf8_text_event = mock_send_text;
    out_ops->send_controller_event = mock_send_controller;
}

int lume_ml_mock_inject_video(LumeMlMockBackend *mock, const LumeMlDecodeUnit *du) {
    if (!mock || !mock->connected || !du || !mock->cbs.on_video_decode_unit) {
        return -EINVAL;
    }
    int rc = mock->cbs.on_video_decode_unit(mock->cbs.ctx, du);
    mock->last_decode_unit_rc = rc;
    if (rc == LUME_ML_DR_NEED_IDR) {
        mock->idr_requests_observed++;
    }
    return rc;
}

int lume_ml_mock_inject_audio(LumeMlMockBackend *mock, const uint8_t *data, size_t len, bool is_opus) {
    if (!mock || !mock->connected || !data || len == 0u || !mock->cbs.on_audio_packet) {
        return -EINVAL;
    }
    mock->cbs.on_audio_packet(mock->cbs.ctx, data, len, is_opus);
    return 0;
}

void lume_ml_mock_inject_disconnect(LumeMlMockBackend *mock, int error_code) {
    if (!mock) return;
    if (mock->cbs.on_connection_terminated) {
        mock->cbs.on_connection_terminated(mock->cbs.ctx, error_code);
    }
}

/* ---- Real Upstream moonlight-common-c (Limelight.h) Backend Bridge ---- */

#ifdef LUME_HAVE_MOONLIGHT_COMMON_C

static LumeMlStreamCallbacks g_li_cbs;

static LumeMlVideoCodec li_format_to_codec(int video_format) {
    if ((video_format & VIDEO_FORMAT_MASK_AV1) != 0) return LUME_ML_CODEC_AV1;
    if ((video_format & VIDEO_FORMAT_MASK_H265) != 0) return LUME_ML_CODEC_H265;
    return LUME_ML_CODEC_H264;
}

static int li_dr_setup(int video_format, int width, int height, int redraw_rate, void *context, int dr_flags) {
    (void)context;
    (void)dr_flags;
    if (!g_li_cbs.on_video_setup) return 0;
    return g_li_cbs.on_video_setup(g_li_cbs.ctx, li_format_to_codec(video_format),
                                   (uint32_t)width, (uint32_t)height, (uint32_t)redraw_rate);
}

static void li_dr_start(void) {}
static void li_dr_stop(void) {}

static void li_dr_cleanup(void) {
    if (g_li_cbs.on_video_cleanup) g_li_cbs.on_video_cleanup(g_li_cbs.ctx);
}

static int li_dr_submit_decode_unit(PDECODE_UNIT du) {
    if (!du || !g_li_cbs.on_video_decode_unit) return DR_OK;
    /* Translate linked LENTRY list (bounded stack array for fast zero-alloc bridge). */
    LumeMlBufferEntry entries[64];
    size_t count = 0u;
    for (PLENTRY e = du->bufferList; e != NULL && count < 64u; e = e->next) {
        entries[count].data = (const uint8_t *)e->data;
        entries[count].length = (e->length > 0) ? (size_t)e->length : 0u;
        entries[count].buffer_type = e->bufferType;
        entries[count].next = NULL;
        if (count > 0u) entries[count - 1u].next = &entries[count];
        count++;
    }
    if (count == 0u) return DR_NEED_IDR;
    LumeMlDecodeUnit ml_du;
    memset(&ml_du, 0, sizeof(ml_du));
    ml_du.frame_number = du->frameNumber;
    ml_du.frame_type = (du->frameType == FRAME_TYPE_IDR) ? LUME_ML_FRAME_TYPE_IDR : LUME_ML_FRAME_TYPE_PFRAME;
    ml_du.receive_time_us = du->receiveTimeUs;
    ml_du.enqueue_time_us = du->enqueueTimeUs;
    ml_du.presentation_time_us = du->presentationTimeUs;
    ml_du.full_length = (du->fullLength > 0) ? (size_t)du->fullLength : 0u;
    ml_du.buffer_list = &entries[0];
    int rc = g_li_cbs.on_video_decode_unit(g_li_cbs.ctx, &ml_du);
    return (rc == LUME_ML_DR_OK) ? DR_OK : DR_NEED_IDR;
}

static int li_ar_init(int audio_config, const POPUS_MULTISTREAM_CONFIGURATION opus_cfg,
                      void *context, int ar_flags) {
    (void)audio_config;
    (void)context;
    (void)ar_flags;
    if (!g_li_cbs.on_audio_init) return 0;
    uint32_t rate = opus_cfg ? (uint32_t)opus_cfg->sampleRate : 48000u;
    uint16_t ch = opus_cfg ? (uint16_t)opus_cfg->channelCount : 2u;
    uint32_t spf = opus_cfg ? (uint32_t)opus_cfg->samplesPerFrame : 240u;
    return g_li_cbs.on_audio_init(g_li_cbs.ctx, rate, ch, spf);
}

static void li_ar_start(void) {}
static void li_ar_stop(void) {}

static void li_ar_cleanup(void) {
    if (g_li_cbs.on_audio_cleanup) g_li_cbs.on_audio_cleanup(g_li_cbs.ctx);
}

static void li_ar_decode_and_play(char *sample_data, int sample_length) {
    if (!sample_data || sample_length <= 0 || !g_li_cbs.on_audio_packet) return;
    g_li_cbs.on_audio_packet(g_li_cbs.ctx, (const uint8_t *)sample_data, (size_t)sample_length, true);
}

static void li_cl_started(void) {
    if (g_li_cbs.on_connection_started) g_li_cbs.on_connection_started(g_li_cbs.ctx);
}

static void li_cl_terminated(int error_code) {
    if (g_li_cbs.on_connection_terminated) g_li_cbs.on_connection_terminated(g_li_cbs.ctx, error_code);
}

static int li_start(void *ctx, const LumeMlStreamConfig *cfg, const LumeMlStreamCallbacks *cbs) {
    (void)ctx;
    if (!cfg || !cbs || !cfg->server_address) return -EINVAL;
    g_li_cbs = *cbs;

    SERVER_INFORMATION srv;
    LiInitializeServerInformation(&srv);
    srv.address = cfg->server_address;
    srv.rtspSessionUrl = cfg->rtsp_session_url;

    STREAM_CONFIGURATION sc;
    LiInitializeStreamConfiguration(&sc);
    sc.width = (int)cfg->width;
    sc.height = (int)cfg->height;
    sc.fps = (int)cfg->fps;
    sc.bitrate = (int)cfg->bitrate_kbps;
    sc.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
    if (cfg->codec == LUME_ML_CODEC_AV1) {
        sc.supportedVideoFormats = VIDEO_FORMAT_AV1_MAIN8;
    } else if (cfg->codec == LUME_ML_CODEC_H265) {
        sc.supportedVideoFormats = VIDEO_FORMAT_H265;
    } else {
        sc.supportedVideoFormats = VIDEO_FORMAT_H264;
    }
    memcpy(sc.remoteInputAesKey, cfg->aes_key, sizeof(sc.remoteInputAesKey));
    memcpy(sc.remoteInputAesIv, cfg->aes_iv, sizeof(sc.remoteInputAesIv));

    DECODER_RENDERER_CALLBACKS dr;
    LiInitializeVideoCallbacks(&dr);
    dr.setup = li_dr_setup;
    dr.start = li_dr_start;
    dr.stop = li_dr_stop;
    dr.cleanup = li_dr_cleanup;
    dr.submitDecodeUnit = li_dr_submit_decode_unit;
    dr.capabilities = CAPABILITY_DIRECT_SUBMIT;

    AUDIO_RENDERER_CALLBACKS ar;
    LiInitializeAudioCallbacks(&ar);
    ar.init = li_ar_init;
    ar.start = li_ar_start;
    ar.stop = li_ar_stop;
    ar.cleanup = li_ar_cleanup;
    ar.decodeAndPlaySample = li_ar_decode_and_play;
    ar.capabilities = CAPABILITY_DIRECT_SUBMIT;

    CONNECTION_LISTENER_CALLBACKS cl;
    LiInitializeConnectionCallbacks(&cl);
    cl.connectionStarted = li_cl_started;
    cl.connectionTerminated = li_cl_terminated;

    return LiStartConnection(&srv, &sc, &cl, &dr, &ar, NULL, 0, NULL, 0);
}

static void li_stop(void *ctx) {
    (void)ctx;
    LiStopConnection();
}

static int li_send_key(void *ctx, int16_t key_code, int8_t action, int8_t modifiers) {
    (void)ctx;
    return LiSendKeyboardEvent((short)key_code, (char)action, (char)modifiers);
}

static int li_send_mouse_move(void *ctx, int16_t dx, int16_t dy) {
    (void)ctx;
    return LiSendMouseMoveEvent((short)dx, (short)dy);
}

static int li_send_mouse_pos(void *ctx, int16_t x, int16_t y, int16_t ref_w, int16_t ref_h) {
    (void)ctx;
    return LiSendMousePositionEvent((short)x, (short)y, (short)ref_w, (short)ref_h);
}

static int li_send_mouse_btn(void *ctx, int8_t action, int button) {
    (void)ctx;
    return LiSendMouseButtonEvent((char)action, button);
}

static int li_send_scroll(void *ctx, int8_t scroll_clicks) {
    (void)ctx;
    return LiSendScrollEvent((signed char)scroll_clicks);
}

static int li_send_text(void *ctx, const char *text, size_t len) {
    (void)ctx;
    return LiSendUtf8TextEvent(text, (unsigned int)len);
}

static int li_send_controller(void *ctx, int32_t button_flags, uint8_t lt, uint8_t rt,
                              int16_t lx, int16_t ly, int16_t rx, int16_t ry) {
    (void)ctx;
    return LiSendControllerEvent((int)button_flags, lt, rt, lx, ly, rx, ry);
}

bool lume_ml_has_limelight_backend(void) {
    return true;
}

int lume_ml_limelight_backend_init(LumeMlBackendOps *out_ops) {
    if (!out_ops) return -EINVAL;
    out_ops->name = "moonlight-common-c";
    out_ops->ctx = NULL;
    out_ops->start_connection = li_start;
    out_ops->stop_connection = li_stop;
    out_ops->send_keyboard_event = li_send_key;
    out_ops->send_mouse_move_event = li_send_mouse_move;
    out_ops->send_mouse_position_event = li_send_mouse_pos;
    out_ops->send_mouse_button_event = li_send_mouse_btn;
    out_ops->send_scroll_event = li_send_scroll;
    out_ops->send_utf8_text_event = li_send_text;
    out_ops->send_controller_event = li_send_controller;
    return 0;
}

#else

bool lume_ml_has_limelight_backend(void) {
    return false;
}

int lume_ml_limelight_backend_init(LumeMlBackendOps *out_ops) {
    (void)out_ops;
    return -ENOTSUP;
}

#endif
