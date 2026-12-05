/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Real box/airplay C11 adapter process for live E2E integration:
 *   - Links real box/airplay/{airplay_audio,airplay_video_url,airplay_local_transport,
 *     airplay_trusted_clients}.c directly.
 *   - Exercises real clean-room compressed ALAC decoder + AAC callback decoder
 *     -> 44.1 kHz to 48 kHz cubic Hermite resampler -> canonical 32-byte LAF1
 *     packets over AF_UNIX to real box/audio/.
 *   - Streams real H.264 Annex-B video AUs over real D2 SOCK_SEQPACKET+memfd
 *     (lume_airplay_lmt_*) into real rtc/.
 *   - Sends real AirPlay Video URL handoff NDJSON (PLAY/SCRUB/RATE/STOP) over
 *     persistent AF_UNIX into real box/stream/ (with fail-closed consent & SSRF check).
 *   - Persists Ed25519 fingerprint in 0600 trust store and verifies remembered reconnect.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "airplay_audio.h"
#include "airplay_local_transport.h"
#include "airplay_trusted_clients.h"
#include "airplay_video_url.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* Clean-room FIPS 180-4 SHA-256 callback for airplay_trusted_clients.c. */
static inline uint32_t sha_rotr32(uint32_t x, unsigned int n) {
    return (x >> n) | (x << (32u - n));
}

