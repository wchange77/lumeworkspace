/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_CRYPTO_H
#define LUME_ML_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_ML_SHA256_BYTES 32u
#define LUME_ML_SHA256_HEX_LEN 64u

void lume_ml_sha256(const uint8_t *data, size_t len, uint8_t out[LUME_ML_SHA256_BYTES]);

void lume_ml_hmac_sha256(const uint8_t *key,
                         size_t key_len,
                         const uint8_t *msg,
                         size_t msg_len,
                         uint8_t out[LUME_ML_SHA256_BYTES]);

bool lume_ml_consttime_eq(const uint8_t *a, const uint8_t *b, size_t len);
void lume_ml_secure_zero(void *ptr, size_t len);

void lume_ml_hex_encode(const uint8_t *in, size_t in_len, char *out_hex);
int lume_ml_hex_decode(const char *hex, size_t hex_len, uint8_t *out, size_t out_cap);

int lume_ml_random_bytes(uint8_t *out, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* LUME_ML_CRYPTO_H */
