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

#include "fake_hub.h"

#include <errno.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define FH_MAX_MSGS 1024u
#define FH_MSG_BYTES 1024u
#define FH_MAX_CONNS 16u
#define FH_LINE_MAX 70000u

typedef struct {
    int conn;
    char text[FH_MSG_BYTES];
} FhMsg;

typedef struct FhConn {
    FakeHub *hub;
    int index;
    int fd;
    pthread_t th;
    bool thread_started;
    pthread_mutex_t wmu;
    char nonce[64];
    bool authed;
    atomic_bool closed;
} FhConn;

struct FakeHub {
    int listen_fd;
    char path[108];
    EVP_PKEY *pub;
    FakeHubOptions opts;
    pthread_t accept_th;
    atomic_bool stop;

    pthread_mutex_t mu;
    FhMsg msgs[FH_MAX_MSGS];
    size_t nmsgs;
    FhConn *conns[FH_MAX_CONNS];
    size_t nconns;
    int attach_conn;
    size_t attach_acks;
};

static void fh_record(FakeHub *h, int conn, const char *line) {
    pthread_mutex_lock(&h->mu);
    if (h->nmsgs < FH_MAX_MSGS) {
        FhMsg *m = &h->msgs[h->nmsgs++];
        m->conn = conn;
        snprintf(m->text, sizeof(m->text), "%s", line);
    }
    pthread_mutex_unlock(&h->mu);
}

static bool fh_write(FhConn *c, const char *line) {
    pthread_mutex_lock(&c->wmu);
    size_t len = strlen(line);
    char *buf = (char *)malloc(len + 1u);
    bool ok = buf != NULL;
    if (ok) {
        memcpy(buf, line, len);
        buf[len] = '\n';
        size_t off = 0u;
        while (off < len + 1u) {
            ssize_t n = write(c->fd, buf + off, len + 1u - off);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                ok = false;
                break;
            }
            off += (size_t)n;
        }
    }
    free(buf);
    pthread_mutex_unlock(&c->wmu);
    return ok;
}

static bool extract_str(const char *json, const char *key, char *out, size_t cap) {
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    size_t n = 0u;
    while (*p && *p != '"' && n + 1u < cap) out[n++] = *p++;
    if (*p != '"') return false;
    out[n] = '\0';
    return true;
}

static bool verify_signature(FakeHub *h, const char *nonce, const char *sig_b64) {
    unsigned char sig[96];
    size_t b64len = strlen(sig_b64);
    if (b64len == 0u || b64len > 100u || (b64len % 4u) != 0u) return false;
    int n = EVP_DecodeBlock(sig, (const unsigned char *)sig_b64, (int)b64len);
    if (n < 0) return false;
    size_t pad = 0u;
    while (pad < 2u && b64len > pad && sig_b64[b64len - 1u - pad] == '=') pad++;
    size_t sig_len = (size_t)n - pad;
    if (sig_len != 64u) return false;
    char payload[256];
    int plen = snprintf(payload, sizeof(payload), "lume-bus-v1\nmoonlight\n%s", nonce);
    if (plen <= 0 || (size_t)plen >= sizeof(payload)) return false;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) return false;
    bool ok = EVP_DigestVerifyInit(ctx, NULL, NULL, NULL, h->pub) == 1 &&
              EVP_DigestVerify(ctx, sig, sig_len, (const unsigned char *)payload, (size_t)plen) == 1;
    EVP_MD_CTX_free(ctx);
    return ok;
}

