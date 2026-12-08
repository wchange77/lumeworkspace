/* SPDX-License-Identifier: GPL-3.0-only */
/* In-process Sunshine / Apollo host stand-in. See gs_host_stub.h for the contract. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "gs_host_stub.h"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define MAX_CONN 64
#define MAX_PAIRED 16
#define MAX_PATHS 16
#define REQ_MAX 32768u
#define IDLE_MS 15000u
#define CLIENT_UNIQUE_ID "0123456789ABCDEF"

/* ---- small utilities (deliberately not shared with the client) ---- */

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void sleep_ms(unsigned ms) {
    struct timespec ts = {.tv_sec = ms / 1000u, .tv_nsec = (long)(ms % 1000u) * 1000000L};
    nanosleep(&ts, NULL);
}

static void hex_enc(const uint8_t *in, size_t n, char *out) {
    static const char d[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = d[in[i] >> 4];
        out[2 * i + 1] = d[in[i] & 15];
    }
    out[2 * n] = '\0';
}

static int hex_val(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static long hex_dec(const char *h, size_t n, uint8_t *out, size_t cap) {
    if (n % 2u != 0u || n / 2u > cap) return -1;
    for (size_t i = 0; i < n / 2u; i++) {
        int a = hex_val(h[2 * i]), b = hex_val(h[2 * i + 1]);
        if (a < 0 || b < 0) return -1;
        out[i] = (uint8_t)(a * 16 + b);
    }
    return (long)(n / 2u);
}

static void sha256(const uint8_t *d, size_t n, uint8_t out[32]) {
    unsigned len = 32;
    static const uint8_t empty = 0;
    EVP_Digest(d ? d : &empty, n, out, &len, EVP_sha256(), NULL);
}

static void x509_fp_hex(X509 *x, char out[65]) {
    uint8_t der[8192];
    unsigned char *p = der;
    int n = i2d_X509(x, NULL);
    out[0] = '\0';
    if (n <= 0 || (size_t)n > sizeof(der) || i2d_X509(x, &p) != n) return;
    uint8_t h[32];
    sha256(der, (size_t)n, h);
    hex_enc(h, 32, out);
}

/* AES-128-ECB, no padding; 0 on success. */
static int aes_ecb(const uint8_t key[16], const uint8_t *in, int len, uint8_t *out, int enc) {
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    int ol = 0, fl = 0, ok = 0;
    if (c && EVP_CipherInit_ex(c, EVP_aes_128_ecb(), NULL, key, NULL, enc) == 1 &&
        EVP_CIPHER_CTX_set_padding(c, 0) == 1 && EVP_CipherUpdate(c, out, &ol, in, len) == 1 &&
        EVP_CipherFinal_ex(c, out + ol, &fl) == 1 && ol + fl == len) {
        ok = 1;
    }
    EVP_CIPHER_CTX_free(c);
    return ok ? 0 : -1;
}

static int rsa_sign(EVP_PKEY *k, const uint8_t *m, size_t n, uint8_t *sig, size_t *sl) {
    EVP_MD_CTX *c = EVP_MD_CTX_new();
    int ok = c && EVP_DigestSignInit(c, NULL, EVP_sha256(), NULL, k) == 1 && EVP_DigestSign(c, sig, sl, m, n) == 1;
    EVP_MD_CTX_free(c);
    return ok ? 0 : -1;
}

static int rsa_verify(EVP_PKEY *k, const uint8_t *m, size_t n, const uint8_t *sig, size_t sl) {
    EVP_MD_CTX *c = EVP_MD_CTX_new();
    int ok = c && EVP_DigestVerifyInit(c, NULL, EVP_sha256(), NULL, k) == 1 && EVP_DigestVerify(c, sig, sl, m, n) == 1;
    EVP_MD_CTX_free(c);
    return ok ? 0 : -1;
}

static int cert_sig(X509 *x, const uint8_t **p, size_t *n) {
    const ASN1_BIT_STRING *b = NULL;
    X509_get0_signature(&b, NULL, x);
    if (!b || ASN1_STRING_length(b) <= 0) return -1;
    *p = ASN1_STRING_get0_data(b);
    *n = (size_t)ASN1_STRING_length(b);
    return 0;
}

/* growable string */
typedef struct Sb {
    char *p;
    size_t len, cap;
    bool oom;
} Sb;

static void sb_put(Sb *b, const char *s, size_t n) {
    if (b->oom) return;
    if (b->len + n + 1u > b->cap) {
        size_t nc = b->cap ? b->cap : 512u;
        while (nc < b->len + n + 1u) nc *= 2u;
        char *np = realloc(b->p, nc);
        if (!np) {
            b->oom = true;
            return;
        }
        b->p = np;
        b->cap = nc;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void sb_puts(Sb *b, const char *s) { sb_put(b, s, strlen(s)); }

/* XML text escaping, as Sunshine's writer does it. */
static void sb_put_escaped(Sb *b, const char *s) {
    for (; *s; s++) {
        switch (*s) {
        case '&': sb_puts(b, "&amp;"); break;
        case '<': sb_puts(b, "&lt;"); break;
        case '>': sb_puts(b, "&gt;"); break;
        case '"': sb_puts(b, "&quot;"); break;
        case '\'': sb_puts(b, "&apos;"); break;
        default: sb_put(b, s, 1); break;
        }
    }
}

static void sb_printf(Sb *b, const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > 0 && (size_t)n < sizeof(tmp)) sb_put(b, tmp, (size_t)n);
}

/* ---- shared keys (RSA keygen is slow; every stub in a process reuses three of them) ---- */

static struct {
    pthread_mutex_t mu;
    bool ready;
    X509 *server, *other;
    EVP_PKEY *skey, *okey, *forger;
} g_shared = {.mu = PTHREAD_MUTEX_INITIALIZER};

static X509 *make_cert(EVP_PKEY *key, const char *cn) {
    X509 *x = X509_new();
    uint8_t rnd[8];
    if (!x || RAND_bytes(rnd, sizeof(rnd)) != 1) {
        X509_free(x);
        return NULL;
    }
    uint64_t serial = 0;
    for (int i = 0; i < 8; i++) serial = (serial << 8) | rnd[i];
    serial = (serial & 0x3FFFFFFFFFFFFFFFull) | 1u;
    X509_NAME *nm = X509_get_subject_name(x);
    if (X509_set_version(x, 2) != 1 || ASN1_INTEGER_set_uint64(X509_get_serialNumber(x), serial) != 1 ||
        X509_gmtime_adj(X509_getm_notBefore(x), -3600) == NULL || X509_gmtime_adj(X509_getm_notAfter(x), 3600L * 24 * 365 * 10) == NULL ||
        X509_NAME_add_entry_by_txt(nm, "CN", MBSTRING_ASC, (const unsigned char *)cn, -1, -1, 0) != 1 ||
        X509_set_issuer_name(x, nm) != 1 || X509_set_pubkey(x, key) != 1 || X509_sign(x, key, EVP_sha256()) <= 0) {
        X509_free(x);
        return NULL;
    }
    return x;
}

static bool shared_ensure(void) {
    pthread_mutex_lock(&g_shared.mu);
    if (!g_shared.ready) {
        g_shared.skey = EVP_RSA_gen(2048);
        g_shared.okey = EVP_RSA_gen(2048);
        g_shared.forger = EVP_RSA_gen(2048);
        if (g_shared.skey && g_shared.okey && g_shared.forger) {
            g_shared.server = make_cert(g_shared.skey, "Sunshine Gamestream Host");
            g_shared.other = make_cert(g_shared.okey, "Impostor Gamestream Host");
        }
        g_shared.ready = g_shared.server && g_shared.other;
        if (!g_shared.ready) {
            EVP_PKEY_free(g_shared.skey); EVP_PKEY_free(g_shared.okey); EVP_PKEY_free(g_shared.forger);
            X509_free(g_shared.server); X509_free(g_shared.other);
            g_shared.skey = g_shared.okey = g_shared.forger = NULL;
            g_shared.server = g_shared.other = NULL;
        }
    }
    bool ok = g_shared.ready;
    pthread_mutex_unlock(&g_shared.mu);
    return ok;
}

void gs_stub_release_shared_keys(void) {
    pthread_mutex_lock(&g_shared.mu);
    EVP_PKEY_free(g_shared.skey); EVP_PKEY_free(g_shared.okey); EVP_PKEY_free(g_shared.forger);
    X509_free(g_shared.server); X509_free(g_shared.other);
    g_shared.skey = g_shared.okey = g_shared.forger = NULL;
    g_shared.server = g_shared.other = NULL;
    g_shared.ready = false;
    pthread_mutex_unlock(&g_shared.mu);
}

/* ---- stub state ---- */

typedef struct Conn {
    GsStub *s;
    int fd;
    bool tls;
    bool used;
    pthread_t th;
    atomic_bool done;
} Conn;

typedef struct Listener {
    GsStub *s;
    int fd;
    bool tls;
    bool started;
    pthread_t th;
} Listener;

typedef struct PathCount {
    char path[24];
    uint32_t http, https;
} PathCount;

struct GsStub {
    pthread_mutex_t mu;
    pthread_mutex_t conn_mu; /* the connection slot table, shared by both accept threads */
    atomic_bool stop;
    Listener http, https;
    uint16_t http_port, https_port;
    Conn conns[MAX_CONN];
    SSL_CTX *ctx;

    char typed_pin[8];
    uint32_t pin_delay_ms;
    char hostname[64];
    char http_hostname[64];
    char http_unique_id[80];
    char https_unique_id[80];
    char app_version[32];
    uint32_t current_game;
    bool tls12_only;

    GsStubFault fault;
    int fault_arg;
    char fault_prefix[32];

    X509 *server_cert, *other_cert;
    EVP_PKEY *server_key, *other_key, *forger_key;
    char *server_pem;
    size_t server_pem_len;

    struct {
        bool active;
        bool have_key;
        int step; /* last completed pairing step: 1 getservercert .. 4 clientpairingsecret */
        unsigned gen;
        uint8_t salt[16], aes_key[16], server_secret[16], server_challenge[16], client_hash[32];
        X509 *client_cert;
    } sess;
    char last_session_fp[65];

    char paired[MAX_PAIRED][65];
    size_t paired_n;

    PathCount paths[MAX_PATHS];
    uint32_t https_parsed, handshakes, unpairs, bad_requests;
    char last_device[130];
    char last_host_hdr[160];
    GsStubLaunch launch;
};

static bool is_paired_locked(const GsStub *s, const char *fp) {
    for (size_t i = 0; i < s->paired_n; i++) {
        if (strcasecmp(s->paired[i], fp) == 0) return true;
    }
    return false;
}

static void add_paired_locked(GsStub *s, const char *fp) {
    if (is_paired_locked(s, fp)) return;
    if (s->paired_n == MAX_PAIRED) {
        memmove(s->paired[0], s->paired[1], (MAX_PAIRED - 1u) * sizeof(s->paired[0]));
        s->paired_n--;
    }
    snprintf(s->paired[s->paired_n++], sizeof(s->paired[0]), "%s", fp);
}

static void remove_paired_locked(GsStub *s, const char *fp) {
    for (size_t i = 0; i < s->paired_n; i++) {
        if (strcasecmp(s->paired[i], fp) == 0) {
            memmove(s->paired[i], s->paired[i + 1], (s->paired_n - i - 1u) * sizeof(s->paired[0]));
            s->paired_n--;
            return;
        }
    }
}

static void session_reset_locked(GsStub *s) {
    unsigned gen = s->sess.gen + 1u; /* waiters on the old session notice the change */
    X509_free(s->sess.client_cert);
    memset(&s->sess, 0, sizeof(s->sess));
    s->sess.gen = gen;
}

/* ---- connection I/O with deadlines and stop checks ---- */

typedef struct Io {
    GsStub *s;
    int fd;
    SSL *ssl;
    uint64_t deadline;
} Io;

static int io_wait(Io *io, short ev) {
    for (;;) {
        if (atomic_load(&io->s->stop) || now_ms() > io->deadline) return -1;
        struct pollfd p = {.fd = io->fd, .events = ev};
        int r = poll(&p, 1, 50);
        if (r > 0) return 0;
        if (r < 0 && errno != EINTR) return -1;
    }
}

static long io_read(Io *io, void *buf, size_t cap) {
    for (;;) {
        if (io->ssl) {
            ERR_clear_error();
            int r = SSL_read(io->ssl, buf, (int)cap);
            if (r > 0) return r;
            int e = SSL_get_error(io->ssl, r);
            if (e == SSL_ERROR_ZERO_RETURN) return 0;
            if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) return -1;
            if (io_wait(io, e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT) != 0) return -1;
        } else {
            ssize_t r = recv(io->fd, buf, cap, 0);
            if (r >= 0) return r;
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
            if (io_wait(io, POLLIN) != 0) return -1;
        }
    }
}

static int io_write(Io *io, const void *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        if (io->ssl) {
            ERR_clear_error();
            int r = SSL_write(io->ssl, (const char *)buf + off, (int)(n - off > 16384u ? 16384u : n - off));
            if (r > 0) {
                off += (size_t)r;
                continue;
            }
            int e = SSL_get_error(io->ssl, r);
            if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) return -1;
            if (io_wait(io, e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT) != 0) return -1;
        } else {
            ssize_t r = send(io->fd, (const char *)buf + off, n - off, MSG_NOSIGNAL);
            if (r > 0) {
                off += (size_t)r;
                continue;
            }
            if (r < 0 && errno == EINTR) continue;
            if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (io_wait(io, POLLOUT) != 0) return -1;
                continue;
            }
            return -1;
        }
    }
    return 0;
}

