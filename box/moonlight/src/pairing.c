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
#include <sys/file.h>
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

bool lume_ml_state_path_is_safe(const char *path) {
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

enum { DIR_FORCE_0700 = 0, DIR_REQUIRE_0700 = 1, DIR_REFUSE_OTHER_WRITABLE = 2 };

static int flock_retry(int fd, int op) {
    while (flock(fd, op) != 0) {
        if (errno == EINTR) continue;
        return -errno;
    }
    return 0;
}

static int open_trusted_dir_nofollow(const char *dir_path, bool create_if_missing, int policy) {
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
    if (policy == DIR_REQUIRE_0700) {
        if ((st.st_mode & 0077) != 0) {
            close(dir_fd);
            return -EPERM;
        }
    } else if (policy == DIR_REFUSE_OTHER_WRITABLE) {
        if ((st.st_mode & 0022) != 0) {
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

int lume_ml_open_state_dir(const char *dir_path, bool create_if_missing) {
    if (!lume_ml_state_path_is_safe(dir_path)) return -EINVAL;
    return open_trusted_dir_nofollow(dir_path, create_if_missing, DIR_REFUSE_OTHER_WRITABLE);
}

int lume_ml_trust_store_init(LumeMlTrustStore *store, const char *dir_path) {
    if (!store || !lume_ml_state_path_is_safe(dir_path)) return -EINVAL;

    int dir_fd = open_trusted_dir_nofollow(dir_path, true, DIR_FORCE_0700);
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

int lume_ml_trust_store_load_stream(FILE *fp, LumeMlTrustStore *store) {
    if (!fp || !store) return -EINVAL;
    store->count = 0u;
    memset(store->entries, 0, sizeof(store->entries));

    int read_err = 0;
    char line[512];
    for (;;) {
        errno = 0;
        if (fgets(line, (int)sizeof(line), fp) == NULL) {
            if (ferror(fp)) {
                read_err = errno != 0 ? errno : EIO;
            }
            break;
        }
        if (ferror(fp)) {
            read_err = errno != 0 ? errno : EIO;
            break;
        }
        if (store->count >= LUME_ML_MAX_TRUSTED_HOSTS) continue;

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

    if (read_err == 0 && ferror(fp)) {
        read_err = EIO;
    }
    if (read_err != 0) {
        store->count = 0u;
        memset(store->entries, 0, sizeof(store->entries));
        return -read_err;
    }
    return 0;
}

static int trust_store_load_locked(int dir_fd, LumeMlTrustStore *store) {
    store->count = 0u;
    memset(store->entries, 0, sizeof(store->entries));

    int fd = openat(dir_fd, "trusted_hosts.tsv", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return 0;
        if (errno == ELOOP) return -EPERM;
        return -errno;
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

    int rc = lume_ml_trust_store_load_stream(fp, store);
    errno = 0;
    if (fclose(fp) != 0 && rc == 0) {
        rc = -(errno != 0 ? errno : EIO);
        store->count = 0u;
        memset(store->entries, 0, sizeof(store->entries));
    }
    return rc;
}

int lume_ml_trust_store_load(LumeMlTrustStore *store) {
    if (!store || store->store_dir[0] == '\0' || store->store_file[0] == '\0') return -EINVAL;
    store->count = 0u;

    int dir_fd = open_trusted_dir_nofollow(store->store_dir, false, DIR_REQUIRE_0700);
    if (dir_fd < 0) return dir_fd;

    int rc = flock_retry(dir_fd, LOCK_SH);
    if (rc == 0) {
        rc = trust_store_load_locked(dir_fd, store);
    }
    close(dir_fd);
    return rc;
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

static int trust_store_save_locked(int dir_fd, const LumeMlTrustStore *store) {
    struct stat target_st;
    if (fstatat(dir_fd, "trusted_hosts.tsv", &target_st, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISLNK(target_st.st_mode)) {
        return -EPERM;
    }

    char tmp_name[64];
    int fd = -1;
    for (int attempt = 0; attempt < 8; attempt++) {
        uint8_t rnd[8];
        char hex[17];
        if (lume_ml_random_bytes(rnd, sizeof(rnd)) != 0) {
            return -EIO;
        }
        lume_ml_hex_encode(rnd, sizeof(rnd), hex);
        snprintf(tmp_name, sizeof(tmp_name), "trusted_hosts.tmp.%s", hex);
        fd = openat(dir_fd, tmp_name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) break;
        if (errno != EEXIST) {
            return -errno;
        }
    }
    if (fd < 0) {
        return -EEXIST;
    }

    if (fchmod(fd, 0600) != 0) {
        int err = errno;
        close(fd);
        (void)unlinkat(dir_fd, tmp_name, 0);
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
        return rc;
    }
    if (renameat(dir_fd, tmp_name, dir_fd, "trusted_hosts.tsv") != 0) {
        int err = errno;
        (void)unlinkat(dir_fd, tmp_name, 0);
        return -err;
    }
    (void)fsync(dir_fd);
    return 0;
}

int lume_ml_trust_store_save(const LumeMlTrustStore *store) {
    if (!store || store->store_dir[0] == '\0' || store->store_file[0] == '\0') return -EINVAL;

    int dir_fd = open_trusted_dir_nofollow(store->store_dir, false, DIR_FORCE_0700);
    if (dir_fd < 0) return dir_fd;

    int rc = flock_retry(dir_fd, LOCK_EX);
    if (rc == 0) {
        rc = trust_store_save_locked(dir_fd, store);
    }
    close(dir_fd);
    return rc;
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
    if (!store || store->store_dir[0] == '\0' || store->store_file[0] == '\0' || !entry) return -EINVAL;
    if (!lume_ml_valid_host_id(entry->host_id) ||
        !valid_hex64(entry->client_cert_fp) ||
        !valid_hex64(entry->server_cert_fp)) {
        return -EINVAL;
    }

    int dir_fd = open_trusted_dir_nofollow(store->store_dir, false, DIR_REQUIRE_0700);
    if (dir_fd < 0) return dir_fd;

    int rc = flock_retry(dir_fd, LOCK_EX);
    if (rc != 0) {
        close(dir_fd);
        return rc;
    }

    LumeMlTrustStore *latest = (LumeMlTrustStore *)calloc(1u, sizeof(*latest));
    if (!latest) {
        close(dir_fd);
        return -ENOMEM;
    }
    memcpy(latest->store_dir, store->store_dir, sizeof(latest->store_dir));
    memcpy(latest->store_file, store->store_file, sizeof(latest->store_file));

    rc = trust_store_load_locked(dir_fd, latest);
    if (rc == 0) {
        LumeMlTrustedHost clean = *entry;
        sanitize_tsv_label(clean.label, sizeof(clean.label), entry->label);

        size_t idx = latest->count;
        for (size_t i = 0u; i < latest->count; i++) {
            if (strcmp(latest->entries[i].host_id, clean.host_id) == 0) {
                idx = i;
                break;
            }
        }
        if (idx == latest->count) {
            if (latest->count >= LUME_ML_MAX_TRUSTED_HOSTS) {
                memmove(&latest->entries[0], &latest->entries[1],
                        (LUME_ML_MAX_TRUSTED_HOSTS - 1u) * sizeof(latest->entries[0]));
                idx = LUME_ML_MAX_TRUSTED_HOSTS - 1u;
            } else {
                latest->count++;
            }
        }
        latest->entries[idx] = clean;

        rc = trust_store_save_locked(dir_fd, latest);
        if (rc == 0) {
            *store = *latest;
        }
    }

    free(latest);
    close(dir_fd);
    return rc;
}

int lume_ml_trust_store_revoke(LumeMlTrustStore *store, const char *host_id) {
    if (!store || store->store_dir[0] == '\0' || store->store_file[0] == '\0' ||
        !lume_ml_valid_host_id(host_id)) {
        return -EINVAL;
    }

    int dir_fd = open_trusted_dir_nofollow(store->store_dir, false, DIR_REQUIRE_0700);
    if (dir_fd < 0) return dir_fd;

    int rc = flock_retry(dir_fd, LOCK_EX);
    if (rc != 0) {
        close(dir_fd);
        return rc;
    }

    LumeMlTrustStore *latest = (LumeMlTrustStore *)calloc(1u, sizeof(*latest));
    if (!latest) {
        close(dir_fd);
        return -ENOMEM;
    }
    memcpy(latest->store_dir, store->store_dir, sizeof(latest->store_dir));
    memcpy(latest->store_file, store->store_file, sizeof(latest->store_file));

    rc = trust_store_load_locked(dir_fd, latest);
    if (rc == 0) {
        size_t found = latest->count;
        for (size_t i = 0u; i < latest->count; i++) {
            if (strcmp(latest->entries[i].host_id, host_id) == 0) {
                found = i;
                break;
            }
        }
        if (found == latest->count) {
            rc = -ENOENT;
        } else {
            if (found + 1u < latest->count) {
                memmove(&latest->entries[found], &latest->entries[found + 1u],
                        (latest->count - found - 1u) * sizeof(latest->entries[0]));
            }
            latest->count--;
            memset(&latest->entries[latest->count], 0, sizeof(latest->entries[0]));
            rc = trust_store_save_locked(dir_fd, latest);
            if (rc == 0) {
                *store = *latest;
            }
        }
    }

    free(latest);
    close(dir_fd);
    return rc;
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
