/* SPDX-License-Identifier: GPL-3.0-only */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include <assert.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "lume_audio_bus.h"
#include "lume_audio_laf1.h"
#include "airplay_audio.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ---- Tiny Bit Writer for Deterministic ALAC Packet Generation in Tests ---- */

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t bit_pos;
} test_bitwriter_t;

static void bw_write(test_bitwriter_t *bw, uint32_t val, unsigned int nbits) {
    for (unsigned int i = 0u; i < nbits; i++) {
        size_t byte_idx = bw->bit_pos >> 3;
        unsigned int bit_off = 7u - (unsigned int)(bw->bit_pos & 7u);
        assert(byte_idx < bw->cap);
        if (bit_off == 7u) bw->buf[byte_idx] = 0u;
        uint32_t bit = (val >> (nbits - 1u - i)) & 1u;
        bw->buf[byte_idx] |= (uint8_t)(bit << bit_off);
        bw->bit_pos++;
    }
}

static size_t bw_bytes(const test_bitwriter_t *bw) {
    return (bw->bit_pos + 7u) >> 3;
}

static uint32_t test_clz32(uint32_t x) {
    if (x == 0u) return 32u;
    uint32_t n = 0u;
    while ((x & 0x80000000u) == 0u) { n++; x <<= 1; }
    return n;
}

static void bw_dyn_put(test_bitwriter_t *bw, uint32_t val, uint32_t k, unsigned int escape_bits) {
    uint32_t m = (1u << k) - 1u;
    uint32_t q = (k <= 1u) ? val : (val / m);
    uint32_t r = (k <= 1u) ? 0u : (val % m);
    if (q >= 9u) {
        bw_write(bw, 0x1FFu, 9u);
        bw_write(bw, val, escape_bits);
        return;
    }
    for (uint32_t i = 0u; i < q; i++) bw_write(bw, 1u, 1u);
    bw_write(bw, 0u, 1u);
    if (k > 1u) {
        if (r == 0u) {
            bw_write(bw, 0u, k - 1u);
        } else {
            bw_write(bw, r + 1u, k);
        }
    }
}

/* Spec-compliant ALAC stereo compressed encoder (delta mode + mid/side + zero-run) for self-test. */
static size_t encode_test_alac_compressed(
    const int16_t *stereo,
    uint32_t nframes,
    uint8_t mix_bits,
    uint8_t mix_res,
    uint8_t *out,
    size_t out_cap
) {
    test_bitwriter_t bw = {out, out_cap, 0u};
    bw_write(&bw, 1u, 3u); /* CPE stereo */
    bw_write(&bw, 0u, 4u); /* instance */
    bw_write(&bw, 0u, 12u); /* unused */
    bw_write(&bw, 1u, 1u); /* has_size = 1 */
    bw_write(&bw, 0u, 2u); /* extra_bytes = 0 */
    bw_write(&bw, 0u, 1u); /* compressed */
    bw_write(&bw, nframes, 32u);
    bw_write(&bw, mix_bits, 8u);
    bw_write(&bw, mix_res, 8u);

    /* Both channels use 1st-order delta (num_coefs=31, mode=0, den_shift=0, pb_factor=4). */
    for (int ch = 0; ch < 2; ch++) {
        bw_write(&bw, 0u, 4u);
        bw_write(&bw, 0u, 4u);
        bw_write(&bw, 4u, 3u);
        bw_write(&bw, 31u, 5u);
        for (int j = 0; j < 31; j++) bw_write(&bw, 0u, 16u);
    }

    int32_t ch_sig[2][512];
    assert(nframes <= 512u);
    for (uint32_t i = 0u; i < nframes; i++) {
        int32_t l = stereo[i * 2u];
        int32_t r = stereo[i * 2u + 1u];
        if (mix_res != 0u) {
            int32_t v = l - r;
            int32_t u = r + ((v * (int32_t)mix_res) >> mix_bits);
            ch_sig[0][i] = u;
            ch_sig[1][i] = v;
        } else {
            ch_sig[0][i] = l;
            ch_sig[1][i] = r;
        }
    }

    const unsigned int chan_bits = 17u;
    const uint32_t pb_local = 40u;
    const uint32_t kb = 14u;
    for (int ch = 0; ch < 2; ch++) {
        int32_t res[512];
        res[0] = ch_sig[ch][0];
        for (uint32_t i = 1u; i < nframes; i++) {
            res[i] = ch_sig[ch][i] - ch_sig[ch][i - 1u];
        }
        uint32_t mb = 10u;
        uint32_t zmode = 0u;
        uint32_t c = 0u;
        while (c < nframes) {
            uint32_t k = 31u - test_clz32((mb >> 9) + 3u);
            if (k > kb) k = kb;
            int32_t r = res[c++];
            uint32_t n = (r < 0) ? (uint32_t)((-r) * 2 - 1) : (uint32_t)(r * 2);
            assert(n >= zmode);
            bw_dyn_put(&bw, n - zmode, k, chan_bits);
            zmode = 0u;
            if (n > 0xFFFFu) mb = 0xFFFFu;
            else mb = mb + pb_local * n - ((mb * pb_local) >> 9);
            if ((mb << 2) < 512u && c < nframes) {
                uint32_t run = 0u;
                while (c + run < nframes && res[c + run] == 0 && run < 0xFFFFu) run++;
                uint32_t k_run = test_clz32(mb) - 24u + ((mb + 16u) >> 6);
                if (k_run > 16u) k_run = 16u;
                bw_dyn_put(&bw, run, k_run, 16u);
                c += run;
                if (run < 0xFFFFu) zmode = 1u;
                mb = 0u;
            }
        }
    }
    bw_write(&bw, 7u, 3u); /* END tag */
    return bw_bytes(&bw);
}

