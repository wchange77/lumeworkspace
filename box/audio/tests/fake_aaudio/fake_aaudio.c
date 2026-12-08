/* SPDX-License-Identifier: GPL-3.0-only */
/* Fake Android NDK AAudio implementation for deterministic host CI testing. */

#if defined(__linux__) && !defined(__ANDROID__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "fake_aaudio.h"

#include <stdlib.h>
#include <string.h>

struct AAudioStreamBuilderStruct {
    aaudio_direction_t direction;
    int32_t sample_rate;
    int32_t channel_count;
    aaudio_format_t format;
    aaudio_sharing_mode_t sharing_mode;
    aaudio_performance_mode_t performance_mode;
    aaudio_usage_t usage;
    aaudio_content_type_t content_type;
    int32_t buffer_capacity;
    int32_t frames_per_callback;
    AAudioStream_dataCallback data_cb;
    void *data_user_data;
    AAudioStream_errorCallback error_cb;
    void *error_user_data;
    bool alive;
};

struct AAudioStreamStruct {
    aaudio_direction_t direction;
    int32_t sample_rate;
    int32_t channel_count;
    aaudio_format_t format;
    aaudio_sharing_mode_t sharing_mode;
    aaudio_performance_mode_t performance_mode;
    int32_t frames_per_burst;
    int32_t buffer_capacity;
    int32_t buffer_size;
    int64_t frames_written;
    aaudio_stream_state_t state;
    AAudioStream_dataCallback data_cb;
    void *data_user_data;
    AAudioStream_errorCallback error_cb;
    void *error_user_data;
    bool alive;
};

static FakeAAudioStats g_stats;
static AAudioStream *g_active_stream = NULL;
static aaudio_result_t g_next_open_err = AAUDIO_OK;
static bool g_fail_next_start_wait = false;
static aaudio_result_t g_next_start_wait_rc = AAUDIO_OK;
static aaudio_stream_state_t g_next_start_wait_state = AAUDIO_STREAM_STATE_STARTED;
static aaudio_format_t g_forced_format = AAUDIO_FORMAT_UNSPECIFIED;
static int32_t g_xrun_count = 0;
static bool g_ts_valid = false;
static int64_t g_ts_base_ns = 0;
static int64_t g_ts_hw_latency_frames = 0;
static bool g_in_callback = false;

void fake_aaudio_reset(void) {
    memset(&g_stats, 0, sizeof(g_stats));
    g_active_stream = NULL;
    g_next_open_err = AAUDIO_OK;
    g_fail_next_start_wait = false;
    g_next_start_wait_rc = AAUDIO_OK;
    g_next_start_wait_state = AAUDIO_STREAM_STATE_STARTED;
    g_forced_format = AAUDIO_FORMAT_UNSPECIFIED;
    g_xrun_count = 0;
    g_ts_valid = false;
    g_ts_base_ns = 0;
    g_ts_hw_latency_frames = 0;
    g_in_callback = false;
}

void fake_aaudio_get_stats(FakeAAudioStats *out) {
    if (out != NULL) {
        *out = g_stats;
    }
}

void fake_aaudio_fail_next_open(aaudio_result_t err) {
    g_next_open_err = err;
}

void fake_aaudio_fail_next_start_wait(aaudio_result_t wait_rc, aaudio_stream_state_t state_after_start) {
    g_fail_next_start_wait = true;
    g_next_start_wait_rc = wait_rc;
    g_next_start_wait_state = state_after_start;
}

void fake_aaudio_set_forced_format(aaudio_format_t fmt) {
    g_forced_format = fmt;
}

void fake_aaudio_set_xrun_count(int32_t xruns) {
    g_xrun_count = xruns;
}

void fake_aaudio_set_timestamp(bool valid, int64_t base_time_ns, int64_t hw_latency_frames) {
    g_ts_valid = valid;
    g_ts_base_ns = base_time_ns;
    g_ts_hw_latency_frames = hw_latency_frames;
}

const char *AAudio_convertResultToText(aaudio_result_t returnCode) {
    switch (returnCode) {
    case AAUDIO_OK:
        return "AAUDIO_OK";
    case AAUDIO_ERROR_DISCONNECTED:
        return "AAUDIO_ERROR_DISCONNECTED";
    case AAUDIO_ERROR_UNAVAILABLE:
        return "AAUDIO_ERROR_UNAVAILABLE";
    default:
        return "AAUDIO_ERROR_OTHER";
    }
}

