/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * "LAF1" local audio ingress for box/audio (Contract 5 transport).
 *
 * Ingress adapters run in their own processes (box/airplay today) and write
 * LAF1 packets to an AF_UNIX SOCK_STREAM socket: a 32-byte little-endian
 * header followed by interleaved 48 kHz stereo PCM.
 *
 *   offset  0  u32 magic "LAF1" (0x3146414C)
 *   offset  4  u16 version (1)
 *   offset  6  u8  codec (LUME_AUDIO_CODEC_PCM_F32 or LUME_AUDIO_CODEC_PCM_S16)
 *   offset  7  u8  channels (2)
 *   offset  8  u32 sample_rate_hz (48000)
 *   offset 12  u32 tile_id
 *   offset 16  u32 frames (1 .. LUME_AUDIO_LAF1_MAX_FRAMES)
 *   offset 20  u32 data_bytes (frames * 2 * sample size)
 *   offset 24  u64 pts_us (CLOCK_MONOTONIC microseconds, 0 = untimed)
 *
 * One ingress serves one tile: it listens on its own socket path and pushes
 * every valid packet into a LumeAudioBus on its own thread (the tile's single
 * producer). Fail-closed: a packet that does not decode, or names another
 * tile, closes that connection. A peer running as another user is refused.
 * A newer connection replaces the current one, so a restarted adapter never
 * waits behind its dead predecessor.
 */

#ifndef LUME_AUDIO_LAF1_H
#define LUME_AUDIO_LAF1_H

#include "lume_audio_bus.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_AUDIO_LAF1_MAGIC       0x3146414Cu
#define LUME_AUDIO_LAF1_VERSION     1u
#define LUME_AUDIO_LAF1_HEADER_SIZE 32u
#define LUME_AUDIO_LAF1_MAX_FRAMES  8192u

typedef struct LumeAudioLaf1Header {
    uint32_t magic;
    uint16_t version;
    uint8_t codec;
    uint8_t channels;
    uint32_t sample_rate_hz;
    uint32_t tile_id;
    uint32_t frames;
    uint32_t data_bytes;
    uint64_t pts_us;
} LumeAudioLaf1Header;

typedef struct LumeAudioLaf1IngressStats {
    uint64_t connections_accepted;
    uint64_t connections_refused; /* peer ran as another user */
    uint64_t packets_pushed;
    uint64_t packets_rejected;    /* each one closed its connection */
    uint64_t frames_pushed;
    uint64_t frames_dropped;      /* ring full or tile not attached */
} LumeAudioLaf1IngressStats;

typedef struct LumeAudioLaf1Ingress LumeAudioLaf1Ingress;

/*
 * Decodes and validates one header. Returns 0, or LUME_AUDIO_ERR_INVALID for
 * any value outside the layout above (OPUS included: the bus cannot take it).
 */
int lume_audio_laf1_decode_header(const uint8_t in[LUME_AUDIO_LAF1_HEADER_SIZE],
                                  LumeAudioLaf1Header *out);

/*
 * Listens on `socket_path` (created mode 0600) for packets of `tile_id` and
 * pushes them into `bus`. The caller attaches the tile. A stale socket left at
 * the path is replaced; any other file there fails with LUME_AUDIO_ERR_EXISTS
 * and is left alone. `bus` must outlive the ingress.
 */
int lume_audio_laf1_ingress_create(LumeAudioBus *bus, const char *socket_path,
                                   uint32_t tile_id, LumeAudioLaf1Ingress **out);

/* Stops the thread, closes the connection and removes the socket path. */
void lume_audio_laf1_ingress_destroy(LumeAudioLaf1Ingress *ingress);

void lume_audio_laf1_ingress_get_stats(const LumeAudioLaf1Ingress *ingress,
                                       LumeAudioLaf1IngressStats *out);

#ifdef __cplusplus
}
#endif

#endif /* LUME_AUDIO_LAF1_H */
