/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_INTERNAL_H
#define LUME_ML_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

struct LumeMlTrustStore;

/* Parses a trusted_hosts.tsv stream into store, failing closed on any stream read error. */
int lume_ml_trust_store_load_stream(FILE *fp, struct LumeMlTrustStore *store);

uint64_t lume_ml_mono_us(void);
uint64_t lume_ml_mono_ms(void);

bool lume_ml_is_valid_utf8(const char *s, size_t len);
size_t lume_ml_json_escape(char *dst, size_t dst_cap, const char *src, size_t src_len);

static inline void lume_ml_put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static inline void lume_ml_put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static inline void lume_ml_put_be64(uint8_t *p, uint64_t v) {
    lume_ml_put_be32(p, (uint32_t)(v >> 32));
    lume_ml_put_be32(p + 4, (uint32_t)(v & 0xFFFFFFFFu));
}

static inline uint32_t lume_ml_get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

#endif /* LUME_ML_INTERNAL_H */
