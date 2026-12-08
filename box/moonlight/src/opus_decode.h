/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_OPUS_DECODE_H
#define LUME_ML_OPUS_DECODE_H

#include "lume_ml_backend.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* libopus multistream decoder built from the host's negotiated layout (Sunshine stereo: 48 kHz,
 * 2 channels, 1 stream, 1 coupled stream, mapping {0,1}). Output is interleaved S16 at 48 kHz,
 * stereo. Only a build with libopus (LUME_HAVE_OPUS) can create one; otherwise create returns
 * -ENOTSUP. */
typedef struct LumeMlOpusDecoder LumeMlOpusDecoder;

/* -EINVAL for a layout this adapter cannot play (not 48 kHz stereo, bad stream counts or mapping),
 * -ENOTSUP without libopus, -ENOMEM / -EIO if libopus refuses. */
int lume_ml_opus_decoder_create(const LumeMlOpusConfig *cfg, LumeMlOpusDecoder **out);
void lume_ml_opus_decoder_destroy(LumeMlOpusDecoder *dec);

/* LumeMlOpusDecodeFn-compatible: decodes one packet, returns the number of stereo frames written
 * to pcm_out (<= max_frames) or a negative errno. Call from one thread at a time. */
int lume_ml_opus_decode(void *dec, const uint8_t *data, size_t len, int16_t *pcm_out, size_t max_frames);

#ifdef __cplusplus
}
#endif

#endif /* LUME_ML_OPUS_DECODE_H */
