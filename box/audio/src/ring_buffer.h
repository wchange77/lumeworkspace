/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Lock-free SPSC stereo float32 ring buffer with atomic CLOCK_MONOTONIC PTS
 * anchor tracking using C11 <stdatomic.h> acquire/release memory ordering.
 *
 * Ownership contract:
 *   - Producer side updates `write_pos`, `discard_before_pos` (during slot
 *     rebind under producer lock), and the 4-slot atomic PTS anchor ring, and
 *     reads `read_pos` with acquire ordering.
 *   - Consumer side (real-time audio callback) is the SOLE writer of `read_pos`,
 *     reads `discard_before_pos`, `write_pos`, and PTS anchors with acquire
 *     ordering, and never blocks or allocates.
 */

#ifndef LUME_AUDIO_RING_BUFFER_H
#define LUME_AUDIO_RING_BUFFER_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LUME_AUDIO_PTS_ANCHOR_SLOTS 4u

typedef struct LumeAudioPtsAnchorSlot {
    atomic_uint_fast64_t seq; /* Even = consistent; odd = write in progress; 0 = empty */
    atomic_uint_fast64_t frame_pos;
    atomic_uint_fast64_t pts_us;
} LumeAudioPtsAnchorSlot;

typedef struct LumeAudioPtsAnchor {
    uint64_t frame_pos;
    uint64_t pts_us; /* 0 = untimed */
} LumeAudioPtsAnchor;

typedef struct LumeAudioRingBuffer {
    float *samples; /* Interleaved stereo: capacity_frames * 2 floats */
    size_t capacity_frames;
    size_t mask;
    atomic_uint_fast64_t write_pos;
    atomic_uint_fast64_t read_pos;
    atomic_uint_fast64_t discard_before_pos;

    /* 4-slot atomic PTS anchor ring (every field is _Atomic -> TSan race-free). */
    atomic_uint_fast64_t anchor_write_idx;
    LumeAudioPtsAnchorSlot anchors[LUME_AUDIO_PTS_ANCHOR_SLOTS];
} LumeAudioRingBuffer;

bool lume_audio_is_power_of_two(size_t v);

int lume_audio_ring_init(LumeAudioRingBuffer *ring, size_t capacity_frames);
void lume_audio_ring_destroy(LumeAudioRingBuffer *ring);

/*
 * Producer-side logical flush: marks all previously written frames up to the
 * current write_pos as discarded and clears any stale PTS anchor so the
 * consumer skips old frames without racing on read_pos. Caller MUST serialize
 * with producer writes.
 */
void lume_audio_ring_mark_discard_up_to_write(LumeAudioRingBuffer *ring);

/*
 * Producer push (stereo float32) with optional CLOCK_MONOTONIC pts_us (0 = untimed).
 * Sanitizes non-finite samples to 0.0f and reports sanitized count in *sanitized_out.
 * Returns number of stereo frames written (<= frames).
 */
size_t lume_audio_ring_push_f32_pts(LumeAudioRingBuffer *ring,
                                    const float *interleaved_stereo,
                                    size_t frames,
                                    uint64_t pts_us,
                                    uint64_t *sanitized_out);

/* Producer push (stereo int16_t converted to [-1.0, 1.0] float32) with optional pts_us. */
size_t lume_audio_ring_push_s16_pts(LumeAudioRingBuffer *ring,
                                    const int16_t *interleaved_stereo,
                                    size_t frames,
                                    uint64_t pts_us);

/*
 * Consumer-side discard synchronization: advances read_pos to discard_before_pos
 * if needed and returns the current synchronized (read_pos, available_frames).
 */
void lume_audio_ring_consumer_sync(LumeAudioRingBuffer *ring,
                                   uint64_t *read_pos_out,
                                   size_t *avail_frames_out);

/* Consumer-side lock-free snapshot of latest consistent PTS anchor. */
bool lume_audio_ring_read_pts_anchor(const LumeAudioRingBuffer *ring,
                                     LumeAudioPtsAnchor *out);

/* Consumer-side lock-free peek of frame at absolute monotonic ring position `abs_pos`. */
void lume_audio_ring_peek_abs(const LumeAudioRingBuffer *ring,
                              uint64_t abs_pos,
                              float *out_l,
                              float *out_r);

/* Consumer-side release publish of updated monotonic read_pos. */
void lume_audio_ring_commit_read(LumeAudioRingBuffer *ring, uint64_t new_read_pos);

/*
 * Consumer-side discard sync + contiguous pop (stereo float32 fast path).
 * Returns number of stereo frames read (<= frames).
 */
size_t lume_audio_ring_pop_f32(LumeAudioRingBuffer *ring,
                               float *out_interleaved_stereo,
                               size_t frames);

/* Approximate readable frame count for diagnostics. */
size_t lume_audio_ring_readable_frames(const LumeAudioRingBuffer *ring);

#endif /* LUME_AUDIO_RING_BUFFER_H */
