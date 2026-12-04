/* SPDX-License-Identifier: GPL-3.0-only */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "airplay_trusted_clients.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static bool is_b64_char(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '+' || c == '/' || c == '=' || c == '-' || c == '_';
}

static void sanitize_tsv_field(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0u) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t out = 0u;
    for (const unsigned char *p = (const unsigned char *)src; *p != '\0' && out + 1u < cap; p++) {
        unsigned char c = *p;
        if (c == '\t' || c == '\r' || c == '\n' || c < 0x20u || c == 0x7fu) {
            continue;
        }
        dst[out++] = (char)c;
    }
    dst[out] = '\0';
}

bool lume_airplay_normalize_pk_fp(const char *raw, char out_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u]) {
    if (!raw || !out_fp) return false;
    while (*raw == ' ' || *raw == '\t') raw++;
    if (strncmp(raw, "ed25519:", 8) == 0) {
        raw += 8;
    }
    size_t len = strlen(raw);
    while (len > 0u && (raw[len - 1u] == ' ' || raw[len - 1u] == '\t' ||
                        raw[len - 1u] == '\r' || raw[len - 1u] == '\n')) {
        len--;
    }
    if (len != LUME_AIRPLAY_PK_FP_HEX_LEN) return false;
    for (size_t i = 0u; i < LUME_AIRPLAY_PK_FP_HEX_LEN; i++) {
        int nib = hex_nibble(raw[i]);
        if (nib < 0) return false;
        out_fp[i] = "0123456789abcdef"[nib];
    }
    out_fp[LUME_AIRPLAY_PK_FP_HEX_LEN] = '\0';
    return true;
}

bool lume_airplay_compute_pk_fp(
    lume_airplay_sha256_fn sha256_fn,
    const char *pk_b64,
    char out_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u],
    char out_clean_pk[LUME_AIRPLAY_PK_B64_MAX]
) {
    if (!sha256_fn || !pk_b64 || !out_fp) return false;
    while (*pk_b64 == ' ' || *pk_b64 == '\t') pk_b64++;
    size_t len = strlen(pk_b64);
    while (len > 0u && (pk_b64[len - 1u] == ' ' || pk_b64[len - 1u] == '\t' ||
                        pk_b64[len - 1u] == '\r' || pk_b64[len - 1u] == '\n')) {
        len--;
    }
    /* Ed25519 32-byte key base64 is 43-44 chars; allow 32..95 for hex/base64 variants. */
    if (len < 32u || len >= LUME_AIRPLAY_PK_B64_MAX) return false;
    for (size_t i = 0u; i < len; i++) {
        if (!is_b64_char((unsigned char)pk_b64[i])) return false;
    }

    uint8_t digest[32];
    if (!sha256_fn((const uint8_t *)pk_b64, len, digest)) {
        return false;
    }
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0u; i < 32u; i++) {
        out_fp[i * 2u] = kHex[(digest[i] >> 4) & 0x0fu];
        out_fp[i * 2u + 1u] = kHex[digest[i] & 0x0fu];
    }
    out_fp[LUME_AIRPLAY_PK_FP_HEX_LEN] = '\0';
    if (out_clean_pk) {
        memcpy(out_clean_pk, pk_b64, len);
        out_clean_pk[len] = '\0';
    }
    return true;
}

void lume_airplay_trusted_init(
    lume_airplay_trusted_store_t *store,
    const char *file_path,
    lume_airplay_sha256_fn sha256_fn
) {
    if (!store) return;
    memset(store, 0, sizeof(*store));
    store->sha256_fn = sha256_fn;
    if (file_path && file_path[0] != '\0') {
        snprintf(store->file_path, sizeof(store->file_path), "%s", file_path);
    }
}

