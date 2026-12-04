/* SPDX-License-Identifier: GPL-3.0-only */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "airplay_audio.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__) || defined(__ANDROID__)
#include <dlfcn.h>
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* ---- Little-Endian Helpers ---- */

static inline void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void put_le64(uint8_t *p, uint64_t v) {
    put_le32(p, (uint32_t)(v & 0xffffffffu));
    put_le32(p + 4, (uint32_t)(v >> 32));
}

static inline uint16_t get_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t get_le64(const uint8_t *p) {
    return (uint64_t)get_le32(p) | ((uint64_t)get_le32(p + 4) << 32);
}

static uint64_t audio_mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
}

static uint64_t audio_realtime_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
}

static uint64_t audio_mono_ms(void) {
    return audio_mono_us() / 1000ull;
}

/* ---- LAF1 Header Encode / Decode ---- */

bool lume_laf1_encode_header(uint8_t out[LUME_LAF1_HEADER_SIZE], const lume_laf1_header_t *hdr) {
    if (!out || !hdr) return false;
    if (hdr->magic != LUME_LAF1_MAGIC || hdr->version != LUME_LAF1_VERSION) return false;
    if (hdr->tile_id == 0u || hdr->channels != LUME_AIRPLAY_AUDIO_OUT_CHANNELS ||
        hdr->sample_rate_hz != LUME_AIRPLAY_AUDIO_OUT_RATE) {
        return false;
    }
    if (hdr->codec < 1u || hdr->codec > 3u) return false;
    if (hdr->frames > LUME_AIRPLAY_AUDIO_MAX_FRAMES) return false;
    if (hdr->codec == LUME_AIRPLAY_AUDIO_CODEC_PCM_S16) {
        if ((uint64_t)hdr->frames * (uint64_t)hdr->channels * 2ull != (uint64_t)hdr->data_bytes) {
            return false;
        }
    }
    put_le32(out + 0, hdr->magic);
    put_le16(out + 4, hdr->version);
    out[6] = hdr->codec;
    out[7] = hdr->channels;
    put_le32(out + 8, hdr->sample_rate_hz);
    put_le32(out + 12, hdr->tile_id);
    put_le32(out + 16, hdr->frames);
    put_le32(out + 20, hdr->data_bytes);
    put_le64(out + 24, hdr->pts_us);
    return true;
}

bool lume_laf1_decode_header(const uint8_t in[LUME_LAF1_HEADER_SIZE], lume_laf1_header_t *out) {
    if (!in || !out) return false;
    lume_laf1_header_t h;
    h.magic = get_le32(in + 0);
    h.version = get_le16(in + 4);
    h.codec = in[6];
    h.channels = in[7];
    h.sample_rate_hz = get_le32(in + 8);
    h.tile_id = get_le32(in + 12);
    h.frames = get_le32(in + 16);
    h.data_bytes = get_le32(in + 20);
    h.pts_us = get_le64(in + 24);

    if (h.magic != LUME_LAF1_MAGIC || h.version != LUME_LAF1_VERSION) return false;
    if (h.tile_id == 0u || h.channels != LUME_AIRPLAY_AUDIO_OUT_CHANNELS ||
        h.sample_rate_hz != LUME_AIRPLAY_AUDIO_OUT_RATE) {
        return false;
    }
    if (h.codec < 1u || h.codec > 3u) return false;
    if (h.frames > LUME_AIRPLAY_AUDIO_MAX_FRAMES) return false;
    if (h.codec == LUME_AIRPLAY_AUDIO_CODEC_PCM_S16) {
        if ((uint64_t)h.frames * (uint64_t)h.channels * 2ull != (uint64_t)h.data_bytes) {
            return false;
        }
    }
    *out = h;
    return true;
}

/* ---- Timestamp, Volume & Format Helpers ---- */

uint64_t lume_airplay_ntp_to_monotonic_us_at(
    uint64_t ntp_time_local_ns,
    uint64_t now_realtime_us,
    uint64_t now_monotonic_us
) {
    if (ntp_time_local_ns == 0ull) {
        return now_monotonic_us;
    }
    uint64_t ntp_us = ntp_time_local_ns / 1000ull;
    int64_t delta = (int64_t)ntp_us - (int64_t)now_realtime_us;
    /* Guard against wall-clock jumps or uninitialized NTP sync (> +-10 seconds). */
    if (delta >= -10000000ll && delta <= 10000000ll) {
        int64_t mapped = (int64_t)now_monotonic_us + delta;
        if (mapped > 0) {
            return (uint64_t)mapped;
        }
    }
    return now_monotonic_us;
}

uint64_t lume_airplay_ntp_to_monotonic_us(uint64_t ntp_time_local_ns) {
    uint64_t mono = audio_mono_us();
    if (ntp_time_local_ns == 0ull) {
        return mono;
    }
    return lume_airplay_ntp_to_monotonic_us_at(ntp_time_local_ns, audio_realtime_us(), mono);
}

float lume_airplay_raop_db_to_gain(float volume_db) {
    if (!isfinite(volume_db) || volume_db <= -144.0f) {
        return 0.0f;
    }
    if (volume_db >= 0.0f) {
        return 1.0f;
    }
    if (volume_db < -60.0f) {
        return 0.0f;
    }
    double g = pow(10.0, (double)volume_db / 20.0);
    if (g < 0.0) g = 0.0;
    if (g > 1.0) g = 1.0;
    return (float)g;
}

uint32_t lume_airplay_sample_rate_from_audio_format(uint64_t audio_format) {
    /* AirPlay 2 audioFormat bitmask (48 kHz flags: PCM 0x100000, ALAC 0x200000,
     * AAC-LC 0x800000, AAC-ELD 0x2000000, 48kHz 24-bit variants). */
    static const uint64_t kRate48kMask =
        (1ull << 20) | (1ull << 21) | (1ull << 23) | (1ull << 25) |
        (1ull << 26) | (1ull << 27) | (1ull << 29) | (1ull << 30);
    if (audio_format != 0ull && (audio_format & kRate48kMask) != 0ull) {
        return 48000u;
    }
    return 44100u;
}

/* ---- Clean-Room Spec-Based C11 ALAC Decoder ---- */

typedef struct {
    const uint8_t *buf;
    size_t bit_len;
    size_t bit_pos;
} alac_bits_t;

static inline size_t alac_bits_rem(const alac_bits_t *b) {
    return (b->bit_pos <= b->bit_len) ? (b->bit_len - b->bit_pos) : 0u;
}

static bool alac_read_bits(alac_bits_t *b, unsigned int n, uint32_t *out) {
    if (n == 0u) {
        *out = 0u;
        return true;
    }
    if (n > 32u || alac_bits_rem(b) < n) {
        return false;
    }
    uint32_t val = 0u;
    unsigned int rem = n;
    while (rem > 0u) {
        size_t byte_idx = b->bit_pos >> 3;
        unsigned int bit_off = (unsigned int)(b->bit_pos & 7u);
        unsigned int avail = 8u - bit_off;
        unsigned int take = (rem < avail) ? rem : avail;
        uint32_t mask = (take == 8u) ? 0xffu : ((1u << take) - 1u);
        uint32_t chunk = ((uint32_t)b->buf[byte_idx] >> (avail - take)) & mask;
        val = (val << take) | chunk;
        b->bit_pos += take;
        rem -= take;
    }
    *out = val;
    return true;
}

