/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_PAIRING_H
#define LUME_ML_PAIRING_H

#include "lume_ml_crypto.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_ML_HOST_ID_MAX 64u
#define LUME_ML_LABEL_MAX 128u
#define LUME_ML_PIN_LEN 4u
#define LUME_ML_SALT_BYTES 16u
#define LUME_ML_CHALLENGE_BYTES 32u
#define LUME_ML_MAX_TRUSTED_HOSTS 32u
#define LUME_ML_MAX_SEEN_NONCES 64u
#define LUME_ML_STORE_PATH_MAX 512u

typedef enum LumeMlPairingState {
    LUME_ML_PAIR_IDLE = 0,
    LUME_ML_PAIR_CHALLENGE_SENT = 1,
    LUME_ML_PAIR_PAIRED = 2,
    LUME_ML_PAIR_FAILED = 3
} LumeMlPairingState;

typedef struct LumeMlTrustedHost {
    char host_id[LUME_ML_HOST_ID_MAX + 1u];
    char label[LUME_ML_LABEL_MAX + 1u];
    char client_cert_fp[LUME_ML_SHA256_HEX_LEN + 1u];
    char server_cert_fp[LUME_ML_SHA256_HEX_LEN + 1u];
    uint64_t paired_epoch_sec;
} LumeMlTrustedHost;

typedef struct LumeMlTrustStore {
    char store_dir[LUME_ML_STORE_PATH_MAX];
    char store_file[LUME_ML_STORE_PATH_MAX];
    LumeMlTrustedHost entries[LUME_ML_MAX_TRUSTED_HOSTS];
    size_t count;
} LumeMlTrustStore;

typedef struct LumeMlPairingChallenge {
    char host_id[LUME_ML_HOST_ID_MAX + 1u];
    uint8_t salt[LUME_ML_SALT_BYTES];
    uint8_t client_challenge[LUME_ML_CHALLENGE_BYTES];
    uint8_t client_cert_fp[LUME_ML_SHA256_BYTES];
    uint64_t nonce;
} LumeMlPairingChallenge;

typedef struct LumeMlPairingResponse {
    uint8_t server_response_hmac[LUME_ML_SHA256_BYTES];
    uint8_t server_challenge[LUME_ML_CHALLENGE_BYTES];
    const uint8_t *server_cert_der;
    size_t server_cert_der_len;
    uint64_t nonce;
} LumeMlPairingResponse;

typedef struct LumeMlPairingCtx {
    LumeMlPairingState state;
    char host_id[LUME_ML_HOST_ID_MAX + 1u];
    char label[LUME_ML_LABEL_MAX + 1u];
    char pin[LUME_ML_PIN_LEN + 1u];
    uint8_t salt[LUME_ML_SALT_BYTES];
    uint8_t client_challenge[LUME_ML_CHALLENGE_BYTES];
    uint8_t client_cert_fp[LUME_ML_SHA256_BYTES];
    uint8_t server_cert_fp[LUME_ML_SHA256_BYTES];
    uint64_t active_nonce;
    uint64_t seen_nonces[LUME_ML_MAX_SEEN_NONCES];
    size_t seen_nonce_count;
    size_t seen_nonce_cursor;
    bool pin_active;
} LumeMlPairingCtx;

/* Validates host_id: non-empty, <= 64 chars, [A-Za-z0-9._-], no path traversal. */
bool lume_ml_valid_host_id(const char *host_id);

/* Validates a 4-digit decimal Sunshine/Moonlight pairing PIN ("0000".."9999"). */
bool lume_ml_valid_pin(const char *pin);

/* Computes lowercase 64-char SHA-256 hex fingerprint of raw certificate bytes. */
int lume_ml_cert_fingerprint_hex(const uint8_t *cert_bytes,
                                 size_t cert_len,
                                 char out_hex[LUME_ML_SHA256_HEX_LEN + 1u]);

/* Initializes a trust store backed by <dir_path>/trusted_hosts.tsv (dir 0700, file 0600).
 * Rejects path traversal (".."), control chars, or symlink directory/file targets. */
int lume_ml_trust_store_init(LumeMlTrustStore *store, const char *dir_path);
int lume_ml_trust_store_load(LumeMlTrustStore *store);
int lume_ml_trust_store_save(const LumeMlTrustStore *store);
int lume_ml_trust_store_upsert(LumeMlTrustStore *store, const LumeMlTrustedHost *entry);
int lume_ml_trust_store_revoke(LumeMlTrustStore *store, const char *host_id);
const LumeMlTrustedHost *lume_ml_trust_store_find(const LumeMlTrustStore *store,
                                                  const char *host_id);

/* Initializes pairing context (zeroes secrets safely). */
void lume_ml_pairing_init(LumeMlPairingCtx *ctx);
void lume_ml_pairing_reset(LumeMlPairingCtx *ctx);

/* Step 1: Begin pairing with a 4-digit PIN and client certificate bytes.
 * Generates fresh CSPRNG salt, client challenge, and single-use replay-protected nonce. */
int lume_ml_pairing_begin(LumeMlPairingCtx *ctx,
                          const char *host_id,
                          const char *label,
                          const char *pin,
                          const uint8_t *client_cert_der,
                          size_t client_cert_len,
                          LumeMlPairingChallenge *out_challenge);

/* Helper (used by Sunshine peer / tests) to compute expected HMAC response over challenge. */
int lume_ml_pairing_compute_server_hmac(const char *pin,
                                        const LumeMlPairingChallenge *ch,
                                        const uint8_t *server_cert_der,
                                        size_t server_cert_len,
                                        const uint8_t server_challenge[LUME_ML_CHALLENGE_BYTES],
                                        uint8_t out_hmac[LUME_ML_SHA256_BYTES]);

/* Step 2: Verify server's challenge/response + X.509 cert and persist pin into 0700/0600 trust store.
 * Rejects wrong PIN, replayed nonce, invalid cert, or wrong state (fail-closed). */
int lume_ml_pairing_finish(LumeMlPairingCtx *ctx,
                           LumeMlTrustStore *store,
                           const LumeMlPairingResponse *resp,
                           uint64_t now_epoch_sec,
                           uint8_t out_client_proof[LUME_ML_SHA256_BYTES]);

/* Fail-closed runtime TLS peer verification against trust store before starting any session.
 * Returns 0 ONLY when host_id is paired and SHA-256(presented_server_cert) matches pinned fp.
 * Returns -EACCES on unpaired host or fingerprint mismatch; never escalates auth_strength. */
int lume_ml_trust_verify_server_cert(const LumeMlTrustStore *store,
                                     const char *host_id,
                                     const uint8_t *presented_server_cert,
                                     size_t presented_server_cert_len,
                                     char out_verified_fp[LUME_ML_SHA256_HEX_LEN + 1u]);

#ifdef __cplusplus
}
#endif

#endif /* LUME_ML_PAIRING_H */
