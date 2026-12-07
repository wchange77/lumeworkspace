/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_LAF1_EGRESS_H
#define LUME_ML_LAF1_EGRESS_H

#include "lume_audio_bus.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* LAF1 audio egress: an AF_UNIX SOCK_STREAM client that writes Contract 5 PCM_S16 frames, one
 * packet each, in the layout of box/stream/include/lume_stream_audio_egress.h (32-byte little-endian
 * header {magic "LAF1", version 1, codec, channels, sample_rate, tile_id, frames, data_bytes,
 * pts_us} + payload). It runs on the audio callback thread, so it never blocks: the socket is
 * non-blocking, a packet that does not fit is dropped and counted, and a broken connection is
 * re-established lazily (at most once per LUME_ML_LAF1_RECONNECT_MS). */
#define LUME_ML_LAF1_RECONNECT_MS 500u

typedef struct LumeMlLaf1Egress LumeMlLaf1Egress;

typedef struct LumeMlLaf1Stats {
    uint64_t packets_sent;
    uint64_t packets_dropped; /* socket full, not connected, or a non-PCM frame */
    uint64_t connects;
    uint64_t broken; /* connections closed because a packet could not be written whole */
} LumeMlLaf1Stats;

/* Does not connect yet. -EINVAL for an empty path or one longer than sun_path. */
int lume_ml_laf1_create(const char *socket_path, LumeMlLaf1Egress **out);
void lume_ml_laf1_destroy(LumeMlLaf1Egress *eg);

/* LumeMlAudioFrameSinkFn-compatible. Always returns 0 for a droppable condition (audio is
 * best-effort); -EINVAL for a malformed frame. */
int lume_ml_laf1_send_frame(void *eg, const LumeAudioFrame *frame);

void lume_ml_laf1_get_stats(LumeMlLaf1Egress *eg, LumeMlLaf1Stats *out);

#ifdef __cplusplus
}
#endif

#endif /* LUME_ML_LAF1_EGRESS_H */
