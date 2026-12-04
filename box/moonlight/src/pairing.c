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

#include "lume_ml_pairing.h"
#include "ml_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif

bool lume_ml_valid_host_id(const char *host_id) {
    if (!host_id || host_id[0] == '\0') return false;
    size_t len = strlen(host_id);
    if (len > LUME_ML_HOST_ID_MAX) return false;
    if (strcmp(host_id, ".") == 0 || strcmp(host_id, "..") == 0) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)host_id[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' || c == ':';
        if (!ok) return false;
        if (c == '.' && i + 1u < len && host_id[i + 1u] == '.') return false;
    }
    return true;
}

bool lume_ml_valid_pin(const char *pin) {
    if (!pin) return false;
    if (strlen(pin) != LUME_ML_PIN_LEN) return false;
    for (size_t i = 0u; i < LUME_ML_PIN_LEN; i++) {
        if (pin[i] < '0' || pin[i] > '9') return false;
    }
    return true;
}

static bool path_is_safe(const char *path) {
    if (!path || path[0] == '\0') return false;
    size_t len = strlen(path);
    if (len >= LUME_ML_STORE_PATH_MAX - 32u) return false;
    /* Reject trailing '/' to prevent lstat("symlink/") dereference bypass and root "/". */
    if (path[len - 1u] == '/') return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)path[i];
        if (c < 0x20u || c == 0x7Fu || c == '\\') return false;
    }
    /* Reject path traversal components (".."). */
    const char *p = path;
    while (*p != '\0') {
        const char *slash = strchr(p, '/');
        size_t comp_len = slash ? (size_t)(slash - p) : strlen(p);
        if (comp_len == 2u && p[0] == '.' && p[1] == '.') {
            return false;
        }
        if (!slash) break;
        p = slash + 1;
    }
    return true;
}

static bool valid_hex64(const char *s) {
    if (!s || strlen(s) != LUME_ML_SHA256_HEX_LEN) return false;
    for (size_t i = 0u; i < LUME_ML_SHA256_HEX_LEN; i++) {
        char c = s[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) return false;
    }
    return true;
}

static void sanitize_tsv_label(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0u) return;
    if (!src || src[0] == '\0') {
        snprintf(dst, cap, "Sunshine-Host");
        return;
    }
    size_t out = 0u;
    for (const unsigned char *p = (const unsigned char *)src; *p != '\0' && out + 1u < cap; p++) {
        unsigned char c = *p;
        if (c == '\t' || c == '\r' || c == '\n' || c < 0x20u || c == 0x7Fu) {
            continue;
        }
        dst[out++] = (char)c;
    }
    if (out == 0u) {
        snprintf(dst, cap, "Sunshine-Host");
    } else {
        dst[out] = '\0';
    }
}

int lume_ml_cert_fingerprint_hex(const uint8_t *cert_bytes,
                                 size_t cert_len,
                                 char out_hex[LUME_ML_SHA256_HEX_LEN + 1u]) {
    if (!cert_bytes || cert_len == 0u || !out_hex) return -EINVAL;
    uint8_t digest[LUME_ML_SHA256_BYTES];
    lume_ml_sha256(cert_bytes, cert_len, digest);
    lume_ml_hex_encode(digest, sizeof(digest), out_hex);
    lume_ml_secure_zero(digest, sizeof(digest));
    return 0;
}

static int open_trusted_dir_nofollow(const char *dir_path, bool create_if_missing,
                                     bool enforce_strict_mode) {
    int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int dir_fd = open(dir_path, flags);
    if (dir_fd < 0) {
        if (errno == ELOOP || errno == ENOTDIR) return -EPERM;
        if (errno == ENOENT && create_if_missing) {
            if (mkdir(dir_path, 0700) != 0 && errno != EEXIST) {
                return -errno;
            }
            dir_fd = open(dir_path, flags);
            if (dir_fd < 0) {
                return (errno == ELOOP || errno == ENOTDIR) ? -EPERM : -errno;
            }
        } else {
            return -errno;
        }
    }

    struct stat st;
    if (fstat(dir_fd, &st) != 0) {
        int err = errno;
        close(dir_fd);
        return -err;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid()) {
        close(dir_fd);
        return -EPERM;
    }
    if (enforce_strict_mode) {
        if ((st.st_mode & 0077) != 0) {
            close(dir_fd);
            return -EPERM;
        }
    } else {
        if (fchmod(dir_fd, 0700) != 0) {
            int err = errno;
            close(dir_fd);
            return -err;
        }
    }
    return dir_fd;
}

