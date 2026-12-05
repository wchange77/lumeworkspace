/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_ml_crypto.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/syscall.h>
#endif

/* ---- Portable FIPS 180-4 SHA-256 ---- */

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t buf[64];
    size_t buf_len;
} MlSha256Ctx;

static const uint32_t k_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static void sha256_transform(MlSha256Ctx *ctx, const uint8_t block[64]) {
    uint32_t w[64];
    for (size_t i = 0u; i < 16u; i++) {
        w[i] = ((uint32_t)block[i * 4u] << 24) |
               ((uint32_t)block[i * 4u + 1u] << 16) |
               ((uint32_t)block[i * 4u + 2u] << 8) |
               ((uint32_t)block[i * 4u + 3u]);
    }
    for (size_t i = 16u; i < 64u; i++) {
        uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];
    uint32_t e = ctx->state[4];
    uint32_t f = ctx->state[5];
    uint32_t g = ctx->state[6];
    uint32_t h = ctx->state[7];

    for (size_t i = 0u; i < 64u; i++) {
        uint32_t s1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + s1 + ch + k_sha256_k[i] + w[i];
        uint32_t s0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256_init(MlSha256Ctx *ctx) {
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->bitlen = 0u;
    ctx->buf_len = 0u;
}

static void sha256_update(MlSha256Ctx *ctx, const uint8_t *data, size_t len) {
    for (size_t i = 0u; i < len; i++) {
        ctx->buf[ctx->buf_len++] = data[i];
        if (ctx->buf_len == 64u) {
            sha256_transform(ctx, ctx->buf);
            ctx->bitlen += 512u;
            ctx->buf_len = 0u;
        }
    }
}

static void sha256_final(MlSha256Ctx *ctx, uint8_t out[LUME_ML_SHA256_BYTES]) {
    uint64_t total_bits = ctx->bitlen + (uint64_t)ctx->buf_len * 8u;
    size_t i = ctx->buf_len;

    ctx->buf[i++] = 0x80u;
    if (i > 56u) {
        while (i < 64u) ctx->buf[i++] = 0x00u;
        sha256_transform(ctx, ctx->buf);
        i = 0u;
    }
    while (i < 56u) ctx->buf[i++] = 0x00u;

    for (int shift = 56; shift >= 0; shift -= 8) {
        ctx->buf[i++] = (uint8_t)((total_bits >> (unsigned)shift) & 0xFFu);
    }
    sha256_transform(ctx, ctx->buf);

    for (size_t j = 0u; j < 8u; j++) {
        out[j * 4u] = (uint8_t)((ctx->state[j] >> 24) & 0xFFu);
        out[j * 4u + 1u] = (uint8_t)((ctx->state[j] >> 16) & 0xFFu);
        out[j * 4u + 2u] = (uint8_t)((ctx->state[j] >> 8) & 0xFFu);
        out[j * 4u + 3u] = (uint8_t)(ctx->state[j] & 0xFFu);
    }
    lume_ml_secure_zero(ctx, sizeof(*ctx));
}

void lume_ml_sha256(const uint8_t *data, size_t len, uint8_t out[LUME_ML_SHA256_BYTES]) {
    MlSha256Ctx ctx;
    sha256_init(&ctx);
    if (data && len > 0u) {
        sha256_update(&ctx, data, len);
    }
    sha256_final(&ctx, out);
}

void lume_ml_hmac_sha256(const uint8_t *key,
                         size_t key_len,
                         const uint8_t *msg,
                         size_t msg_len,
                         uint8_t out[LUME_ML_SHA256_BYTES]) {
    uint8_t k_block[64];
    memset(k_block, 0, sizeof(k_block));
    if (key && key_len > 64u) {
        lume_ml_sha256(key, key_len, k_block);
    } else if (key && key_len > 0u) {
        memcpy(k_block, key, key_len);
    }

    uint8_t ipad[64];
    uint8_t opad[64];
    for (size_t i = 0u; i < 64u; i++) {
        ipad[i] = (uint8_t)(k_block[i] ^ 0x36u);
        opad[i] = (uint8_t)(k_block[i] ^ 0x5Cu);
    }

    uint8_t inner_hash[LUME_ML_SHA256_BYTES];
    MlSha256Ctx ictx;
    sha256_init(&ictx);
    sha256_update(&ictx, ipad, sizeof(ipad));
    if (msg && msg_len > 0u) {
        sha256_update(&ictx, msg, msg_len);
    }
    sha256_final(&ictx, inner_hash);

    MlSha256Ctx octx;
    sha256_init(&octx);
    sha256_update(&octx, opad, sizeof(opad));
    sha256_update(&octx, inner_hash, sizeof(inner_hash));
    sha256_final(&octx, out);

    lume_ml_secure_zero(k_block, sizeof(k_block));
    lume_ml_secure_zero(ipad, sizeof(ipad));
    lume_ml_secure_zero(opad, sizeof(opad));
    lume_ml_secure_zero(inner_hash, sizeof(inner_hash));
}

bool lume_ml_consttime_eq(const uint8_t *a, const uint8_t *b, size_t len) {
    if (!a || !b) return false;
    volatile uint8_t diff = 0u;
    for (size_t i = 0u; i < len; i++) {
        diff = (uint8_t)(diff | (uint8_t)(a[i] ^ b[i]));
    }
    return diff == 0u;
}

void lume_ml_secure_zero(void *ptr, size_t len) {
    if (!ptr || len == 0u) return;
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--) {
        *p++ = 0u;
    }
}

void lume_ml_hex_encode(const uint8_t *in, size_t in_len, char *out_hex) {
    static const char k_hex[] = "0123456789abcdef";
    if (!in || !out_hex) return;
    for (size_t i = 0u; i < in_len; i++) {
        out_hex[i * 2u] = k_hex[(in[i] >> 4) & 0x0Fu];
        out_hex[i * 2u + 1u] = k_hex[in[i] & 0x0Fu];
    }
    out_hex[in_len * 2u] = '\0';
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

int lume_ml_hex_decode(const char *hex, size_t hex_len, uint8_t *out, size_t out_cap) {
    if (!hex || !out || (hex_len % 2u) != 0u) return -EINVAL;
    size_t nbytes = hex_len / 2u;
    if (nbytes > out_cap) return -ENOBUFS;
    for (size_t i = 0u; i < nbytes; i++) {
        int hi = hex_nibble(hex[i * 2u]);
        int lo = hex_nibble(hex[i * 2u + 1u]);
        if (hi < 0 || lo < 0) return -EINVAL;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

int lume_ml_random_bytes(uint8_t *out, size_t len) {
    if (!out) return -EINVAL;
    if (len == 0u) return 0;

#if defined(__linux__) && defined(__NR_getrandom)
    size_t off = 0u;
    bool fallback_urandom = false;
    while (off < len) {
        long r = syscall(__NR_getrandom, out + off, len - off, 0u);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == ENOSYS) {
                fallback_urandom = true;
                break;
            }
            return -errno;
        }
        off += (size_t)r;
    }
    if (!fallback_urandom) {
        return 0;
    }
#endif

    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    size_t read_off = 0u;
    while (read_off < len) {
        ssize_t n = read(fd, out + read_off, len - read_off);
        if (n < 0) {
            if (errno == EINTR) continue;
            int err = errno;
            close(fd);
            return -err;
        }
        if (n == 0) {
            close(fd);
            return -EIO;
        }
        read_off += (size_t)n;
    }
    close(fd);
    return 0;
}
