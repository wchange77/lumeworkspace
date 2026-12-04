/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_AIRPLAY_TRUSTED_CLIENTS_H
#define LUME_AIRPLAY_TRUSTED_CLIENTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LUME_AIRPLAY_MAX_TRUSTED_CLIENTS 64u
#define LUME_AIRPLAY_PK_FP_HEX_LEN 64u
#define LUME_AIRPLAY_PK_B64_MAX 96u
#define LUME_AIRPLAY_CLIENT_FIELD_MAX 128u

typedef bool (*lume_airplay_sha256_fn)(const uint8_t *data, size_t len, uint8_t out_digest[32]);

typedef struct {
    char pk_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u];
    char pk_b64[LUME_AIRPLAY_PK_B64_MAX];
    char did[LUME_AIRPLAY_CLIENT_FIELD_MAX];
    char name[LUME_AIRPLAY_CLIENT_FIELD_MAX];
} lume_airplay_trusted_client_t;

typedef struct {
    char file_path[512];
    lume_airplay_sha256_fn sha256_fn;
    lume_airplay_trusted_client_t entries[LUME_AIRPLAY_MAX_TRUSTED_CLIENTS];
    size_t count;
} lume_airplay_trusted_store_t;

/* Validates and normalizes a 64-char hex Ed25519 public-key fingerprint (with optional "ed25519:" prefix). */
bool lume_airplay_normalize_pk_fp(const char *raw, char out_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u]);

/* Computes lowercase 64-hex SHA-256 fingerprint of a validated base64 Ed25519 public key string. */
bool lume_airplay_compute_pk_fp(
    lume_airplay_sha256_fn sha256_fn,
    const char *pk_b64,
    char out_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u],
    char out_clean_pk[LUME_AIRPLAY_PK_B64_MAX]
);

void lume_airplay_trusted_init(
    lume_airplay_trusted_store_t *store,
    const char *file_path,
    lume_airplay_sha256_fn sha256_fn
);

bool lume_airplay_trusted_load(lume_airplay_trusted_store_t *store);
bool lume_airplay_trusted_save(const lume_airplay_trusted_store_t *store);

bool lume_airplay_trusted_contains_fp(
    const lume_airplay_trusted_store_t *store,
    const char *pk_fp
);

/* Registers or updates a verified Ed25519 client public key and atomically persists (0600) if configured. */
bool lume_airplay_trusted_upsert(
    lume_airplay_trusted_store_t *store,
    const char *pk_b64,
    const char *did,
    const char *name,
    char out_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u]
);

/* Checks whether pk_b64 is currently registered in the trusted store and outputs its SHA-256 fp. */
bool lume_airplay_trusted_check_pk(
    const lume_airplay_trusted_store_t *store,
    const char *pk_b64,
    char out_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u]
);

/* Revokes a trusted client by SHA-256 fingerprint (raw hex or "ed25519:<hex>"). Returns true if removed. */
bool lume_airplay_trusted_revoke_fp(
    lume_airplay_trusted_store_t *store,
    const char *fp_or_peer,
    char out_norm_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u]
);

void lume_airplay_trusted_clear(lume_airplay_trusted_store_t *store);

typedef struct {
    bool active;
    uint64_t epoch;
    char pk_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u];
    char pk_b64[LUME_AIRPLAY_PK_B64_MAX];
    char did[LUME_AIRPLAY_CLIENT_FIELD_MAX];
    char name[LUME_AIRPLAY_CLIENT_FIELD_MAX];
} lume_airplay_staged_trust_t;

/* Stages a verified Ed25519 client in memory ONLY (never persists until ADMIT_REMEMBER). */
bool lume_airplay_staged_trust_set(
    lume_airplay_staged_trust_t *staged,
    lume_airplay_sha256_fn sha256_fn,
    uint64_t epoch,
    const char *pk_b64,
    const char *did,
    const char *name,
    char out_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u]
);

void lume_airplay_staged_trust_clear(lume_airplay_staged_trust_t *staged);

/* Commits staged Ed25519 key to disk ONLY when remember==true and epoch matches; always clears staged. */
bool lume_airplay_staged_trust_commit_on_admit(
    lume_airplay_trusted_store_t *store,
    lume_airplay_staged_trust_t *staged,
    uint64_t admit_epoch,
    bool remember
);

/* Parses "ADMIT <epoch>" (remember=false) or "ADMIT_REMEMBER <epoch>" (remember=true). */
bool lume_airplay_parse_admit_cmd(
    const char *line,
    uint64_t *epoch_out,
    bool *remember_out
);

/* Parses "REVOKE_CLIENT_PK <fp|ed25519:fp>" stdin command. */
bool lume_airplay_parse_revoke_pk_cmd(
    const char *line,
    char out_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u]
);

/* Parses "CLEAR_TRUSTED_CLIENTS" stdin command. */
bool lume_airplay_parse_clear_trusted_cmd(const char *line);

#endif /* LUME_AIRPLAY_TRUSTED_CLIENTS_H */