int lume_ml_trust_store_init(LumeMlTrustStore *store, const char *dir_path) {
    if (!store || !path_is_safe(dir_path)) return -EINVAL;

    int dir_fd = open_trusted_dir_nofollow(dir_path, true, false);
    if (dir_fd < 0) return dir_fd;
    close(dir_fd);

    memset(store, 0, sizeof(*store));
    int n1 = snprintf(store->store_dir, sizeof(store->store_dir), "%s", dir_path);
    int n2 = snprintf(store->store_file, sizeof(store->store_file), "%s/trusted_hosts.tsv", dir_path);
    if (n1 <= 0 || (size_t)n1 >= sizeof(store->store_dir) ||
        n2 <= 0 || (size_t)n2 >= sizeof(store->store_file)) {
        return -ENAMETOOLONG;
    }
    return 0;
}

int lume_ml_trust_store_load(LumeMlTrustStore *store) {
    if (!store || store->store_dir[0] == '\0' || store->store_file[0] == '\0') return -EINVAL;
    store->count = 0u;

    int dir_fd = open_trusted_dir_nofollow(store->store_dir, false, true);
    if (dir_fd < 0) return dir_fd;

    int fd = openat(dir_fd, "trusted_hosts.tsv", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    int open_err = errno;
    close(dir_fd);
    if (fd < 0) {
        if (open_err == ENOENT) return 0;
        if (open_err == ELOOP) return -EPERM;
        return -open_err;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    /* Fail-closed integrity: must be a regular file owned by euid with zero group/other bits (0600). */
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077) != 0) {
        close(fd);
        return -EPERM;
    }

    FILE *fp = fdopen(fd, "r");
    if (!fp) {
        int err = errno;
        close(fd);
        return -err;
    }

    char line[512];
    while (fgets(line, (int)sizeof(line), fp) != NULL &&
           store->count < LUME_ML_MAX_TRUSTED_HOSTS) {
        size_t len = strlen(line);
        while (len > 0u && (line[len - 1u] == '\n' || line[len - 1u] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0u || line[0] == '#') continue;

        char *t1 = strchr(line, '\t');
        if (!t1) continue;
        *t1 = '\0';
        char *t2 = strchr(t1 + 1, '\t');
        if (!t2) continue;
        *t2 = '\0';
        char *t3 = strchr(t2 + 1, '\t');
        if (!t3) continue;
        *t3 = '\0';
        char *t4 = strchr(t3 + 1, '\t');
        if (!t4) continue;
        *t4 = '\0';

        const char *f_host = line;
        const char *f_client_fp = t1 + 1;
        const char *f_server_fp = t2 + 1;
        const char *f_epoch = t3 + 1;
        const char *f_label = t4 + 1;

        if (!lume_ml_valid_host_id(f_host) ||
            !valid_hex64(f_client_fp) ||
            !valid_hex64(f_server_fp)) {
            continue;
        }
        if (lume_ml_trust_store_find(store, f_host) != NULL) {
            continue;
        }

        char *end = NULL;
        errno = 0;
        unsigned long long ep = strtoull(f_epoch, &end, 10);
        if (errno != 0 || !end || *end != '\0') continue;

        LumeMlTrustedHost *e = &store->entries[store->count++];
        memset(e, 0, sizeof(*e));
        size_t host_len = strlen(f_host);
        if (host_len > LUME_ML_HOST_ID_MAX) host_len = LUME_ML_HOST_ID_MAX;
        memcpy(e->host_id, f_host, host_len);
        e->host_id[host_len] = '\0';
        memcpy(e->client_cert_fp, f_client_fp, LUME_ML_SHA256_HEX_LEN + 1u);
        memcpy(e->server_cert_fp, f_server_fp, LUME_ML_SHA256_HEX_LEN + 1u);
        e->paired_epoch_sec = (uint64_t)ep;
        sanitize_tsv_label(e->label, sizeof(e->label), f_label);
    }

    fclose(fp);
    return 0;
}

static int write_all_exact(int fd, const char *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (n == 0) return -EIO;
        off += (size_t)n;
    }
    return 0;
}