static void bw_dyn_encode_residuals(
    test_bitwriter_t *bw,
    const int32_t *res,
    uint32_t nframes,
    unsigned int chan_bits,
    uint32_t pb_local,
    uint32_t kb
) {
    uint32_t mb = 10u;
    uint32_t zmode = 0u;
    uint32_t c = 0u;
    while (c < nframes) {
        uint32_t k = 31u - test_clz32((mb >> 9) + 3u);
        if (k > kb) k = kb;
        int32_t r = res[c++];
        uint32_t n = (r < 0) ? (uint32_t)((-r) * 2 - 1) : (uint32_t)(r * 2);
        assert(n >= zmode);
        bw_dyn_put(bw, n - zmode, k, chan_bits);
        zmode = 0u;
        if (n > 0xFFFFu) mb = 0xFFFFu;
        else mb = mb + pb_local * n - ((mb * pb_local) >> 9);
        if ((mb << 2) < 512u && c < nframes) {
            uint32_t run = 0u;
            while (c + run < nframes && res[c + run] == 0 && run < 0xFFFFu) run++;
            uint32_t k_run = test_clz32(mb) - 24u + ((mb + 16u) >> 6);
            if (k_run > 16u) k_run = 16u;
            bw_dyn_put(bw, run, k_run, 16u);
            c += run;
            if (run < 0xFFFFu) zmode = 1u;
            mb = 0u;
        }
    }
}

static int64_t test_ashr64(int64_t v, unsigned int shift) {
    if (shift == 0u) return v;
    if (v >= 0) return v >> shift;
    return -(((-v - 1) >> shift) + 1);
}

/* Forward adaptive LPC predictor matching ALAC spec (produces residuals for decode verification). */
static void test_lpc_forward(
    const int32_t *sig,
    int32_t *res,
    uint32_t nframes,
    const int16_t *init_coefs,
    unsigned int num_coefs,
    unsigned int den_shift
) {
    int16_t coefs[32];
    memcpy(coefs, init_coefs, num_coefs * sizeof(int16_t));
    uint32_t warmup = num_coefs + 1u;
    if (warmup > nframes) warmup = nframes;
    res[0] = sig[0];
    for (uint32_t i = 1u; i < warmup; i++) {
        res[i] = sig[i] - sig[i - 1u];
    }
    int64_t den_half = (den_shift > 0u) ? ((int64_t)1 << (den_shift - 1u)) : 0;
    for (uint32_t i = warmup; i < nframes; i++) {
        int32_t top = sig[i - num_coefs - 1u];
        int64_t sum = den_half;
        for (unsigned int j = 0u; j < num_coefs; j++) {
            sum += ((int64_t)sig[i - 1u - j] - (int64_t)top) * (int64_t)coefs[j];
        }
        int32_t pred = (int32_t)test_ashr64(sum, den_shift);
        int32_t err = sig[i] - top - pred;
        res[i] = err;
        if (err > 0) {
            for (unsigned int j = 0u; j < num_coefs && err > 0; j++) {
                int32_t d = top - sig[i - 1u - (num_coefs - 1u - j)];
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
                int32_t d = top - sig[i - 1u - (num_coefs - 1u - j)];
                int32_t sgn = (d > 0) ? 1 : ((d < 0) ? -1 : 0);
                coefs[num_coefs - 1u - j] = (int16_t)(coefs[num_coefs - 1u - j] + sgn);
                if (d != 0) {
                    int64_t neg_abs_d = (d < 0) ? (int64_t)d : -(int64_t)d;
                    int64_t step = -test_ashr64(neg_abs_d, den_shift) * (int64_t)(j + 1u);
                    err = (step >= -(int64_t)err) ? 0 : (int32_t)((int64_t)err + step);
                }
            }
        }
    }
}