static int io_puts(Io *io, const char *s) { return io_write(io, s, strlen(s)); }

/* ---- request parsing ---- */

typedef struct Req {
    char path[48];
    const char *query;
    size_t query_len;
    bool https;
    bool peer_paired;
    bool conformant; /* uniqueid / uuid / Host / User-Agent as moonlight-qt sends them */
    GsStubFault fault;
    int fault_arg;
} Req;

static bool qhas(const Req *rq, const char *key) {
    size_t kl = strlen(key);
    const char *p = rq->query, *end = rq->query + rq->query_len;
    while (p < end) {
        const char *amp = memchr(p, '&', (size_t)(end - p));
        const char *seg_end = amp ? amp : end;
        if ((size_t)(seg_end - p) > kl && memcmp(p, key, kl) == 0 && p[kl] == '=') return true;
        p = amp ? amp + 1 : end;
    }
    return false;
}

/* Decoded value of key in the query; -1 absent, -2 does not fit. */
static long qget(const Req *rq, const char *key, char *out, size_t cap) {
    size_t kl = strlen(key);
    const char *p = rq->query, *end = rq->query + rq->query_len;
    while (p < end) {
        const char *amp = memchr(p, '&', (size_t)(end - p));
        const char *seg_end = amp ? amp : end;
        if ((size_t)(seg_end - p) > kl && memcmp(p, key, kl) == 0 && p[kl] == '=') {
            size_t o = 0;
            for (const char *v = p + kl + 1; v < seg_end; v++) {
                int c = (unsigned char)*v;
                if (c == '%' && v + 2 < seg_end && hex_val(v[1]) >= 0 && hex_val(v[2]) >= 0) {
                    c = hex_val(v[1]) * 16 + hex_val(v[2]);
                    v += 2;
                }
                if (o + 1 >= cap) return -2;
                out[o++] = (char)c;
            }
            out[o] = '\0';
            return (long)o;
        }
        p = amp ? amp + 1 : end;
    }
    return -1;
}