static inline uint32_t alac_clz32(uint32_t x) {
    if (x == 0u) return 32u;
    uint32_t n = 0u;
    if ((x & 0xFFFF0000u) == 0u) { n += 16u; x <<= 16; }
    if ((x & 0xFF000000u) == 0u) { n += 8u;  x <<= 8;  }
    if ((x & 0xF0000000u) == 0u) { n += 4u;  x <<= 4;  }
    if ((x & 0xC0000000u) == 0u) { n += 2u;  x <<= 2;  }
    if ((x & 0x80000000u) == 0u) { n += 1u; }
    return n;
}

static inline uint32_t alac_lg3a(uint32_t x) {
    return 31u - alac_clz32(x + 3u);
}

static inline int32_t alac_sign_extend(uint32_t v, unsigned int bits) {
    if (bits >= 32u) return (int32_t)v;
    uint32_t mask = (1u << bits) - 1u;
    uint32_t sign = 1u << (bits - 1u);
    v &= mask;
    return (int32_t)((v ^ sign) - sign);
}

static inline int64_t alac_ashr64(int64_t v, unsigned int shift) {
    if (shift == 0u) return v;
    if (shift >= 63u) return v < 0 ? -1 : 0;
    if (v >= 0) return v >> shift;
    return -(((-v - 1) >> shift) + 1);
}

static bool alac_dyn_get(alac_bits_t *b, uint32_t k, unsigned int escape_bits, uint32_t *out) {
    /* Count unary leading 1-bits up to max_prefix = 9. */
    uint32_t prefix = 0u;
    while (prefix < 9u) {
        uint32_t bit = 0u;
        if (!alac_read_bits(b, 1u, &bit)) return false;
        if (bit == 0u) break;
        prefix++;
    }
    if (prefix >= 9u) {
        /* Escape: read raw escape_bits directly. */
        return alac_read_bits(b, escape_bits, out);
    }
    if (k <= 1u) {
        *out = prefix;
        return true;
    }
    uint32_t m = (1u << k) - 1u;
    uint32_t rem = 0u;
    if (!alac_read_bits(b, k - 1u, &rem)) return false;
    if (rem > 0u) {
        uint32_t lsb = 0u;
        if (!alac_read_bits(b, 1u, &lsb)) return false;
        rem = ((rem << 1) | lsb) - 1u;
    }
    *out = prefix * m + rem;
    return true;
}

static bool alac_dyn_decomp(
    alac_bits_t *b,
    int32_t *out_res,
    uint32_t num_samples,
    unsigned int chan_bits,
    uint32_t pb_local,
    uint32_t kb
) {
    uint32_t mb = 10u; /* Standard ALAC MB0 = 10 initial Rice history. */
    uint32_t zmode = 0u;
    uint32_t c = 0u;

    while (c < num_samples) {
        uint32_t k = alac_lg3a(mb >> 9);
        if (k > kb) k = kb;

        uint32_t val = 0u;
        if (!alac_dyn_get(b, k, chan_bits, &val)) {
            return false;
        }
        uint32_t n = val + zmode;
        zmode = 0u;

        /* Zigzag decode to signed residual. */
        int32_t res = (n & 1u) ? -(int32_t)((n + 1u) >> 1) : (int32_t)(n >> 1);
        out_res[c++] = res;

        /* Adaptive history update. */
        if (n > 0xFFFFu) {
            mb = 0xFFFFu;
        } else {
            mb = mb + pb_local * n - ((mb * pb_local) >> 9);
        }

        /* Zero-run mode when history drops below 128 (QB >> 2). */
        if ((mb << 2) < 512u && c < num_samples) {
            uint32_t k_run = alac_clz32(mb) - 24u + ((mb + 16u) >> 6);
            if (k_run > 16u) k_run = 16u;
            uint32_t run = 0u;
            if (!alac_dyn_get(b, k_run, 16u, &run)) {
                return false;
            }
            if (run > num_samples - c) {
                return false;
            }
            for (uint32_t r = 0u; r < run; r++) {
                out_res[c++] = 0;
            }
            if (run < 0xFFFFu) {
                zmode = 1u;
            }
            mb = 0u;
        }
    }
    return true;
}

static void alac_unpc_block(
    const int32_t *res,
    int32_t *out,
    uint32_t num_samples,
    int16_t *coefs,
    unsigned int num_coefs,
    unsigned int chan_bits,
    unsigned int den_shift
) {
    if (num_samples == 0u) return;
    if (num_coefs == 0u) {
        for (uint32_t i = 0u; i < num_samples; i++) {
            out[i] = alac_sign_extend((uint32_t)res[i], chan_bits);
        }
        return;
    }
    if (num_coefs == 31u) {
        out[0] = alac_sign_extend((uint32_t)res[0], chan_bits);
        for (uint32_t i = 1u; i < num_samples; i++) {
            out[i] = alac_sign_extend((uint32_t)out[i - 1u] + (uint32_t)res[i], chan_bits);
        }
        return;
    }

    uint32_t warmup = (uint32_t)num_coefs + 1u;
    if (warmup > num_samples) warmup = num_samples;
    out[0] = alac_sign_extend((uint32_t)res[0], chan_bits);
    for (uint32_t i = 1u; i < warmup; i++) {
        out[i] = alac_sign_extend((uint32_t)out[i - 1u] + (uint32_t)res[i], chan_bits);
    }

    int64_t den_half = (den_shift > 0u) ? ((int64_t)1 << (den_shift - 1u)) : 0;
    for (uint32_t i = warmup; i < num_samples; i++) {
        int32_t top = out[i - num_coefs - 1u];
        int64_t sum = den_half;
        for (unsigned int j = 0u; j < num_coefs; j++) {
            int64_t diff = (int64_t)out[i - 1u - j] - (int64_t)top;
            sum += diff * (int64_t)coefs[j];
        }
        int32_t err = res[i];
        int32_t pred = (int32_t)alac_ashr64(sum, den_shift);
        out[i] = alac_sign_extend((uint32_t)err + (uint32_t)top + (uint32_t)pred, chan_bits);

        if (err > 0) {
            for (unsigned int j = 0u; j < num_coefs && err > 0; j++) {
                int32_t d = top - out[i - 1u - (num_coefs - 1u - j)];
                int32_t sgn = (d > 0) ? 1 : ((d < 0) ? -1 : 0);
                coefs[num_coefs - 1u - j] = (int16_t)(coefs[num_coefs - 1u - j] - sgn);
                if (d != 0) {
                    int64_t abs_d = (d < 0) ? -(int64_t)d : (int64_t)d;
                    int64_t step = (abs_d >> den_shift) * (int64_t)(j + 1u);
                    err = (step >= err) ? 0 : (int32_t)((int64_t)err - step);
                }
            }
        } else if (err < 0) {
            for (unsigned int j = 0u; j < num_coefs && err < 0; j++) {
                int32_t d = top - out[i - 1u - (num_coefs - 1u - j)];
                int32_t sgn = (d > 0) ? 1 : ((d < 0) ? -1 : 0);
                coefs[num_coefs - 1u - j] = (int16_t)(coefs[num_coefs - 1u - j] + sgn);
                if (d != 0) {
                    int64_t neg_abs_d = (d < 0) ? (int64_t)d : -(int64_t)d;
                    int64_t step = -alac_ashr64(neg_abs_d, den_shift) * (int64_t)(j + 1u);
                    err = (step >= -(int64_t)err) ? 0 : (int32_t)((int64_t)err + step);
                }
            }
        }
    }
}

