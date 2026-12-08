/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Client identity for GameStream pairing: an RSA-2048 key and a self-signed certificate
 * (CN=NVIDIA GameStream Client, like Moonlight), kept as PEM in <state_dir>/client.key and
 * client.crt. The host stores the certificate when it pairs with us, so the files are never
 * regenerated behind its back: one file without the other is an error, not a reason to start over.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "gs_internal.h"

#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/pem.h>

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

#define KEY_FILE "client.key"
#define CERT_FILE "client.crt"
#define IDENTITY_FILE_MAX 16384
#define RSA_BITS 2048
#define CERT_VALID_DAYS 7305 /* 20 years */

static int flock_retry(int fd, int op) {
    while (flock(fd, op) != 0) {
        if (errno == EINTR) continue;
        return -errno;
    }
    return 0;
}

static int pem_no_password(char *buf, int size, int rwflag, void *u) {
    (void)buf; (void)size; (void)rwflag; (void)u;
    return 0; /* an encrypted key is an error, never a prompt on the terminal */
}

static int identity_finish(LumeMlGsIdentity *id) {
    /* Canonical PEM (what the host receives) and DER (what is fingerprinted). */
    BIO *bio = BIO_new(BIO_s_mem());
    if (!bio) return -ENOMEM;
    int rc = 0;
    if (PEM_write_bio_X509(bio, id->cert) != 1) {
        rc = -EIO;
    } else {
        char *data = NULL;
        long n = BIO_get_mem_data(bio, &data);
        if (n <= 0 || (size_t)n >= sizeof(id->cert_pem)) {
            rc = -EIO;
        } else {
            memcpy(id->cert_pem, data, (size_t)n);
            id->cert_pem[n] = '\0';
            id->cert_pem_len = (size_t)n;
        }
    }
    BIO_free(bio);
    if (rc != 0) return rc;

    int der_len = i2d_X509(id->cert, NULL);
    if (der_len <= 0 || (size_t)der_len > sizeof(id->cert_der)) return -EIO;
    unsigned char *p = id->cert_der;
    if (i2d_X509(id->cert, &p) != der_len) return -EIO;
    id->cert_der_len = (size_t)der_len;

    uint8_t digest[LUME_ML_SHA256_BYTES];
    lume_ml_sha256(id->cert_der, id->cert_der_len, digest);
    lume_ml_hex_encode(digest, sizeof(digest), id->fp_hex);
    return 0;
}

static bool key_is_acceptable(EVP_PKEY *key) {
    return key && EVP_PKEY_get_base_id(key) == EVP_PKEY_RSA && EVP_PKEY_get_bits(key) >= RSA_BITS;
}

static X509 *make_certificate(EVP_PKEY *key) {
    X509 *x = X509_new();
    if (!x) return NULL;
    uint8_t rnd[8];
    if (lume_ml_random_bytes(rnd, sizeof(rnd)) != 0) {
        X509_free(x);
        return NULL;
    }
    uint64_t serial = 0u;
    for (size_t i = 0u; i < sizeof(rnd); i++) serial = (serial << 8) | rnd[i];
    serial = (serial & 0x3FFFFFFFFFFFFFFFull) | 0x4000000000000000ull; /* positive, never tiny */

    X509_NAME *name = X509_get_subject_name(x);
    if (X509_set_version(x, 2) != 1 ||
        ASN1_INTEGER_set_uint64(X509_get_serialNumber(x), serial) != 1 ||
        X509_gmtime_adj(X509_getm_notBefore(x), 0) == NULL ||
        X509_time_adj_ex(X509_getm_notAfter(x), CERT_VALID_DAYS, 0, NULL) == NULL ||
        !name ||
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   (const unsigned char *)"NVIDIA GameStream Client", -1, -1, 0) != 1 ||
        X509_set_issuer_name(x, name) != 1 ||
        X509_set_pubkey(x, key) != 1 ||
        X509_sign(x, key, EVP_sha256()) <= 0) {
        X509_free(x);
        return NULL;
    }
    return x;
}

