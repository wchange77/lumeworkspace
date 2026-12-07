/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "opus_decode.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#ifdef LUME_HAVE_OPUS
#include <opus_multistream.h>

struct LumeMlOpusDecoder {
    OpusMSDecoder *dec;
    uint32_t channels;
};

int lume_ml_opus_decoder_create(const LumeMlOpusConfig *cfg, LumeMlOpusDecoder **out) {
    if (!cfg || !out) return -EINVAL;
    *out = NULL;
    /* The audio bus takes 48 kHz stereo only; a surround layout is a configuration error, not
     * something to downmix silently. */
    if (cfg->sample_rate_hz != 48000u || cfg->channels != 2u) return -EINVAL;
    if (cfg->streams < 1u || cfg->streams > 2u || cfg->coupled_streams > cfg->streams) return -EINVAL;
    if (cfg->streams + cfg->coupled_streams != cfg->channels) return -EINVAL;
    unsigned char mapping[2];
    for (size_t i = 0u; i < 2u; i++) {
        if (cfg->mapping[i] >= cfg->streams + cfg->coupled_streams) return -EINVAL;
        mapping[i] = (unsigned char)cfg->mapping[i];
    }

    LumeMlOpusDecoder *d = (LumeMlOpusDecoder *)calloc(1u, sizeof(*d));
    if (!d) return -ENOMEM;
    int err = OPUS_OK;
    d->dec = opus_multistream_decoder_create(48000, 2, (int)cfg->streams, (int)cfg->coupled_streams,
                                             mapping, &err);
    if (!d->dec || err != OPUS_OK) {
        free(d);
        return (err == OPUS_ALLOC_FAIL) ? -ENOMEM : -EIO;
    }
    d->channels = 2u;
    *out = d;
    return 0;
}

void lume_ml_opus_decoder_destroy(LumeMlOpusDecoder *dec) {
    if (!dec) return;
    if (dec->dec) opus_multistream_decoder_destroy(dec->dec);
    free(dec);
}

int lume_ml_opus_decode(void *ctx, const uint8_t *data, size_t len, int16_t *pcm_out, size_t max_frames) {
    LumeMlOpusDecoder *d = (LumeMlOpusDecoder *)ctx;
    if (!d || !d->dec || !data || len == 0u || len > 0x7FFFFFFFu || !pcm_out || max_frames == 0u ||
        max_frames > 0x7FFFFFFFu) {
        return -EINVAL;
    }
    int n = opus_multistream_decode(d->dec, data, (opus_int32)len, pcm_out, (int)max_frames, 0);
    if (n < 0) return (n == OPUS_BUFFER_TOO_SMALL) ? -ENOSPC : -EBADMSG;
    return n;
}

#else /* !LUME_HAVE_OPUS */

int lume_ml_opus_decoder_create(const LumeMlOpusConfig *cfg, LumeMlOpusDecoder **out) {
    (void)cfg;
    if (out) *out = NULL;
    return -ENOTSUP;
}

void lume_ml_opus_decoder_destroy(LumeMlOpusDecoder *dec) {
    (void)dec;
}

int lume_ml_opus_decode(void *dec, const uint8_t *data, size_t len, int16_t *pcm_out, size_t max_frames) {
    (void)dec; (void)data; (void)len; (void)pcm_out; (void)max_frames;
    return -ENOTSUP;
}

#endif