int lume_airplay_alac_decode(
    const uint8_t *in_data,
    size_t in_len,
    uint16_t default_spf,
    int16_t *out_stereo_s16,
    size_t max_out_frames
) {
    if (!in_data || in_len < 3u || !out_stereo_s16 || max_out_frames == 0u) {
        return -1;
    }
    if (in_len > (size_t)SIZE_MAX / 8u) {
        return -1;
    }

    alac_bits_t bits;
    bits.buf = in_data;
    bits.bit_len = in_len * 8u;
    bits.bit_pos = 0u;

    uint32_t tag = 0u, inst = 0u, unused = 0u, has_size = 0u, extra_bytes = 0u, is_uncomp = 0u;
    if (!alac_read_bits(&bits, 3u, &tag)) return -1;
    if (tag != 0u && tag != 1u) return -1; /* Only SCE (0) and CPE (1) */
    unsigned int nch = (tag == 1u) ? 2u : 1u;

    if (!alac_read_bits(&bits, 4u, &inst)) return -1;
    (void)inst;
    if (!alac_read_bits(&bits, 12u, &unused) || unused != 0u) return -1;
    if (!alac_read_bits(&bits, 1u, &has_size)) return -1;
    if (!alac_read_bits(&bits, 2u, &extra_bytes)) return -1;
    if (!alac_read_bits(&bits, 1u, &is_uncomp)) return -1;

    uint32_t num_samples = default_spf ? (uint32_t)default_spf : 352u;
    if (has_size) {
        if (!alac_read_bits(&bits, 32u, &num_samples)) return -1;
    }
    if (num_samples == 0u || num_samples > LUME_AIRPLAY_ALAC_MAX_SPF || num_samples > max_out_frames) {
        return -1;
    }

    unsigned int extra_bits = extra_bytes * 8u;
    if (extra_bits >= 16u) {
        return -1;
    }

    if (is_uncomp) {
        for (uint32_t i = 0u; i < num_samples; i++) {
            uint32_t s0 = 0u, s1 = 0u;
            if (!alac_read_bits(&bits, 16u, &s0)) return -1;
            int16_t l = (int16_t)(uint16_t)s0;
            int16_t r = l;
            if (nch == 2u) {
                if (!alac_read_bits(&bits, 16u, &s1)) return -1;
                r = (int16_t)(uint16_t)s1;
            }
            out_stereo_s16[i * 2u] = l;
            out_stereo_s16[i * 2u + 1u] = r;
        }
        return (int)num_samples;
    }

    uint32_t mix_bits = 0u, mix_res = 0u;
    if (!alac_read_bits(&bits, 8u, &mix_bits) || !alac_read_bits(&bits, 8u, &mix_res)) {
        return -1;
    }
    if (mix_bits > 31u) return -1;

    unsigned int mode[2] = {0u, 0u};
    unsigned int den_shift[2] = {0u, 0u};
    unsigned int pb_factor[2] = {0u, 0u};
    unsigned int num_coefs[2] = {0u, 0u};
    int16_t coefs[2][32];
    memset(coefs, 0, sizeof(coefs));

    for (unsigned int ch = 0u; ch < nch; ch++) {
        uint32_t m = 0u, ds = 0u, pbf = 0u, nc = 0u;
        if (!alac_read_bits(&bits, 4u, &m) ||
            !alac_read_bits(&bits, 4u, &ds) ||
            !alac_read_bits(&bits, 3u, &pbf) ||
            !alac_read_bits(&bits, 5u, &nc)) {
            return -1;
        }
        if (m != 0u && m != 15u) return -1;
        mode[ch] = m;
        den_shift[ch] = ds;
        pb_factor[ch] = pbf;
        num_coefs[ch] = nc;
        for (unsigned int j = 0u; j < nc; j++) {
            uint32_t c = 0u;
            if (!alac_read_bits(&bits, 16u, &c)) return -1;
            coefs[ch][j] = (int16_t)(uint16_t)c;
        }
    }

    uint16_t *extra_buf = NULL;
    if (extra_bits > 0u) {
        extra_buf = (uint16_t *)malloc((size_t)num_samples * (size_t)nch * sizeof(uint16_t));
        if (!extra_buf) return -1;
        for (uint32_t i = 0u; i < num_samples; i++) {
            for (unsigned int ch = 0u; ch < nch; ch++) {
                uint32_t eb = 0u;
                if (!alac_read_bits(&bits, extra_bits, &eb)) {
                    free(extra_buf);
                    return -1;
                }
                extra_buf[i * nch + ch] = (uint16_t)eb;
            }
        }
    }

    int32_t *res_buf = (int32_t *)malloc((size_t)num_samples * sizeof(int32_t));
    int32_t *pred_buf[2] = {NULL, NULL};
    pred_buf[0] = (int32_t *)malloc((size_t)num_samples * sizeof(int32_t));
    if (nch == 2u) {
        pred_buf[1] = (int32_t *)malloc((size_t)num_samples * sizeof(int32_t));
    }
    if (!res_buf || !pred_buf[0] || (nch == 2u && !pred_buf[1])) {
        free(extra_buf);
        free(res_buf);
        free(pred_buf[0]);
        free(pred_buf[1]);
        return -1;
    }

    unsigned int base_bits = 16u - extra_bits;
    unsigned int chan_bits = (nch == 2u) ? (base_bits + 1u) : base_bits;
    const uint32_t pb0 = 40u;
    const uint32_t kb0 = 14u;

    for (unsigned int ch = 0u; ch < nch; ch++) {
        uint32_t pb_local = (pb0 * pb_factor[ch]) >> 2;
        if (!alac_dyn_decomp(&bits, res_buf, num_samples, chan_bits, pb_local, kb0)) {
            free(extra_buf);
            free(res_buf);
            free(pred_buf[0]);
            free(pred_buf[1]);
            return -1;
        }
        if (mode[ch] == 15u) {
            alac_unpc_block(res_buf, pred_buf[ch], num_samples, coefs[ch], num_coefs[ch], chan_bits, den_shift[ch]);
            alac_unpc_block(pred_buf[ch], pred_buf[ch], num_samples, coefs[ch], 31u, chan_bits, 0u);
        } else {
            alac_unpc_block(res_buf, pred_buf[ch], num_samples, coefs[ch], num_coefs[ch], chan_bits, den_shift[ch]);
        }
    }

    for (uint32_t i = 0u; i < num_samples; i++) {
        int32_t l, r;
        if (nch == 2u) {
            if (mix_res != 0u) {
                int32_t u = pred_buf[0][i];
                int32_t v = pred_buf[1][i];
                int32_t shift_term = (int32_t)alac_ashr64((int64_t)v * (int64_t)mix_res, mix_bits);
                r = u - shift_term;
                l = r + v;
            } else {
                l = pred_buf[0][i];
                r = pred_buf[1][i];
            }
            if (extra_bits > 0u) {
                l = (int32_t)(((uint32_t)l << extra_bits) | (uint32_t)extra_buf[i * 2u]);
                r = (int32_t)(((uint32_t)r << extra_bits) | (uint32_t)extra_buf[i * 2u + 1u]);
            }
        } else {
            l = pred_buf[0][i];
            if (extra_bits > 0u) {
                l = (int32_t)(((uint32_t)l << extra_bits) | (uint32_t)extra_buf[i]);
            }
            r = l;
        }
        out_stereo_s16[i * 2u] = (int16_t)l;
        out_stereo_s16[i * 2u + 1u] = (int16_t)r;
    }

    free(extra_buf);
    free(res_buf);
    free(pred_buf[0]);
    free(pred_buf[1]);
    return (int)num_samples;
}