aaudio_result_t AAudio_createStreamBuilder(AAudioStreamBuilder **builder) {
    if (builder == NULL) {
        g_stats.bad_calls++;
        return AAUDIO_ERROR_NULL;
    }
    AAudioStreamBuilder *b = (AAudioStreamBuilder *)calloc(1u, sizeof(AAudioStreamBuilder));
    if (b == NULL) {
        return AAUDIO_ERROR_NO_MEMORY;
    }
    b->direction = AAUDIO_DIRECTION_OUTPUT;
    b->sharing_mode = AAUDIO_SHARING_MODE_SHARED;
    b->performance_mode = AAUDIO_PERFORMANCE_MODE_NONE;
    b->usage = AAUDIO_USAGE_MEDIA;
    b->content_type = AAUDIO_CONTENT_TYPE_MUSIC;
    b->alive = true;
    g_stats.builders_live++;
    *builder = b;
    return AAUDIO_OK;
}

void AAudioStreamBuilder_setDirection(AAudioStreamBuilder *builder, aaudio_direction_t direction) {
    if (builder != NULL) {
        builder->direction = direction;
    }
}

void AAudioStreamBuilder_setSampleRate(AAudioStreamBuilder *builder, int32_t sampleRate) {
    if (builder != NULL) {
        builder->sample_rate = sampleRate;
    }
}

void AAudioStreamBuilder_setChannelCount(AAudioStreamBuilder *builder, int32_t channelCount) {
    if (builder != NULL) {
        builder->channel_count = channelCount;
    }
}

void AAudioStreamBuilder_setFormat(AAudioStreamBuilder *builder, aaudio_format_t format) {
    if (builder != NULL) {
        builder->format = format;
    }
}

void AAudioStreamBuilder_setSharingMode(AAudioStreamBuilder *builder,
                                        aaudio_sharing_mode_t sharingMode) {
    if (builder != NULL) {
        builder->sharing_mode = sharingMode;
    }
}

void AAudioStreamBuilder_setPerformanceMode(AAudioStreamBuilder *builder,
                                            aaudio_performance_mode_t mode) {
    if (builder != NULL) {
        builder->performance_mode = mode;
    }
}

void AAudioStreamBuilder_setUsage(AAudioStreamBuilder *builder, aaudio_usage_t usage) {
    if (builder != NULL) {
        builder->usage = usage;
    }
}

void AAudioStreamBuilder_setContentType(AAudioStreamBuilder *builder,
                                        aaudio_content_type_t contentType) {
    if (builder != NULL) {
        builder->content_type = contentType;
    }
}

void AAudioStreamBuilder_setBufferCapacityInFrames(AAudioStreamBuilder *builder, int32_t numFrames) {
    if (builder != NULL) {
        builder->buffer_capacity = numFrames;
    }
}

void AAudioStreamBuilder_setFramesPerDataCallback(AAudioStreamBuilder *builder, int32_t numFrames) {
    if (builder != NULL) {
        builder->frames_per_callback = numFrames;
    }
}

void AAudioStreamBuilder_setDataCallback(AAudioStreamBuilder *builder,
                                         AAudioStream_dataCallback callback, void *userData) {
    if (builder != NULL) {
        builder->data_cb = callback;
        builder->data_user_data = userData;
    }
}

void AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder *builder,
                                          AAudioStream_errorCallback callback, void *userData) {
    if (builder != NULL) {
        builder->error_cb = callback;
        builder->error_user_data = userData;
    }
}

aaudio_result_t AAudioStreamBuilder_openStream(AAudioStreamBuilder *builder, AAudioStream **stream) {
    if (builder == NULL || stream == NULL || !builder->alive) {
        g_stats.bad_calls++;
        return AAUDIO_ERROR_NULL;
    }
    *stream = NULL;
    if (g_next_open_err != AAUDIO_OK) {
        aaudio_result_t err = g_next_open_err;
        g_next_open_err = AAUDIO_OK;
        return err;
    }

    AAudioStream *s = (AAudioStream *)calloc(1u, sizeof(AAudioStream));
    if (s == NULL) {
        return AAUDIO_ERROR_NO_MEMORY;
    }

    s->direction = builder->direction;
    s->sample_rate = (builder->sample_rate > 0) ? builder->sample_rate : 48000;
    s->channel_count = (builder->channel_count > 0) ? builder->channel_count : 2;
    s->format = (g_forced_format != AAUDIO_FORMAT_UNSPECIFIED)
                    ? g_forced_format
                    : ((builder->format != AAUDIO_FORMAT_UNSPECIFIED) ? builder->format
                                                                      : AAUDIO_FORMAT_PCM_FLOAT);
    s->sharing_mode = builder->sharing_mode;
    s->performance_mode = builder->performance_mode;
    s->frames_per_burst = (builder->frames_per_callback > 0) ? builder->frames_per_callback : 192;
    s->buffer_capacity = (builder->buffer_capacity > s->frames_per_burst * 2)
                             ? builder->buffer_capacity
                             : (s->frames_per_burst * 4);
    s->buffer_size = s->frames_per_burst * 2;
    s->state = AAUDIO_STREAM_STATE_OPEN;
    s->data_cb = builder->data_cb;
    s->data_user_data = builder->data_user_data;
    s->error_cb = builder->error_cb;
    s->error_user_data = builder->error_user_data;
    s->alive = true;

    g_stats.streams_live++;
    g_stats.opens_total++;
    g_stats.last_direction = builder->direction;
    g_stats.last_sample_rate = builder->sample_rate;
    g_stats.last_channel_count = builder->channel_count;
    g_stats.last_format = builder->format;
    g_stats.last_sharing_mode = builder->sharing_mode;
    g_stats.last_performance_mode = builder->performance_mode;
    g_stats.last_usage = builder->usage;
    g_stats.last_content_type = builder->content_type;
    g_stats.last_frames_per_callback = builder->frames_per_callback;
    g_stats.last_buffer_size_frames = s->buffer_size;

    g_active_stream = s;
    *stream = s;
    return AAUDIO_OK;
}

