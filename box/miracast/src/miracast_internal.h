/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_MIRACAST_INTERNAL_H
#define LUME_MIRACAST_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Big-endian wire helpers. */
static inline uint16_t lume_mc_get_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t lume_mc_get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

static inline uint64_t lume_mc_get_be64(const uint8_t *p) {
    return ((uint64_t)p[0] << 56) |
           ((uint64_t)p[1] << 48) |
           ((uint64_t)p[2] << 40) |
           ((uint64_t)p[3] << 32) |
           ((uint64_t)p[4] << 24) |
           ((uint64_t)p[5] << 16) |
           ((uint64_t)p[6] << 8)  |
           (uint64_t)p[7];
}

static inline void lume_mc_put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static inline void lume_mc_put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static inline void lume_mc_put_be64(uint8_t *p, uint64_t v) {
    p[0] = (uint8_t)((v >> 56) & 0xFFu);
    p[1] = (uint8_t)((v >> 48) & 0xFFu);
    p[2] = (uint8_t)((v >> 40) & 0xFFu);
    p[3] = (uint8_t)((v >> 32) & 0xFFu);
    p[4] = (uint8_t)((v >> 24) & 0xFFu);
    p[5] = (uint8_t)((v >> 16) & 0xFFu);
    p[6] = (uint8_t)((v >> 8) & 0xFFu);
    p[7] = (uint8_t)(v & 0xFFu);
}

/* Little-endian wire helpers (for canonical LAF1 local audio header). */
static inline uint16_t lume_mc_get_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t lume_mc_get_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t lume_mc_get_le64(const uint8_t *p) {
    return (uint64_t)p[0] |
           ((uint64_t)p[1] << 8) |
           ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) |
           ((uint64_t)p[4] << 32) |
           ((uint64_t)p[5] << 40) |
           ((uint64_t)p[6] << 48) |
           ((uint64_t)p[7] << 56);
}

static inline void lume_mc_put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void lume_mc_put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void lume_mc_put_le64(uint8_t *p, uint64_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
    p[4] = (uint8_t)((v >> 32) & 0xFFu);
    p[5] = (uint8_t)((v >> 40) & 0xFFu);
    p[6] = (uint8_t)((v >> 48) & 0xFFu);
    p[7] = (uint8_t)((v >> 56) & 0xFFu);
}

/* MPEG-2 PSI CRC, polynomial 0x04C11DB7, no reflection or final XOR. */
static inline uint32_t lume_mc_mpeg_crc32(const uint8_t *p, size_t len) {
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint32_t)p[i] << 24;
        for (unsigned bit = 0; bit < 8u; ++bit) {
            uint32_t polynomial = (crc & UINT32_C(0x80000000)) ? UINT32_C(0x04c11db7) : 0u;
            crc = (crc << 1) ^ polynomial;
        }
    }
    return crc;
}

/* Volatile zeroization immune to dead-store elimination. */
static inline void lume_mc_secure_zero(void *ptr, size_t len) {
    volatile uint8_t *vp = (volatile uint8_t *)ptr;
    while (len-- > 0u) {
        *vp++ = 0u;
    }
}

/* Shared helpers implemented in control_lifecycle.c. */
bool lume_mc_is_valid_utf8_seq(const unsigned char *s, size_t rem, size_t *out_len);
bool lume_mc_is_valid_utf8(const char *s, size_t len);
size_t lume_mc_json_escape(char *dst, size_t dst_cap, const char *src, size_t src_len);

/* Parses a JSON string token starting at *pp ('"'), supporting full \uXXXX (including
 * UTF-16 surrogate pairs) into UTF-8. If out == NULL, validates and skips without storing. */
int lume_mc_json_parse_string(const char **pp, const char *end, char *out, size_t out_cap);

int lume_mc_send_all(int fd, const uint8_t *data, size_t len, int timeout_ms);

uint64_t lume_mc_mono_us(void);
uint64_t lume_mc_mono_ms(void);

#endif /* LUME_MIRACAST_INTERNAL_H */
