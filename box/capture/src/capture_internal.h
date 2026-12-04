/* SPDX-License-Identifier: GPL-3.0-only */
/* Internal portable helpers shared across box/capture compilation units. */

#ifndef LUME_CAPTURE_INTERNAL_H
#define LUME_CAPTURE_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Monotonic CLOCK_MONOTONIC timestamp helpers. */
uint64_t lume_capture_now_us(void);
uint64_t lume_capture_now_ms(void);

/* JSON string body escaping (without surrounding quotes). Returns bytes written. */
size_t lume_capture_json_escape(char* dst, size_t dst_cap, const char* src, size_t src_len);

/* Validates a Linux/POSIX network interface name (1..15 chars, no path traversal/flags). */
bool lume_capture_valid_ifname(const char* name);

/* Case-insensitive ASCII substring check. */
bool lume_capture_strcasestr_ascii(const char* haystack, const char* needle);

/* Creates an anonymous shared-memory fd sized to size_bytes (memfd on Linux,
 * unlinked shm_open on macOS) and maps it PROT_READ|PROT_WRITE. Returns 0 or -errno. */
int lume_capture_create_anon_shm(size_t size_bytes, int* out_fd, void** out_map);

/* Big-endian encoding helpers for wire protocols. */
static inline void lume_cap_put_be16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFu);
}

static inline void lume_cap_put_be32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static inline uint16_t lume_cap_get_be16(const uint8_t* p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t lume_cap_get_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

#endif /* LUME_CAPTURE_INTERNAL_H */