/* Encodes mono SCE compressed ALAC frame (with Apple/FFmpeg 16-bit mix_bits/mix_res=0 header)
 * using adaptive LPC (num_coefs=4) and selectable mode (0 or 15). */
static size_t encode_test_alac_mono_lpc(
    const int16_t *mono,
    uint32_t nframes,
    unsigned int mode,
    uint8_t *out,
    size_t out_cap
) {
    assert(nframes <= 512u);
    const unsigned int den_shift = 9u;
    const unsigned int num_coefs = 4u;
    const int16_t init_coefs[4] = {1024, -512, 256, -64};

    test_bitwriter_t bw = {out, out_cap, 0u};
    bw_write(&bw, 0u, 3u); /* ID_SCE mono */
    bw_write(&bw, 0u, 4u);
    bw_write(&bw, 0u, 12u);
    bw_write(&bw, 1u, 1u); /* has_size */
    bw_write(&bw, 0u, 2u); /* extra_bytes */
    bw_write(&bw, 0u, 1u); /* compressed */
    bw_write(&bw, nframes, 32u);
    bw_write(&bw, 0u, 8u); /* mix_bits = 0 (Apple CoreAudio + FFmpeg SCE header) */
    bw_write(&bw, 0u, 8u); /* mix_res = 0 */

    bw_write(&bw, mode, 4u);
    bw_write(&bw, den_shift, 4u);
    bw_write(&bw, 4u, 3u); /* pb_factor = 4 */
    bw_write(&bw, num_coefs, 5u);
    for (unsigned int j = 0u; j < num_coefs; j++) {
        bw_write(&bw, (uint16_t)init_coefs[j], 16u);
    }

    int32_t sig[512], lpc_res[512], final_res[512];
    for (uint32_t i = 0u; i < nframes; i++) sig[i] = mono[i];
    test_lpc_forward(sig, lpc_res, nframes, init_coefs, num_coefs, den_shift);

    if (mode == 15u) {
        /* Mode 15 decoder runs 1st-order delta FIRST, then adaptive LPC SECOND ->
         * forward encoder computes LPC residual first, then differentiates it! */
        final_res[0] = lpc_res[0];
        for (uint32_t i = 1u; i < nframes; i++) {
            final_res[i] = lpc_res[i] - lpc_res[i - 1u];
        }
    } else {
        memcpy(final_res, lpc_res, nframes * sizeof(int32_t));
    }

    bw_dyn_encode_residuals(&bw, final_res, nframes, 16u, 40u, 14u);
    bw_write(&bw, 7u, 3u);
    return bw_bytes(&bw);
}

static size_t encode_test_alac_uncompressed(const int16_t *stereo, uint32_t nframes, uint8_t *out, size_t cap) {
    test_bitwriter_t bw = {out, cap, 0u};
    bw_write(&bw, 1u, 3u); /* CPE stereo */
    bw_write(&bw, 0u, 4u);
    bw_write(&bw, 0u, 12u);
    bw_write(&bw, 1u, 1u); /* has_size */
    bw_write(&bw, 0u, 2u); /* extra_bytes */
    bw_write(&bw, 1u, 1u); /* uncompressed */
    bw_write(&bw, nframes, 32u);
    for (uint32_t i = 0u; i < nframes; i++) {
        bw_write(&bw, (uint16_t)stereo[i * 2u], 16u);
        bw_write(&bw, (uint16_t)stereo[i * 2u + 1u], 16u);
    }
    bw_write(&bw, 7u, 3u);
    return bw_bytes(&bw);
}

/* ---- Tests ---- */

static void test_laf1_header_layout(void) {
    lume_laf1_header_t in = {
        .magic = LUME_LAF1_MAGIC,
        .version = LUME_LAF1_VERSION,
        .codec = LUME_AUDIO_CODEC_PCM_S16,
        .channels = LUME_AUDIO_CHANNELS,
        .sample_rate_hz = LUME_AUDIO_SAMPLE_RATE,
        .tile_id = 9001u,
        .frames = 384u,
        .data_bytes = 384u * 4u,
        .pts_us = 9876543210ull
    };
    uint8_t raw[LUME_LAF1_HEADER_SIZE];
    assert(lume_laf1_encode_header(raw, &in));
    assert(raw[0] == 'L' && raw[1] == 'A' && raw[2] == 'F' && raw[3] == '1');

    lume_laf1_header_t dec;
    assert(lume_laf1_decode_header(raw, &dec));
    assert(dec.magic == LUME_LAF1_MAGIC);
    assert(dec.version == 1u);
    assert(dec.codec == LUME_AUDIO_CODEC_PCM_S16);
    assert(dec.channels == 2u);
    assert(dec.sample_rate_hz == 48000u);
    assert(dec.tile_id == 9001u);
    assert(dec.frames == 384u);
    assert(dec.data_bytes == 1536u);
    assert(dec.pts_us == 9876543210ull);

    /* Reject malformed headers. */
    raw[0] = 'X';
    assert(!lume_laf1_decode_header(raw, &dec));
    raw[0] = 'L';
    in.sample_rate_hz = 44100u;
    assert(!lume_laf1_encode_header(raw, &in));
    in.sample_rate_hz = 48000u;
    in.data_bytes = 123u;
    assert(!lume_laf1_encode_header(raw, &in));
}

