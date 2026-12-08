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

#include "hub_bus.h"

#include "lume_ml_crypto.h"
#include "lume_ml_lifecycle.h"
#include "ml_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#ifdef MSG_NOSIGNAL
#define HUB_SEND_FLAGS MSG_NOSIGNAL
#else
#define HUB_SEND_FLAGS 0
#endif

/* ---- Device key ---- */

struct LumeMlHubKey {
    EVP_PKEY *pkey;
};

int lume_ml_hub_key_load(const char *path, LumeMlHubKey **out) {
    if (!out) return -EINVAL;
    *out = NULL;
    if (!path || path[0] == '\0') return -EINVAL;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -errno;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    if (!S_ISREG(st.st_mode) || st.st_size != (off_t)LUME_ML_HUB_KEY_BYTES) {
        close(fd);
        return -EINVAL;
    }
    uint8_t seed[LUME_ML_HUB_KEY_BYTES];
    size_t got = 0u;
    while (got < sizeof(seed)) {
        ssize_t n = read(fd, seed + got, sizeof(seed) - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
    }
    uint8_t extra;
    bool longer = (got == sizeof(seed)) && read(fd, &extra, 1) > 0; /* grew since fstat */
    close(fd);
    if (got != sizeof(seed) || longer) {
        lume_ml_secure_zero(seed, sizeof(seed));
        return -EINVAL;
    }
    LumeMlHubKey *k = (LumeMlHubKey *)calloc(1u, sizeof(*k));
    if (!k) {
        lume_ml_secure_zero(seed, sizeof(seed));
        return -ENOMEM;
    }
    k->pkey = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, NULL, seed, sizeof(seed));
    lume_ml_secure_zero(seed, sizeof(seed));
    if (!k->pkey) {
        free(k);
        return -EINVAL;
    }
    *out = k;
    return 0;
}

void lume_ml_hub_key_free(LumeMlHubKey *key) {
    if (!key) return;
    EVP_PKEY_free(key->pkey);
    free(key);
}

/* ---- Line reader ---- */

struct LumeMlLineBuf {
    char buf[LUME_ML_HUB_LINE_MAX + 1u]; /* one full line plus its "\n" */
    size_t len;
    bool discarding; /* inside an over-long line: drop bytes up to the next "\n" */
};

LumeMlLineBuf *lume_ml_linebuf_new(void) {
    return (LumeMlLineBuf *)calloc(1u, sizeof(LumeMlLineBuf));
}

void lume_ml_linebuf_free(LumeMlLineBuf *lb) {
    free(lb);
}

static void lb_consume(LumeMlLineBuf *lb, size_t n) {
    memmove(lb->buf, lb->buf + n, lb->len - n);
    lb->len -= n;
}

/* Pops one line from the buffer: length, -EAGAIN (none), or -EMSGSIZE (line skipped). */
static int lb_pop(LumeMlLineBuf *lb, char *out, size_t cap) {
    for (;;) {
        char *nl = memchr(lb->buf, '\n', lb->len);
        if (lb->discarding) {
            if (!nl) {
                lb->len = 0u;
                return -EAGAIN;
            }
            lb_consume(lb, (size_t)(nl - lb->buf) + 1u);
            lb->discarding = false;
            continue;
        }
        if (!nl) {
            if (lb->len >= sizeof(lb->buf)) { /* no newline within the bound */
                lb->len = 0u;
                lb->discarding = true;
                return -EMSGSIZE;
            }
            return -EAGAIN;
        }
        size_t n = (size_t)(nl - lb->buf);
        size_t ln = (n > 0u && lb->buf[n - 1u] == '\r') ? n - 1u : n;
        if (ln > LUME_ML_HUB_LINE_MAX || ln + 1u > cap) {
            lb_consume(lb, n + 1u);
            return -EMSGSIZE;
        }
        memcpy(out, lb->buf, ln);
        out[ln] = '\0';
        lb_consume(lb, n + 1u);
        return (int)ln;
    }
}