static bool parse_request(char *buf, size_t len, Req *rq, bool *has_host, bool *has_ua,
                          char *host_hdr, size_t host_hdr_cap) {
    memset(rq, 0, sizeof(*rq));
    if (len < 16 || strncmp(buf, "GET /", 5) != 0) return false;
    char *sp = memchr(buf + 4, ' ', len - 4);
    if (!sp || strncmp(sp, " HTTP/1.1\r\n", 11) != 0) return false;
    char *q = memchr(buf + 4, '?', (size_t)(sp - (buf + 4)));
    char *pend = q ? q : sp;
    if ((size_t)(pend - (buf + 4)) >= sizeof(rq->path)) return false;
    memcpy(rq->path, buf + 4, (size_t)(pend - (buf + 4)));
    rq->query = q ? q + 1 : sp;
    rq->query_len = q ? (size_t)(sp - q - 1) : 0;
    *has_host = false;
    if (host_hdr && host_hdr_cap > 0u) host_hdr[0] = '\0';
    const char *hp = strstr(sp, "\r\nHost: ");
    if (hp) {
        hp += 8;
        const char *he = strstr(hp, "\r\n");
        if (he && he > hp) {
            const char *colon = NULL;
            for (const char *p = he; p > hp; p--) {
                if (p[-1] == ':') {
                    colon = p - 1;
                    break;
                }
            }
            bool ok = colon && colon > hp && colon + 1 < he;
            for (const char *p = hp; ok && p < he; p++) {
                if ((unsigned char)*p <= 0x20u || (unsigned char)*p >= 0x7Fu) ok = false;
            }
            for (const char *p = colon ? colon + 1 : he; ok && p < he; p++) {
                if (*p < '0' || *p > '9') ok = false;
            }
            if (ok) {
                *has_host = true;
                if (host_hdr && host_hdr_cap > 0u) {
                    size_t hlen = (size_t)(he - hp);
                    size_t cp = hlen < host_hdr_cap - 1u ? hlen : host_hdr_cap - 1u;
                    memcpy(host_hdr, hp, cp);
                    host_hdr[cp] = '\0';
                }
            }
        }
    }
    *has_ua = strstr(sp, "\r\nUser-Agent: LumeWorkspace\r\n") != NULL;
    return true;
}

/* ---- XML ---- */

static void xml_open(Sb *b, int status) {
    sb_printf(b, "<?xml version=\"1.0\" encoding=\"utf-8\"?><root status_code=\"%d\">", status);
}

static void xml_close(Sb *b) { sb_puts(b, "</root>"); }

static void xml_error(Sb *b, int status, const char *msg) {
    sb_printf(b, "<?xml version=\"1.0\" encoding=\"utf-8\"?><root status_code=\"%d\" status_message=\"%s\"/>", status, msg);
}

static void xml_paired(Sb *b, bool ok) {
    xml_open(b, 200);
    sb_printf(b, "<paired>%d</paired>", ok ? 1 : 0);
}

/* ---- handlers ---- */

enum { H_REPLY = 0, H_ABORT = 1 };

static void bad_request(GsStub *s, Sb *b, const char *why) {
    pthread_mutex_lock(&s->mu);
    s->bad_requests++;
    pthread_mutex_unlock(&s->mu);
    xml_error(b, 400, why);
}

static bool refuse_step(const Req *rq, int step) {
    return rq->fault == GS_STUB_FAULT_PAIR_REFUSE && rq->fault_arg == step;
}

static int pair_getservercert(GsStub *s, const Req *rq, Sb *b) {
    char salt_hex[64], dev[130], upd[8];
    char *cc = malloc(REQ_MAX);
    if (!cc) return H_ABORT;
    long cl = qget(rq, "clientcert", cc, REQ_MAX);
    uint8_t salt[16];
    if (qget(rq, "salt", salt_hex, sizeof(salt_hex)) != 32 || hex_dec(salt_hex, 32, salt, 16) != 16 ||
        qget(rq, "devicename", dev, sizeof(dev)) < 1 || qget(rq, "updateState", upd, sizeof(upd)) != 1 || upd[0] != '1' ||
        cl < 100 || (cl % 2) != 0) {
        free(cc);
        bad_request(s, b, "bad getservercert");
        return H_REPLY;
    }
    uint8_t *pem = malloc((size_t)cl / 2u + 1u);
    long pl = pem ? hex_dec(cc, (size_t)cl, pem, (size_t)cl / 2u) : -1;
    X509 *cert = NULL;
    if (pl > 0) {
        BIO *bio = BIO_new_mem_buf(pem, (int)pl);
        cert = bio ? PEM_read_bio_X509(bio, NULL, NULL, NULL) : NULL;
        BIO_free(bio);
    }
    free(pem);
    free(cc);
    if (!cert) {
        bad_request(s, b, "clientcert is not a PEM certificate");
        return H_REPLY;
    }

    pthread_mutex_lock(&s->mu);
    snprintf(s->last_device, sizeof(s->last_device), "%s", dev);
    if (rq->fault == GS_STUB_FAULT_BUSY || s->sess.active) {
        pthread_mutex_unlock(&s->mu);
        X509_free(cert);
        xml_paired(b, false);
        xml_close(b);
        return H_REPLY;
    }
    s->sess.active = true;
    memcpy(s->sess.salt, salt, 16);
    s->sess.client_cert = cert;
    unsigned my_gen = ++s->sess.gen;
    char fp[65];
    x509_fp_hex(cert, fp);
    snprintf(s->last_session_fp, sizeof(s->last_session_fp), "%s", fp);
    uint32_t delay = s->pin_delay_ms;
    pthread_mutex_unlock(&s->mu);

    /* The host's user is typing the PIN. */
    uint64_t until = now_ms() + delay;
    while (now_ms() < until) {
        if (atomic_load(&s->stop)) return H_ABORT;
        pthread_mutex_lock(&s->mu);
        bool gone = s->sess.gen != my_gen;
        pthread_mutex_unlock(&s->mu);
        if (gone) return H_ABORT;
        sleep_ms(10);
    }

    pthread_mutex_lock(&s->mu);
    if (s->sess.gen != my_gen) {
        pthread_mutex_unlock(&s->mu);
        return H_ABORT;
    }
    uint8_t mat[16 + 4], dig[32];
    memcpy(mat, s->sess.salt, 16);
    memcpy(mat + 16, s->typed_pin, 4);
    sha256(mat, sizeof(mat), dig);
    memcpy(s->sess.aes_key, dig, 16);
    s->sess.have_key = true;
    s->sess.step = 1;
    pthread_mutex_unlock(&s->mu);

    xml_paired(b, true);
    sb_puts(b, "<plaincert>");
    char *hx = malloc(2 * s->server_pem_len + 1);
    if (!hx) return H_ABORT;
    hex_enc((const uint8_t *)s->server_pem, s->server_pem_len, hx);
    sb_puts(b, hx);
    free(hx);
    sb_puts(b, "</plaincert>");
    xml_close(b);
    return H_REPLY;
}