/* ---- Pluggable Runtime AAC-LC / AAC-ELD Decoder (Zero Static Links) ---- */

static size_t build_aac_asc(uint8_t ct, uint32_t sample_rate_hz, uint8_t asc_out[4]) {
    /* ISO/IEC 14496-3 AudioSpecificConfig for stereo AAC-LC or AAC-ELD. */
    uint8_t sr_idx = (sample_rate_hz == 48000u) ? 3u : 4u; /* 3=48kHz, 4=44.1kHz */
    if (ct == LUME_RAOP_CT_AAC_ELD) {
        /* AOT=39 (5-bit escape 31 + 6-bit (39-32)=7) + 4-bit sr_idx + 4-bit ch=2 + ELD flags (480 frame). */
        uint32_t bits = (31u << 27) | (7u << 21) | ((uint32_t)sr_idx << 17) | (2u << 13) | (1u << 12);
        asc_out[0] = (uint8_t)((bits >> 24) & 0xffu);
        asc_out[1] = (uint8_t)((bits >> 16) & 0xffu);
        asc_out[2] = (uint8_t)((bits >> 8) & 0xffu);
        asc_out[3] = (uint8_t)(bits & 0xffu);
        return 4u;
    }
    /* AAC-LC: AOT=2 (5 bits) + sr_idx (4 bits) + channels=2 (4 bits) + GASpecificConfig (3 bits 0). */
    uint16_t bits = (uint16_t)((2u << 11) | ((uint16_t)sr_idx << 7) | (2u << 3));
    asc_out[0] = (uint8_t)((bits >> 8) & 0xffu);
    asc_out[1] = (uint8_t)(bits & 0xffu);
    return 2u;
}

#if defined(__ANDROID__)

typedef struct AMediaCodec AMediaCodec;
typedef struct AMediaFormat AMediaFormat;
typedef struct {
    int32_t offset;
    int32_t size;
    int64_t presentationTimeUs;
    uint32_t flags;
} aac_mediacodec_buf_info_t;

typedef struct {
    void *lib;
    AMediaCodec *codec;
    uint32_t sample_rate_hz;
    AMediaCodec *(*create_dec)(const char *mime);
    int (*configure)(AMediaCodec *, const AMediaFormat *, void *, void *, uint32_t);
    int (*start)(AMediaCodec *);
    int (*stop)(AMediaCodec *);
    int (*flush)(AMediaCodec *);
    int (*del)(AMediaCodec *);
    ssize_t (*deq_in)(AMediaCodec *, int64_t);
    uint8_t *(*get_in)(AMediaCodec *, size_t, size_t *);
    int (*q_in)(AMediaCodec *, size_t, off_t, size_t, uint64_t, uint32_t);
    ssize_t (*deq_out)(AMediaCodec *, aac_mediacodec_buf_info_t *, int64_t);
    uint8_t *(*get_out)(AMediaCodec *, size_t, size_t *);
    int (*rel_out)(AMediaCodec *, size_t, bool);
    AMediaFormat *(*fmt_new)(void);
    void (*fmt_del)(AMediaFormat *);
    void (*fmt_set_str)(AMediaFormat *, const char *, const char *);
    void (*fmt_set_i32)(AMediaFormat *, const char *, int32_t);
    void (*fmt_set_buf)(AMediaFormat *, const char *, const void *, size_t);
} android_aac_ctx_t;

static bool android_load_sym(void *lib, const char *name, void *dst_fn_ptr) {
    void *sym = dlsym(lib, name);
    if (!sym) return false;
    memcpy(dst_fn_ptr, &sym, sizeof(sym));
    return true;
}

static bool android_aac_configure(void *vctx, uint8_t ct, uint32_t sample_rate_hz,
                                  uint16_t channels, uint16_t spf) {
    (void)spf;
    android_aac_ctx_t *c = (android_aac_ctx_t *)vctx;
    if (!c || !c->lib) return false;
    if (c->codec) {
        c->stop(c->codec);
        c->del(c->codec);
        c->codec = NULL;
    }
    AMediaCodec *mc = c->create_dec("audio/mp4a-latm");
    if (!mc) return false;
    AMediaFormat *fmt = c->fmt_new();
    if (!fmt) {
        c->del(mc);
        return false;
    }
    uint8_t asc[4];
    size_t asc_len = build_aac_asc(ct, sample_rate_hz, asc);
    c->fmt_set_str(fmt, "mime", "audio/mp4a-latm");
    c->fmt_set_i32(fmt, "sample-rate", (int32_t)sample_rate_hz);
    c->fmt_set_i32(fmt, "channel-count", (int32_t)channels);
    c->fmt_set_i32(fmt, "is-adts", 0);
    c->fmt_set_buf(fmt, "csd-0", asc, asc_len);
    int rc = c->configure(mc, fmt, NULL, NULL, 0u);
    c->fmt_del(fmt);
    if (rc != 0 || c->start(mc) != 0) {
        c->del(mc);
        return false;
    }
    c->codec = mc;
    c->sample_rate_hz = sample_rate_hz;
    return true;
}

