/* SPDX-License-Identifier: GPL-3.0-only */
/* Controls and telemetry inspection for the fake AAudio test harness. */

#ifndef LUME_FAKE_AAUDIO_H
#define LUME_FAKE_AAUDIO_H

#include <aaudio/AAudio.h>

#include <stdbool.h>
#include <stdint.h>

typedef struct FakeAAudioStats {
    int64_t builders_live;
    int64_t streams_live;
    uint64_t opens_total;
    uint64_t starts_total;
    uint64_t stops_total;
    uint64_t closes_total;
    uint64_t callbacks_invoked;
    uint64_t errors_invoked;
    uint64_t timestamp_queries;
    uint64_t bad_calls; /* Illegal stop/close inside callback, double close, etc. */

    /* Last opened stream configuration captured from AAudioStreamBuilder. */
    aaudio_direction_t last_direction;
    int32_t last_sample_rate;
    int32_t last_channel_count;
    aaudio_format_t last_format;
    aaudio_sharing_mode_t last_sharing_mode;
    aaudio_performance_mode_t last_performance_mode;
    aaudio_usage_t last_usage;
    aaudio_content_type_t last_content_type;
    int32_t last_frames_per_callback;
    int32_t last_buffer_size_frames;
} FakeAAudioStats;

void fake_aaudio_reset(void);
void fake_aaudio_get_stats(FakeAAudioStats *out);

/* Fault / behavior controls. */
void fake_aaudio_fail_next_open(aaudio_result_t err);
void fake_aaudio_fail_next_start_wait(aaudio_result_t wait_rc, aaudio_stream_state_t state_after_start);
void fake_aaudio_set_forced_format(aaudio_format_t fmt); /* AAUDIO_FORMAT_UNSPECIFIED = honor builder */
void fake_aaudio_set_xrun_count(int32_t xruns);
/*
 * Configure deterministic CLOCK_MONOTONIC timestamps returned by
 * AAudioStream_getTimestamp(). When valid == true, frame 0 is presented at
 * base_present_ns + hw_latency_frames * (1e9 / 48000), advancing monotonically
 * with frames_written.
 */
void fake_aaudio_set_timestamp(bool valid, int64_t base_time_ns, int64_t hw_latency_frames);

/* Deterministic callback triggers on the currently open stream. */
int fake_aaudio_pump_f32(int32_t num_frames, float *capture_interleaved_stereo);
int fake_aaudio_pump_s16(int32_t num_frames, int16_t *capture_interleaved_stereo);
int fake_aaudio_trigger_error(aaudio_result_t err);

#endif /* LUME_FAKE_AAUDIO_H */