bool lume_airplay_trusted_load(lume_airplay_trusted_store_t *store) {
    if (!store || store->file_path[0] == '\0' || !store->sha256_fn) return false;
    store->count = 0u;
    FILE *fp = fopen(store->file_path, "r");
    if (!fp) {
        return errno == ENOENT;
    }
    char line[512];
    while (fgets(line, (int)sizeof(line), fp) != NULL &&
           store->count < LUME_AIRPLAY_MAX_TRUSTED_CLIENTS) {
        size_t len = strlen(line);
        while (len > 0u && (line[len - 1u] == '\n' || line[len - 1u] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0u || line[0] == '#') continue;

        char *t1 = strchr(line, '\t');
        if (!t1) continue;
        *t1 = '\0';
        char *f_fp = line;
        char *rest1 = t1 + 1;

        char *t2 = strchr(rest1, '\t');
        char *f_pk = rest1;
        char *f_did = "";
        char *f_name = "";
        if (t2) {
            *t2 = '\0';
            f_did = t2 + 1;
            char *t3 = strchr(f_did, '\t');
            if (t3) {
                *t3 = '\0';
                f_name = t3 + 1;
            }
        }

        char norm_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u];
        char calc_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u];
        char clean_pk[LUME_AIRPLAY_PK_B64_MAX];
        if (!lume_airplay_normalize_pk_fp(f_fp, norm_fp)) continue;
        if (!lume_airplay_compute_pk_fp(store->sha256_fn, f_pk, calc_fp, clean_pk)) continue;
        /* Fail-closed integrity check: stored fingerprint MUST match SHA-256 of stored public key. */
        if (strcmp(norm_fp, calc_fp) != 0) continue;
        if (lume_airplay_trusted_contains_fp(store, norm_fp)) continue;

        lume_airplay_trusted_client_t *e = &store->entries[store->count++];
        memcpy(e->pk_fp, norm_fp, sizeof(e->pk_fp));
        memcpy(e->pk_b64, clean_pk, sizeof(e->pk_b64));
        sanitize_tsv_field(e->did, sizeof(e->did), f_did);
        sanitize_tsv_field(e->name, sizeof(e->name), f_name);
    }
    fclose(fp);
    return true;
}

static bool write_all_exact(int fd, const char *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += (size_t)n;
    }
    return true;
}

bool lume_airplay_trusted_save(const lume_airplay_trusted_store_t *store) {
    if (!store) return false;
    if (store->file_path[0] == '\0') return true;

    char tmp_path[560];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", store->file_path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) return false;

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    (void)fchmod(fd, 0600);

    bool ok = true;
    for (size_t i = 0u; i < store->count; i++) {
        const lume_airplay_trusted_client_t *e = &store->entries[i];
        char row[512];
        int rlen = snprintf(row, sizeof(row), "%s\t%s\t%s\t%s\n",
                            e->pk_fp, e->pk_b64, e->did, e->name);
        if (rlen <= 0 || (size_t)rlen >= sizeof(row) ||
            !write_all_exact(fd, row, (size_t)rlen)) {
            ok = false;
            break;
        }
    }
    if (ok && fsync(fd) != 0) {
        ok = false;
    }
    if (close(fd) != 0) {
        ok = false;
    }
    if (!ok) {
        unlink(tmp_path);
        return false;
    }
    if (rename(tmp_path, store->file_path) != 0) {
        unlink(tmp_path);
        return false;
    }
    return true;
}

bool lume_airplay_trusted_contains_fp(
    const lume_airplay_trusted_store_t *store,
    const char *pk_fp
) {
    if (!store || !pk_fp) return false;
    char norm[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u];
    if (!lume_airplay_normalize_pk_fp(pk_fp, norm)) return false;
    for (size_t i = 0u; i < store->count; i++) {
        if (strcmp(store->entries[i].pk_fp, norm) == 0) {
            return true;
        }
    }
    return false;
}