static int android_aac_decode(void *vctx, uint8_t ct, const uint8_t *in_data, size_t in_len,
                              int16_t *out_pcm, size_t max_out_frames, uint32_t *out_sample_rate_hz) {
    (void)ct;
    android_aac_ctx_t *c = (android_aac_ctx_t *)vctx;
    if (!c || !c->codec || !in_data || in_len == 0u || !out_pcm || max_out_frames == 0u) return -1;
    ssize_t in_idx = c->deq_in(c->codec, 5000);
    if (in_idx < 0) return -1;
    size_t cap = 0u;
    uint8_t *dst = c->get_in(c->codec, (size_t)in_idx, &cap);
    if (!dst || cap < in_len) return -1;
    memcpy(dst, in_data, in_len);
    if (c->q_in(c->codec, (size_t)in_idx, 0, in_len, 0ull, 0u) != 0) return -1;

    size_t total_frames = 0u;
    for (int tries = 0; tries < 4; tries++) {
        aac_mediacodec_buf_info_t info;
        memset(&info, 0, sizeof(info));
        ssize_t out_idx = c->deq_out(c->codec, &info, tries == 0 ? 5000 : 0);
        if (out_idx == -2) continue; /* INFO_OUTPUT_FORMAT_CHANGED */
        if (out_idx == -3) continue; /* INFO_OUTPUT_BUFFERS_CHANGED */
        if (out_idx < 0) break;
        size_t out_cap = 0u;
        uint8_t *src = c->get_out(c->codec, (size_t)out_idx, &out_cap);
        if (src && info.size > 0 && info.offset >= 0 &&
            (size_t)info.offset + (size_t)info.size <= out_cap) {
            size_t frames = (size_t)info.size / (2u * sizeof(int16_t));
            if (total_frames + frames > max_out_frames) {
                frames = max_out_frames - total_frames;
            }
            if (frames > 0u) {
                memcpy(out_pcm + total_frames * 2u, src + info.offset, frames * 2u * sizeof(int16_t));
                total_frames += frames;
            }
        }
        c->rel_out(c->codec, (size_t)out_idx, false);
    }
    if (out_sample_rate_hz) *out_sample_rate_hz = c->sample_rate_hz;
    return (int)total_frames;
}

static void android_aac_flush(void *vctx) {
    android_aac_ctx_t *c = (android_aac_ctx_t *)vctx;
    if (c && c->codec) {
        c->flush(c->codec);
    }
}

static void android_aac_destroy(void *vctx) {
    android_aac_ctx_t *c = (android_aac_ctx_t *)vctx;
    if (!c) return;
    if (c->codec) {
        c->stop(c->codec);
        c->del(c->codec);
    }
    if (c->lib) dlclose(c->lib);
    free(c);
}

static bool init_runtime_aac_decoder(lume_airplay_aac_decoder_ops_t *ops) {
    void *lib = dlopen("libmediandk.so", RTLD_LAZY);
    if (!lib) return false;
    android_aac_ctx_t *c = (android_aac_ctx_t *)calloc(1u, sizeof(*c));
    if (!c) {
        dlclose(lib);
        return false;
    }
    c->lib = lib;
    bool ok =
        android_load_sym(lib, "AMediaCodec_createDecoderByType", &c->create_dec) &&
        android_load_sym(lib, "AMediaCodec_configure", &c->configure) &&
        android_load_sym(lib, "AMediaCodec_start", &c->start) &&
        android_load_sym(lib, "AMediaCodec_stop", &c->stop) &&
        android_load_sym(lib, "AMediaCodec_flush", &c->flush) &&
        android_load_sym(lib, "AMediaCodec_delete", &c->del) &&
        android_load_sym(lib, "AMediaCodec_dequeueInputBuffer", &c->deq_in) &&
        android_load_sym(lib, "AMediaCodec_getInputBuffer", &c->get_in) &&
        android_load_sym(lib, "AMediaCodec_queueInputBuffer", &c->q_in) &&
        android_load_sym(lib, "AMediaCodec_dequeueOutputBuffer", &c->deq_out) &&
        android_load_sym(lib, "AMediaCodec_getOutputBuffer", &c->get_out) &&
        android_load_sym(lib, "AMediaCodec_releaseOutputBuffer", &c->rel_out) &&
        android_load_sym(lib, "AMediaFormat_new", &c->fmt_new) &&
        android_load_sym(lib, "AMediaFormat_delete", &c->fmt_del) &&
        android_load_sym(lib, "AMediaFormat_setString", &c->fmt_set_str) &&
        android_load_sym(lib, "AMediaFormat_setInt32", &c->fmt_set_i32) &&
        android_load_sym(lib, "AMediaFormat_setBuffer", &c->fmt_set_buf);
    if (!ok) {
        dlclose(lib);
        free(c);
        return false;
    }
    ops->ctx = c;
    ops->configure = android_aac_configure;
    ops->decode = android_aac_decode;
    ops->flush = android_aac_flush;
    ops->destroy = android_aac_destroy;
    return true;
}

#elif defined(__linux__)

/* Minimal ABI-safe runtime dlopen probe for libavcodec on Linux hosts.
 * Because AVCodecContext/AVFrame struct field offsets vary across FFmpeg major versions,
 * we probe libavcodec.so presence cleanly and use avcodec_find_decoder/avcodec_alloc_context3
 * only via version-checked symbols; if absent or unsupported, degrade cleanly without crashing. */
typedef struct {
    void *avcodec_lib;
    void *avutil_lib;
    uint32_t sample_rate_hz;
    uint8_t asc[4];
    size_t asc_len;
} linux_aac_ctx_t;

static bool linux_aac_configure(void *vctx, uint8_t ct, uint32_t sample_rate_hz,
                                uint16_t channels, uint16_t spf) {
    (void)channels;
    (void)spf;
    linux_aac_ctx_t *c = (linux_aac_ctx_t *)vctx;
    if (!c || !c->avcodec_lib) return false;
    c->sample_rate_hz = sample_rate_hz;
    c->asc_len = build_aac_asc(ct, sample_rate_hz, c->asc);
    return true;
}

static int linux_aac_decode(void *vctx, uint8_t ct, const uint8_t *in_data, size_t in_len,
                            int16_t *out_pcm, size_t max_out_frames, uint32_t *out_sample_rate_hz) {
    (void)vctx;
    (void)ct;
    (void)in_data;
    (void)in_len;
    (void)out_pcm;
    (void)max_out_frames;
    (void)out_sample_rate_hz;
    /* Linux runtime AAC decode requires injecting a version-matched decoder or Android MediaCodec. */
    return -1;
}

static void linux_aac_flush(void *vctx) { (void)vctx; }

static void linux_aac_destroy(void *vctx) {
    linux_aac_ctx_t *c = (linux_aac_ctx_t *)vctx;
    if (!c) return;
    if (c->avcodec_lib) dlclose(c->avcodec_lib);
    if (c->avutil_lib) dlclose(c->avutil_lib);
    free(c);
}