static void test_ntp_pts_and_volume(void) {
    uint64_t rt = 1700000000000000ull;
    uint64_t mono = 50000000ull;
    /* 12 ms behind realtime -> 12 ms behind monotonic */
    uint64_t pts = lume_airplay_ntp_to_monotonic_us_at((rt - 12000ull) * 1000ull, rt, mono);
    assert(pts == mono - 12000ull);
    /* Zero NTP -> monotonic fallback */
    assert(lume_airplay_ntp_to_monotonic_us_at(0ull, rt, mono) == mono);
    /* Wild wall-clock jump (> 10 s) and extreme unsigned values -> monotonic fallback with zero UB */
    assert(lume_airplay_ntp_to_monotonic_us_at((rt + 60000000ull) * 1000ull, rt, mono) == mono);
    assert(lume_airplay_ntp_to_monotonic_us_at(UINT64_MAX, rt, mono) == mono);
    assert(lume_airplay_ntp_to_monotonic_us_at(1000ull, rt, mono) == mono);

    assert(lume_airplay_raop_db_to_gain(-144.0f) == 0.0f);
    assert(lume_airplay_raop_db_to_gain(0.0f) == 1.0f);
    assert(fabsf(lume_airplay_raop_db_to_gain(-6.0206f) - 0.5f) < 0.01f);
    assert(lume_airplay_raop_db_to_gain(NAN) == 0.0f);

    assert(lume_airplay_sample_rate_from_audio_format(0x40000ull) == 44100u);
    assert(lume_airplay_sample_rate_from_audio_format(0x100000ull) == 48000u);
    assert(lume_airplay_sample_rate_from_audio_format(0x200000ull) == 48000u);
}

static void test_alac_decoder_and_fuzz(void) {
    const uint32_t n = 352u;
    int16_t src[352u * 2u];
    for (uint32_t i = 0u; i < n; i++) {
        if (i >= 100u && i < 180u) {
            src[i * 2u] = 0;
            src[i * 2u + 1u] = 0;
        } else {
            src[i * 2u] = (int16_t)(16000.0 * sin(2.0 * M_PI * 440.0 * (double)i / 44100.0));
            src[i * 2u + 1u] = (int16_t)(14000.0 * sin(2.0 * M_PI * 440.0 * (double)i / 44100.0 + 0.2));
        }
    }

    uint8_t pkt[4096];
    int16_t dec[512 * 2];

    /* 1. Uncompressed ALAC roundtrip. */
    size_t ulen = encode_test_alac_uncompressed(src, n, pkt, sizeof(pkt));
    int got = lume_airplay_alac_decode(pkt, ulen, 352u, dec, 512u);
    assert(got == (int)n);
    assert(memcmp(src, dec, n * 2u * sizeof(int16_t)) == 0);

    /* 2. Compressed ALAC (independent channels, mix_res=0 + zero-run). */
    size_t clen0 = encode_test_alac_compressed(src, n, 0u, 0u, pkt, sizeof(pkt));
    got = lume_airplay_alac_decode(pkt, clen0, 352u, dec, 512u);
    assert(got == (int)n);
    assert(memcmp(src, dec, n * 2u * sizeof(int16_t)) == 0);

    /* 3. Compressed ALAC (mid/side decorrelated stereo, mix_bits=2, mix_res=1 + zero-run). */
    size_t clen1 = encode_test_alac_compressed(src, n, 2u, 1u, pkt, sizeof(pkt));
    got = lume_airplay_alac_decode(pkt, clen1, 352u, dec, 512u);
    assert(got == (int)n);
    assert(memcmp(src, dec, n * 2u * sizeof(int16_t)) == 0);

    /* 3b. P2-1: Mono SCE adaptive LPC (num_coefs=4, mode=0) and mode=15 (delta-first then LPC). */
    int16_t mono_src[128];
    for (uint32_t i = 0u; i < 128u; i++) {
        mono_src[i] = (int16_t)(8000.0 * sin(2.0 * M_PI * 660.0 * (double)i / 44100.0));
    }
    size_t mlen0 = encode_test_alac_mono_lpc(mono_src, 128u, 0u, pkt, sizeof(pkt));
    got = lume_airplay_alac_decode(pkt, mlen0, 352u, dec, 512u);
    assert(got == 128);
    for (uint32_t i = 0u; i < 128u; i++) {
        assert(dec[i * 2u] == mono_src[i] && dec[i * 2u + 1u] == mono_src[i]);
    }

    size_t mlen15 = encode_test_alac_mono_lpc(mono_src, 128u, 15u, pkt, sizeof(pkt));
    got = lume_airplay_alac_decode(pkt, mlen15, 352u, dec, 512u);
    assert(got == 128);
    for (uint32_t i = 0u; i < 128u; i++) {
        assert(dec[i * 2u] == mono_src[i] && dec[i * 2u + 1u] == mono_src[i]);
    }

    /* 4. Bounds & fuzz hardening: truncated + 2,000 deterministic malformed packets. */
    assert(lume_airplay_alac_decode(NULL, 10u, 352u, dec, 512u) == -1);
    assert(lume_airplay_alac_decode(pkt, 0u, 352u, dec, 512u) == -1);
    assert(lume_airplay_alac_decode(pkt, 2u, 352u, dec, 512u) == -1);
    for (size_t cut = 0u; cut < clen1; cut += 7u) {
        int r = lume_airplay_alac_decode(pkt, cut, 352u, dec, 512u);
        assert(r <= (int)n);
    }

    uint32_t rng = 0x13579BDFu;
    uint8_t fuzz[128];
    for (int iter = 0; iter < 2000; iter++) {
        size_t flen = (size_t)(rng % sizeof(fuzz));
        for (size_t j = 0u; j < flen; j++) {
            rng = rng * 1664525u + 1013904223u;
            fuzz[j] = (uint8_t)(rng >> 24);
        }
        int r = lume_airplay_alac_decode(fuzz, flen, 352u, dec, 512u);
        assert(r == -1 || (r > 0 && r <= 512));
    }
}