static void pair_clientchallenge(GsStub *s, const Req *rq, Sb *b) {
    char hx[128];
    uint8_t enc[16], dec[16];
    if (qget(rq, "clientchallenge", hx, sizeof(hx)) != 32 || hex_dec(hx, 32, enc, 16) != 16) {
        bad_request(s, b, "bad clientchallenge");
        return;
    }
    pthread_mutex_lock(&s->mu);
    bool ok = s->sess.active && s->sess.have_key && s->sess.step == 1 && !refuse_step(rq, 2);
    if (!ok) {
        session_reset_locked(s);
        pthread_mutex_unlock(&s->mu);
        xml_paired(b, false);
        xml_close(b);
        return;
    }
    const uint8_t *ssig;
    size_t ssig_len;
    uint8_t plain[48], out[48], msg[16 + 1024 + 16];
    if (aes_ecb(s->sess.aes_key, enc, 16, dec, 0) != 0 || cert_sig(s->server_cert, &ssig, &ssig_len) != 0 || ssig_len > 1024 ||
        RAND_bytes(s->sess.server_secret, 16) != 1 || RAND_bytes(s->sess.server_challenge, 16) != 1) {
        pthread_mutex_unlock(&s->mu);
        bad_request(s, b, "stub crypto failure");
        return;
    }
    size_t m = 0;
    memcpy(msg + m, dec, 16); m += 16;
    memcpy(msg + m, ssig, ssig_len); m += ssig_len;
    memcpy(msg + m, s->sess.server_secret, 16); m += 16;
    sha256(msg, m, plain);
    memcpy(plain + 32, s->sess.server_challenge, 16);
    int arc = aes_ecb(s->sess.aes_key, plain, 48, out, 1);
    s->sess.step = 2;
    pthread_mutex_unlock(&s->mu);
    char oh[97];
    hex_enc(out, 48, oh);
    xml_paired(b, arc == 0);
    sb_printf(b, "<challengeresponse>%s</challengeresponse>", oh);
    xml_close(b);
}

static void pair_serverchallengeresp(GsStub *s, const Req *rq, Sb *b) {
    char hx[128];
    uint8_t enc[32];
    if (qget(rq, "serverchallengeresp", hx, sizeof(hx)) != 64 || hex_dec(hx, 64, enc, 32) != 32) {
        bad_request(s, b, "bad serverchallengeresp");
        return;
    }
    pthread_mutex_lock(&s->mu);
    if (!(s->sess.active && s->sess.step == 2) || refuse_step(rq, 3)) {
        session_reset_locked(s);
        pthread_mutex_unlock(&s->mu);
        xml_paired(b, false);
        xml_close(b);
        return;
    }
    uint8_t sig[512];
    size_t sl = sizeof(sig);
    EVP_PKEY *k = rq->fault == GS_STUB_FAULT_FORGED_SERVER_SIGNATURE ? s->forger_key : s->server_key;
    if (aes_ecb(s->sess.aes_key, enc, 32, s->sess.client_hash, 0) != 0 ||
        rsa_sign(k, s->sess.server_secret, 16, sig, &sl) != 0) {
        pthread_mutex_unlock(&s->mu);
        bad_request(s, b, "stub crypto failure");
        return;
    }
    uint8_t blob[16 + 512];
    memcpy(blob, s->sess.server_secret, 16);
    memcpy(blob + 16, sig, sl);
    s->sess.step = 3;
    pthread_mutex_unlock(&s->mu);
    char hex[2 * sizeof(blob) + 1];
    hex_enc(blob, 16 + sl, hex);
    xml_paired(b, true);
    sb_printf(b, "<pairingsecret>%s</pairingsecret>", hex);
    xml_close(b);
}

static void pair_clientpairingsecret(GsStub *s, const Req *rq, Sb *b) {
    char hx[2 * 600 + 2];
    uint8_t blob[600];
    long hl = qget(rq, "clientpairingsecret", hx, sizeof(hx));
    long bl = hl > 0 ? hex_dec(hx, (size_t)hl, blob, sizeof(blob)) : -1;
    if (bl < 17) {
        bad_request(s, b, "bad clientpairingsecret");
        return;
    }
    pthread_mutex_lock(&s->mu);
    bool ok = s->sess.active && s->sess.step == 3 && !refuse_step(rq, 5);
    if (ok) {
        const uint8_t *csig;
        size_t csig_len;
        EVP_PKEY *ck = X509_get0_pubkey(s->sess.client_cert);
        uint8_t msg[16 + 1024 + 16], expect[32];
        ok = ck && cert_sig(s->sess.client_cert, &csig, &csig_len) == 0 && csig_len <= 1024 &&
             rsa_verify(ck, blob, 16, blob + 16, (size_t)bl - 16) == 0;
        if (ok) {
            size_t m = 0;
            memcpy(msg + m, s->sess.server_challenge, 16); m += 16;
            memcpy(msg + m, csig, csig_len); m += csig_len;
            memcpy(msg + m, blob, 16); m += 16;
            sha256(msg, m, expect);
            ok = memcmp(expect, s->sess.client_hash, 32) == 0;
        }
    }
    if (ok) {
        char fp[65];
        x509_fp_hex(s->sess.client_cert, fp);
        add_paired_locked(s, fp);
    }
    session_reset_locked(s); /* the pairing session is over either way; a new attempt may start */
    pthread_mutex_unlock(&s->mu);
    xml_paired(b, ok);
    xml_close(b);
}