int lume_ml_linebuf_next(LumeMlLineBuf *lb, int fd, char *out, size_t out_cap) {
    if (!lb || !out || out_cap == 0u) return -EINVAL;
    int r = lb_pop(lb, out, out_cap);
    if (r != -EAGAIN || fd < 0) return r;
    ssize_t n;
    do {
        n = read(fd, lb->buf + lb->len, sizeof(lb->buf) - lb->len);
    } while (n < 0 && errno == EINTR);
    if (n == 0) return -ECONNRESET;
    if (n < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? -EAGAIN : -errno;
    lb->len += (size_t)n;
    return lb_pop(lb, out, out_cap);
}

/* ---- Connections ---- */

struct LumeMlHubConn {
    int fd;
    LumeMlLineBuf *lb;
};

int lume_ml_hub_fd(const LumeMlHubConn *c) {
    return c ? c->fd : -1;
}

void lume_ml_hub_close(LumeMlHubConn *c) {
    if (!c) return;
    if (c->fd >= 0) close(c->fd);
    lume_ml_linebuf_free(c->lb);
    free(c);
}

static int wait_fd(int fd, short events, int timeout_ms) {
    struct pollfd pfd = { fd, events, 0 };
    for (;;) {
        int r = poll(&pfd, 1, timeout_ms);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return -errno;
        return r == 0 ? -ETIMEDOUT : 0;
    }
}

int lume_ml_hub_send(LumeMlHubConn *c, const char *json, int timeout_ms) {
    if (!c || c->fd < 0 || !json) return -EINVAL;
    size_t len = strlen(json);
    if (len == 0u || len > LUME_ML_HUB_LINE_MAX) return -EMSGSIZE;
    char *buf = (char *)malloc(len + 1u);
    if (!buf) return -ENOMEM;
    memcpy(buf, json, len);
    buf[len] = '\n';
    size_t off = 0u;
    int rc = 0;
    uint64_t deadline = lume_ml_mono_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0);
    while (off < len + 1u) {
        ssize_t n = send(c->fd, buf + off, len + 1u - off, HUB_SEND_FLAGS);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            uint64_t now = lume_ml_mono_ms();
            if (now >= deadline) {
                rc = -ETIMEDOUT;
                break;
            }
            rc = wait_fd(c->fd, POLLOUT, (int)(deadline - now));
            if (rc != 0) break;
            continue;
        }
        rc = n < 0 ? -errno : -EPIPE;
        break;
    }
    free(buf);
    return rc;
}

int lume_ml_hub_recv_line(LumeMlHubConn *c, char *out, size_t out_cap, int timeout_ms) {
    if (!c || c->fd < 0 || !out) return -EINVAL;
    uint64_t deadline = lume_ml_mono_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0);
    for (;;) {
        int r = lume_ml_linebuf_next(c->lb, c->fd, out, out_cap);
        if (r != -EAGAIN) return r;
        uint64_t now = lume_ml_mono_ms();
        if (now >= deadline) return -ETIMEDOUT;
        int w = wait_fd(c->fd, POLLIN, (int)(deadline - now));
        if (w != 0) return w;
    }
}

static int parse_ack(const char *line, size_t len, bool *ok, char *err_code, size_t err_cap) {
    LumeMlBusMsg m;
    int rc = lume_ml_bus_parse_line(line, len, &m);
    if (rc != 0 || m.type != LUME_ML_BUS_ACK) return -EBADMSG;
    *ok = m.ack_ok;
    if (err_code && err_cap > 0u) snprintf(err_code, err_cap, "%s", m.error_code);
    return 0;
}

int lume_ml_hub_request_ack(LumeMlHubConn *c, const char *json, int timeout_ms,
                            char *err_code_out, size_t err_code_cap) {
    if (err_code_out && err_code_cap > 0u) err_code_out[0] = '\0';
    int rc = lume_ml_hub_send(c, json, timeout_ms);
    if (rc != 0) return rc;
    char *line = (char *)malloc(LUME_ML_HUB_LINE_MAX + 1u);
    if (!line) return -ENOMEM;
    rc = lume_ml_hub_recv_line(c, line, LUME_ML_HUB_LINE_MAX + 1u, timeout_ms);
    if (rc >= 0) {
        bool ok = false;
        if (parse_ack(line, (size_t)rc, &ok, err_code_out, err_code_cap) != 0) {
            rc = -EBADMSG;
        } else {
            rc = ok ? 0 : -EACCES;
        }
    }
    free(line);
    return rc;
}