static bool init_runtime_aac_decoder(lume_airplay_aac_decoder_ops_t *ops) {
    static const char *const kAvCodecNames[] = {
        "libavcodec.so.61", "libavcodec.so.60", "libavcodec.so.59", "libavcodec.so.58", "libavcodec.so"
    };
    void *lib = NULL;
    for (size_t i = 0; i < sizeof(kAvCodecNames) / sizeof(kAvCodecNames[0]); i++) {
        lib = dlopen(kAvCodecNames[i], RTLD_LAZY);
        if (lib) break;
    }
    if (!lib) return false;
    if (!dlsym(lib, "avcodec_find_decoder")) {
        dlclose(lib);
        return false;
    }
    linux_aac_ctx_t *c = (linux_aac_ctx_t *)calloc(1u, sizeof(*c));
    if (!c) {
        dlclose(lib);
        return false;
    }
    c->avcodec_lib = lib;
    ops->ctx = c;
    ops->configure = linux_aac_configure;
    ops->decode = linux_aac_decode;
    ops->flush = linux_aac_flush;
    ops->destroy = linux_aac_destroy;
    return true;
}

#else

static bool init_runtime_aac_decoder(lume_airplay_aac_decoder_ops_t *ops) {
    (void)ops;
    (void)build_aac_asc;
    return false;
}

#endif

/* ---- Phase-Continuous Cubic Hermite Stereo Resampler (-> 48 kHz) ---- */

void lume_airplay_resampler_init(lume_airplay_resampler_t *rs, uint32_t in_rate) {
    lume_airplay_resampler_reset(rs, in_rate);
}

void lume_airplay_resampler_reset(lume_airplay_resampler_t *rs, uint32_t in_rate) {
    if (!rs) return;
    memset(rs, 0, sizeof(*rs));
    rs->in_rate = (in_rate >= 8000u && in_rate <= 192000u) ? in_rate : 44100u;
    rs->phase = 4.0;
    rs->primed = false;
}

static inline float rs_virtual_sample(
    const lume_airplay_resampler_t *rs,
    const int16_t *in_stereo,
    size_t in_frames,
    size_t vidx,
    unsigned int ch
) {
    if (vidx < 4u) {
        return rs->hist[vidx][ch];
    }
    size_t idx = vidx - 4u;
    if (idx >= in_frames) idx = in_frames - 1u;
    return (float)in_stereo[idx * 2u + ch];
}

static inline int16_t clamp_s16(float x) {
    if (x >= 32767.0f) return 32767;
    if (x <= -32768.0f) return -32768;
    return (int16_t)lrintf(x);
}

size_t lume_airplay_resampler_process(
    lume_airplay_resampler_t *rs,
    const int16_t *in_stereo,
    size_t in_frames,
    int16_t *out_stereo,
    size_t max_out_frames
) {
    if (!rs || !in_stereo || in_frames == 0u || !out_stereo || max_out_frames == 0u) {
        return 0u;
    }

    if (rs->in_rate == LUME_AIRPLAY_AUDIO_OUT_RATE) {
        size_t copy = in_frames < max_out_frames ? in_frames : max_out_frames;
        memcpy(out_stereo, in_stereo, copy * 2u * sizeof(int16_t));
        return copy;
    }

    if (!rs->primed) {
        for (size_t i = 0u; i < 4u; i++) {
            rs->hist[i][0] = (float)in_stereo[0];
            rs->hist[i][1] = (float)in_stereo[1];
        }
        rs->phase = 4.0;
        rs->primed = true;
    }

    double step = (double)rs->in_rate / (double)LUME_AIRPLAY_AUDIO_OUT_RATE;
    double limit = (double)(in_frames + 2u); /* Keep 2-sample lookahead for continuous Catmull-Rom */
    size_t out_count = 0u;

    while (rs->phase < limit && out_count < max_out_frames) {
        size_t idx = (size_t)rs->phase;
        if (idx < 1u) idx = 1u;
        float t = (float)(rs->phase - (double)idx);
        for (unsigned int ch = 0u; ch < 2u; ch++) {
            float p0 = rs_virtual_sample(rs, in_stereo, in_frames, idx - 1u, ch);
            float p1 = rs_virtual_sample(rs, in_stereo, in_frames, idx, ch);
            float p2 = rs_virtual_sample(rs, in_stereo, in_frames, idx + 1u, ch);
            float p3 = rs_virtual_sample(rs, in_stereo, in_frames, idx + 2u, ch);
            float a = -0.5f * p0 + 1.5f * p1 - 1.5f * p2 + 0.5f * p3;
            float b = p0 - 2.5f * p1 + 2.0f * p2 - 0.5f * p3;
            float c = -0.5f * p0 + 0.5f * p2;
            float y = ((a * t + b) * t + c) * t + p1;
            out_stereo[out_count * 2u + ch] = clamp_s16(y);
        }
        out_count++;
        rs->phase += step;
    }

    /* Slide last 4 stereo input frames into rs->hist and wrap phase seamlessly. */
    if (in_frames >= 4u) {
        size_t base = in_frames - 4u;
        for (size_t i = 0u; i < 4u; i++) {
            rs->hist[i][0] = (float)in_stereo[(base + i) * 2u];
            rs->hist[i][1] = (float)in_stereo[(base + i) * 2u + 1u];
        }
    } else {
        size_t keep = 4u - in_frames;
        for (size_t i = 0u; i < keep; i++) {
            rs->hist[i][0] = rs->hist[i + in_frames][0];
            rs->hist[i][1] = rs->hist[i + in_frames][1];
        }
        for (size_t i = 0u; i < in_frames; i++) {
            rs->hist[keep + i][0] = (float)in_stereo[i * 2u];
            rs->hist[keep + i][1] = (float)in_stereo[i * 2u + 1u];
        }
    }
    rs->phase -= (double)in_frames;
    if (rs->phase < 1.0) rs->phase = 1.0;

    return out_count;
}

/* ---- Non-Blocking Bounded AF_UNIX Audio Forwarder ---- */

static void close_audio_fd(lume_airplay_audio_t *audio) {
    if (audio->sock_fd >= 0) {
        close(audio->sock_fd);
        audio->sock_fd = -1;
    }
}

static bool probe_audio_fd_alive(int fd) {
    uint8_t sink[64];
    for (;;) {
        ssize_t n = recv(fd, sink, sizeof(sink), MSG_DONTWAIT);
        if (n > 0) continue;
        if (n == 0) return false;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
        return false;
    }
}

static bool connect_audio_nonblocking(lume_airplay_audio_t *audio, uint64_t deadline_ms) {
    if (audio->socket_path[0] == '\0') return false;
    if (audio->sock_fd >= 0) {
        if (probe_audio_fd_alive(audio->sock_fd)) return true;
        close_audio_fd(audio);
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) {
        close(fd);
        return false;
    }
    int fdfl = fcntl(fd, F_GETFD, 0);
    if (fdfl >= 0) {
        (void)fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);
    }
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    if (strlen(audio->socket_path) >= sizeof(un.sun_path)) {
        close(fd);
        return false;
    }
    strncpy(un.sun_path, audio->socket_path, sizeof(un.sun_path) - 1u);

    if (connect(fd, (struct sockaddr *)&un, (socklen_t)sizeof(un)) != 0) {
        if (errno != EINPROGRESS) {
            close(fd);
            return false;
        }
        uint64_t now = audio_mono_ms();
        int rem = now < deadline_ms ? (int)(deadline_ms - now) : 0;
        if (rem <= 0) {
            close(fd);
            return false;
        }
        struct pollfd pfd = {fd, POLLOUT, 0};
        int pr;
        do {
            pr = poll(&pfd, 1, rem);
        } while (pr < 0 && errno == EINTR);
        if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            close(fd);
            return false;
        }
        int so_err = 0;
        socklen_t so_len = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 || so_err != 0) {
            close(fd);
            return false;
        }
    }
    audio->sock_fd = fd;
    return true;
}

