/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Internal helpers shared across box/stream translation units.
 */
#ifndef LUME_STREAM_INTERNAL_H
#define LUME_STREAM_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- Endianness helpers ---- */

static inline void lume_put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static inline void lume_put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static inline void lume_put_be64(uint8_t *p, uint64_t v) {
    p[0] = (uint8_t)((v >> 56) & 0xFFu);
    p[1] = (uint8_t)((v >> 48) & 0xFFu);
    p[2] = (uint8_t)((v >> 40) & 0xFFu);
    p[3] = (uint8_t)((v >> 32) & 0xFFu);
    p[4] = (uint8_t)((v >> 24) & 0xFFu);
    p[5] = (uint8_t)((v >> 16) & 0xFFu);
    p[6] = (uint8_t)((v >> 8) & 0xFFu);
    p[7] = (uint8_t)(v & 0xFFu);
}

static inline uint16_t lume_get_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t lume_get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint64_t lume_get_be64(const uint8_t *p) {
    return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) |
           ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
           ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
           ((uint64_t)p[6] << 8) | (uint64_t)p[7];
}

static inline void lume_put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void lume_put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void lume_put_le64(uint8_t *p, uint64_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
    p[4] = (uint8_t)((v >> 32) & 0xFFu);
    p[5] = (uint8_t)((v >> 40) & 0xFFu);
    p[6] = (uint8_t)((v >> 48) & 0xFFu);
    p[7] = (uint8_t)((v >> 56) & 0xFFu);
}

static inline uint16_t lume_get_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t lume_get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t lume_get_le64(const uint8_t *p) {
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) |
           ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24) |
           ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
           ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
}

/* ---- UTF-8 & JSON helpers (src/json_util.c) ---- */

bool lume_stream_is_valid_utf8_seq(const unsigned char *s, size_t avail, size_t *seq_len);
bool lume_stream_is_valid_utf8(const char *s, size_t len);
size_t lume_stream_json_escape(char *dst, size_t dst_cap, const char *src, size_t src_len);
size_t lume_stream_xml_escape(char *dst, size_t dst_cap, const char *src, size_t src_len);

/* Lightweight strict JSON cursor helpers (zero dynamic allocations). */
typedef struct LumeJsonCursor {
    const char *p;
    const char *end;
} LumeJsonCursor;

void lume_json_skip_ws(LumeJsonCursor *c);
bool lume_json_consume_char(LumeJsonCursor *c, char expected);
int lume_json_parse_string(LumeJsonCursor *c, char *out, size_t out_cap, size_t *out_len);
int lume_json_parse_uint64(LumeJsonCursor *c, uint64_t *out);
int lume_json_parse_double(LumeJsonCursor *c, double *out);
int lume_json_parse_bool(LumeJsonCursor *c, bool *out);
int lume_json_skip_value(LumeJsonCursor *c, int depth);

/* ---- Socket & clock helpers (src/json_util.c) ---- */

uint64_t lume_stream_mono_us(void);
uint64_t lume_stream_mono_ms(void);
void lume_stream_sleep_ms(uint32_t ms);
void lume_stream_set_cloexec(int fd);
int lume_stream_write_all(int fd, const void *buf, size_t len);
int lume_stream_read_exact(int fd, void *buf, size_t len, int timeout_ms);
int lume_stream_tcp_connect(const char *host, uint16_t port, uint32_t timeout_ms);
int lume_stream_check_peer_uid(int client_fd);

#endif /* LUME_STREAM_INTERNAL_H */
