/* SPDX-License-Identifier: GPL-3.0-only */

#include "ring_buffer.h"
#include "lume_audio_bus.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Guard extreme finite inputs so 6-tile summation never overflows float32 to Inf. */
#define LUME_AUDIO_MAX_SAMPLE_MAGNITUDE 1000.0f

bool lume_audio_is_power_of_two(size_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

static inline float sanitize_input_sample(float s, uint64_t *sanitized_count) {
    if (!isfinite(s)) {
        (*sanitized_count)++;
        return 0.0f;
    }
    if (s > LUME_AUDIO_MAX_SAMPLE_MAGNITUDE) {
        return LUME_AUDIO_MAX_SAMPLE_MAGNITUDE;
    }
    if (s < -LUME_AUDIO_MAX_SAMPLE_MAGNITUDE) {
        return -LUME_AUDIO_MAX_SAMPLE_MAGNITUDE;
    }
    return s;
}

static void publish_pts_anchor(LumeAudioRingBuffer *ring, uint64_t frame_pos, uint64_t pts_us) {
    uint64_t next_idx = atomic_load_explicit(&ring->anchor_write_idx, memory_order_relaxed) + 1u;
    size_t slot_i = (size_t)((next_idx - 1u) & (LUME_AUDIO_PTS_ANCHOR_SLOTS - 1u));
    LumeAudioPtsAnchorSlot *slot = &ring->anchors[slot_i];

    uint64_t s = atomic_load_explicit(&slot->seq, memory_order_relaxed);
    atomic_store_explicit(&slot->seq, s + 1u, memory_order_relaxed); /* odd = write in progress */
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&slot->frame_pos, frame_pos, memory_order_relaxed);
    atomic_store_explicit(&slot->pts_us, pts_us, memory_order_relaxed);
    atomic_store_explicit(&slot->seq, s + 2u, memory_order_release); /* even = consistent */
    atomic_store_explicit(&ring->anchor_write_idx, next_idx, memory_order_release);
}