static void serverinfo(GsStub *s, const Req *rq, Sb *b) {
    pthread_mutex_lock(&s->mu);
    const char *ver = rq->fault == GS_STUB_FAULT_OLD_APPVERSION ? "6.0.0.0" : s->app_version;
    const char *host = rq->https ? s->hostname : s->http_hostname;
    const char *uid = rq->https ? s->https_unique_id : s->http_unique_id;
    xml_open(b, 200);
    sb_puts(b, "<hostname>");
    sb_put_escaped(b, host);
    sb_printf(b, "</hostname><appversion>%s</appversion><GfeVersion>3.23.0.74</GfeVersion>"
                 "<uniqueid>%s</uniqueid><HttpsPort>%u</HttpsPort><ExternalPort>%u</ExternalPort>"
                 "<MaxLumaPixelsHEVC>1869449984</MaxLumaPixelsHEVC><mac>00:00:00:00:00:00</mac>"
                 "<LocalIP>127.0.0.1</LocalIP><ServerCodecModeSupport>259</ServerCodecModeSupport>"
                 "<PairStatus>%d</PairStatus><currentgame>%u</currentgame><state>%s</state>",
              ver, uid, (unsigned)s->https_port, (unsigned)s->http_port,
              rq->https && rq->peer_paired ? 1 : 0, (unsigned)s->current_game,
              s->current_game ? "SUNSHINE_SERVER_BUSY" : "SUNSHINE_SERVER_FREE");
    xml_close(b);
    pthread_mutex_unlock(&s->mu);
}

static void applist(Sb *b, int filler) {
    xml_open(b, 200);
    for (int i = 0; i < filler; i++) {
        sb_printf(b, "<App><IsHdrSupported>0</IsHdrSupported><AppTitle>Filler %05d</AppTitle><UUID>f</UUID><IDX>9</IDX><ID>%d</ID></App>", i, i + 1);
    }
    sb_printf(b, "<App><IsHdrSupported>0</IsHdrSupported><AppTitle>Desktop</AppTitle><UUID>a</UUID><IDX>0</IDX><ID>%u</ID></App>", GS_STUB_APP_DESKTOP_ID);
    sb_printf(b, "<App><IsHdrSupported>0</IsHdrSupported><AppTitle>Steam Big Picture</AppTitle><UUID>b</UUID><IDX>1</IDX><ID>%u</ID></App>", GS_STUB_APP_STEAM_ID);
    sb_printf(b, "<App><IsHdrSupported>0</IsHdrSupported><AppTitle>%s</AppTitle><UUID>c</UUID><IDX>2</IDX><ID>%u</ID></App>", GS_STUB_APP_ENTITY_TITLE_XML, GS_STUB_APP_ENTITY_ID);
    sb_printf(b, "<App><IsHdrSupported>0</IsHdrSupported><AppTitle>%s</AppTitle><UUID>d</UUID><IDX>3</IDX><ID>%u</ID></App>", GS_STUB_APP_UTF8_TITLE, GS_STUB_APP_UTF8_ID);
    xml_close(b);
}

static bool all_digits(const char *s, size_t max) {
    size_t n = strlen(s);
    if (n == 0 || n > max) return false;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
    }
    return true;
}

static void launch(GsStub *s, const Req *rq, bool resume, Sb *b) {
    char appid[16], mode[40], rikey[48], rikeyid[16], surround[16], t[16];
    unsigned w = 0, h = 0, f = 0;
    char extra[8];
    bool ok = qget(rq, "appid", appid, sizeof(appid)) > 0 && all_digits(appid, 10) &&
              qget(rq, "mode", mode, sizeof(mode)) > 0 && sscanf(mode, "%ux%ux%u%7s", &w, &h, &f, extra) == 3 &&
              w > 0 && h > 0 && f > 0 && qget(rq, "rikey", rikey, sizeof(rikey)) == 32 &&
              qget(rq, "rikeyid", rikeyid, sizeof(rikeyid)) > 0 &&
              qget(rq, "surroundAudioInfo", surround, sizeof(surround)) > 0 && all_digits(surround, 10);
    for (size_t i = 0; ok && i < 32; i++) {
        if (!((rikey[i] >= '0' && rikey[i] <= '9') || (rikey[i] >= 'a' && rikey[i] <= 'f'))) ok = false;
    }
    char *end = NULL;
    long long idv = ok ? strtoll(rikeyid, &end, 10) : 0;
    ok = ok && end && *end == '\0' && idv >= INT32_MIN && idv <= INT32_MAX;
    ok = ok && qget(rq, "additionalStates", t, sizeof(t)) == 1 && t[0] == '1' && qget(rq, "sops", t, sizeof(t)) == 1 && t[0] == '0' &&
         qget(rq, "localAudioPlayMode", t, sizeof(t)) == 1 && t[0] == '0' && qget(rq, "remoteControllersBitmap", t, sizeof(t)) == 1 && t[0] == '0' &&
         qget(rq, "gcmap", t, sizeof(t)) == 1 && t[0] == '0' && qget(rq, "gcpersist", t, sizeof(t)) == 1 && t[0] == '0';
    if (!ok) {
        bad_request(s, b, "bad launch parameters");
        return;
    }
    GsStubLaunch rec;
    memset(&rec, 0, sizeof(rec));
    rec.resume = resume;
    snprintf(rec.raw_query, sizeof(rec.raw_query), "%.*s", (int)(rq->query_len < sizeof(rec.raw_query) - 1 ? rq->query_len : sizeof(rec.raw_query) - 1), rq->query);
    const char *tail = strstr(rec.raw_query, "&gcpersist=0");
    snprintf(rec.tail, sizeof(rec.tail), "%s", tail ? tail + strlen("&gcpersist=0") : "");
    rec.app_id = (uint32_t)strtoul(appid, NULL, 10);
    rec.width = w; rec.height = h; rec.fps = f;
    snprintf(rec.rikey, sizeof(rec.rikey), "%.*s", (int)(sizeof(rec.rikey) - 1u), rikey);
    snprintf(rec.rikeyid, sizeof(rec.rikeyid), "%s", rikeyid);
    rec.rikeyid_value = (int32_t)idv;
    rec.surround_audio_info = (uint32_t)strtoul(surround, NULL, 10);
    pthread_mutex_lock(&s->mu);
    rec.count = s->launch.count + 1u;
    s->launch = rec;
    pthread_mutex_unlock(&s->mu);

    int variant = rq->fault == GS_STUB_FAULT_LAUNCH_REPLY ? rq->fault_arg : 0;
    xml_open(b, 200);
    sb_printf(b, "<%s>%d</%s>", resume ? "resume" : "gamesession", variant == 1 ? 0 : 1, resume ? "resume" : "gamesession");
    if (variant == 2) sb_puts(b, "<sessionUrl0>http://evil.example/</sessionUrl0>");
    else if (variant == 4) {
        sb_puts(b, "<sessionUrl0>rtsp://");
        for (int i = 0; i < 300; i++) sb_puts(b, "a");
        sb_puts(b, "</sessionUrl0>");
    } else if (variant != 3) sb_printf(b, "<sessionUrl0>%s</sessionUrl0>", GS_STUB_RTSP_URL);
    xml_close(b);
}