int lume_ml_hub_send_ack(LumeMlHubConn *c, bool ok, const char *error_code, int timeout_ms) {
    char msg[160];
    if (ok) {
        snprintf(msg, sizeof(msg), "{\"v\":1,\"type\":\"ack\",\"ok\":true}");
    } else {
        /* error_code is one of our own fixed words, never hub input. */
        snprintf(msg, sizeof(msg), "{\"v\":1,\"type\":\"ack\",\"ok\":false,\"error_code\":\"%s\"}",
                 error_code ? error_code : "invalid_payload");
    }
    return lume_ml_hub_send(c, msg, timeout_ms);
}

static int sign_b64(const LumeMlHubKey *key, const char *payload, size_t plen, char *out, size_t cap) {
    unsigned char sig[64];
    size_t sig_len = sizeof(sig);
    EVP_MD_CTX *mctx = EVP_MD_CTX_new();
    if (!mctx) return -ENOMEM;
    int ok = EVP_DigestSignInit(mctx, NULL, NULL, NULL, key->pkey) == 1 &&
             EVP_DigestSign(mctx, sig, &sig_len, (const unsigned char *)payload, plen) == 1 &&
             sig_len == sizeof(sig);
    EVP_MD_CTX_free(mctx);
    if (!ok || cap < 4u * ((sizeof(sig) + 2u) / 3u) + 1u) return -EIO;
    int n = EVP_EncodeBlock((unsigned char *)out, sig, (int)sizeof(sig));
    return n > 0 ? 0 : -EIO;
}

int lume_ml_hub_connect(const char *sock_path, const LumeMlHubKey *key, int timeout_ms,
                        LumeMlHubConn **out) {
    if (!out) return -EINVAL;
    *out = NULL;
    if (!sock_path || !key || !key->pkey) return -EINVAL;
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(un.sun_path)) return -ENAMETOOLONG;
    memcpy(un.sun_path, sock_path, strlen(sock_path) + 1u);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    if (connect(fd, (struct sockaddr *)&un, (socklen_t)sizeof(un)) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) {
        close(fd);
        return -EIO;
    }
    LumeMlHubConn *c = (LumeMlHubConn *)calloc(1u, sizeof(*c));
    if (!c) {
        close(fd);
        return -ENOMEM;
    }
    c->fd = fd;
    c->lb = lume_ml_linebuf_new();
    if (!c->lb) {
        lume_ml_hub_close(c);
        return -ENOMEM;
    }

    char *line = (char *)malloc(LUME_ML_HUB_LINE_MAX + 1u);
    if (!line) {
        lume_ml_hub_close(c);
        return -ENOMEM;
    }
    int rc = lume_ml_hub_send(c, "{\"v\":1,\"type\":\"auth.challenge\",\"device_id\":\"" LUME_ML_HUB_DEVICE_ID "\"}",
                              timeout_ms);
    LumeMlBusMsg m;
    if (rc == 0) rc = lume_ml_hub_recv_line(c, line, LUME_ML_HUB_LINE_MAX + 1u, timeout_ms);
    if (rc >= 0) {
        int pr = lume_ml_bus_parse_line(line, (size_t)rc, &m);
        if (pr != 0 || m.type != LUME_ML_BUS_ACK) {
            rc = -EBADMSG;
        } else if (!m.ack_ok) {
            rc = -EACCES;
        } else if (m.nonce[0] == '\0') {
            rc = -EPROTO;
        } else {
            rc = 0;
        }
    }
    if (rc == 0) {
        char payload[256];
        int plen = snprintf(payload, sizeof(payload), "lume-bus-v1\n%s\n%s", LUME_ML_HUB_DEVICE_ID, m.nonce);
        char sig_b64[96];
        char verify[256];
        if (plen <= 0 || (size_t)plen >= sizeof(payload)) {
            rc = -EPROTO;
        } else {
            rc = sign_b64(key, payload, (size_t)plen, sig_b64, sizeof(sig_b64));
        }
        if (rc == 0) {
            snprintf(verify, sizeof(verify),
                     "{\"v\":1,\"type\":\"auth.verify\",\"device_id\":\"" LUME_ML_HUB_DEVICE_ID
                     "\",\"signature\":\"%s\"}", sig_b64);
            rc = lume_ml_hub_request_ack(c, verify, timeout_ms, NULL, 0u);
        }
    }
    free(line);
    if (rc != 0) {
        lume_ml_hub_close(c);
        return rc;
    }
    *out = c;
    return 0;
}