bool lume_airplay_trusted_upsert(
    lume_airplay_trusted_store_t *store,
    const char *pk_b64,
    const char *did,
    const char *name,
    char out_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u]
) {
    if (!store || !store->sha256_fn) return false;
    char fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u];
    char clean_pk[LUME_AIRPLAY_PK_B64_MAX];
    if (!lume_airplay_compute_pk_fp(store->sha256_fn, pk_b64, fp, clean_pk)) {
        return false;
    }
    if (out_fp) {
        memcpy(out_fp, fp, sizeof(fp));
    }

    size_t prev_count = store->count;
    size_t idx = store->count;
    for (size_t i = 0u; i < store->count; i++) {
        if (strcmp(store->entries[i].pk_fp, fp) == 0) {
            idx = i;
            break;
        }
    }
    bool evicted = false;
    bool replaced = (idx < prev_count);
    lume_airplay_trusted_client_t saved_prev;
    memset(&saved_prev, 0, sizeof(saved_prev));

    if (idx == store->count) {
        if (store->count >= LUME_AIRPLAY_MAX_TRUSTED_CLIENTS) {
            /* Evict oldest entry (FIFO bounded cap = 64); save for rollback if persist fails. */
            saved_prev = store->entries[0];
            evicted = true;
            memmove(&store->entries[0], &store->entries[1],
                    (LUME_AIRPLAY_MAX_TRUSTED_CLIENTS - 1u) * sizeof(store->entries[0]));
            idx = LUME_AIRPLAY_MAX_TRUSTED_CLIENTS - 1u;
        } else {
            store->count++;
        }
    } else {
        saved_prev = store->entries[idx];
    }

    lume_airplay_trusted_client_t *e = &store->entries[idx];
    memcpy(e->pk_fp, fp, sizeof(e->pk_fp));
    memcpy(e->pk_b64, clean_pk, sizeof(e->pk_b64));
    sanitize_tsv_field(e->did, sizeof(e->did), did);
    sanitize_tsv_field(e->name, sizeof(e->name), name);

    if (!lume_airplay_trusted_save(store)) {
        /* P3: Roll back in-memory mutation if atomic disk persistence failed. */
        if (evicted) {
            memmove(&store->entries[1], &store->entries[0],
                    (LUME_AIRPLAY_MAX_TRUSTED_CLIENTS - 1u) * sizeof(store->entries[0]));
            store->entries[0] = saved_prev;
            store->count = prev_count;
        } else if (replaced) {
            store->entries[idx] = saved_prev;
        } else {
            memset(&store->entries[idx], 0, sizeof(store->entries[0]));
            store->count = prev_count;
        }
        return false;
    }
    return true;
}

bool lume_airplay_trusted_check_pk(
    const lume_airplay_trusted_store_t *store,
    const char *pk_b64,
    char out_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u]
) {
    if (!store || !store->sha256_fn) return false;
    char fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u];
    if (!lume_airplay_compute_pk_fp(store->sha256_fn, pk_b64, fp, NULL)) {
        return false;
    }
    if (!lume_airplay_trusted_contains_fp(store, fp)) {
        return false;
    }
    if (out_fp) {
        memcpy(out_fp, fp, sizeof(fp));
    }
    return true;
}

bool lume_airplay_trusted_revoke_fp(
    lume_airplay_trusted_store_t *store,
    const char *fp_or_peer,
    char out_norm_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u]
) {
    if (!store || !fp_or_peer) return false;
    char norm[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u];
    if (!lume_airplay_normalize_pk_fp(fp_or_peer, norm)) return false;
    if (out_norm_fp) {
        memcpy(out_norm_fp, norm, sizeof(norm));
    }
    for (size_t i = 0u; i < store->count; i++) {
        if (strcmp(store->entries[i].pk_fp, norm) == 0) {
            if (i + 1u < store->count) {
                memmove(&store->entries[i], &store->entries[i + 1u],
                        (store->count - i - 1u) * sizeof(store->entries[0]));
            }
            store->count--;
            memset(&store->entries[store->count], 0, sizeof(store->entries[0]));
            (void)lume_airplay_trusted_save(store);
            return true;
        }
    }
    return false;
}