aaudio_result_t AAudioStreamBuilder_delete(AAudioStreamBuilder *builder) {
    if (builder == NULL || !builder->alive) {
        g_stats.bad_calls++;
        return AAUDIO_ERROR_NULL;
    }
    builder->alive = false;
    g_stats.builders_live--;
    free(builder);
    return AAUDIO_OK;
}

aaudio_result_t AAudioStream_close(AAudioStream *stream) {
    if (g_in_callback || stream == NULL || !stream->alive) {
        g_stats.bad_calls++;
        return AAUDIO_ERROR_INVALID_STATE;
    }
    stream->alive = false;
    stream->state = AAUDIO_STREAM_STATE_CLOSED;
    if (g_active_stream == stream) {
        g_active_stream = NULL;
    }
    g_stats.streams_live--;
    g_stats.closes_total++;
    free(stream);
    return AAUDIO_OK;
}

aaudio_result_t AAudioStream_requestStart(AAudioStream *stream) {
    if (g_in_callback || stream == NULL || !stream->alive) {
        g_stats.bad_calls++;
        return AAUDIO_ERROR_INVALID_STATE;
    }
    stream->state = g_fail_next_start_wait ? g_next_start_wait_state : AAUDIO_STREAM_STATE_STARTED;
    g_stats.starts_total++;
    return AAUDIO_OK;
}

aaudio_result_t AAudioStream_requestStop(AAudioStream *stream) {
    if (g_in_callback || stream == NULL || !stream->alive) {
        g_stats.bad_calls++;
        return AAUDIO_ERROR_INVALID_STATE;
    }
    stream->state = AAUDIO_STREAM_STATE_STOPPED;
    g_stats.stops_total++;
    return AAUDIO_OK;
}

aaudio_stream_state_t AAudioStream_getState(AAudioStream *stream) {
    if (stream == NULL || !stream->alive) {
        g_stats.bad_calls++;
        return AAUDIO_STREAM_STATE_UNKNOWN;
    }
    return stream->state;
}

aaudio_result_t AAudioStream_waitForStateChange(AAudioStream *stream,
                                                aaudio_stream_state_t inputState,
                                                aaudio_stream_state_t *nextState,
                                                int64_t timeoutNanoseconds) {
    (void)timeoutNanoseconds;
    if (g_in_callback || stream == NULL || !stream->alive) {
        g_stats.bad_calls++;
        return AAUDIO_ERROR_INVALID_STATE;
    }
    if (nextState != NULL) {
        *nextState = stream->state;
    }
    if (inputState == AAUDIO_STREAM_STATE_STARTING && g_fail_next_start_wait) {
        aaudio_result_t rc = g_next_start_wait_rc;
        g_fail_next_start_wait = false;
        g_next_start_wait_rc = AAUDIO_OK;
        g_next_start_wait_state = AAUDIO_STREAM_STATE_STARTED;
        return rc;
    }
    return AAUDIO_OK;
}

aaudio_result_t AAudioStream_setBufferSizeInFrames(AAudioStream *stream, int32_t numFrames) {
    if (stream == NULL || !stream->alive || numFrames <= 0) {
        g_stats.bad_calls++;
        return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    }
    if (numFrames > stream->buffer_capacity) {
        numFrames = stream->buffer_capacity;
    }
    stream->buffer_size = numFrames;
    g_stats.last_buffer_size_frames = numFrames;
    return numFrames;
}

int32_t AAudioStream_getBufferSizeInFrames(AAudioStream *stream) {
    return (stream != NULL && stream->alive) ? stream->buffer_size : 0;
}

int32_t AAudioStream_getFramesPerBurst(AAudioStream *stream) {
    return (stream != NULL && stream->alive) ? stream->frames_per_burst : 0;
}