static void test_resampler_phase_continuity(void) {
    /* Resample 20 consecutive 352-frame 44.1 kHz packets of a 440 Hz sine wave -> 48 kHz
     * and verify ZERO click / slope discontinuity across every packet boundary. */
    lume_airplay_resampler_t rs;
    lume_airplay_resampler_init(&rs, 44100u);

    int16_t all_out[16384 * 2];
    size_t total_out = 0u;
    size_t sample_idx = 0u;
    for (int p = 0; p < 20; p++) {
        int16_t in[352 * 2];
        for (size_t i = 0u; i < 352u; i++) {
            int16_t v = (int16_t)(20000.0 * sin(2.0 * M_PI * 440.0 * (double)sample_idx / 44100.0));
            in[i * 2u] = v;
            in[i * 2u + 1u] = (int16_t)(-v);
            sample_idx++;
        }
        size_t produced = lume_airplay_resampler_process(
            &rs, in, 352u, all_out + total_out * 2u, 16384u - total_out);
        assert(produced > 350u && produced < 420u);
        total_out += produced;
    }

    /* Check output count matches 48000 / 44100 ratio closely. */
    double expected = (double)(20 * 352) * 48000.0 / 44100.0;
    assert(fabs((double)total_out - expected) < 8.0);

    /* Max sample-to-sample step of a 440 Hz 20000-amp sine at 48 kHz is ~1152.
     * Any boundary click would produce a huge jump (> 3000). */
    int max_step = 0;
    for (size_t i = 4u; i < total_out; i++) {
        int d = abs((int)all_out[i * 2u] - (int)all_out[(i - 1u) * 2u]);
        if (d > max_step) max_step = d;
    }
    assert(max_step < 1500);
}

/* ---- Injectable AAC Mock Decoder ---- */

typedef struct {
    int configured_count;
    int flush_count;
    uint8_t last_ct;
} mock_aac_ctx_t;

static bool mock_aac_configure(void *vctx, uint8_t ct, uint32_t sr, uint16_t ch, uint16_t spf) {
    (void)sr; (void)ch; (void)spf;
    mock_aac_ctx_t *m = (mock_aac_ctx_t *)vctx;
    m->configured_count++;
    m->last_ct = ct;
    return true;
}

static int mock_aac_decode(void *vctx, uint8_t ct, const uint8_t *in, size_t in_len,
                           int16_t *out, size_t max_out, uint32_t *out_sr) {
    (void)vctx; (void)ct;
    if (!in || in_len < 2u || max_out < 480u) return -1;
    for (size_t i = 0u; i < 480u; i++) {
        int16_t v = (int16_t)(12000.0 * sin(2.0 * M_PI * 1000.0 * (double)i / 48000.0));
        out[i * 2u] = v;
        out[i * 2u + 1u] = v;
    }
    if (out_sr) *out_sr = 48000u;
    return 480;
}