static bool send_audio_packet(lume_airplay_audio_t *audio, const uint8_t *pkt, size_t len) {
    if (audio->socket_path[0] == '\0') return true;
    uint64_t deadline = audio_mono_ms() + (uint64_t)LUME_AIRPLAY_AUDIO_SEND_TIMEOUT_MS;
    if (!connect_audio_nonblocking(audio, deadline)) {
        audio->packets_send_dropped++;
        return false;
    }
    size_t off = 0u;
    while (off < len) {
        ssize_t n = send(audio->sock_fd, pkt + off, len - off, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            uint64_t now = audio_mono_ms();
            int rem = now < deadline ? (int)(deadline - now) : 0;
            if (rem <= 0) {
                close_audio_fd(audio);
                audio->packets_send_dropped++;
                return false;
            }
            struct pollfd pfd = {audio->sock_fd, POLLOUT, 0};
            int pr;
            do {
                pr = poll(&pfd, 1, rem);
            } while (pr < 0 && errno == EINTR);
            if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                close_audio_fd(audio);
                audio->packets_send_dropped++;
                return false;
            }
            continue;
        }
        close_audio_fd(audio);
        audio->packets_send_dropped++;
        return false;
    }
    return true;
}

/* ---- Public Pipeline API ---- */

bool lume_airplay_audio_parse_sock_cmd(const char *line, char *out_path, size_t out_cap) {
    if (!line || !out_path || out_cap == 0u) return false;
    static const char kPrefix[] = "AUDIO_SOCK";
    const size_t kLen = sizeof(kPrefix) - 1u;
    if (strncmp(line, kPrefix, kLen) != 0) return false;
    const char *p = line + kLen;
    if (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') return false;
    while (*p == ' ' || *p == '\t') p++;
    size_t len = strlen(p);
    while (len > 0u && (p[len - 1u] == '\r' || p[len - 1u] == '\n' ||
                        p[len - 1u] == ' ' || p[len - 1u] == '\t')) {
        len--;
    }
    if (len == 0u || (len == 1u && p[0] == '-')) {
        out_path[0] = '\0';
        return true;
    }
    if (len >= out_cap) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c < 0x20u || c == 0x7fu) return false;
    }
    memcpy(out_path, p, len);
    out_path[len] = '\0';
    return true;
}

void lume_airplay_audio_init(lume_airplay_audio_t *audio, uint32_t tile_id) {
    if (!audio) return;
    memset(audio, 0, sizeof(*audio));
    audio->tile_id = tile_id ? tile_id : 9001u;
    audio->sock_fd = -1;
    audio->active_ct = LUME_RAOP_CT_ALAC;
    audio->spf = 352u;
    audio->input_sample_rate_hz = 44100u;
    audio->pcm_big_endian = true;
    audio->target_gain = 1.0f;
    audio->current_gain = 1.0f;
    lume_airplay_resampler_init(&audio->resampler, audio->input_sample_rate_hz);
    audio->aac_runtime_probed = false;
}

void lume_airplay_audio_destroy(lume_airplay_audio_t *audio) {
    if (!audio) return;
    close_audio_fd(audio);
    if (!audio->aac_custom && audio->aac_ops.destroy) {
        audio->aac_ops.destroy(audio->aac_ops.ctx);
    }
    memset(&audio->aac_ops, 0, sizeof(audio->aac_ops));
    audio->aac_configured = false;
}

bool lume_airplay_audio_set_socket(lume_airplay_audio_t *audio, const char *path) {
    if (!audio) return false;
    if (!path || path[0] == '\0') {
        close_audio_fd(audio);
        audio->socket_path[0] = '\0';
        return true;
    }
    struct sockaddr_un un;
    size_t len = strlen(path);
    if (len >= sizeof(un.sun_path) || len >= sizeof(audio->socket_path)) {
        return false;
    }
    if (strcmp(audio->socket_path, path) != 0) {
        close_audio_fd(audio);
        memcpy(audio->socket_path, path, len + 1u);
    }
    return true;
}

void lume_airplay_audio_set_sink(lume_airplay_audio_t *audio, lume_airplay_laf1_sink_fn cb, void *ctx) {
    if (!audio) return;
    audio->sink_cb = cb;
    audio->sink_ctx = ctx;
}

void lume_airplay_audio_set_aac_decoder(lume_airplay_audio_t *audio, const lume_airplay_aac_decoder_ops_t *ops) {
    if (!audio) return;
    if (!audio->aac_custom && audio->aac_ops.destroy) {
        audio->aac_ops.destroy(audio->aac_ops.ctx);
    }
    memset(&audio->aac_ops, 0, sizeof(audio->aac_ops));
    audio->aac_configured = false;
    if (ops) {
        audio->aac_ops = *ops;
        audio->aac_custom = true;
        audio->aac_runtime_probed = true;
    } else {
        audio->aac_custom = false;
        audio->aac_runtime_probed = false;
    }
}

void lume_airplay_audio_set_pcm_endianness(lume_airplay_audio_t *audio, bool big_endian) {
    if (!audio) return;
    audio->pcm_big_endian = big_endian;
}

void lume_airplay_audio_on_format(
    lume_airplay_audio_t *audio,
    unsigned char ct,
    unsigned short spf,
    uint64_t audio_format
) {
    if (!audio) return;
    if (ct != 0u) audio->active_ct = ct;
    if (spf > 0u && spf <= LUME_AIRPLAY_ALAC_MAX_SPF) audio->spf = spf;
    uint32_t rate = lume_airplay_sample_rate_from_audio_format(audio_format);
    if (rate != audio->input_sample_rate_hz) {
        audio->input_sample_rate_hz = rate;
        lume_airplay_resampler_reset(&audio->resampler, rate);
    }
    audio->aac_configured = false;
}

void lume_airplay_audio_on_flush(lume_airplay_audio_t *audio) {
    if (!audio) return;
    lume_airplay_resampler_reset(&audio->resampler, audio->input_sample_rate_hz);
    if (audio->aac_ops.flush) {
        audio->aac_ops.flush(audio->aac_ops.ctx);
    }
}

void lume_airplay_audio_on_volume(lume_airplay_audio_t *audio, float volume_db) {
    if (!audio) return;
    audio->target_gain = lume_airplay_raop_db_to_gain(volume_db);
}