static int dispatch(GsStub *s, const Req *rq, Sb *b) {
    const char *p = rq->path;
    if (!rq->conformant) {
        bad_request(s, b, "not a moonlight-style request");
        return H_REPLY;
    }
    if (rq->https && !rq->peer_paired) {
        xml_error(b, 401, "The client is not authorized. Certificate verification failed.");
        return H_REPLY;
    }
    char phrase[24];
    if (strcmp(p, "/serverinfo") == 0) {
        serverinfo(s, rq, b);
    } else if (strcmp(p, "/pair") == 0) {
        if (qget(rq, "phrase", phrase, sizeof(phrase)) > 0 && strcmp(phrase, "getservercert") == 0 && !rq->https) {
            return pair_getservercert(s, rq, b);
        } else if (qget(rq, "phrase", phrase, sizeof(phrase)) > 0 && strcmp(phrase, "pairchallenge") == 0) {
            if (!rq->https) {
                bad_request(s, b, "pairchallenge needs HTTPS");
            } else {
                xml_paired(b, !refuse_step(rq, 6));
                xml_close(b);
            }
        } else if (!rq->https && qhas(rq, "clientchallenge")) {
            pair_clientchallenge(s, rq, b);
        } else if (!rq->https && qhas(rq, "serverchallengeresp")) {
            pair_serverchallengeresp(s, rq, b);
        } else if (!rq->https && qhas(rq, "clientpairingsecret")) {
            pair_clientpairingsecret(s, rq, b);
        } else {
            bad_request(s, b, "unknown pairing request");
        }
    } else if (strcmp(p, "/unpair") == 0) {
        pthread_mutex_lock(&s->mu);
        s->unpairs++;
        session_reset_locked(s);
        remove_paired_locked(s, s->last_session_fp);
        pthread_mutex_unlock(&s->mu);
        xml_error(b, 200, "ok");
    } else if (strcmp(p, "/applist") == 0 && rq->https) {
        applist(b, rq->fault == GS_STUB_FAULT_BIG_APPLIST ? rq->fault_arg : 0);
    } else if ((strcmp(p, "/launch") == 0 || strcmp(p, "/resume") == 0) && rq->https) {
        launch(s, rq, strcmp(p, "/resume") == 0, b);
    } else {
        xml_error(b, 404, "not found");
    }
    return H_REPLY;
}

/* ---- response ---- */

static int send_reply(Io *io, const Req *rq, Sb *body) {
    char hdr[256];
    const char *head = "HTTP/1.1 200 OK\r\nContent-Type: text/xml\r\n";
    Sb alt = {0};
    const char *data = body->p ? body->p : "";
    size_t n = body->len;
    int rc = 0;

    switch (rq->fault) {
    case GS_STUB_FAULT_RAW_REPLY: {
        const char *xml = "<?xml version=\"1.0\" encoding=\"utf-8\"?><root status_code=\"200\"></root>";
        char big[20480];
        switch (rq->fault_arg) {
        case 1: return io_puts(io, "NOT HTTP AT ALL\r\n\r\n");
        case 2:
            snprintf(hdr, sizeof(hdr), "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\nContent-Length: %zu\r\n\r\n", strlen(xml), strlen(xml) + 1u);
            rc = io_write(io, hdr, strlen(hdr));
            return rc == 0 ? io_write(io, xml, strlen(xml)) : rc;
        case 3:
            snprintf(hdr, sizeof(hdr), "HTTP/1.1 404 Not Found\r\nContent-Length: %zu\r\n\r\n", strlen(xml));
            rc = io_write(io, hdr, strlen(hdr));
            return rc == 0 ? io_write(io, xml, strlen(xml)) : rc;
        case 4:
            memset(big, 'p', sizeof(big) - 1u);
            big[sizeof(big) - 1u] = '\0';
            rc = io_puts(io, "HTTP/1.1 200 OK\r\nX-Pad: ");
            if (rc == 0) rc = io_write(io, big, strlen(big));
            return rc == 0 ? io_puts(io, "\r\nContent-Length: 0\r\n\r\n") : rc;
        case 5:
            rc = io_puts(io, "HTTP/1.1 200 OK\r\nContent-Length: 100000\r\n\r\n");
            while (rc == 0 && !atomic_load(&io->s->stop)) {
                io->deadline = now_ms() + IDLE_MS;
                rc = io_write(io, "<", 1);
                sleep_ms(100);
            }
            return rc;
        case 6: return 0;
        case 7: return io_puts(io, "HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n\r\n");
        case 8: return io_puts(io, "HTTP/1.1 200 OK\r\nContent-Length: abc\r\n\r\n");
        default: return -1;
        }
    }
    case GS_STUB_FAULT_MALFORMED_XML:
        data = "<?xml version=\"1.0\" encoding=\"utf-8\"?><root status_code=\"200\"><hostname>Stu";
        n = strlen(data);
        break;
    case GS_STUB_FAULT_STATUS_CODE:
        xml_error(&alt, rq->fault_arg, "refused by the stub");
        data = alt.p ? alt.p : "";
        n = alt.len;
        break;
    case GS_STUB_FAULT_OVERSIZED_BODY: {
        const size_t total = 2u * 1024u * 1024u;
        char chunk[4096];
        memset(chunk, 'a', sizeof(chunk));
        if (rq->fault_arg == 0) {
            snprintf(hdr, sizeof(hdr), "%sContent-Length: %zu\r\nConnection: close\r\n\r\n", head, total);
        } else {
            snprintf(hdr, sizeof(hdr), "%sConnection: close\r\n\r\n", head);
        }
        rc = io_write(io, hdr, strlen(hdr));
        for (size_t sent = 0; rc == 0 && sent < total; sent += sizeof(chunk)) rc = io_write(io, chunk, sizeof(chunk));
        free(alt.p);
        return rc;
    }
    case GS_STUB_FAULT_TRUNCATED_BODY:
        snprintf(hdr, sizeof(hdr), "%sContent-Length: %zu\r\nConnection: close\r\n\r\n", head, n + 64u);
        rc = io_write(io, hdr, strlen(hdr));
        if (rc == 0) rc = io_write(io, data, n);
        free(alt.p);
        return rc;
    case GS_STUB_FAULT_CHUNKED:
        snprintf(hdr, sizeof(hdr), "%sTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n%zx\r\n", head, n);
        rc = io_write(io, hdr, strlen(hdr));
        if (rc == 0) rc = io_write(io, data, n);
        if (rc == 0) rc = io_puts(io, "\r\n0\r\n\r\n");
        free(alt.p);
        return rc;
    default:
        break;
    }
    snprintf(hdr, sizeof(hdr), "%sContent-Length: %zu\r\nConnection: close\r\n\r\n", head, n);
    rc = io_write(io, hdr, strlen(hdr));
    if (rc == 0 && n > 0) rc = io_write(io, data, n);
    free(alt.p);
    return rc;
}

/* ---- connection thread ---- */

static bool fault_matches(const GsStub *s, const char *path) {
    return s->fault != GS_STUB_FAULT_NONE &&
           (s->fault_prefix[0] == '\0' || strncmp(path, s->fault_prefix, strlen(s->fault_prefix)) == 0);
}

static void count_request(GsStub *s, const char *path, bool https) {
    pthread_mutex_lock(&s->mu);
    for (int i = 0; i < MAX_PATHS; i++) {
        if (s->paths[i].path[0] == '\0') snprintf(s->paths[i].path, sizeof(s->paths[i].path), "%s", path);
        if (strcmp(s->paths[i].path, path) == 0) {
            if (https) s->paths[i].https++; else s->paths[i].http++;
            break;
        }
    }
    if (https) s->https_parsed++;
    pthread_mutex_unlock(&s->mu);
}

static int accept_all_certs(X509_STORE_CTX *ctx, void *arg) {
    (void)ctx; (void)arg;
    return 1;
}