static void mock_aac_flush(void *vctx) {
    mock_aac_ctx_t *m = (mock_aac_ctx_t *)vctx;
    m->flush_count++;
}

typedef struct {
    size_t count;
    uint32_t total_frames;
    uint8_t last_pkt[36000];
    size_t last_len;
} sink_capture_t;

static void on_laf1_sink(void *ctx, const uint8_t *pkt, size_t len) {
    sink_capture_t *sc = (sink_capture_t *)ctx;
    sc->count++;
    lume_laf1_header_t h;
    assert(lume_laf1_decode_header(pkt, &h));
    sc->total_frames += h.frames;
    if (len <= sizeof(sc->last_pkt)) {
        memcpy(sc->last_pkt, pkt, len);
        sc->last_len = len;
    }
}

static void test_consent_aac_and_contract5_audio_bus_interop(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || tmp[0] == '\0') tmp = "/tmp";
    char sock_path[108];
    snprintf(sock_path, sizeof(sock_path), "%s/lume_ap_aud_%ld.sock", tmp, (long)getpid());
    (void)unlink(sock_path);

    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(lfd >= 0);
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    strncpy(un.sun_path, sock_path, sizeof(un.sun_path) - 1u);
    assert(bind(lfd, (struct sockaddr *)&un, (socklen_t)sizeof(un)) == 0);
    assert(listen(lfd, 4) == 0);

    lume_airplay_audio_t audio;
    lume_airplay_audio_init(&audio, 9001u);
    assert(lume_airplay_audio_set_socket(&audio, sock_path));

    sink_capture_t sc;
    memset(&sc, 0, sizeof(sc));
    lume_airplay_audio_set_sink(&audio, on_laf1_sink, &sc);

    mock_aac_ctx_t mctx = {0, 0, 0};
    lume_airplay_aac_decoder_ops_t ops = {
        .ctx = &mctx,
        .configure = mock_aac_configure,
        .decode = mock_aac_decode,
        .flush = mock_aac_flush,
        .destroy = NULL
    };
    lume_airplay_audio_set_aac_decoder(&audio, &ops);

    /* 1. Prepare big-endian PCM L16 stereo payload (44.1 kHz, 352 frames). */
    uint8_t pcm_be[352u * 4u];
    for (size_t i = 0u; i < 352u; i++) {
        int16_t s = (int16_t)(18000.0 * sin(2.0 * M_PI * 500.0 * (double)i / 44100.0));
        uint16_t u = (uint16_t)s;
        pcm_be[i * 4u + 0u] = (uint8_t)(u >> 8);
        pcm_be[i * 4u + 1u] = (uint8_t)(u & 0xffu);
        pcm_be[i * 4u + 2u] = (uint8_t)(u >> 8);
        pcm_be[i * 4u + 3u] = (uint8_t)(u & 0xffu);
    }

    /* Fail-closed consent gate: ZERO audio emitted before admission! */
    assert(!lume_airplay_audio_process(&audio, LUME_RAOP_CT_PCM, pcm_be, sizeof(pcm_be), 0ull, false));
    assert(sc.count == 0u);
    assert(audio.packets_blocked_consent == 1u);
    struct pollfd lpfd = {lfd, POLLIN, 0};
    assert(poll(&lpfd, 1, 20) == 0);

    /* 2. Once admitted: PCM, AAC-ELD, and AAC-LC decode & forward over Unix socket! */
    lume_airplay_audio_on_format(&audio, LUME_RAOP_CT_PCM, 352u, 0x40000ull);
    assert(lume_airplay_audio_process(&audio, LUME_RAOP_CT_PCM, pcm_be, sizeof(pcm_be), 0ull, true));
    assert(sc.count == 1u);

    int cfd = accept(lfd, NULL, NULL);
    assert(cfd >= 0);

    /* Read complete LAF1 packet from socket and push into real Contract 5 LumeAudioBus! */
    uint8_t hdr_raw[LUME_LAF1_HEADER_SIZE];
    size_t got = 0u;
    while (got < sizeof(hdr_raw)) {
        ssize_t n = recv(cfd, hdr_raw + got, sizeof(hdr_raw) - got, 0);
        assert(n > 0);
        got += (size_t)n;
    }
    lume_laf1_header_t hdr;
    assert(lume_laf1_decode_header(hdr_raw, &hdr));
    assert(hdr.tile_id == 9001u && hdr.sample_rate_hz == 48000u && hdr.channels == 2u);

    uint8_t *full_pkt = (uint8_t *)malloc(LUME_LAF1_HEADER_SIZE + hdr.data_bytes);
    assert(full_pkt != NULL);
    memcpy(full_pkt, hdr_raw, LUME_LAF1_HEADER_SIZE);
    size_t pgot = 0u;
    while (pgot < hdr.data_bytes) {
        ssize_t n = recv(cfd, full_pkt + LUME_LAF1_HEADER_SIZE + pgot, hdr.data_bytes - pgot, 0);
        assert(n > 0);
        pgot += (size_t)n;
    }

    LumeAudioBus *bus = NULL;
    assert(lume_audio_bus_create(NULL, &bus) == LUME_AUDIO_OK);
    assert(lume_audio_bus_attach_tile(bus, 9001u) == LUME_AUDIO_OK);
    assert(lume_audio_bus_set_focused_tile(bus, 9001u) == LUME_AUDIO_OK);

    size_t written = 0u;
    assert(lume_laf1_push_to_audio_bus(bus, full_pkt, LUME_LAF1_HEADER_SIZE + hdr.data_bytes, &written) == LUME_AUDIO_OK);
    assert(written == hdr.frames);

    /* Also test AAC-ELD (ct=8) and AAC-LC (ct=4) through the pluggable decoder into LumeAudioBus. */
    const uint8_t fake_aac[8] = {0xDE, 0xAD, 0xBE, 0xEF, 1, 2, 3, 4};
    assert(lume_airplay_audio_process(&audio, LUME_RAOP_CT_AAC_ELD, fake_aac, sizeof(fake_aac), 0ull, true));
    assert(mctx.configured_count == 1 && mctx.last_ct == LUME_RAOP_CT_AAC_ELD);
    assert(lume_laf1_push_to_audio_bus(bus, sc.last_pkt, sc.last_len, &written) == LUME_AUDIO_OK);
    assert(written == 480u);

    assert(lume_airplay_audio_process(&audio, LUME_RAOP_CT_AAC_LC, fake_aac, sizeof(fake_aac), 0ull, true));
    assert(mctx.configured_count == 2 && mctx.last_ct == LUME_RAOP_CT_AAC_LC);

    lume_airplay_audio_on_flush(&audio);
    assert(mctx.flush_count == 1);

    /* Render mixed output from real LumeAudioBus and confirm non-silent valid stereo output. */
    int16_t rendered[512 * 2];
    size_t nrend = lume_audio_bus_render_s16(bus, rendered, 512u);
    assert(nrend == 512u);
    int peak = 0;
    for (size_t i = 0u; i < 512u * 2u; i++) {
        int a = abs((int)rendered[i]);
        if (a > peak) peak = a;
    }
    assert(peak > 1000);

    free(full_pkt);
    lume_audio_bus_destroy(bus);
    lume_airplay_audio_destroy(&audio);
    close(cfd);
    close(lfd);
    (void)unlink(sock_path);
}