int lume_audio_ring_init(LumeAudioRingBuffer *ring, size_t capacity_frames) {
    if (ring == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    if (!lume_audio_is_power_of_two(capacity_frames) ||
        capacity_frames < LUME_AUDIO_MIN_RING_FRAMES ||
        capacity_frames > LUME_AUDIO_MAX_RING_FRAMES) {
        return LUME_AUDIO_ERR_INVALID;
    }

    size_t total_samples = capacity_frames * LUME_AUDIO_CHANNELS;
    float *buf = (float *)calloc(total_samples, sizeof(float));
    if (buf == NULL) {
        return LUME_AUDIO_ERR_NOMEM;
    }

    ring->samples = buf;
    ring->capacity_frames = capacity_frames;
    ring->mask = capacity_frames - 1u;
    atomic_init(&ring->write_pos, 0u);
    atomic_init(&ring->read_pos, 0u);
    atomic_init(&ring->discard_before_pos, 0u);
    atomic_init(&ring->anchor_write_idx, 0u);
    for (size_t i = 0u; i < LUME_AUDIO_PTS_ANCHOR_SLOTS; i++) {
        atomic_init(&ring->anchors[i].seq, 0u);
        atomic_init(&ring->anchors[i].frame_pos, 0u);
        atomic_init(&ring->anchors[i].pts_us, 0u);
    }
    return LUME_AUDIO_OK;
}

void lume_audio_ring_destroy(LumeAudioRingBuffer *ring) {
    if (ring == NULL) {
        return;
    }
    free(ring->samples);
    ring->samples = NULL;
    ring->capacity_frames = 0u;
    ring->mask = 0u;
}

void lume_audio_ring_mark_discard_up_to_write(LumeAudioRingBuffer *ring) {
    uint64_t w = atomic_load_explicit(&ring->write_pos, memory_order_relaxed);
    publish_pts_anchor(ring, w, 0u);
    atomic_store_explicit(&ring->discard_before_pos, w, memory_order_release);
}

size_t lume_audio_ring_push_f32_pts(LumeAudioRingBuffer *ring,
                                    const float *interleaved_stereo,
                                    size_t frames,
                                    uint64_t pts_us,
                                    uint64_t *sanitized_out) {
    uint64_t sanitized = 0u;
    if (sanitized_out != NULL) {
        *sanitized_out = 0u;
    }
    if (ring == NULL || ring->samples == NULL || interleaved_stereo == NULL || frames == 0u) {
        return 0u;
    }

    uint64_t w = atomic_load_explicit(&ring->write_pos, memory_order_relaxed);
    uint64_t r = atomic_load_explicit(&ring->read_pos, memory_order_acquire);
    uint64_t used = w - r;
    if (used >= ring->capacity_frames) {
        return 0u;
    }

    size_t avail = (size_t)(ring->capacity_frames - used);
    size_t to_write = frames < avail ? frames : avail;

    size_t start_idx = (size_t)(w & ring->mask);
    size_t first_chunk = ring->capacity_frames - start_idx;
    if (first_chunk > to_write) {
        first_chunk = to_write;
    }
    size_t second_chunk = to_write - first_chunk;

    float *dst0 = ring->samples + (start_idx * LUME_AUDIO_CHANNELS);
    size_t first_samples = first_chunk * LUME_AUDIO_CHANNELS;
    for (size_t i = 0u; i < first_samples; i++) {
        dst0[i] = sanitize_input_sample(interleaved_stereo[i], &sanitized);
    }

    if (second_chunk > 0u) {
        float *dst1 = ring->samples;
        const float *src1 = interleaved_stereo + first_samples;
        size_t second_samples = second_chunk * LUME_AUDIO_CHANNELS;
        for (size_t i = 0u; i < second_samples; i++) {
            dst1[i] = sanitize_input_sample(src1[i], &sanitized);
        }
    }

    if (pts_us > 0u && to_write > 0u) {
        publish_pts_anchor(ring, w, pts_us);
    }

    atomic_store_explicit(&ring->write_pos, w + to_write, memory_order_release);
    if (sanitized_out != NULL) {
        *sanitized_out = sanitized;
    }
    return to_write;
}

size_t lume_audio_ring_push_s16_pts(LumeAudioRingBuffer *ring,
                                    const int16_t *interleaved_stereo,
                                    size_t frames,
                                    uint64_t pts_us) {
    if (ring == NULL || ring->samples == NULL || interleaved_stereo == NULL || frames == 0u) {
        return 0u;
    }

    uint64_t w = atomic_load_explicit(&ring->write_pos, memory_order_relaxed);
    uint64_t r = atomic_load_explicit(&ring->read_pos, memory_order_acquire);
    uint64_t used = w - r;
    if (used >= ring->capacity_frames) {
        return 0u;
    }

    size_t avail = (size_t)(ring->capacity_frames - used);
    size_t to_write = frames < avail ? frames : avail;

    size_t start_idx = (size_t)(w & ring->mask);
    size_t first_chunk = ring->capacity_frames - start_idx;
    if (first_chunk > to_write) {
        first_chunk = to_write;
    }
    size_t second_chunk = to_write - first_chunk;

    const float inv_scale = 1.0f / 32768.0f;
    float *dst0 = ring->samples + (start_idx * LUME_AUDIO_CHANNELS);
    size_t first_samples = first_chunk * LUME_AUDIO_CHANNELS;
    for (size_t i = 0u; i < first_samples; i++) {
        dst0[i] = (float)interleaved_stereo[i] * inv_scale;
    }

    if (second_chunk > 0u) {
        float *dst1 = ring->samples;
        const int16_t *src1 = interleaved_stereo + first_samples;
        size_t second_samples = second_chunk * LUME_AUDIO_CHANNELS;
        for (size_t i = 0u; i < second_samples; i++) {
            dst1[i] = (float)src1[i] * inv_scale;
        }
    }

    if (pts_us > 0u && to_write > 0u) {
        publish_pts_anchor(ring, w, pts_us);
    }

    atomic_store_explicit(&ring->write_pos, w + to_write, memory_order_release);
    return to_write;
}

void lume_audio_ring_consumer_sync(LumeAudioRingBuffer *ring,
                                   uint64_t *read_pos_out,
                                   size_t *avail_frames_out) {
    if (ring == NULL || ring->samples == NULL) {
        if (read_pos_out != NULL) {
            *read_pos_out = 0u;
        }
        if (avail_frames_out != NULL) {
            *avail_frames_out = 0u;
        }
        return;
    }

    /*
     * Load discard_before_pos BEFORE write_pos (both acquire) so write_pos is
     * guaranteed >= discard_before_pos whenever discard_before_pos was published
     * from a previously stored write_pos.
     */
    uint64_t disc = atomic_load_explicit(&ring->discard_before_pos, memory_order_acquire);
    uint64_t w = atomic_load_explicit(&ring->write_pos, memory_order_acquire);
    if (disc > w) {
        disc = w;
    }

    uint64_t r = atomic_load_explicit(&ring->read_pos, memory_order_relaxed);
    if (r < disc) {
        r = disc;
        atomic_store_explicit(&ring->read_pos, r, memory_order_release);
    }

    uint64_t avail = (w >= r) ? (w - r) : 0u;
    if (avail > ring->capacity_frames) {
        avail = ring->capacity_frames;
    }
    if (read_pos_out != NULL) {
        *read_pos_out = r;
    }
    if (avail_frames_out != NULL) {
        *avail_frames_out = (size_t)avail;
    }
}

bool lume_audio_ring_read_pts_anchor(const LumeAudioRingBuffer *ring,
                                     LumeAudioPtsAnchor *out) {
    if (ring == NULL || out == NULL) {
        return false;
    }
    out->frame_pos = 0u;
    out->pts_us = 0u;

    for (int attempt = 0; attempt < 4; attempt++) {
        uint64_t idx = atomic_load_explicit(&ring->anchor_write_idx, memory_order_acquire);
        if (idx == 0u) {
            return false;
        }
        size_t slot_i = (size_t)((idx - 1u) & (LUME_AUDIO_PTS_ANCHOR_SLOTS - 1u));
        const LumeAudioPtsAnchorSlot *slot = &ring->anchors[slot_i];
        uint64_t s1 = atomic_load_explicit(&slot->seq, memory_order_acquire);
        if ((s1 & 1u) != 0u || s1 == 0u) {
            continue;
        }
        uint64_t fp = atomic_load_explicit(&slot->frame_pos, memory_order_relaxed);
        uint64_t pu = atomic_load_explicit(&slot->pts_us, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        uint64_t s2 = atomic_load_explicit(&slot->seq, memory_order_relaxed);
        if (s1 == s2) {
            out->frame_pos = fp;
            out->pts_us = pu;
            return pu > 0u;
        }
    }
    return false;
}

void lume_audio_ring_peek_abs(const LumeAudioRingBuffer *ring,
                              uint64_t abs_pos,
                              float *out_l,
                              float *out_r) {
    size_t idx = (size_t)(abs_pos & ring->mask);
    *out_l = ring->samples[idx * LUME_AUDIO_CHANNELS];
    *out_r = ring->samples[idx * LUME_AUDIO_CHANNELS + 1u];
}

void lume_audio_ring_commit_read(LumeAudioRingBuffer *ring, uint64_t new_read_pos) {
    atomic_store_explicit(&ring->read_pos, new_read_pos, memory_order_release);
}

size_t lume_audio_ring_pop_f32(LumeAudioRingBuffer *ring,
                               float *out_interleaved_stereo,
                               size_t frames) {
    if (ring == NULL || ring->samples == NULL || frames == 0u) {
        return 0u;
    }

    uint64_t r = 0u;
    size_t avail = 0u;
    lume_audio_ring_consumer_sync(ring, &r, &avail);
    size_t to_read = frames < avail ? frames : avail;

    if (to_read > 0u && out_interleaved_stereo != NULL) {
        size_t start_idx = (size_t)(r & ring->mask);
        size_t first_chunk = ring->capacity_frames - start_idx;
        if (first_chunk > to_read) {
            first_chunk = to_read;
        }
        size_t second_chunk = to_read - first_chunk;

        const float *src0 = ring->samples + (start_idx * LUME_AUDIO_CHANNELS);
        size_t first_samples = first_chunk * LUME_AUDIO_CHANNELS;
        memcpy(out_interleaved_stereo, src0, first_samples * sizeof(float));

        if (second_chunk > 0u) {
            memcpy(out_interleaved_stereo + first_samples,
                   ring->samples,
                   second_chunk * LUME_AUDIO_CHANNELS * sizeof(float));
        }
    }

    atomic_store_explicit(&ring->read_pos, r + to_read, memory_order_release);
    return to_read;
}

size_t lume_audio_ring_readable_frames(const LumeAudioRingBuffer *ring) {
    if (ring == NULL || ring->samples == NULL) {
        return 0u;
    }
    uint64_t disc = atomic_load_explicit(&ring->discard_before_pos, memory_order_acquire);
    uint64_t w = atomic_load_explicit(&ring->write_pos, memory_order_acquire);
    uint64_t r = atomic_load_explicit(&ring->read_pos, memory_order_acquire);
    if (r < disc) {
        r = disc;
    }
    if (w <= r) {
        return 0u;
    }
    uint64_t diff = w - r;
    if (diff > ring->capacity_frames) {
        return ring->capacity_frames;
    }
    return (size_t)diff;
}