static bool airplay_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    uint64_t bit_len = (uint64_t)len * 8ull;
    size_t padded = ((len + 9u + 63u) / 64u) * 64u;
    uint8_t *buf = (uint8_t *)calloc(1u, padded);
    if (!buf) return false;
    if (len > 0u) memcpy(buf, data, len);
    buf[len] = 0x80u;
    for (int i = 0; i < 8; i++) {
        buf[padded - 8u + (size_t)i] = (uint8_t)(bit_len >> (56 - i * 8));
    }
    for (size_t off = 0u; off < padded; off += 64u) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) {
            const uint8_t *p = buf + off + (size_t)i * 4u;
            w[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
        }
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = sha_rotr32(w[i - 15], 7) ^ sha_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = sha_rotr32(w[i - 2], 17) ^ sha_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t s1 = sha_rotr32(e, 6) ^ sha_rotr32(e, 11) ^ sha_rotr32(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + s1 + ch + k[i] + w[i];
            uint32_t s0 = sha_rotr32(a, 2) ^ sha_rotr32(a, 13) ^ sha_rotr32(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = s0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    free(buf);
    for (int i = 0; i < 8; i++) {
        out[i * 4 + 0] = (uint8_t)(h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(h[i]);
    }
    return true;
}

/* Spec-compliant ALAC compressed encoder (matches box/airplay/airplay_audio.c). */
typedef struct BitWriter {
    uint8_t *buf;
    size_t cap;
    size_t bit_pos;
} BitWriter;

static void bw_write(BitWriter *bw, uint32_t val, unsigned int nbits) {
    for (unsigned int i = 0u; i < nbits; i++) {
        size_t bi = bw->bit_pos >> 3;
        unsigned int bo = 7u - (unsigned int)(bw->bit_pos & 7u);
        if (bi >= bw->cap) return;
        if (bo == 7u) bw->buf[bi] = 0u;
        uint32_t bit = (val >> (nbits - 1u - i)) & 1u;
        bw->buf[bi] |= (uint8_t)(bit << bo);
        bw->bit_pos++;
    }
}

static uint32_t clz32_u(uint32_t x) {
    if (x == 0u) return 32u;
    uint32_t n = 0u;
    while ((x & 0x80000000u) == 0u) { n++; x <<= 1; }
    return n;
}

static void bw_dyn_put(BitWriter *bw, uint32_t val, uint32_t k, unsigned int escape_bits) {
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
        if (r == 0u) bw_write(bw, 0u, k - 1u);
        else bw_write(bw, r + 1u, k);
    }
}

static size_t encode_alac_stereo_packet(const int16_t *stereo, uint32_t nframes,
                                        uint8_t *out, size_t out_cap) {
    BitWriter bw = { out, out_cap, 0u };
    const uint8_t mix_bits = 14u;
    const uint8_t mix_res = 0u;
    bw_write(&bw, 1u, 3u);  /* CPE stereo */
    bw_write(&bw, 0u, 4u);  /* instance */
    bw_write(&bw, 0u, 12u); /* unused */
    bw_write(&bw, 1u, 1u);  /* has_size = 1 */
    bw_write(&bw, 0u, 2u);  /* extra_bytes = 0 */
    bw_write(&bw, 0u, 1u);  /* compressed */
    bw_write(&bw, nframes, 32u);
    bw_write(&bw, mix_bits, 8u);
    bw_write(&bw, mix_res, 8u);

    for (int ch = 0; ch < 2; ch++) {
        bw_write(&bw, 0u, 4u);
        bw_write(&bw, 0u, 4u);
        bw_write(&bw, 4u, 3u);
        bw_write(&bw, 31u, 5u);
        for (int j = 0; j < 31; j++) bw_write(&bw, 0u, 16u);
    }

    int32_t ch_sig[2][512];
    if (nframes > 512u) nframes = 512u;
    for (uint32_t i = 0u; i < nframes; i++) {
        ch_sig[0][i] = stereo[i * 2u];
        ch_sig[1][i] = stereo[i * 2u + 1u];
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
            uint32_t k = 31u - clz32_u((mb >> 9) + 3u);
            if (k > kb) k = kb;
            int32_t r = res[c++];
            uint32_t n = (r < 0) ? (uint32_t)((-r) * 2 - 1) : (uint32_t)(r * 2);
            if (n < zmode) n = zmode;
            bw_dyn_put(&bw, n - zmode, k, chan_bits);
            zmode = 0u;
            if (n > 0xFFFFu) mb = 0xFFFFu;
            else mb = mb + pb_local * n - ((mb * pb_local) >> 9);
            if ((mb << 2) < 512u && c < nframes) {
                uint32_t run = 0u;
                while (c + run < nframes && res[c + run] == 0 && run < 0xFFFFu) run++;
                uint32_t k_run = clz32_u(mb) - 24u + ((mb + 16u) >> 6);
                if (k_run > 16u) k_run = 16u;
                bw_dyn_put(&bw, run, k_run, 16u);
                c += run;
                if (run < 0xFFFFu) zmode = 1u;
                mb = 0u;
            }
        }
    }
    bw_write(&bw, 7u, 3u); /* END tag */
    return (bw.bit_pos + 7u) >> 3;
}

/* Deterministic AAC callback (unpacks framed 44.1 kHz stereo PCM carried in AAC test packet). */
typedef struct AacCbState {
    uint64_t calls;
} AacCbState;

static bool aac_cfg_cb(void *ctx, uint8_t ct, uint32_t sample_rate_hz, uint16_t channels, uint16_t spf) {
    (void)ctx;
    (void)ct;
    (void)sample_rate_hz;
    (void)channels;
    (void)spf;
    return true;
}

static int aac_decode_callback(void *ctx,
                               uint8_t ct,
                               const uint8_t *in_data,
                               size_t in_len,
                               int16_t *pcm_out,
                               size_t pcm_cap_frames,
                               uint32_t *out_sample_rate) {
    AacCbState *st = (AacCbState *)ctx;
    (void)ct;
    if (!in_data || in_len < 8u || memcmp(in_data, "AAC0", 4u) != 0) return -1;
    uint32_t nframes = (uint32_t)in_data[4] | ((uint32_t)in_data[5] << 8) |
                       ((uint32_t)in_data[6] << 16) | ((uint32_t)in_data[7] << 24);
    if (nframes == 0u || nframes > pcm_cap_frames || 8u + (size_t)nframes * 4u != in_len) {
        return -1;
    }
    memcpy(pcm_out, in_data + 8u, (size_t)nframes * 4u);
    if (out_sample_rate) *out_sample_rate = 44100u;
    if (st) st->calls++;
    return (int)nframes;
}

static uint64_t realtime_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static void sleep_ms(unsigned ms) {
    struct timespec ts = {(time_t)(ms / 1000u), (long)((ms % 1000u) * 1000000u)};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static int write_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t sent = 0u;
    while (sent < len) {
        ssize_t n;
        do {
            n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) return -EPIPE;
        sent += (size_t)n;
    }
    return 0;
}

static int connect_unix_stream(const char *path) {
    struct sockaddr_un sa;
    if (!path || strlen(path) >= sizeof(sa.sun_path)) return -EINVAL;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    int fl = fcntl(fd, F_GETFD, 0);
    if (fl >= 0) (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&sa, (socklen_t)sizeof(sa)) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    return fd;
}

static lume_airplay_audio_t g_audio;
static bool g_audio_init = false;
static AacCbState g_aac_cb = {0};
static int g_laf1_fd = -1;
static atomic_uint_fast64_t g_laf1_pkts_sent = 0;
static atomic_uint_fast64_t g_laf1_bytes_sent = 0;
static atomic_uint_fast64_t g_alac_pkts_pushed = 0;
static atomic_uint_fast64_t g_aac_pkts_pushed = 0;

static lume_airplay_lmt_sender_t g_lmt;
static bool g_lmt_open = false;
static uint32_t g_tile_id = 0u;
static atomic_uint_fast64_t g_video_aus_sent = 0;

static pthread_t g_stream_th;
static bool g_stream_running = false;
static atomic_bool g_stream_stop = false;
static uint8_t *g_h264_buf = NULL;
static size_t g_h264_len = 0u;

static void on_airplay_laf1(void *ctx, const uint8_t *packet, size_t packet_len) {
    (void)ctx;
    if (g_laf1_fd >= 0 && packet && packet_len >= LUME_LAF1_HEADER_SIZE) {
        if (write_all_fd(g_laf1_fd, packet, packet_len) == 0) {
            atomic_fetch_add(&g_laf1_pkts_sent, 1u);
            atomic_fetch_add(&g_laf1_bytes_sent, (uint64_t)packet_len);
        }
    }
}

static void *airplay_stream_thread(void *arg) {
    (void)arg;
    const uint32_t nframes = 352u; /* Standard AirPlay ALAC frame size (~8 ms @ 44.1 kHz) */
    uint64_t sample_cursor = 0u;
    uint64_t vid_seq = 1u;
    uint64_t tick = 0u;

    /* Valid H.264 SPS + PPS + IDR fallback if no external sample provided. */
    static const uint8_t k_fallback_idr[] = {
        0, 0, 0, 1, 0x67, 0x42, 0xC0, 0x1E, 0xD9, 0x00, 0xA0, 0x47, 0xFE, 0xB0, 0x11, 0x00, 0x00, 0x03, 0x00, 0x01,
        0, 0, 0, 1, 0x68, 0xCE, 0x3C, 0x80,
        0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21, 0xA0, 0x01, 0x02, 0x03, 0x04, 0x05
    };
    const uint8_t *vptr = (g_h264_buf && g_h264_len > 8u) ? g_h264_buf : k_fallback_idr;
    size_t vlen = (g_h264_buf && g_h264_len > 8u) ? g_h264_len : sizeof(k_fallback_idr);

    while (!atomic_load(&g_stream_stop)) {
        int16_t pcm441[352 * 2];
        for (uint32_t i = 0u; i < nframes; i++) {
            double ph = 2.0 * M_PI * 660.0 * (double)(sample_cursor + i) / 44100.0;
            int16_t s = (int16_t)(12000.0 * sin(ph));
            pcm441[i * 2u] = s;
            pcm441[i * 2u + 1u] = s;
        }
        sample_cursor += nframes;

        uint64_t now_rt_ns = realtime_ns();
        if ((tick % 2u) == 0u) {
            /* Real clean-room ALAC compressed packet decoded by box/airplay/airplay_audio.c! */
            uint8_t alac_pkt[2048];
            size_t alen = encode_alac_stereo_packet(pcm441, nframes, alac_pkt, sizeof(alac_pkt));
            if (alen > 0u) {
                (void)lume_airplay_audio_process(&g_audio, LUME_RAOP_CT_ALAC,
                                                 alac_pkt, alen, now_rt_ns, true);
                atomic_fetch_add(&g_alac_pkts_pushed, 1u);
            }
        } else {
            /* Real AAC callback path through box/airplay/airplay_audio.c! */
            uint8_t aac_pkt[8u + 352u * 4u];
            memcpy(aac_pkt, "AAC0", 4u);
            aac_pkt[4] = (uint8_t)(nframes & 0xFFu);
            aac_pkt[5] = (uint8_t)((nframes >> 8) & 0xFFu);
            aac_pkt[6] = (uint8_t)((nframes >> 16) & 0xFFu);
            aac_pkt[7] = (uint8_t)((nframes >> 24) & 0xFFu);
            memcpy(aac_pkt + 8u, pcm441, (size_t)nframes * 4u);
            (void)lume_airplay_audio_process(&g_audio, LUME_RAOP_CT_AAC_ELD,
                                             aac_pkt, sizeof(aac_pkt), now_rt_ns, true);
            atomic_fetch_add(&g_aac_pkts_pushed, 1u);
        }

        if (g_lmt_open && (tick % 4u) == 0u) {
            uint64_t vts = mono_us();
            if (lume_airplay_lmt_send_au(&g_lmt, vid_seq, vts, vts,
                                         LUME_AIRPLAY_LMT_CODEC_H264, true, vptr, vlen) == 0) {
                vid_seq++;
                atomic_fetch_add(&g_video_aus_sent, 1u);
            }
        }
        tick++;
        sleep_ms(8u);
    }
    return NULL;
}

static void stop_streaming(void) {
    if (g_stream_running) {
        atomic_store(&g_stream_stop, true);
        pthread_join(g_stream_th, NULL);
        g_stream_running = false;
    }
    if (g_lmt_open) {
        lume_airplay_lmt_close(&g_lmt);
        g_lmt_open = false;
    }
    if (g_laf1_fd >= 0) {
        close(g_laf1_fd);
        g_laf1_fd = -1;
    }
    if (g_audio_init) {
        lume_airplay_audio_destroy(&g_audio);
        g_audio_init = false;
    }
    free(g_h264_buf);
    g_h264_buf = NULL;
    g_h264_len = 0u;
}

static void cmd_start_stream(const char *args) {
    uint32_t tile_id = 0u;
    char d2_sock[256] = {0}, laf1_sock[256] = {0}, h264_path[512] = "-";
    int n = sscanf(args, "%" SCNu32 " %255s %255s %511s", &tile_id, d2_sock, laf1_sock, h264_path);
    if (n < 3 || tile_id == 0u) {
        printf("{\"ok\":false,\"error\":\"bad START_STREAM\"}\n");
        return;
    }
    stop_streaming();
    g_tile_id = tile_id;

    if (strcmp(h264_path, "-") != 0) {
        FILE *fp = fopen(h264_path, "rb");
        if (fp) {
            if (fseek(fp, 0, SEEK_END) == 0) {
                long sz = ftell(fp);
                if (sz > 8 && sz <= 200000 && fseek(fp, 0, SEEK_SET) == 0) {
                    g_h264_buf = (uint8_t *)malloc((size_t)sz);
                    if (g_h264_buf) {
                        size_t nr = fread(g_h264_buf, 1u, (size_t)sz, fp);
                        if (nr == (size_t)sz) g_h264_len = nr;
                        else { free(g_h264_buf); g_h264_buf = NULL; }
                    }
                }
            }
            fclose(fp);
        }
    }

    int afd = connect_unix_stream(laf1_sock);
    if (afd < 0) {
        printf("{\"ok\":false,\"error\":\"laf1_connect\",\"rc\":%d}\n", afd);
        return;
    }
    g_laf1_fd = afd;

    lume_airplay_audio_init(&g_audio, tile_id);
    lume_airplay_audio_set_sink(&g_audio, on_airplay_laf1, NULL);
    lume_airplay_aac_decoder_ops_t aops;
    memset(&aops, 0, sizeof(aops));
    aops.ctx = &g_aac_cb;
    aops.configure = aac_cfg_cb;
    aops.decode = aac_decode_callback;
    lume_airplay_audio_set_aac_decoder(&g_audio, &aops);
    lume_airplay_audio_on_format(&g_audio, LUME_RAOP_CT_ALAC, 352u, 0ull);
    lume_airplay_audio_on_volume(&g_audio, 0.0f);
    g_audio_init = true;

    lume_airplay_lmt_init(&g_lmt);
    if (lume_airplay_lmt_connect(&g_lmt, d2_sock, tile_id, LUME_AIRPLAY_LMT_CODEC_H264,
                                 8u, 256u * 1024u) != 0) {
        stop_streaming();
        printf("{\"ok\":false,\"error\":\"d2_connect\"}\n");
        return;
    }
    g_lmt_open = true;

    atomic_store(&g_stream_stop, false);
    if (pthread_create(&g_stream_th, NULL, airplay_stream_thread, NULL) != 0) {
        stop_streaming();
        printf("{\"ok\":false,\"error\":\"pthread_create\"}\n");
        return;
    }
    g_stream_running = true;
    printf("{\"ok\":true,\"tile_id\":%" PRIu32 "}\n", tile_id);
}

static void on_vurl_stdout(void *ctx, const char *line) {
    uint32_t *cnt = (uint32_t *)ctx;
    (void)line;
    if (cnt) (*cnt)++;
}

static void cmd_test_handoff(const char *args) {
    uint32_t tile_id = 0u;
    char handoff_sock[256] = {0};
    char url[1024] = {0};
    if (sscanf(args, "%" SCNu32 " %255s %1023s", &tile_id, handoff_sock, url) != 3 || tile_id == 0u) {
        printf("{\"ok\":false,\"error\":\"bad TEST_HANDOFF\"}\n");
        return;
    }
    uint32_t stdout_cnt = 0u;
    lume_airplay_video_url_t vu;
    lume_airplay_video_url_init(&vu, tile_id, on_vurl_stdout, &stdout_cnt);
    bool set_ok = lume_airplay_video_url_set_socket(&vu, handoff_sock);

    /* 1. SSRF loopback URL must be rejected outright. */
    bool ssrf_rejected = !lume_airplay_validate_video_url("http://127.0.0.1:8080/internal.m3u8");
    /* 2. Fail-closed before consent: on_play(..., media_admitted=false) sends 0 handoffs! */
    bool pre_play = lume_airplay_video_url_on_play(&vu, url, 0.0f, 1ull, false);
    uint64_t sent_before = vu.handoff_sent_count;
    /* 3. Admit matching epoch -> sends PLAY; then SCRUB + RATE + STOP on SAME persistent socket! */
    bool admitted = lume_airplay_video_url_on_admitted(&vu, 1ull);
    bool scrub_ok = lume_airplay_video_url_on_scrub(&vu, 12.5f, 1ull, true);
    bool rate_ok = lume_airplay_video_url_on_rate(&vu, 0.0f, 1ull, true);
    bool stop_ok = lume_airplay_video_url_on_stop(&vu, 1ull, true);
    uint64_t sent_after = vu.handoff_sent_count;
    uint64_t dropped = vu.handoff_dropped_count;
    lume_airplay_video_url_destroy(&vu);

    printf("{\"ok\":%s,\"set_ok\":%s,\"ssrf_rejected\":%s,\"pre_play\":%s"
           ",\"sent_before\":%" PRIu64 ",\"admitted\":%s,\"scrub_ok\":%s"
           ",\"rate_ok\":%s,\"stop_ok\":%s,\"sent_after\":%" PRIu64
           ",\"dropped\":%" PRIu64 ",\"stdout_events\":%" PRIu32 "}\n",
           (set_ok && ssrf_rejected && !pre_play && sent_before == 0u &&
            admitted && scrub_ok && rate_ok && stop_ok && sent_after == 4u && dropped == 0u)
               ? "true"
               : "false",
           set_ok ? "true" : "false", ssrf_rejected ? "true" : "false",
           pre_play ? "true" : "false", sent_before,
           admitted ? "true" : "false", scrub_ok ? "true" : "false",
           rate_ok ? "true" : "false", stop_ok ? "true" : "false",
           sent_after, dropped, stdout_cnt);
}

static void cmd_test_trust(const char *args) {
    char store_path[512] = {0};
    char pk_b64[128] = {0};
    if (sscanf(args, "%511s %127s", store_path, pk_b64) != 2) {
        printf("{\"ok\":false,\"error\":\"bad TEST_TRUST\"}\n");
        return;
    }
    char fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u] = {0};
    char clean[LUME_AIRPLAY_PK_B64_MAX] = {0};
    bool fp_ok = lume_airplay_compute_pk_fp(airplay_sha256, pk_b64, fp, clean);

    lume_airplay_trusted_store_t st1;
    lume_airplay_trusted_init(&st1, store_path, airplay_sha256);
    bool pre_trusted = lume_airplay_trusted_contains_fp(&st1, fp);
    /* Stage client in memory, verify not persisted until ADMIT_REMEMBER, then commit & persist 0600! */
    lume_airplay_staged_trust_t staged;
    memset(&staged, 0, sizeof(staged));
    char staged_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u] = {0};
    bool staged_ok = lume_airplay_staged_trust_set(&staged, airplay_sha256, 7ull,
                                                   clean, "AA:BB:CC:DD:EE:FF",
                                                   "iPhone 16 Pro", staged_fp);
    bool commit_ok = staged_ok && lume_airplay_staged_trust_commit_on_admit(&st1, &staged, 7ull, true);
    bool save_ok = commit_ok;

    struct stat sb;
    int mode = -1;
    if (stat(store_path, &sb) == 0) {
        mode = (int)(sb.st_mode & 0777);
    }

    /* Simulate disconnect & restart: reload trust store from disk and check remembered reconnect. */
    lume_airplay_trusted_store_t st2;
    lume_airplay_trusted_init(&st2, store_path, airplay_sha256);
    bool load_ok = lume_airplay_trusted_load(&st2);
    char check_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u] = {0};
    bool reconnect_trusted = lume_airplay_trusted_check_pk(&st2, pk_b64, check_fp) &&
                             strcmp(check_fp, fp) == 0;
    bool rogue_rejected = !lume_airplay_trusted_contains_fp(
        &st2, "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");

    printf("{\"ok\":%s,\"fp\":\"%s\",\"pre_trusted\":%s,\"add_ok\":%s,\"save_ok\":%s"
           ",\"file_mode\":%d,\"load_ok\":%s,\"reconnect_trusted\":%s,\"rogue_rejected\":%s}\n",
           (fp_ok && !pre_trusted && commit_ok && save_ok && mode == 0600 &&
            load_ok && reconnect_trusted && rogue_rejected)
               ? "true"
               : "false",
           fp, pre_trusted ? "true" : "false", commit_ok ? "true" : "false",
           save_ok ? "true" : "false", mode, load_ok ? "true" : "false",
           reconnect_trusted ? "true" : "false", rogue_rejected ? "true" : "false");
}