static void wait_ingress(LumeAudioLaf1Ingress *in, uint64_t pushed, uint64_t rejected,
                         LumeAudioLaf1IngressStats *st) {
    for (int i = 0; i < 400; i++) {
        lume_audio_laf1_ingress_get_stats(in, st);
        if (st->packets_pushed >= pushed && st->packets_rejected >= rejected) return;
        struct timespec ts = {0, 5000000L};
        nanosleep(&ts, NULL);
    }
}

/* The receiver's audio module talks to the box's LAF1 ingress (box/audio) as in the APK. */
static void test_receiver_to_box_audio_ingress(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || tmp[0] == '\0' || strlen(tmp) > 48u) tmp = "/tmp"; /* sun_path: 104 bytes on macOS */
    char dir[96];
    snprintf(dir, sizeof(dir), "%s/lume-ap-ingress-XXXXXX", tmp);
    assert(mkdtemp(dir) != NULL);
    char sock_path[128];
    snprintf(sock_path, sizeof(sock_path), "%s/airplay.sock", dir);

    LumeAudioBus *bus = NULL;
    assert(lume_audio_bus_create(NULL, &bus) == LUME_AUDIO_OK);
    assert(lume_audio_bus_attach_tile(bus, 9001u) == LUME_AUDIO_OK);
    assert(lume_audio_bus_set_focused_tile(bus, 9001u) == LUME_AUDIO_OK);
    LumeAudioLaf1Ingress *in = NULL;
    assert(lume_audio_laf1_ingress_create(bus, sock_path, 9001u, &in) == LUME_AUDIO_OK);

    lume_airplay_audio_t *audio = (lume_airplay_audio_t *)calloc(1u, sizeof(*audio));
    assert(audio != NULL);
    lume_airplay_audio_init(audio, 9001u);
    assert(lume_airplay_audio_set_socket(audio, sock_path));
    lume_airplay_audio_on_format(audio, LUME_RAOP_CT_PCM, 352u, 0x40000ull);

    uint8_t pcm_be[352u * 4u];
    for (size_t i = 0u; i < 352u; i++) {
        uint16_t u = (uint16_t)(int16_t)(18000.0 * sin(2.0 * M_PI * 500.0 * (double)i / 44100.0));
        pcm_be[i * 4u + 0u] = pcm_be[i * 4u + 2u] = (uint8_t)(u >> 8);
        pcm_be[i * 4u + 1u] = pcm_be[i * 4u + 3u] = (uint8_t)(u & 0xffu);
    }

    /* Before consent nothing reaches the box. */
    LumeAudioLaf1IngressStats st;
    assert(!lume_airplay_audio_process(audio, LUME_RAOP_CT_PCM, pcm_be, sizeof(pcm_be), 0ull, false));
    struct timespec settle = {0, 50000000L};
    nanosleep(&settle, NULL);
    lume_audio_laf1_ingress_get_stats(in, &st);
    assert(st.connections_accepted == 0u && st.packets_pushed == 0u);

    /* Admitted: four RAOP packets, resampled to 48 kHz, arrive on the bus and play. */
    for (int i = 0; i < 4; i++) {
        assert(lume_airplay_audio_process(audio, LUME_RAOP_CT_PCM, pcm_be, sizeof(pcm_be), 0ull, true));
    }
    wait_ingress(in, 4u, 0u, &st);
    assert(st.connections_accepted == 1u && st.packets_pushed == 4u && st.packets_rejected == 0u);
    assert(st.frames_pushed > 4u * 352u && st.frames_dropped == 0u);
    assert(audio->packets_forwarded == 4u && audio->packets_send_dropped == 0u);
    LumeAudioTileStats ts;
    assert(lume_audio_bus_get_tile_stats(bus, 9001u, &ts) == LUME_AUDIO_OK);
    assert(ts.pushed_frames == st.frames_pushed);
    int16_t rendered[1024 * 2];
    assert(lume_audio_bus_render_s16(bus, rendered, 1024u) == 1024u);
    int peak = 0;
    for (size_t i = 0u; i < 1024u * 2u; i++) {
        int a = abs((int)rendered[i]);
        if (a > peak) peak = a;
    }
    assert(peak > 1000);

    /* A receiver started with another tile id is refused (fail-closed), not mixed in. */
    lume_airplay_audio_t *other = (lume_airplay_audio_t *)calloc(1u, sizeof(*other));
    assert(other != NULL);
    lume_airplay_audio_init(other, 9002u);
    assert(lume_airplay_audio_set_socket(other, sock_path));
    lume_airplay_audio_on_format(other, LUME_RAOP_CT_PCM, 352u, 0x40000ull);
    (void)lume_airplay_audio_process(other, LUME_RAOP_CT_PCM, pcm_be, sizeof(pcm_be), 0ull, true);
    wait_ingress(in, 4u, 1u, &st);
    assert(st.packets_rejected == 1u && st.packets_pushed == 4u);

    lume_airplay_audio_destroy(other);
    free(other);
    lume_airplay_audio_destroy(audio);
    free(audio);
    lume_audio_laf1_ingress_destroy(in);
    lume_audio_bus_destroy(bus);
    assert(rmdir(dir) == 0);
}

