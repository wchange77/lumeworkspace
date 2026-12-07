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

#include <openssl/evp.h>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/syscall.h>
#endif

void lume_ml_sha256(const uint8_t *data, size_t len, uint8_t out[LUME_ML_SHA256_BYTES]) {
    static const uint8_t k_empty = 0u;
    unsigned int out_len = 0u;
    if (EVP_Digest(data ? data : &k_empty, data ? len : 0u, out, &out_len, EVP_sha256(), NULL) != 1 ||
        out_len != LUME_ML_SHA256_BYTES) {
        /* Cannot happen with the default provider; never hand back a half-written digest. */
        memset(out, 0, LUME_ML_SHA256_BYTES);
    }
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