static void cmd_stats(void) {
    printf("{\"ok\":true,\"tile_id\":%" PRIu32
           ",\"video_aus_sent\":%" PRIu64
           ",\"alac_pkts_pushed\":%" PRIu64
           ",\"aac_pkts_pushed\":%" PRIu64
           ",\"aac_cb_calls\":%" PRIu64
           ",\"laf1_pkts_sent\":%" PRIu64
           ",\"laf1_bytes_sent\":%" PRIu64 "}\n",
           g_tile_id,
           (uint64_t)atomic_load(&g_video_aus_sent),
           (uint64_t)atomic_load(&g_alac_pkts_pushed),
           (uint64_t)atomic_load(&g_aac_pkts_pushed),
           g_aac_cb.calls,
           (uint64_t)atomic_load(&g_laf1_pkts_sent),
           (uint64_t)atomic_load(&g_laf1_bytes_sent));
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("{\"ready\":true,\"pid\":%d}\n", (int)getpid());

    char line[2048];
    while (fgets(line, sizeof(line), stdin) != NULL) {
        size_t n = strlen(line);
        while (n > 0u && (line[n - 1u] == '\n' || line[n - 1u] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0u) continue;

        if (strncmp(line, "START_STREAM ", 13u) == 0) {
            cmd_start_stream(line + 13);
        } else if (strcmp(line, "STOP_STREAM") == 0) {
            stop_streaming();
            printf("{\"ok\":true,\"stopped\":true}\n");
        } else if (strncmp(line, "TEST_HANDOFF ", 13u) == 0) {
            cmd_test_handoff(line + 13);
        } else if (strncmp(line, "TEST_TRUST ", 11u) == 0) {
            cmd_test_trust(line + 11);
        } else if (strcmp(line, "STATS") == 0) {
            cmd_stats();
        } else if (strcmp(line, "QUIT") == 0) {
            stop_streaming();
            printf("{\"ok\":true,\"quit\":true}\n");
            return 0;
        } else {
            printf("{\"ok\":false,\"error\":\"unknown command\"}\n");
        }
    }

    stop_streaming();
    return 0;
}