static int mock_aac_overflow_decode(void *vctx, uint8_t ct, const uint8_t *in, size_t in_len,
                                    int16_t *out, size_t max_out, uint32_t *out_sr) {
    (void)vctx; (void)ct; (void)in; (void)in_len; (void)out; (void)max_out; (void)out_sr;
    return (int)LUME_AIRPLAY_ALAC_MAX_SPF + 1;
}

static void test_aac_decoded_frames_upper_bound(void) {
    lume_airplay_audio_t *audio = (lume_airplay_audio_t *)calloc(1u, sizeof(*audio));
    assert(audio != NULL);
    lume_airplay_audio_init(audio, 9001u);
    lume_airplay_aac_decoder_ops_t bad_ops = {
        .ctx = NULL,
        .configure = NULL,
        .decode = mock_aac_overflow_decode,
        .flush = NULL,
        .destroy = NULL
    };
    lume_airplay_audio_set_aac_decoder(audio, &bad_ops);
    const uint8_t pkt[4] = {1, 2, 3, 4};
    assert(!lume_airplay_audio_process(audio, LUME_RAOP_CT_AAC_LC, pkt, sizeof(pkt), 0ull, true));
    assert(audio->packets_decode_failed == 1u);
    lume_airplay_audio_destroy(audio);
    free(audio);
}

int main(void) {
    test_laf1_header_layout();
    test_ntp_pts_and_volume();
    test_alac_decoder_and_fuzz();
    test_resampler_phase_continuity();
    test_consent_aac_and_contract5_audio_bus_interop();
    test_receiver_to_box_audio_ingress();
    test_aac_decoded_frames_upper_bound();
    printf("[PASS] box/airplay airplay_audio + Contract 5 LumeAudioBus interop tests\n");
    return 0;
}