static void fh_handle_line(FhConn *c, const char *line) {
    FakeHub *h = c->hub;
    fh_record(h, c->index, line);
    const char *ack_ok = "{\"v\":1,\"type\":\"ack\",\"ok\":true}";
    const char *nack = "{\"v\":1,\"type\":\"ack\",\"ok\":false,\"error_code\":\"unauthorized\"}";

    if (strstr(line, "\"type\":\"auth.challenge\"")) {
        unsigned char rnd[32];
        char b64[64];
        if (RAND_bytes(rnd, sizeof(rnd)) != 1) return;
        int n = EVP_EncodeBlock((unsigned char *)b64, rnd, (int)sizeof(rnd));
        b64[n] = '\0';
        snprintf(c->nonce, sizeof(c->nonce), "%s", b64);
        char reply[160];
        snprintf(reply, sizeof(reply), "{\"v\":1,\"type\":\"ack\",\"ok\":true,\"nonce\":\"%s\"}", c->nonce);
        (void)fh_write(c, reply);
        return;
    }
    if (strstr(line, "\"type\":\"auth.verify\"")) {
        char sig[160];
        bool ok = !h->opts.reject_auth && c->nonce[0] != '\0' && extract_str(line, "signature", sig, sizeof(sig)) &&
                  verify_signature(h, c->nonce, sig);
        c->authed = ok;
        (void)fh_write(c, ok ? ack_ok : nack);
        return;
    }
    if (!c->authed) {
        (void)fh_write(c, nack);
        return;
    }
    if (strstr(line, "\"type\":\"ack\"")) {
        if (strstr(line, "\"ok\":true")) {
            pthread_mutex_lock(&h->mu);
            if (h->attach_conn == c->index) h->attach_acks++;
            pthread_mutex_unlock(&h->mu);
        }
        return;
    }
    if (h->opts.hold_acks) return;
    if (strstr(line, "\"type\":\"source.attach\"")) {
        pthread_mutex_lock(&h->mu);
        h->attach_conn = c->index;
        pthread_mutex_unlock(&h->mu);
    }
    if (strstr(line, "\"type\":\"source.request\"") && h->opts.nack_source_request) {
        (void)fh_write(c, "{\"v\":1,\"type\":\"ack\",\"ok\":false,\"error_code\":\"too_many_requests\"}");
        return;
    }
    (void)fh_write(c, ack_ok);
}

static void *fh_conn_main(void *arg) {
    FhConn *c = (FhConn *)arg;
    char *buf = (char *)malloc(FH_LINE_MAX);
    size_t len = 0u;
    while (buf && !atomic_load(&c->hub->stop)) {
        struct pollfd pfd = { c->fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 50);
        if (pr < 0 && errno == EINTR) continue;
        if (pr < 0) break;
        if (pr == 0) continue;
        ssize_t n = read(c->fd, buf + len, FH_LINE_MAX - len);
        if (n <= 0) break;
        len += (size_t)n;
        for (;;) {
            char *nl = memchr(buf, '\n', len);
            if (!nl) break;
            *nl = '\0';
            fh_handle_line(c, buf);
            size_t used = (size_t)(nl - buf) + 1u;
            memmove(buf, buf + used, len - used);
            len -= used;
        }
        if (len >= FH_LINE_MAX) break;
    }
    free(buf);
    atomic_store(&c->closed, true);
    return NULL;
}

static void *fh_accept_main(void *arg) {
    FakeHub *h = (FakeHub *)arg;
    while (!atomic_load(&h->stop)) {
        struct pollfd pfd = { h->listen_fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 50);
        if (pr <= 0) continue;
        int fd = accept(h->listen_fd, NULL, NULL);
        if (fd < 0) continue;
        pthread_mutex_lock(&h->mu);
        if (h->nconns >= FH_MAX_CONNS) {
            pthread_mutex_unlock(&h->mu);
            close(fd);
            continue;
        }
        FhConn *c = (FhConn *)calloc(1u, sizeof(*c));
        if (!c) {
            pthread_mutex_unlock(&h->mu);
            close(fd);
            continue;
        }
        c->hub = h;
        c->index = (int)h->nconns;
        c->fd = fd;
        atomic_init(&c->closed, false);
        pthread_mutex_init(&c->wmu, NULL);
        h->conns[h->nconns++] = c;
        c->thread_started = pthread_create(&c->th, NULL, fh_conn_main, c) == 0;
        if (!c->thread_started) atomic_store(&c->closed, true);
        pthread_mutex_unlock(&h->mu);
    }
    return NULL;
}

FakeHub *fake_hub_start(const char *socket_path, const uint8_t seed[32], const FakeHubOptions *opts) {
    FakeHub *h = (FakeHub *)calloc(1u, sizeof(*h));
    if (!h) return NULL;
    h->attach_conn = -1;
    h->listen_fd = -1;
    if (opts) h->opts = *opts;
    atomic_init(&h->stop, false);
    pthread_mutex_init(&h->mu, NULL);

    EVP_PKEY *priv = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, NULL, seed, 32u);
    unsigned char pub[32];
    size_t publen = sizeof(pub);
    if (!priv || EVP_PKEY_get_raw_public_key(priv, pub, &publen) != 1) {
        EVP_PKEY_free(priv);
        free(h);
        return NULL;
    }
    h->pub = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, pub, publen);
    EVP_PKEY_free(priv);

    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    if (!h->pub || strlen(socket_path) >= sizeof(un.sun_path)) {
        fake_hub_stop(h);
        return NULL;
    }
    memcpy(h->path, socket_path, strlen(socket_path) + 1u); /* length checked above, path is 108 */
    memcpy(un.sun_path, socket_path, strlen(socket_path) + 1u);
    (void)unlink(socket_path);
    h->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (h->listen_fd < 0 || bind(h->listen_fd, (struct sockaddr *)&un, sizeof(un)) != 0 ||
        listen(h->listen_fd, 8) != 0 || pthread_create(&h->accept_th, NULL, fh_accept_main, h) != 0) {
        fake_hub_stop(h);
        return NULL;
    }
    return h;
}