static void *conn_main(void *arg) {
    Conn *c = arg;
    GsStub *s = c->s;
    SSL *ssl = NULL;
    Io io = {.s = s, .fd = c->fd, .ssl = NULL, .deadline = now_ms() + IDLE_MS};
    char peer_fp[65] = "";
    char *buf = malloc(REQ_MAX + 1);
    Sb body = {0};
    if (!buf) goto out;

    if (c->tls) {
        ssl = SSL_new(s->ctx);
        if (!ssl) goto out;
        SSL_set_fd(ssl, c->fd);
        SSL_set_accept_state(ssl);
        pthread_mutex_lock(&s->mu);
        bool alt = s->fault == GS_STUB_FAULT_HTTPS_CERT_DIFFERS;
        pthread_mutex_unlock(&s->mu);
        if (alt && (SSL_use_certificate(ssl, s->other_cert) != 1 || SSL_use_PrivateKey(ssl, s->other_key) != 1)) goto out;
        io.ssl = ssl;
        for (;;) {
            ERR_clear_error();
            int r = SSL_accept(ssl);
            if (r == 1) break;
            int e = SSL_get_error(ssl, r);
            if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) goto out;
            if (io_wait(&io, e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT) != 0) goto out;
        }
        pthread_mutex_lock(&s->mu);
        s->handshakes++;
        pthread_mutex_unlock(&s->mu);
        X509 *peer = SSL_get1_peer_certificate(ssl);
        if (peer) x509_fp_hex(peer, peer_fp);
        X509_free(peer);
    }

    size_t len = 0;
    char *term = NULL;
    while (!term) {
        if (len >= REQ_MAX) goto out;
        long n = io_read(&io, buf + len, REQ_MAX - len);
        if (n <= 0) goto out;
        len += (size_t)n;
        buf[len] = '\0';
        term = strstr(buf, "\r\n\r\n");
    }

    Req rq;
    bool has_host = false, has_ua = false;
    char host_hdr[160];
    if (!parse_request(buf, len, &rq, &has_host, &has_ua, host_hdr, sizeof(host_hdr))) goto out;
    rq.https = c->tls;
    char tmp[64];
    rq.conformant = has_host && has_ua && qget(&rq, "uniqueid", tmp, sizeof(tmp)) > 0 && strcmp(tmp, CLIENT_UNIQUE_ID) == 0;
    if (rq.conformant) {
        long ul = qget(&rq, "uuid", tmp, sizeof(tmp));
        rq.conformant = ul == 32;
        for (long i = 0; rq.conformant && i < ul; i++) {
            if (!((tmp[i] >= '0' && tmp[i] <= '9') || (tmp[i] >= 'a' && tmp[i] <= 'f'))) rq.conformant = false;
        }
    }
    count_request(s, rq.path, c->tls);

    pthread_mutex_lock(&s->mu);
    if (has_host) snprintf(s->last_host_hdr, sizeof(s->last_host_hdr), "%s", host_hdr);
    if (fault_matches(s, rq.path)) {
        rq.fault = s->fault;
        rq.fault_arg = s->fault_arg;
    }
    rq.peer_paired = c->tls && is_paired_locked(s, peer_fp);
    pthread_mutex_unlock(&s->mu);

    if (rq.fault == GS_STUB_FAULT_STALL) {
        while (!atomic_load(&s->stop)) sleep_ms(20);
        goto out;
    }
    io.deadline = now_ms() + IDLE_MS + 60000u; /* the reply may wait for the typed PIN */
    if (dispatch(s, &rq, &body) == H_REPLY && !body.oom) {
        io.deadline = now_ms() + IDLE_MS;
        (void)send_reply(&io, &rq, &body);
    }

out:
    free(body.p);
    free(buf);
    if (ssl) {
        SSL_shutdown(ssl);
        SSL_free(ssl);
    }
    close(c->fd);
    atomic_store(&c->done, true);
    return NULL;
}

static void *accept_main(void *arg) {
    Listener *l = arg;
    GsStub *s = l->s;
    while (!atomic_load(&s->stop)) {
        pthread_mutex_lock(&s->conn_mu);
        for (int i = 0; i < MAX_CONN; i++) { /* reap finished connection threads */
            Conn *c = &s->conns[i];
            if (c->used && atomic_load(&c->done)) {
                pthread_join(c->th, NULL);
                c->used = false;
            }
        }
        pthread_mutex_unlock(&s->conn_mu);
        struct pollfd p = {.fd = l->fd, .events = POLLIN};
        if (poll(&p, 1, 50) <= 0) continue;
        int fd = accept(l->fd, NULL, NULL);
        if (fd < 0) continue;
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        pthread_mutex_lock(&s->conn_mu);
        Conn *slot = NULL;
        for (int i = 0; i < MAX_CONN && !slot; i++) {
            if (!s->conns[i].used) slot = &s->conns[i];
        }
        if (slot) {
            slot->s = s;
            slot->fd = fd;
            slot->tls = l->tls;
            atomic_store(&slot->done, false);
            slot->used = true;
            if (pthread_create(&slot->th, NULL, conn_main, slot) != 0) {
                slot->used = false;
                slot = NULL;
            }
        }
        pthread_mutex_unlock(&s->conn_mu);
        if (!slot) close(fd);
    }
    return NULL;
}

/* ---- lifecycle ---- */

static int listen_loopback(uint16_t *port_out) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof(a);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(fd, 16) != 0 ||
        getsockname(fd, (struct sockaddr *)&a, &al) != 0) {
        close(fd);
        return -1;
    }
    *port_out = ntohs(a.sin_port);
    return fd;
}