void lume_airplay_trusted_clear(lume_airplay_trusted_store_t *store) {
    if (!store) return;
    memset(store->entries, 0, sizeof(store->entries));
    store->count = 0u;
    (void)lume_airplay_trusted_save(store);
}

bool lume_airplay_staged_trust_set(
    lume_airplay_staged_trust_t *staged,
    lume_airplay_sha256_fn sha256_fn,
    uint64_t epoch,
    const char *pk_b64,
    const char *did,
    const char *name,
    char out_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u]
) {
    if (!staged || epoch == 0ull) return false;
    memset(staged, 0, sizeof(*staged));
    char fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u];
    char clean_pk[LUME_AIRPLAY_PK_B64_MAX];
    if (!lume_airplay_compute_pk_fp(sha256_fn, pk_b64, fp, clean_pk)) {
        return false;
    }
    staged->active = true;
    staged->epoch = epoch;
    memcpy(staged->pk_fp, fp, sizeof(staged->pk_fp));
    memcpy(staged->pk_b64, clean_pk, sizeof(staged->pk_b64));
    sanitize_tsv_field(staged->did, sizeof(staged->did), did);
    sanitize_tsv_field(staged->name, sizeof(staged->name), name);
    if (out_fp) {
        memcpy(out_fp, fp, sizeof(fp));
    }
    return true;
}

void lume_airplay_staged_trust_clear(lume_airplay_staged_trust_t *staged) {
    if (!staged) return;
    memset(staged, 0, sizeof(*staged));
}

bool lume_airplay_staged_trust_commit_on_admit(
    lume_airplay_trusted_store_t *store,
    lume_airplay_staged_trust_t *staged,
    uint64_t admit_epoch,
    bool remember
) {
    if (!staged) return false;
    if (!remember) {
        lume_airplay_staged_trust_clear(staged);
        return false;
    }
    if (!store || !staged->active || admit_epoch == 0ull || staged->epoch != admit_epoch) {
        lume_airplay_staged_trust_clear(staged);
        return false;
    }
    bool persisted = lume_airplay_trusted_upsert(
        store, staged->pk_b64, staged->did, staged->name, NULL);
    lume_airplay_staged_trust_clear(staged);
    return persisted;
}

bool lume_airplay_parse_admit_cmd(
    const char *line,
    uint64_t *epoch_out,
    bool *remember_out
) {
    if (!line || !epoch_out || !remember_out) return false;
    const char *p = NULL;
    bool remember = false;
    if (strncmp(line, "ADMIT_REMEMBER ", 15) == 0) {
        p = line + 15;
        remember = true;
    } else if (strncmp(line, "ADMIT ", 6) == 0) {
        p = line + 6;
        remember = false;
    } else {
        return false;
    }
    if (*p < '1' || *p > '9') return false;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(p, &end, 10);
    if (errno != 0 || end == p || *end != '\0' || v == 0ull) return false;
    *epoch_out = (uint64_t)v;
    *remember_out = remember;
    return true;
}

bool lume_airplay_parse_revoke_pk_cmd(
    const char *line,
    char out_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u]
) {
    if (!line || !out_fp) return false;
    static const char kPrefix[] = "REVOKE_CLIENT_PK ";
    const size_t kLen = sizeof(kPrefix) - 1u;
    if (strncmp(line, kPrefix, kLen) != 0) return false;
    return lume_airplay_normalize_pk_fp(line + kLen, out_fp);
}

bool lume_airplay_parse_clear_trusted_cmd(const char *line) {
    if (!line) return false;
    static const char kCmd[] = "CLEAR_TRUSTED_CLIENTS";
    const size_t kLen = sizeof(kCmd) - 1u;
    if (strncmp(line, kCmd, kLen) != 0) return false;
    const char *p = line + kLen;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return *p == '\0';
}
