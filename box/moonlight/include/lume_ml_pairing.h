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
#define LUME_ML_MAX_TRUSTED_HOSTS 32u
#define LUME_ML_STORE_PATH_MAX 512u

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

/* Validates host_id: non-empty, <= 64 chars, [A-Za-z0-9._:-], no path traversal. */
bool lume_ml_valid_host_id(const char *host_id);

/* Validates a 4-digit decimal Sunshine/Moonlight pairing PIN ("0000".."9999"). */
bool lume_ml_valid_pin(const char *pin);

/* Path of a state directory is acceptable: non-empty, no control chars or backslash, no ".."
 * component, no trailing '/'. */
bool lume_ml_state_path_is_safe(const char *path);

/* Opens a state directory for reading and writing files inside it: no symlink, owned by the
 * effective user, not group- or world-writable (nothing is chmod'ed). Created with mode 0700
 * when missing and create_if_missing. Returns an open fd (O_CLOEXEC, caller closes) or -errno
 * (-EINVAL unsafe path, -EPERM symlink / wrong owner / writable by others). */
int lume_ml_open_state_dir(const char *dir_path, bool create_if_missing);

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