static int write_all(int fd, const char *buf, size_t len) {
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

/* Writes data to a fresh 0600 temp file in dir_fd; the temp name is returned for the rename. */
static int write_temp(int dir_fd, const char *final_name, const char *data, size_t len, char tmp_name[64]) {
    for (int attempt = 0; attempt < 8; attempt++) {
        uint8_t rnd[6];
        char hex[13];
        if (lume_ml_random_bytes(rnd, sizeof(rnd)) != 0) return -EIO;
        lume_ml_hex_encode(rnd, sizeof(rnd), hex);
        snprintf(tmp_name, 64u, "%.20s.tmp.%s", final_name, hex);
        int fd = openat(dir_fd, tmp_name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) {
            if (errno == EEXIST) continue;
            return -errno;
        }
        int rc = 0;
        if (fchmod(fd, 0600) != 0) rc = -errno;
        if (rc == 0) rc = write_all(fd, data, len);
        if (rc == 0 && fsync(fd) != 0) rc = -errno;
        if (close(fd) != 0 && rc == 0) rc = -errno;
        if (rc != 0) (void)unlinkat(dir_fd, tmp_name, 0);
        return rc;
    }
    return -EEXIST;
}

static int bio_to_string(BIO *bio, char **out, size_t *out_len) {
    char *data = NULL;
    long n = BIO_get_mem_data(bio, &data);
    if (n <= 0 || n > IDENTITY_FILE_MAX) return -EIO;
    *out = data;
    *out_len = (size_t)n;
    return 0;
}

static int create_identity(int dir_fd, LumeMlGsIdentity *id) {
    int rc = -EIO;
    BIO *key_bio = BIO_new(BIO_s_mem());
    BIO *crt_bio = BIO_new(BIO_s_mem());
    char key_tmp[64] = "", crt_tmp[64] = "";
    bool key_tmp_made = false, crt_tmp_made = false;
    if (!key_bio || !crt_bio) {
        rc = -ENOMEM;
        goto done;
    }
    id->key = EVP_RSA_gen(RSA_BITS);
    if (!id->key) goto done;
    id->cert = make_certificate(id->key);
    if (!id->cert) goto done;
    if (PEM_write_bio_PrivateKey(key_bio, id->key, NULL, NULL, 0, NULL, NULL) != 1 ||
        PEM_write_bio_X509(crt_bio, id->cert) != 1) {
        goto done;
    }
    char *key_pem, *crt_pem;
    size_t key_len, crt_len;
    if (bio_to_string(key_bio, &key_pem, &key_len) != 0 || bio_to_string(crt_bio, &crt_pem, &crt_len) != 0) goto done;

    rc = write_temp(dir_fd, KEY_FILE, key_pem, key_len, key_tmp);
    if (rc != 0) goto done;
    key_tmp_made = true;
    rc = write_temp(dir_fd, CERT_FILE, crt_pem, crt_len, crt_tmp);
    if (rc != 0) goto done;
    crt_tmp_made = true;

    /* dir_fd is held under flock(LOCK_EX) by lume_ml_gs_identity_load_or_create so concurrent
     * first-start processes cannot interleave renames.
     * shortcut: a sudden power loss between the two renames leaves one file, which later loads
     * refuse with -EIO instead of regenerating; upgrade to a staged directory swap if state_dir
     * ever lives on a flaky filesystem. */
    struct stat st;
    if (fstatat(dir_fd, KEY_FILE, &st, AT_SYMLINK_NOFOLLOW) == 0 ||
        fstatat(dir_fd, CERT_FILE, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        rc = -EEXIST; /* somebody else created an identity meanwhile; keep theirs */
        goto done;
    }
    if (renameat(dir_fd, key_tmp, dir_fd, KEY_FILE) != 0) {
        rc = -errno;
        goto done;
    }
    key_tmp_made = false;
    if (renameat(dir_fd, crt_tmp, dir_fd, CERT_FILE) != 0) {
        rc = -errno;
        (void)unlinkat(dir_fd, KEY_FILE, 0); /* never leave a half-published identity */
        goto done;
    }
    crt_tmp_made = false;
    (void)fsync(dir_fd);
    rc = identity_finish(id);
done:
    if (key_tmp_made) (void)unlinkat(dir_fd, key_tmp, 0);
    if (crt_tmp_made) (void)unlinkat(dir_fd, crt_tmp, 0);
    if (key_bio) {
        char *d = NULL;
        long n = BIO_get_mem_data(key_bio, &d);
        if (d && n > 0) OPENSSL_cleanse(d, (size_t)n);
        BIO_free(key_bio);
    }
    BIO_free(crt_bio);
    ERR_clear_error();
    return rc;
}

/* 0 = opened, 1 = absent, <0 = error. */
static int open_identity_file(int dir_fd, const char *name, int *fd_out) {
    int fd = openat(dir_fd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return 1;
        return errno == ELOOP ? -EPERM : -errno;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077) != 0) {
        close(fd);
        return -EPERM;
    }
    if (st.st_size <= 0 || st.st_size > IDENTITY_FILE_MAX) {
        close(fd);
        return -EIO;
    }
    *fd_out = fd;
    return 0;
}

static int read_whole(int fd, char *buf, size_t cap, size_t *len) {
    size_t off = 0u;
    for (;;) {
        if (off == cap) return -EIO;
        ssize_t n = read(fd, buf + off, cap - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (n == 0) break;
        off += (size_t)n;
    }
    *len = off;
    return off > 0u ? 0 : -EIO;
}

static int load_identity(int key_fd, int crt_fd, LumeMlGsIdentity *id) {
    char *key_buf = malloc(IDENTITY_FILE_MAX + 1u);
    char *crt_buf = malloc(IDENTITY_FILE_MAX + 1u);
    int rc = -EIO;
    BIO *kb = NULL, *cb = NULL;
    size_t key_len = 0u, crt_len = 0u;
    if (!key_buf || !crt_buf) {
        rc = -ENOMEM;
        goto done;
    }
    rc = read_whole(key_fd, key_buf, IDENTITY_FILE_MAX, &key_len);
    if (rc == 0) rc = read_whole(crt_fd, crt_buf, IDENTITY_FILE_MAX, &crt_len);
    if (rc != 0) goto done;
    rc = -EIO;
    kb = BIO_new_mem_buf(key_buf, (int)key_len);
    cb = BIO_new_mem_buf(crt_buf, (int)crt_len);
    if (!kb || !cb) goto done;
    id->key = PEM_read_bio_PrivateKey(kb, NULL, pem_no_password, NULL);
    id->cert = PEM_read_bio_X509(cb, NULL, pem_no_password, NULL);
    if (!id->key || !id->cert || !key_is_acceptable(id->key) ||
        X509_check_private_key(id->cert, id->key) != 1) {
        goto done;
    }
    rc = identity_finish(id);
done:
    if (key_buf) OPENSSL_cleanse(key_buf, IDENTITY_FILE_MAX + 1u);
    free(key_buf);
    free(crt_buf);
    BIO_free(kb);
    BIO_free(cb);
    ERR_clear_error();
    return rc;
}

int lume_ml_gs_identity_load_or_create(const char *state_dir, LumeMlGsIdentity **out) {
    if (!out) return -EINVAL;
    *out = NULL;
    if (!state_dir) return -EINVAL;

    int dir_fd = lume_ml_open_state_dir(state_dir, true);
    if (dir_fd < 0) return dir_fd;

    int rc = flock_retry(dir_fd, LOCK_EX);
    if (rc != 0) {
        close(dir_fd);
        return rc;
    }

    LumeMlGsIdentity *id = calloc(1u, sizeof(*id));
    if (!id) {
        close(dir_fd);
        return -ENOMEM;
    }

    int key_fd = -1, crt_fd = -1;
    int key_rc = open_identity_file(dir_fd, KEY_FILE, &key_fd);
    int crt_rc = open_identity_file(dir_fd, CERT_FILE, &crt_fd);
    if (key_rc < 0 || crt_rc < 0) {
        rc = key_rc < 0 ? key_rc : crt_rc;
    } else if (key_rc == 1 && crt_rc == 1) {
        rc = create_identity(dir_fd, id);
    } else if (key_rc == 1 || crt_rc == 1) {
        rc = -EIO; /* the host knows the old certificate: do not replace half of the pair */
    } else {
        rc = load_identity(key_fd, crt_fd, id);
    }
    if (key_fd >= 0) close(key_fd);
    if (crt_fd >= 0) close(crt_fd);
    close(dir_fd);

    if (rc != 0) {
        lume_ml_gs_identity_free(id);
        return rc;
    }
    *out = id;
    return 0;
}

void lume_ml_gs_identity_free(LumeMlGsIdentity *id) {
    if (!id) return;
    EVP_PKEY_free(id->key);
    X509_free(id->cert);
    lume_ml_secure_zero(id, sizeof(*id));
    free(id);
}

int lume_ml_gs_identity_cert_fp(const LumeMlGsIdentity *id, char out_hex[LUME_ML_SHA256_HEX_LEN + 1u]) {
    if (!id || !out_hex || id->fp_hex[0] == '\0') return -EINVAL;
    memcpy(out_hex, id->fp_hex, LUME_ML_SHA256_HEX_LEN + 1u);
    return 0;
}