int32_t AAudioStream_getBufferCapacityInFrames(AAudioStream *stream) {
    return (stream != NULL && stream->alive) ? stream->buffer_capacity : 0;
}

int32_t AAudioStream_getXRunCount(AAudioStream *stream) {
    return (stream != NULL && stream->alive) ? g_xrun_count : 0;
}

int32_t AAudioStream_getSampleRate(AAudioStream *stream) {
    return (stream != NULL && stream->alive) ? stream->sample_rate : 0;
}

int32_t AAudioStream_getChannelCount(AAudioStream *stream) {
    return (stream != NULL && stream->alive) ? stream->channel_count : 0;
}

aaudio_format_t AAudioStream_getFormat(AAudioStream *stream) {
    return (stream != NULL && stream->alive) ? stream->format : AAUDIO_FORMAT_INVALID;
}

aaudio_performance_mode_t AAudioStream_getPerformanceMode(AAudioStream *stream) {
    return (stream != NULL && stream->alive) ? stream->performance_mode
                                             : AAUDIO_PERFORMANCE_MODE_NONE;
}

int64_t AAudioStream_getFramesWritten(AAudioStream *stream) {
    return (stream != NULL && stream->alive) ? stream->frames_written : 0;
}

aaudio_result_t AAudioStream_getTimestamp(AAudioStream *stream,
                                          clockid_t clockid,
                                          int64_t *framePosition,
                                          int64_t *timeNanoseconds) {
    g_stats.timestamp_queries++;
    if (stream == NULL || !stream->alive || framePosition == NULL || timeNanoseconds == NULL) {
        g_stats.bad_calls++;
        return AAUDIO_ERROR_NULL;
    }
    if (clockid != CLOCK_MONOTONIC) {
        g_stats.bad_calls++;
        return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    }
    if (!g_ts_valid || stream->state != AAUDIO_STREAM_STATE_STARTED) {
        return AAUDIO_ERROR_INVALID_STATE;
    }
    int64_t pos = stream->frames_written - g_ts_hw_latency_frames;
    int64_t ts_ns = g_ts_base_ns + (stream->frames_written * 1000000000LL) / 48000LL;
    *framePosition = pos;
    *timeNanoseconds = ts_ns;
    return AAUDIO_OK;
}

int fake_aaudio_pump_f32(int32_t num_frames, float *capture_interleaved_stereo) {
    if (g_active_stream == NULL || !g_active_stream->alive ||
        g_active_stream->state != AAUDIO_STREAM_STATE_STARTED ||
        g_active_stream->data_cb == NULL ||
        g_active_stream->format != AAUDIO_FORMAT_PCM_FLOAT ||
        capture_interleaved_stereo == NULL || num_frames <= 0) {
        return -1;
    }
    g_in_callback = true;
    aaudio_data_callback_result_t res = g_active_stream->data_cb(
        g_active_stream, g_active_stream->data_user_data, capture_interleaved_stereo, num_frames);
    g_in_callback = false;
    g_active_stream->frames_written += num_frames;
    g_stats.callbacks_invoked++;
    return (res == AAUDIO_CALLBACK_RESULT_CONTINUE) ? 0 : 1;
}

int fake_aaudio_pump_s16(int32_t num_frames, int16_t *capture_interleaved_stereo) {
    if (g_active_stream == NULL || !g_active_stream->alive ||
        g_active_stream->state != AAUDIO_STREAM_STATE_STARTED ||
        g_active_stream->data_cb == NULL ||
        g_active_stream->format != AAUDIO_FORMAT_PCM_I16 ||
        capture_interleaved_stereo == NULL || num_frames <= 0) {
        return -1;
    }
    g_in_callback = true;
    aaudio_data_callback_result_t res = g_active_stream->data_cb(
        g_active_stream, g_active_stream->data_user_data, capture_interleaved_stereo, num_frames);
    g_in_callback = false;
    g_active_stream->frames_written += num_frames;
    g_stats.callbacks_invoked++;
    return (res == AAUDIO_CALLBACK_RESULT_CONTINUE) ? 0 : 1;
}

int fake_aaudio_trigger_error(aaudio_result_t err) {
    if (g_active_stream == NULL || !g_active_stream->alive ||
        g_active_stream->error_cb == NULL) {
        return -1;
    }
    g_active_stream->state = (err == AAUDIO_ERROR_DISCONNECTED)
                                 ? AAUDIO_STREAM_STATE_DISCONNECTED
                                 : AAUDIO_STREAM_STATE_STOPPED;
    g_in_callback = true;
    g_active_stream->error_cb(g_active_stream, g_active_stream->error_user_data, err);
    g_in_callback = false;
    g_stats.errors_invoked++;
    return 0;
}