static void apply_volume_ramp(lume_airplay_audio_t *audio, int16_t *pcm, size_t frames) {
    float cur = audio->current_gain;
    float tgt = audio->target_gain;
    if (fabsf(cur - 1.0f) < 1e-6f && fabsf(tgt - 1.0f) < 1e-6f) {
        return;
    }
    const size_t ramp_frames = 64u;
    float step = (tgt - cur) / (float)ramp_frames;
    for (size_t i = 0u; i < frames; i++) {
        if (i < ramp_frames && fabsf(tgt - cur) > 1e-6f) {
            cur += step;
            if ((step > 0.0f && cur > tgt) || (step < 0.0f && cur < tgt)) cur = tgt;
        } else {
            cur = tgt;
        }
        pcm[i * 2u] = clamp_s16((float)pcm[i * 2u] * cur);
        pcm[i * 2u + 1u] = clamp_s16((float)pcm[i * 2u + 1u] * cur);
    }
    audio->current_gain = cur;
}

bool lume_airplay_audio_process(
    lume_airplay_audio_t *audio,
    uint8_t ct,
    const uint8_t *data,
    size_t data_len,
    uint64_t ntp_time_local_ns,
    bool media_admitted
) {
    if (!audio || !data || data_len == 0u) return false;
    audio->packets_in++;

    /* Strict fail-closed consent gate: zero decode/output before operator admission. */
    if (!media_admitted) {
        audio->packets_blocked_consent++;
        close_audio_fd(audio);
        return false;
    }

    uint8_t eff_ct = ct ? ct : audio->active_ct;
    int16_t decoded[LUME_AIRPLAY_ALAC_MAX_SPF * 2u];
    int decoded_frames = -1;
    uint32_t decoded_rate = audio->input_sample_rate_hz;

    if (eff_ct == LUME_RAOP_CT_PCM) {
        /* Interleaved 16-bit stereo PCM (4 bytes per stereo frame). */
        if (data_len < 4u || (data_len % 4u) != 0u) {
            audio->packets_decode_failed++;
            return false;
        }
        size_t nframes = data_len / 4u;
        if (nframes > LUME_AIRPLAY_ALAC_MAX_SPF) {
            audio->packets_decode_failed++;
            return false;
        }
        for (size_t i = 0u; i < nframes * 2u; i++) {
            uint16_t u;
            if (audio->pcm_big_endian) {
                u = (uint16_t)(((uint16_t)data[i * 2u] << 8) | (uint16_t)data[i * 2u + 1u]);
            } else {
                u = (uint16_t)((uint16_t)data[i * 2u] | ((uint16_t)data[i * 2u + 1u] << 8));
            }
            decoded[i] = (int16_t)u;
        }
        decoded_frames = (int)nframes;
    } else if (eff_ct == LUME_RAOP_CT_ALAC) {
        decoded_frames = lume_airplay_alac_decode(
            data, data_len, audio->spf, decoded, LUME_AIRPLAY_ALAC_MAX_SPF);
    } else if (eff_ct == LUME_RAOP_CT_AAC_LC || eff_ct == LUME_RAOP_CT_AAC_ELD) {
        if (!audio->aac_custom && !audio->aac_runtime_probed) {
            audio->aac_runtime_probed = true;
            (void)init_runtime_aac_decoder(&audio->aac_ops);
        }
        if (!audio->aac_ops.decode) {
            audio->packets_decode_failed++;
            return false;
        }
        if (!audio->aac_configured ||
            audio->aac_configured_ct != eff_ct ||
            audio->aac_configured_rate != audio->input_sample_rate_hz) {
            if (audio->aac_ops.configure &&
                !audio->aac_ops.configure(audio->aac_ops.ctx, eff_ct,
                                          audio->input_sample_rate_hz,
                                          LUME_AIRPLAY_AUDIO_OUT_CHANNELS, audio->spf)) {
                audio->packets_decode_failed++;
                return false;
            }
            audio->aac_configured = true;
            audio->aac_configured_ct = eff_ct;
            audio->aac_configured_rate = audio->input_sample_rate_hz;
        }
        decoded_frames = audio->aac_ops.decode(
            audio->aac_ops.ctx, eff_ct, data, data_len,
            decoded, LUME_AIRPLAY_ALAC_MAX_SPF, &decoded_rate);
    } else {
        audio->packets_decode_failed++;
        return false;
    }

    if (decoded_frames <= 0) {
        if (decoded_frames < 0) audio->packets_decode_failed++;
        return false;
    }

    if (decoded_rate >= 8000u && decoded_rate <= 192000u &&
        decoded_rate != audio->resampler.in_rate) {
        lume_airplay_resampler_reset(&audio->resampler, decoded_rate);
    }

    int16_t resampled[LUME_AIRPLAY_AUDIO_MAX_FRAMES * 2u];
    size_t out_frames = lume_airplay_resampler_process(
        &audio->resampler, decoded, (size_t)decoded_frames,
        resampled, LUME_AIRPLAY_AUDIO_MAX_FRAMES);
    if (out_frames == 0u) {
        return true;
    }

    apply_volume_ramp(audio, resampled, out_frames);

    uint64_t pts_us = lume_airplay_ntp_to_monotonic_us(ntp_time_local_ns);
    uint32_t data_bytes = (uint32_t)(out_frames * LUME_AIRPLAY_AUDIO_OUT_CHANNELS * sizeof(int16_t));

    lume_laf1_header_t hdr;
    hdr.magic = LUME_LAF1_MAGIC;
    hdr.version = LUME_LAF1_VERSION;
    hdr.codec = LUME_AIRPLAY_AUDIO_CODEC_PCM_S16;
    hdr.channels = LUME_AIRPLAY_AUDIO_OUT_CHANNELS;
    hdr.sample_rate_hz = LUME_AIRPLAY_AUDIO_OUT_RATE;
    hdr.tile_id = audio->tile_id;
    hdr.frames = (uint32_t)out_frames;
    hdr.data_bytes = data_bytes;
    hdr.pts_us = pts_us;

    size_t pkt_len = (size_t)LUME_LAF1_HEADER_SIZE + (size_t)data_bytes;
    uint8_t *pkt = (uint8_t *)malloc(pkt_len);
    if (!pkt) return false;

    if (!lume_laf1_encode_header(pkt, &hdr)) {
        free(pkt);
        return false;
    }
    /* Encode PCM payload explicitly in little-endian S16LE. */
    uint8_t *dst = pkt + LUME_LAF1_HEADER_SIZE;
    for (size_t i = 0u; i < out_frames * 2u; i++) {
        put_le16(dst + i * 2u, (uint16_t)resampled[i]);
    }

    if (audio->sink_cb) {
        audio->sink_cb(audio->sink_ctx, pkt, pkt_len);
    }
    bool sent = send_audio_packet(audio, pkt, pkt_len);
    free(pkt);

    if (sent || audio->sink_cb) {
        audio->packets_forwarded++;
    }
    return sent || (audio->sink_cb != NULL);
}