GsStub *gs_stub_start(const GsStubConfig *cfg) {
    signal(SIGPIPE, SIG_IGN);
    if (!shared_ensure()) return NULL;
    GsStub *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    pthread_mutex_init(&s->mu, NULL);
    pthread_mutex_init(&s->conn_mu, NULL);
    snprintf(s->typed_pin, sizeof(s->typed_pin), "%s", cfg && cfg->typed_pin ? cfg->typed_pin : "1234");
    snprintf(s->hostname, sizeof(s->hostname), "%s", cfg && cfg->hostname ? cfg->hostname : "StubHost");
    snprintf(s->http_hostname, sizeof(s->http_hostname), "%s",
             cfg && cfg->http_hostname ? cfg->http_hostname : s->hostname);
    snprintf(s->http_unique_id, sizeof(s->http_unique_id), "%s",
             cfg && cfg->http_unique_id ? cfg->http_unique_id : GS_STUB_UNIQUE_ID);
    snprintf(s->https_unique_id, sizeof(s->https_unique_id), "%s",
             cfg && cfg->https_unique_id ? cfg->https_unique_id : GS_STUB_UNIQUE_ID);
    snprintf(s->app_version, sizeof(s->app_version), "%s", cfg && cfg->app_version ? cfg->app_version : "7.1.431.-1");
    s->pin_delay_ms = cfg ? cfg->pin_delay_ms : 0;
    s->current_game = cfg ? cfg->current_game : 0;
    s->tls12_only = cfg && cfg->tls12_only;

    pthread_mutex_lock(&g_shared.mu);
    s->server_cert = g_shared.server; X509_up_ref(s->server_cert);
    s->other_cert = g_shared.other; X509_up_ref(s->other_cert);
    s->server_key = g_shared.skey; EVP_PKEY_up_ref(s->server_key);
    s->other_key = g_shared.okey; EVP_PKEY_up_ref(s->other_key);
    s->forger_key = g_shared.forger; EVP_PKEY_up_ref(s->forger_key);
    pthread_mutex_unlock(&g_shared.mu);

    BIO *bio = BIO_new(BIO_s_mem());
    char *pem = NULL;
    long pl = 0;
    if (bio && PEM_write_bio_X509(bio, s->server_cert) == 1) pl = BIO_get_mem_data(bio, &pem);
    if (pl <= 0) {
        BIO_free(bio);
        gs_stub_stop(s);
        return NULL;
    }
    s->server_pem = malloc((size_t)pl);
    memcpy(s->server_pem, pem, (size_t)pl);
    s->server_pem_len = (size_t)pl;
    BIO_free(bio);

    s->ctx = SSL_CTX_new(TLS_server_method());
    if (!s->ctx || SSL_CTX_set_min_proto_version(s->ctx, TLS1_2_VERSION) != 1 ||
        SSL_CTX_use_certificate(s->ctx, s->server_cert) != 1 || SSL_CTX_use_PrivateKey(s->ctx, s->server_key) != 1) {
        gs_stub_stop(s);
        return NULL;
    }
    if (s->tls12_only && SSL_CTX_set_max_proto_version(s->ctx, TLS1_2_VERSION) != 1) {
        gs_stub_stop(s);
        return NULL;
    }
    SSL_CTX_set_verify(s->ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
    SSL_CTX_set_cert_verify_callback(s->ctx, accept_all_certs, NULL);

    s->http.fd = listen_loopback(&s->http_port);
    s->https.fd = listen_loopback(&s->https_port);
    s->http.s = s->https.s = s;
    s->https.tls = true;
    if (s->http.fd < 0 || s->https.fd < 0) {
        gs_stub_stop(s);
        return NULL;
    }
    atomic_store(&s->stop, false);
    s->http.started = pthread_create(&s->http.th, NULL, accept_main, &s->http) == 0;
    s->https.started = s->http.started && pthread_create(&s->https.th, NULL, accept_main, &s->https) == 0;
    if (!s->https.started) {
        gs_stub_stop(s);
        return NULL;
    }
    return s;
}

void gs_stub_stop(GsStub *s) {
    if (!s) return;
    atomic_store(&s->stop, true);
    if (s->http.started) pthread_join(s->http.th, NULL);
    if (s->https.started) pthread_join(s->https.th, NULL);
    for (int i = 0; i < MAX_CONN; i++) {
        if (s->conns[i].used) {
            pthread_join(s->conns[i].th, NULL);
            s->conns[i].used = false;
        }
    }
    if (s->http.fd > 0) close(s->http.fd);
    if (s->https.fd > 0) close(s->https.fd);
    SSL_CTX_free(s->ctx);
    session_reset_locked(s);
    X509_free(s->server_cert); X509_free(s->other_cert);
    EVP_PKEY_free(s->server_key); EVP_PKEY_free(s->other_key); EVP_PKEY_free(s->forger_key);
    free(s->server_pem);
    pthread_mutex_destroy(&s->mu);
    pthread_mutex_destroy(&s->conn_mu);
    free(s);
}

/* ---- accessors ---- */

uint16_t gs_stub_http_port(const GsStub *s) { return s->http_port; }
uint16_t gs_stub_https_port(const GsStub *s) { return s->https_port; }

void gs_stub_set_fault(GsStub *s, GsStubFault fault, int arg, const char *prefix) {
    pthread_mutex_lock(&s->mu);
    s->fault = fault;
    s->fault_arg = arg;
    snprintf(s->fault_prefix, sizeof(s->fault_prefix), "%s", prefix ? prefix : "");
    pthread_mutex_unlock(&s->mu);
}

void gs_stub_set_https_unique_id(GsStub *s, const char *unique_id) {
    pthread_mutex_lock(&s->mu);
    snprintf(s->https_unique_id, sizeof(s->https_unique_id), "%s",
             unique_id ? unique_id : GS_STUB_UNIQUE_ID);
    pthread_mutex_unlock(&s->mu);
}

void gs_stub_add_paired_client_fp(GsStub *s, const char *fp) {
    pthread_mutex_lock(&s->mu);
    add_paired_locked(s, fp);
    pthread_mutex_unlock(&s->mu);
}

bool gs_stub_client_is_paired(const GsStub *s, const char *fp) {
    GsStub *m = (GsStub *)s;
    pthread_mutex_lock(&m->mu);
    bool r = is_paired_locked(s, fp);
    pthread_mutex_unlock(&m->mu);
    return r;
}

size_t gs_stub_paired_count(const GsStub *s) {
    GsStub *m = (GsStub *)s;
    pthread_mutex_lock(&m->mu);
    size_t n = s->paired_n;
    pthread_mutex_unlock(&m->mu);
    return n;
}

void gs_stub_server_cert_fp(const GsStub *s, char out[65]) { x509_fp_hex(s->server_cert, out); }
void gs_stub_other_cert_fp(const GsStub *s, char out[65]) { x509_fp_hex(s->other_cert, out); }

uint32_t gs_stub_request_count(const GsStub *s, const char *path, bool https) {
    GsStub *m = (GsStub *)s;
    uint32_t r = 0;
    pthread_mutex_lock(&m->mu);
    for (int i = 0; i < MAX_PATHS; i++) {
        if (strcmp(s->paths[i].path, path) == 0) r = https ? s->paths[i].https : s->paths[i].http;
    }
    pthread_mutex_unlock(&m->mu);
    return r;
}

#define GETTER(name, field)                         \
    uint32_t name(const GsStub *s) {                \
        GsStub *m = (GsStub *)s;                    \
        pthread_mutex_lock(&m->mu);                 \
        uint32_t r = s->field;                      \
        pthread_mutex_unlock(&m->mu);               \
        return r;                                   \
    }
GETTER(gs_stub_https_requests_parsed, https_parsed)
GETTER(gs_stub_tls_handshakes, handshakes)
GETTER(gs_stub_unpair_count, unpairs)
GETTER(gs_stub_bad_requests, bad_requests)

bool gs_stub_last_device_name(const GsStub *s, char *out, size_t cap) {
    GsStub *m = (GsStub *)s;
    pthread_mutex_lock(&m->mu);
    bool ok = s->last_device[0] != '\0';
    snprintf(out, cap, "%s", s->last_device);
    pthread_mutex_unlock(&m->mu);
    return ok;
}

bool gs_stub_last_host_header(const GsStub *s, char *out, size_t cap) {
    GsStub *m = (GsStub *)s;
    pthread_mutex_lock(&m->mu);
    bool ok = s->last_host_hdr[0] != '\0';
    snprintf(out, cap, "%s", s->last_host_hdr);
    pthread_mutex_unlock(&m->mu);
    return ok;
}

bool gs_stub_last_launch(const GsStub *s, GsStubLaunch *out) {
    GsStub *m = (GsStub *)s;
    pthread_mutex_lock(&m->mu);
    bool ok = s->launch.count > 0;
    if (ok) *out = s->launch;
    pthread_mutex_unlock(&m->mu);
    return ok;
}