int lume_ml_trust_store_save(const LumeMlTrustStore *store) {
    if (!store || store->store_dir[0] == '\0' || store->store_file[0] == '\0') return -EINVAL;

    int dir_fd = open_trusted_dir_nofollow(store->store_dir, false, false);
    if (dir_fd < 0) return dir_fd;

    struct stat target_st;
    if (fstatat(dir_fd, "trusted_hosts.tsv", &target_st, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISLNK(target_st.st_mode)) {
        close(dir_fd);
        return -EPERM;
    }

    char tmp_name[64];
    int fd = -1;
    for (int attempt = 0; attempt < 8; attempt++) {
        uint8_t rnd[8];
        char hex[17];
        if (lume_ml_random_bytes(rnd, sizeof(rnd)) != 0) {
            close(dir_fd);
            return -EIO;
        }
        lume_ml_hex_encode(rnd, sizeof(rnd), hex);
        snprintf(tmp_name, sizeof(tmp_name), "trusted_hosts.tmp.%s", hex);
        fd = openat(dir_fd, tmp_name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) break;
        if (errno != EEXIST) {
            int err = errno;
            close(dir_fd);
            return -err;
        }
    }
    if (fd < 0) {
        close(dir_fd);
        return -EEXIST;
    }

    if (fchmod(fd, 0600) != 0) {
        int err = errno;
        close(fd);
        (void)unlinkat(dir_fd, tmp_name, 0);
        close(dir_fd);
        return -err;
    }

    int rc = 0;
    const char *hdr = "# host_id\tclient_cert_sha256\tserver_cert_sha256\tpaired_epoch\tlabel\n";
    rc = write_all_exact(fd, hdr, strlen(hdr));
    for (size_t i = 0u; rc == 0 && i < store->count; i++) {
        const LumeMlTrustedHost *e = &store->entries[i];
        char row[512];
        int rlen = snprintf(row, sizeof(row), "%s\t%s\t%s\t%llu\t%s\n",
                            e->host_id,
                            e->client_cert_fp,
                            e->server_cert_fp,
                            (unsigned long long)e->paired_epoch_sec,
                            e->label);
        if (rlen <= 0 || (size_t)rlen >= sizeof(row)) {
            rc = -ENOBUFS;
            break;
        }
        rc = write_all_exact(fd, row, (size_t)rlen);
    }

    if (rc == 0 && fsync(fd) != 0) {
        rc = -errno;
    }
    if (close(fd) != 0 && rc == 0) {
        rc = -errno;
    }
    if (rc != 0) {
        (void)unlinkat(dir_fd, tmp_name, 0);
        close(dir_fd);
        return rc;
    }
    if (renameat(dir_fd, tmp_name, dir_fd, "trusted_hosts.tsv") != 0) {
        int err = errno;
        (void)unlinkat(dir_fd, tmp_name, 0);
        close(dir_fd);
        return -err;
    }
    (void)fsync(dir_fd);
    close(dir_fd);
    return 0;
}

const LumeMlTrustedHost *lume_ml_trust_store_find(const LumeMlTrustStore *store,
                                                  const char *host_id) {
    if (!store || !lume_ml_valid_host_id(host_id)) return NULL;
    for (size_t i = 0u; i < store->count; i++) {
        if (strcmp(store->entries[i].host_id, host_id) == 0) {
            return &store->entries[i];
        }
    }
    return NULL;
}

int lume_ml_trust_store_upsert(LumeMlTrustStore *store, const LumeMlTrustedHost *entry) {
    if (!store || !entry) return -EINVAL;
    if (!lume_ml_valid_host_id(entry->host_id) ||
        !valid_hex64(entry->client_cert_fp) ||
        !valid_hex64(entry->server_cert_fp)) {
        return -EINVAL;
    }

    LumeMlTrustedHost clean = *entry;
    sanitize_tsv_label(clean.label, sizeof(clean.label), entry->label);

    size_t idx = store->count;
    for (size_t i = 0u; i < store->count; i++) {
        if (strcmp(store->entries[i].host_id, clean.host_id) == 0) {
            idx = i;
            break;
        }
    }

    size_t prev_count = store->count;
    bool evicted = false;
    bool replaced = (idx < prev_count);
    LumeMlTrustedHost saved_prev;
    memset(&saved_prev, 0, sizeof(saved_prev));

    if (idx == store->count) {
        if (store->count >= LUME_ML_MAX_TRUSTED_HOSTS) {
            saved_prev = store->entries[0];
            evicted = true;
            memmove(&store->entries[0], &store->entries[1],
                    (LUME_ML_MAX_TRUSTED_HOSTS - 1u) * sizeof(store->entries[0]));
            idx = LUME_ML_MAX_TRUSTED_HOSTS - 1u;
        } else {
            store->count++;
        }
    } else {
        saved_prev = store->entries[idx];
    }

    store->entries[idx] = clean;

    int rc = lume_ml_trust_store_save(store);
    if (rc != 0) {
        if (evicted) {
            memmove(&store->entries[1], &store->entries[0],
                    (LUME_ML_MAX_TRUSTED_HOSTS - 1u) * sizeof(store->entries[0]));
            store->entries[0] = saved_prev;
            store->count = prev_count;
        } else if (replaced) {
            store->entries[idx] = saved_prev;
        } else {
            memset(&store->entries[idx], 0, sizeof(store->entries[0]));
            store->count = prev_count;
        }
        return rc;
    }
    return 0;
}

int lume_ml_trust_store_revoke(LumeMlTrustStore *store, const char *host_id) {
    if (!store || !lume_ml_valid_host_id(host_id)) return -EINVAL;
    for (size_t i = 0u; i < store->count; i++) {
        if (strcmp(store->entries[i].host_id, host_id) == 0) {
            if (i + 1u < store->count) {
                memmove(&store->entries[i], &store->entries[i + 1u],
                        (store->count - i - 1u) * sizeof(store->entries[0]));
            }
            store->count--;
            memset(&store->entries[store->count], 0, sizeof(store->entries[0]));
            return lume_ml_trust_store_save(store);
        }
    }
    return -ENOENT;
}

void lume_ml_pairing_init(LumeMlPairingCtx *ctx) {
    if (!ctx) return;
    lume_ml_secure_zero(ctx, sizeof(*ctx));
    ctx->state = LUME_ML_PAIR_IDLE;
}

void lume_ml_pairing_reset(LumeMlPairingCtx *ctx) {
    if (!ctx) return;
    /* Preserve seen_nonces across resets to block cross-attempt replay attacks! */
    uint64_t saved_nonces[LUME_ML_MAX_SEEN_NONCES];
    size_t saved_count = ctx->seen_nonce_count;
    size_t saved_cursor = ctx->seen_nonce_cursor;
    memcpy(saved_nonces, ctx->seen_nonces, sizeof(saved_nonces));

    lume_ml_secure_zero(ctx, sizeof(*ctx));
    memcpy(ctx->seen_nonces, saved_nonces, sizeof(saved_nonces));
    ctx->seen_nonce_count = saved_count;
    ctx->seen_nonce_cursor = saved_cursor;
    ctx->state = LUME_ML_PAIR_IDLE;
}

static bool nonce_was_seen(const LumeMlPairingCtx *ctx, uint64_t nonce) {
    for (size_t i = 0u; i < ctx->seen_nonce_count; i++) {
        if (ctx->seen_nonces[i] == nonce) return true;
    }
    return false;
}

static void record_seen_nonce(LumeMlPairingCtx *ctx, uint64_t nonce) {
    if (ctx->seen_nonce_count < LUME_ML_MAX_SEEN_NONCES) {
        ctx->seen_nonces[ctx->seen_nonce_count++] = nonce;
    } else {
        ctx->seen_nonces[ctx->seen_nonce_cursor] = nonce;
        ctx->seen_nonce_cursor = (ctx->seen_nonce_cursor + 1u) % LUME_ML_MAX_SEEN_NONCES;
    }
}

static void derive_pair_key(const uint8_t salt[LUME_ML_SALT_BYTES],
                            const char pin[LUME_ML_PIN_LEN],
                            uint8_t out_key[LUME_ML_SHA256_BYTES]) {
    uint8_t material[LUME_ML_SALT_BYTES + LUME_ML_PIN_LEN];
    memcpy(material, salt, LUME_ML_SALT_BYTES);
    memcpy(material + LUME_ML_SALT_BYTES, pin, LUME_ML_PIN_LEN);
    lume_ml_sha256(material, sizeof(material), out_key);
    lume_ml_secure_zero(material, sizeof(material));
}

int lume_ml_pairing_compute_server_hmac(const char *pin,
                                        const LumeMlPairingChallenge *ch,
                                        const uint8_t *server_cert_der,
                                        size_t server_cert_len,
                                        const uint8_t server_challenge[LUME_ML_CHALLENGE_BYTES],
                                        uint8_t out_hmac[LUME_ML_SHA256_BYTES]) {
    if (!lume_ml_valid_pin(pin) || !ch || !server_cert_der || server_cert_len == 0u ||
        !server_challenge || !out_hmac) {
        return -EINVAL;
    }

    uint8_t key[LUME_ML_SHA256_BYTES];
    derive_pair_key(ch->salt, pin, key);

    uint8_t srv_fp[LUME_ML_SHA256_BYTES];
    lume_ml_sha256(server_cert_der, server_cert_len, srv_fp);

    /* Transcript = "LUME-ML-SRV-V1" || nonce_be64 || client_challenge || server_challenge ||
     *              client_cert_fp || server_cert_fp */
    uint8_t transcript[14u + 8u + LUME_ML_CHALLENGE_BYTES * 2u + LUME_ML_SHA256_BYTES * 2u];
    size_t off = 0u;
    memcpy(transcript + off, "LUME-ML-SRV-V1", 14u);
    off += 14u;
    lume_ml_put_be64(transcript + off, ch->nonce);
    off += 8u;
    memcpy(transcript + off, ch->client_challenge, LUME_ML_CHALLENGE_BYTES);
    off += LUME_ML_CHALLENGE_BYTES;
    memcpy(transcript + off, server_challenge, LUME_ML_CHALLENGE_BYTES);
    off += LUME_ML_CHALLENGE_BYTES;
    memcpy(transcript + off, ch->client_cert_fp, LUME_ML_SHA256_BYTES);
    off += LUME_ML_SHA256_BYTES;
    memcpy(transcript + off, srv_fp, LUME_ML_SHA256_BYTES);
    off += LUME_ML_SHA256_BYTES;

    lume_ml_hmac_sha256(key, sizeof(key), transcript, off, out_hmac);
    lume_ml_secure_zero(key, sizeof(key));
    lume_ml_secure_zero(srv_fp, sizeof(srv_fp));
    lume_ml_secure_zero(transcript, sizeof(transcript));
    return 0;
}

int lume_ml_pairing_begin(LumeMlPairingCtx *ctx,
                          const char *host_id,
                          const char *label,
                          const char *pin,
                          const uint8_t *client_cert_der,
                          size_t client_cert_len,
                          LumeMlPairingChallenge *out_challenge) {
    if (!ctx || !lume_ml_valid_host_id(host_id) || !lume_ml_valid_pin(pin) ||
        !client_cert_der || client_cert_len == 0u || !out_challenge) {
        return -EINVAL;
    }

    lume_ml_pairing_reset(ctx);

    if (lume_ml_random_bytes(ctx->salt, sizeof(ctx->salt)) != 0 ||
        lume_ml_random_bytes(ctx->client_challenge, sizeof(ctx->client_challenge)) != 0) {
        ctx->state = LUME_ML_PAIR_FAILED;
        return -EIO;
    }

    uint64_t nonce = 0u;
    for (int attempt = 0; attempt < 8; attempt++) {
        uint8_t nbuf[8];
        if (lume_ml_random_bytes(nbuf, sizeof(nbuf)) != 0) {
            ctx->state = LUME_ML_PAIR_FAILED;
            return -EIO;
        }
        nonce = ((uint64_t)lume_ml_get_be32(nbuf) << 32) | (uint64_t)lume_ml_get_be32(nbuf + 4);
        if (nonce != 0u && !nonce_was_seen(ctx, nonce)) {
            break;
        }
        nonce = 0u;
    }
    if (nonce == 0u) {
        ctx->state = LUME_ML_PAIR_FAILED;
        return -EIO;
    }

    lume_ml_sha256(client_cert_der, client_cert_len, ctx->client_cert_fp);
    snprintf(ctx->host_id, sizeof(ctx->host_id), "%s", host_id);
    sanitize_tsv_label(ctx->label, sizeof(ctx->label), label);
    memcpy(ctx->pin, pin, LUME_ML_PIN_LEN + 1u);
    ctx->pin_active = true;
    ctx->active_nonce = nonce;
    ctx->state = LUME_ML_PAIR_CHALLENGE_SENT;

    memset(out_challenge, 0, sizeof(*out_challenge));
    snprintf(out_challenge->host_id, sizeof(out_challenge->host_id), "%s", ctx->host_id);
    memcpy(out_challenge->salt, ctx->salt, sizeof(ctx->salt));
    memcpy(out_challenge->client_challenge, ctx->client_challenge, sizeof(ctx->client_challenge));
    memcpy(out_challenge->client_cert_fp, ctx->client_cert_fp, sizeof(ctx->client_cert_fp));
    out_challenge->nonce = nonce;
    return 0;
}

int lume_ml_pairing_finish(LumeMlPairingCtx *ctx,
                           LumeMlTrustStore *store,
                           const LumeMlPairingResponse *resp,
                           uint64_t now_epoch_sec,
                           uint8_t out_client_proof[LUME_ML_SHA256_BYTES]) {
    if (!ctx || !store || !resp || !resp->server_cert_der || resp->server_cert_der_len == 0u) {
        return -EINVAL;
    }
    if (ctx->state != LUME_ML_PAIR_CHALLENGE_SENT || !ctx->pin_active) {
        return -EPERM;
    }
    if (resp->nonce == 0u || resp->nonce != ctx->active_nonce || nonce_was_seen(ctx, resp->nonce)) {
        /* Replay or mismatched nonce: fail closed and burn active challenge. */
        lume_ml_secure_zero(ctx->pin, sizeof(ctx->pin));
        ctx->pin_active = false;
        ctx->state = LUME_ML_PAIR_FAILED;
        return -EPERM;
    }

    LumeMlPairingChallenge ch;
    memset(&ch, 0, sizeof(ch));
    snprintf(ch.host_id, sizeof(ch.host_id), "%s", ctx->host_id);
    memcpy(ch.salt, ctx->salt, sizeof(ch.salt));
    memcpy(ch.client_challenge, ctx->client_challenge, sizeof(ch.client_challenge));
    memcpy(ch.client_cert_fp, ctx->client_cert_fp, sizeof(ch.client_cert_fp));
    ch.nonce = ctx->active_nonce;

    uint8_t expected_hmac[LUME_ML_SHA256_BYTES];
    int rc = lume_ml_pairing_compute_server_hmac(ctx->pin, &ch, resp->server_cert_der,
                                                 resp->server_cert_der_len,
                                                 resp->server_challenge, expected_hmac);
    if (rc != 0) {
        lume_ml_secure_zero(ctx->pin, sizeof(ctx->pin));
        ctx->pin_active = false;
        ctx->state = LUME_ML_PAIR_FAILED;
        return rc;
    }

    bool valid = lume_ml_consttime_eq(expected_hmac, resp->server_response_hmac, sizeof(expected_hmac));
    lume_ml_secure_zero(expected_hmac, sizeof(expected_hmac));

    /* Consume nonce unconditionally so neither valid nor invalid responses can be replayed. */
    record_seen_nonce(ctx, ctx->active_nonce);

    if (!valid) {
        lume_ml_secure_zero(ctx->pin, sizeof(ctx->pin));
        ctx->pin_active = false;
        ctx->state = LUME_ML_PAIR_FAILED;
        return -EACCES;
    }

    /* Compute client confirmation proof before wiping the pairing PIN. */
    lume_ml_sha256(resp->server_cert_der, resp->server_cert_der_len, ctx->server_cert_fp);
    if (out_client_proof) {
        uint8_t key[LUME_ML_SHA256_BYTES];
        derive_pair_key(ctx->salt, ctx->pin, key);
        uint8_t msg[14u + 8u + LUME_ML_CHALLENGE_BYTES + LUME_ML_SHA256_BYTES];
        size_t off = 0u;
        memcpy(msg + off, "LUME-ML-CLI-V1", 14u);
        off += 14u;
        lume_ml_put_be64(msg + off, ctx->active_nonce);
        off += 8u;
        memcpy(msg + off, resp->server_challenge, LUME_ML_CHALLENGE_BYTES);
        off += LUME_ML_CHALLENGE_BYTES;
        memcpy(msg + off, ctx->server_cert_fp, LUME_ML_SHA256_BYTES);
        off += LUME_ML_SHA256_BYTES;
        lume_ml_hmac_sha256(key, sizeof(key), msg, off, out_client_proof);
        lume_ml_secure_zero(key, sizeof(key));
        lume_ml_secure_zero(msg, sizeof(msg));
    }

    lume_ml_secure_zero(ctx->pin, sizeof(ctx->pin));
    ctx->pin_active = false;

    LumeMlTrustedHost entry;
    memset(&entry, 0, sizeof(entry));
    snprintf(entry.host_id, sizeof(entry.host_id), "%s", ctx->host_id);
    snprintf(entry.label, sizeof(entry.label), "%s", ctx->label);
    lume_ml_hex_encode(ctx->client_cert_fp, LUME_ML_SHA256_BYTES, entry.client_cert_fp);
    lume_ml_hex_encode(ctx->server_cert_fp, LUME_ML_SHA256_BYTES, entry.server_cert_fp);
    entry.paired_epoch_sec = now_epoch_sec;

    rc = lume_ml_trust_store_upsert(store, &entry);
    if (rc != 0) {
        ctx->state = LUME_ML_PAIR_FAILED;
        return rc;
    }

    ctx->state = LUME_ML_PAIR_PAIRED;
    return 0;
}

int lume_ml_trust_verify_server_cert(const LumeMlTrustStore *store,
                                     const char *host_id,
                                     const uint8_t *presented_server_cert,
                                     size_t presented_server_cert_len,
                                     char out_verified_fp[LUME_ML_SHA256_HEX_LEN + 1u]) {
    if (!store || !lume_ml_valid_host_id(host_id) ||
        !presented_server_cert || presented_server_cert_len == 0u) {
        return -EINVAL;
    }

    const LumeMlTrustedHost *pinned = lume_ml_trust_store_find(store, host_id);
    if (!pinned) {
        return -EACCES;
    }

    char actual_fp[LUME_ML_SHA256_HEX_LEN + 1u];
    int rc = lume_ml_cert_fingerprint_hex(presented_server_cert, presented_server_cert_len, actual_fp);
    if (rc != 0) return rc;

    if (!lume_ml_consttime_eq((const uint8_t *)actual_fp,
                              (const uint8_t *)pinned->server_cert_fp,
                              LUME_ML_SHA256_HEX_LEN)) {
        return -EACCES;
    }

    if (out_verified_fp) {
        memcpy(out_verified_fp, actual_fp, sizeof(actual_fp));
    }
    return 0;
}