void fake_hub_stop(FakeHub *h) {
    if (!h) return;
    atomic_store(&h->stop, true);
    if (h->listen_fd >= 0) {
        pthread_join(h->accept_th, NULL);
        close(h->listen_fd);
        (void)unlink(h->path);
    }
    for (size_t i = 0u; i < h->nconns; i++) {
        FhConn *c = h->conns[i];
        if (c->thread_started) pthread_join(c->th, NULL);
        close(c->fd);
        pthread_mutex_destroy(&c->wmu);
        free(c);
    }
    EVP_PKEY_free(h->pub);
    pthread_mutex_destroy(&h->mu);
    free(h);
}

size_t fake_hub_count(FakeHub *h, const char *needle) {
    size_t n = 0u;
    pthread_mutex_lock(&h->mu);
    for (size_t i = 0u; i < h->nmsgs; i++) {
        if (strstr(h->msgs[i].text, needle)) n++;
    }
    pthread_mutex_unlock(&h->mu);
    return n;
}

static void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

bool fake_hub_wait(FakeHub *h, const char *needle, size_t at_least, int timeout_ms) {
    for (int waited = 0; waited <= timeout_ms; waited += 5) {
        if (fake_hub_count(h, needle) >= at_least) return true;
        sleep_ms(5);
    }
    return false;
}

bool fake_hub_nth(FakeHub *h, const char *needle, size_t nth, char *out, size_t cap, int *conn_out) {
    bool found = false;
    size_t seen = 0u;
    pthread_mutex_lock(&h->mu);
    for (size_t i = 0u; i < h->nmsgs; i++) {
        if (!strstr(h->msgs[i].text, needle)) continue;
        if (seen++ == nth) {
            if (out && cap) snprintf(out, cap, "%s", h->msgs[i].text);
            if (conn_out) *conn_out = h->msgs[i].conn;
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&h->mu);
    return found;
}

long fake_hub_first_index(FakeHub *h, const char *needle) {
    long idx = -1;
    pthread_mutex_lock(&h->mu);
    for (size_t i = 0u; i < h->nmsgs; i++) {
        if (strstr(h->msgs[i].text, needle)) {
            idx = (long)i;
            break;
        }
    }
    pthread_mutex_unlock(&h->mu);
    return idx;
}

size_t fake_hub_connections(FakeHub *h) {
    pthread_mutex_lock(&h->mu);
    size_t n = h->nconns;
    pthread_mutex_unlock(&h->mu);
    return n;
}

bool fake_hub_send_attach(FakeHub *h, const char *json_line) {
    pthread_mutex_lock(&h->mu);
    FhConn *c = (h->attach_conn >= 0) ? h->conns[h->attach_conn] : NULL;
    pthread_mutex_unlock(&h->mu);
    if (!c || atomic_load(&c->closed)) return false;
    return fh_write(c, json_line);
}

size_t fake_hub_attach_acks(FakeHub *h) {
    pthread_mutex_lock(&h->mu);
    size_t n = h->attach_acks;
    pthread_mutex_unlock(&h->mu);
    return n;
}

bool fake_hub_wait_attach_acks(FakeHub *h, size_t at_least, int timeout_ms) {
    for (int waited = 0; waited <= timeout_ms; waited += 5) {
        if (fake_hub_attach_acks(h) >= at_least) return true;
        sleep_ms(5);
    }
    return false;
}

bool fake_hub_attach_closed(FakeHub *h) {
    pthread_mutex_lock(&h->mu);
    FhConn *c = (h->attach_conn >= 0) ? h->conns[h->attach_conn] : NULL;
    pthread_mutex_unlock(&h->mu);
    return c && atomic_load(&c->closed);
}
