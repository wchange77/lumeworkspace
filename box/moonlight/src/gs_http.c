/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * One-shot HTTP/1.1 GET over TCP or TLS for the GameStream client.
 *
 * TLS runs on memory BIOs: OpenSSL never touches the socket, this file moves the bytes with
 * poll(2) and send/recv(MSG_NOSIGNAL). That keeps every wait bounded by a deadline, lets the
 * cancel flag interrupt it within 250 ms, and avoids SIGPIPE without touching process signals.
 *
 * HTTPS trusts nothing but the pinned certificate: the verify callback replaces chain
 * verification with "SHA-256 over the leaf's DER equals the fingerprint we stored when pairing".
 * On a mismatch the handshake fails before a single byte of the request is written.
 *
 * Responses are untrusted: headers are capped at 16 KiB, bodies at 1 MiB, Content-Length is
 * parsed strictly, and "Transfer-Encoding" of any kind is rejected (Sunshine and Apollo always
 * send Content-Length; decoding chunks would be more attack surface for no real host).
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
#include "ml_internal.h"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/sslerr.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define POLL_SLICE_MS 50u
#define TARGET_MAX 32768u

typedef struct GsPin {
    char expected_fp[LUME_ML_SHA256_HEX_LEN + 1u];
    bool seen;
    bool mismatch;
    uint8_t der[LUME_ML_GS_MAX_CERT_DER];
    size_t der_len;
} GsPin;

typedef struct GsConn {
    int fd;
    SSL_CTX *ctx;
    SSL *ssl;
    BIO *rbio; /* owned by ssl once set */
    BIO *wbio;
    bool bios_owned_by_ssl;
    GsPin pin;
    uint64_t deadline_ms;
    const volatile int *cancel;
    char peer_ip[LUME_ML_GS_IP_MAX];
} GsConn;

static bool valid_host_chars(const char *s, size_t n) {
    for (size_t i = 0u; i < n; i++) {
        char c = s[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '-' || c == '_' || c == ':' || c == '%';
        if (!ok) return false; /* also keeps CR/LF and spaces out of the Host header */
    }
    return true;
}

static bool valid_numeric_ip(const char *ip) {
    if (!ip) return false;
    size_t n = strnlen(ip, LUME_ML_GS_IP_MAX);
    if (n == 0u || n >= LUME_ML_GS_IP_MAX || !valid_host_chars(ip, n)) return false;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
    int gai = getaddrinfo(ip, "80", &hints, &res);
    if (gai != 0 || !res) return false;
    freeaddrinfo(res);
    return true;
}

int gs_host_resolve(const LumeMlGsHost *host, uint16_t *http_port, uint16_t *https_port, uint32_t *timeout_ms) {
    if (!host) return -EINVAL;
    size_t n = strnlen(host->address, sizeof(host->address));
    if (n == 0u || n >= sizeof(host->address) || !valid_host_chars(host->address, n)) return -EINVAL;
    size_t cn = strnlen(host->connect_ip, sizeof(host->connect_ip));
    if (cn >= sizeof(host->connect_ip)) return -EINVAL;
    if (cn > 0u && !valid_numeric_ip(host->connect_ip)) return -EINVAL;
    if (http_port) *http_port = host->http_port ? host->http_port : (uint16_t)LUME_ML_GS_DEFAULT_HTTP_PORT;
    if (https_port) *https_port = host->https_port ? host->https_port : (uint16_t)LUME_ML_GS_DEFAULT_HTTPS_PORT;
    if (timeout_ms) *timeout_ms = host->timeout_ms ? host->timeout_ms : LUME_ML_GS_DEFAULT_TIMEOUT_MS;
    return 0;
}

/* ---- waiting and raw I/O ---- */

static bool is_canceled(const volatile int *flag) {
    return flag && __atomic_load_n(flag, __ATOMIC_ACQUIRE) != 0;
}

static int wait_fd(GsConn *c, short events) {
    for (;;) {
        if (is_canceled(c->cancel)) return -ECANCELED;
        uint64_t now = lume_ml_mono_ms();
        if (now >= c->deadline_ms) return -ETIMEDOUT;
        uint64_t left = c->deadline_ms - now;
        struct pollfd pfd = {.fd = c->fd, .events = events, .revents = 0};
        int r = poll(&pfd, 1, (int)(left < POLL_SLICE_MS ? left : POLL_SLICE_MS));
        if (is_canceled(c->cancel)) return -ECANCELED;
        if (r > 0) return 0;
        if (r < 0 && errno != EINTR) return -errno;
    }
}

static int map_socket_error(int err) {
    switch (err) {
    case ECONNREFUSED: case EHOSTUNREACH: case ENETUNREACH: case EHOSTDOWN: case ENETDOWN:
        return -ECONNREFUSED;
    case ECONNRESET: case EPIPE: case ECONNABORTED:
        return -ECONNRESET;
    default:
        return -err;
    }
}

static int raw_send_all(GsConn *c, const uint8_t *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        if (is_canceled(c->cancel)) return -ECANCELED;
        ssize_t n = send(c->fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int rc = wait_fd(c, POLLOUT);
            if (rc != 0) return rc;
            continue;
        }
        return n < 0 ? map_socket_error(errno) : -ECONNRESET;
    }
    return 0;
}

/* >0 bytes, 0 = orderly EOF, <0 error. */
static ssize_t raw_recv(GsConn *c, uint8_t *buf, size_t cap) {
    for (;;) {
        if (is_canceled(c->cancel)) return -ECANCELED;
        ssize_t n = recv(c->fd, buf, cap, 0);
        if (n >= 0) return n;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            int rc = wait_fd(c, POLLIN);
            if (rc != 0) return rc;
            continue;
        }
        return map_socket_error(errno);
    }
}

/* ---- TLS pump ---- */

static int tls_flush(GsConn *c) {
    uint8_t buf[4096];
    while (BIO_ctrl_pending(c->wbio) > 0) {
        int n = BIO_read(c->wbio, buf, (int)sizeof(buf));
        if (n <= 0) break;
        int rc = raw_send_all(c, buf, (size_t)n);
        if (rc != 0) return rc;
    }
    return 0;
}

/* 0 = bytes handed to OpenSSL, 1 = peer closed, <0 error. */
static int tls_feed(GsConn *c) {
    uint8_t buf[4096];
    ssize_t n = raw_recv(c, buf, sizeof(buf));
    if (n < 0) return (int)n;
    if (n == 0) return 1;
    if (BIO_write(c->rbio, buf, (int)n) != (int)n) return -EIO;
    return 0;
}

static int tls_error_to_errno(const GsConn *c) {
    unsigned long e = ERR_peek_last_error();
    int reason = ERR_GET_REASON(e);
    if (c->pin.mismatch) return -EPERM;
    switch (reason) {
    case SSL_R_SSLV3_ALERT_BAD_CERTIFICATE:
    case SSL_R_SSLV3_ALERT_UNSUPPORTED_CERTIFICATE:
    case SSL_R_SSLV3_ALERT_CERTIFICATE_REVOKED:
    case SSL_R_SSLV3_ALERT_CERTIFICATE_EXPIRED:
    case SSL_R_SSLV3_ALERT_CERTIFICATE_UNKNOWN:
    case SSL_R_TLSV1_ALERT_UNKNOWN_CA:
    case SSL_R_TLSV1_ALERT_ACCESS_DENIED:
    case SSL_R_TLSV13_ALERT_CERTIFICATE_REQUIRED:
        return -EACCES; /* the host does not accept our client certificate */
    default:
        return -EPROTO;
    }
}

static int pin_verify_cb(X509_STORE_CTX *sctx, void *arg) {
    GsPin *pin = (GsPin *)arg;
    X509 *leaf = X509_STORE_CTX_get0_cert(sctx);
    pin->mismatch = true; /* until proven otherwise */
    if (!leaf) return 0;
    int len = i2d_X509(leaf, NULL);
    if (len <= 0 || (size_t)len > sizeof(pin->der)) return 0;
    unsigned char *p = pin->der;
    if (i2d_X509(leaf, &p) != len) return 0;
    uint8_t digest[LUME_ML_SHA256_BYTES];
    char hex[LUME_ML_SHA256_HEX_LEN + 1u];
    lume_ml_sha256(pin->der, (size_t)len, digest);
    lume_ml_hex_encode(digest, sizeof(digest), hex);
    if (!lume_ml_consttime_eq((const uint8_t *)hex, (const uint8_t *)pin->expected_fp, LUME_ML_SHA256_HEX_LEN)) {
        X509_STORE_CTX_set_error(sctx, X509_V_ERR_CERT_REJECTED);
        return 0;
    }
    pin->der_len = (size_t)len;
    pin->seen = true;
    pin->mismatch = false;
    return 1;
}

static bool is_ip_literal(const char *addr) {
    struct in6_addr a6;
    struct in_addr a4;
    return inet_pton(AF_INET, addr, &a4) == 1 || inet_pton(AF_INET6, addr, &a6) == 1;
}

static int tls_start(GsConn *c, const GsHttpRequest *rq) {
    c->ctx = SSL_CTX_new(TLS_client_method());
    if (!c->ctx) return -ENOMEM;
    if (SSL_CTX_set_min_proto_version(c->ctx, TLS1_2_VERSION) != 1) return -EIO;
    SSL_CTX_set_session_cache_mode(c->ctx, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_options(c->ctx, SSL_OP_NO_TICKET);
    SSL_CTX_set_verify(c->ctx, SSL_VERIFY_PEER, NULL);
    SSL_CTX_set_cert_verify_callback(c->ctx, pin_verify_cb, &c->pin);
    if (SSL_CTX_use_certificate(c->ctx, rq->id->cert) != 1 ||
        SSL_CTX_use_PrivateKey(c->ctx, rq->id->key) != 1) {
        return -EIO;
    }
    c->ssl = SSL_new(c->ctx);
    c->rbio = BIO_new(BIO_s_mem());
    c->wbio = BIO_new(BIO_s_mem());
    if (!c->ssl || !c->rbio || !c->wbio) return -ENOMEM; /* gs_http_get frees whatever exists */
    BIO_set_mem_eof_return(c->rbio, -1); /* empty means "need more bytes", not end of stream */
    SSL_set_bio(c->ssl, c->rbio, c->wbio);
    c->bios_owned_by_ssl = true;
    SSL_set_connect_state(c->ssl);
    if (!is_ip_literal(rq->host->address) && strchr(rq->host->address, ':') == NULL) {
        (void)SSL_set_tlsext_host_name(c->ssl, rq->host->address);
    }

    for (;;) {
        if (is_canceled(c->cancel)) return -ECANCELED;
        ERR_clear_error();
        int r = SSL_do_handshake(c->ssl);
        if (r == 1) {
            int frc = tls_flush(c);
            if (frc != 0) return frc;
            break;
        }
        int err = SSL_get_error(c->ssl, r);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            int frc = tls_flush(c);
            if (frc != 0) return frc;
            if (err == SSL_ERROR_WANT_READ) {
                int fr = tls_feed(c);
                if (fr == 1) return c->pin.mismatch ? -EPERM : -ECONNRESET;
                if (fr < 0) return fr;
            }
            continue;
        }
        int rc = tls_error_to_errno(c);
        (void)tls_flush(c); /* let the peer see our alert */
        return rc;
    }
    /* Fail closed: a handshake that never called the pin check is not accepted. */
    return (c->pin.seen && !c->pin.mismatch) ? 0 : -EPERM;
}

/* ---- connection ---- */

static int connect_one(GsConn *c, const struct addrinfo *ai, uint64_t attempt_deadline) {
    int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) return -errno;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    c->fd = fd;
    uint64_t saved = c->deadline_ms;
    c->deadline_ms = attempt_deadline < saved ? attempt_deadline : saved;
    int rc = 0;
    if (connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
        if (errno == EINPROGRESS || errno == EINTR) {
            rc = wait_fd(c, POLLOUT);
            if (rc == 0) {
                int soerr = 0;
                socklen_t sl = sizeof(soerr);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) != 0) soerr = errno;
                if (soerr != 0) rc = map_socket_error(soerr);
            }
        } else {
            rc = map_socket_error(errno);
        }
    }
    c->deadline_ms = saved;
    if (rc != 0) {
        close(fd);
        c->fd = -1;
        return rc;
    }
    int nodelay = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    return 0;
}

static int connect_host(GsConn *c, const char *address, const char *connect_ip, uint16_t port) {
    if (is_canceled(c->cancel)) return -ECANCELED;
    if (lume_ml_mono_ms() >= c->deadline_ms) return -ETIMEDOUT;

    bool use_numeric = connect_ip && connect_ip[0] != '\0';
    const char *dial_addr = use_numeric ? connect_ip : address;
    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV | ((use_numeric || is_ip_literal(dial_addr)) ? AI_NUMERICHOST : 0);
    struct addrinfo *res = NULL;
    /* When connect_ip is supplied (e.g. captured from initial /serverinfo) or dial_addr is a
     * literal IP, AI_NUMERICHOST guarantees getaddrinfo never invokes DNS.
     * shortcut: initial hostname resolution without connect_ip uses blocking getaddrinfo;
     * upgrade to an async resolver thread if initial /serverinfo on slow DNS needs cancel. */
    int gai = getaddrinfo(dial_addr, port_str, &hints, &res);
    if (gai != 0 || !res) {
        if (gai == EAI_MEMORY) return -ENOMEM;
        return use_numeric ? -EINVAL : -ECONNREFUSED;
    }

    size_t n_addr = 0u;
    for (const struct addrinfo *ai = res; ai; ai = ai->ai_next) n_addr++;
    int last = -ECONNREFUSED;
    size_t left = n_addr;
    for (const struct addrinfo *ai = res; ai; ai = ai->ai_next, left--) {
        if (is_canceled(c->cancel)) {
            last = -ECANCELED;
            break;
        }
        uint64_t now = lume_ml_mono_ms();
        if (now >= c->deadline_ms) {
            last = -ETIMEDOUT;
            break;
        }
        uint64_t budget = (c->deadline_ms - now) / left; /* share the time between candidates */
        int rc = connect_one(c, ai, now + (budget ? budget : 1u));
        if (rc == 0) {
            if (getnameinfo(ai->ai_addr, ai->ai_addrlen, c->peer_ip, (socklen_t)sizeof(c->peer_ip),
                            NULL, 0, NI_NUMERICHOST) != 0) {
                c->peer_ip[0] = '\0';
            }
            last = 0;
            break;
        }
        last = rc;
        if (rc == -ECANCELED) break;
    }
    freeaddrinfo(res);
    return last;
}

/* ---- request / response ---- */

static int conn_send(GsConn *c, const uint8_t *buf, size_t len) {
    if (!c->ssl) return raw_send_all(c, buf, len);
    size_t off = 0u;
    while (off < len) {
        ERR_clear_error();
        int n = SSL_write(c->ssl, buf + off, (int)(len - off > 16384u ? 16384u : len - off));
        if (n > 0) {
            off += (size_t)n;
            int rc = tls_flush(c);
            if (rc != 0) return rc;
            continue;
        }
        int err = SSL_get_error(c->ssl, n);
        if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ) {
            int rc = tls_flush(c);
            if (rc != 0) return rc;
            if (err == SSL_ERROR_WANT_READ) {
                int fr = tls_feed(c);
                if (fr != 0) return fr < 0 ? fr : -ECONNRESET;
            }
            continue;
        }
        return tls_error_to_errno(c);
    }
    return 0;
}

/* >0 bytes, 0 = end of stream, <0 error. */
static ssize_t conn_recv(GsConn *c, uint8_t *buf, size_t cap) {
    if (!c->ssl) return raw_recv(c, buf, cap);
    for (;;) {
        ERR_clear_error();
        int n = SSL_read(c->ssl, buf, (int)(cap > 16384u ? 16384u : cap));
        if (n > 0) return n;
        int err = SSL_get_error(c->ssl, n);
        if (err == SSL_ERROR_ZERO_RETURN) return 0;
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            int rc = tls_flush(c);
            if (rc != 0) return rc;
            if (err == SSL_ERROR_WANT_READ) {
                int fr = tls_feed(c);
                if (fr == 1) return 0; /* closed without close_notify: callers verify completeness */
                if (fr < 0) return fr;
            }
            continue;
        }
        /* An alert from the host (bad / unknown / required certificate) is an authorization
         * answer; anything else is a broken TLS stream and never counts as end of body. */
        return tls_error_to_errno(c);
    }
}

typedef struct GsHeaders {
    size_t header_len;       /* bytes up to and including the blank line */
    int status;
    bool has_length;
    size_t content_length;
} GsHeaders;

static int parse_headers(const char *h, size_t len, GsHeaders *out) {
    memset(out, 0, sizeof(*out));
    if (len < 12u || strncmp(h, "HTTP/1.", 7) != 0 || (h[7] != '0' && h[7] != '1') || h[8] != ' ') return -EBADMSG;
    for (int i = 9; i < 12; i++) {
        if (h[i] < '0' || h[i] > '9') return -EBADMSG;
        out->status = out->status * 10 + (h[i] - '0');
    }
    if (len > 12u && h[12] != ' ' && h[12] != '\r') return -EBADMSG;

    const char *p = h;
    const char *end = h + len;
    const char *eol = memchr(p, '\n', (size_t)(end - p));
    if (!eol || eol == p || eol[-1] != '\r') return -EBADMSG;
    p = eol + 1;
    while (p < end) {
        eol = memchr(p, '\n', (size_t)(end - p));
        if (!eol || eol == p || eol[-1] != '\r') return -EBADMSG;
        size_t line_len = (size_t)(eol - p) - 1u;
        if (line_len == 0u) break; /* blank line */
        for (size_t i = 0u; i < line_len; i++) {
            if (p[i] == '\0' || (unsigned char)p[i] < 0x09u) return -EBADMSG;
        }
        const char *colon = memchr(p, ':', line_len);
        if (!colon || colon == p) return -EBADMSG;
        size_t name_len = (size_t)(colon - p);
        const char *value = colon + 1;
        size_t value_len = line_len - name_len - 1u;
        while (value_len > 0u && (*value == ' ' || *value == '\t')) {
            value++;
            value_len--;
        }
        while (value_len > 0u && (value[value_len - 1u] == ' ' || value[value_len - 1u] == '\t')) value_len--;

        if (name_len == 14u && strncasecmp(p, "content-length", 14u) == 0) {
            if (value_len == 0u || value_len > 10u) return -EBADMSG;
            uint64_t v = 0u;
            for (size_t i = 0u; i < value_len; i++) {
                if (value[i] < '0' || value[i] > '9') return -EBADMSG;
                v = v * 10u + (uint64_t)(value[i] - '0');
            }
            if (v > GS_HTTP_BODY_MAX) return -EBADMSG;
            if (out->has_length && out->content_length != (size_t)v) return -EBADMSG; /* conflicting lengths */
            out->has_length = true;
            out->content_length = (size_t)v;
        } else if (name_len == 17u && strncasecmp(p, "transfer-encoding", 17u) == 0) {
            return -EBADMSG; /* chunked (or anything else) is not spoken by Sunshine / Apollo */
        }
        p = eol + 1;
    }
    return 0;
}

static int read_response(GsConn *c, GsHttpResponse *out) {
    size_t cap = 8192u, len = 0u;
    char *buf = malloc(cap + 1u);
    if (!buf) return -ENOMEM;
    GsHeaders hd;
    memset(&hd, 0, sizeof(hd));
    bool have_headers = false;
    int rc = 0;

    for (;;) {
        /* A host that keeps bytes flowing never makes recv() block, so wait_fd() alone would not
         * notice the deadline or a cancel. */
        if (is_canceled(c->cancel)) { rc = -ECANCELED; break; }
        if (lume_ml_mono_ms() >= c->deadline_ms) { rc = -ETIMEDOUT; break; }
        if (!have_headers) {
            const char *term = NULL;
            for (size_t i = 3u; i < len; i++) {
                if (buf[i] == '\n' && buf[i - 1u] == '\r' && buf[i - 2u] == '\n' && buf[i - 3u] == '\r') {
                    term = buf + i + 1u;
                    break;
                }
            }
            if (term) {
                size_t hlen = (size_t)(term - buf);
                if (hlen > GS_HTTP_HEADER_MAX) { rc = -EBADMSG; break; }
                rc = parse_headers(buf, hlen, &hd);
                if (rc != 0) break;
                hd.header_len = hlen;
                have_headers = true;
                continue;
            }
            if (len >= GS_HTTP_HEADER_MAX) { rc = -EBADMSG; break; }
        } else {
            size_t body_have = len - hd.header_len;
            if (hd.has_length && body_have >= hd.content_length) break;
            if (body_have > GS_HTTP_BODY_MAX) { rc = -EBADMSG; break; }
        }
        if (len == cap) {
            size_t ncap = cap * 2u;
            if (ncap > GS_HTTP_HEADER_MAX + GS_HTTP_BODY_MAX + 8192u) ncap = GS_HTTP_HEADER_MAX + GS_HTTP_BODY_MAX + 8192u;
            if (ncap <= cap) { rc = -EBADMSG; break; }
            char *nb = realloc(buf, ncap + 1u);
            if (!nb) { rc = -ENOMEM; break; }
            buf = nb;
            cap = ncap;
        }
        ssize_t n = conn_recv(c, (uint8_t *)buf + len, cap - len);
        if (n < 0) { rc = (int)n; break; }
        if (n == 0) {
            if (!have_headers) rc = -EBADMSG;
            else if (hd.has_length) rc = -EBADMSG; /* cut short */
            break;                                   /* read-to-close body: complete at EOF */
        }
        len += (size_t)n;
    }

    if (rc == 0) {
        size_t body_len = len - hd.header_len;
        if (hd.has_length) body_len = hd.content_length;
        if (body_len > GS_HTTP_BODY_MAX) rc = -EBADMSG;
        else {
            memmove(buf, buf + hd.header_len, body_len);
            buf[body_len] = '\0';
            out->http_status = hd.status;
            out->body = buf;
            out->body_len = body_len;
            return 0;
        }
    }
    free(buf);
    return rc;
}

static bool valid_target(const char *t) {
    size_t n = t ? strnlen(t, TARGET_MAX + 1u) : 0u;
    if (n == 0u || n > TARGET_MAX || t[0] != '/') return false;
    for (size_t i = 0u; i < n; i++) {
        if ((unsigned char)t[i] <= 0x20u || (unsigned char)t[i] >= 0x7Fu) return false;
    }
    return true;
}

int gs_http_get(const GsHttpRequest *rq, GsHttpResponse *out) {
    if (!rq || !out || !rq->host || !valid_target(rq->target)) return -EINVAL;
    memset(out, 0, sizeof(*out));
    uint16_t http_port, https_port;
    uint32_t timeout_ms;
    int rc = gs_host_resolve(rq->host, &http_port, &https_port, &timeout_ms);
    if (rc != 0) return rc;
    if (rq->timeout_ms != 0u) timeout_ms = rq->timeout_ms;
    if (rq->https) {
        if (!rq->id || !rq->pin_fp || strlen(rq->pin_fp) != LUME_ML_SHA256_HEX_LEN) return -EINVAL;
    }

    GsConn c;
    memset(&c, 0, sizeof(c));
    c.fd = -1;
    c.cancel = rq->cancel;
    c.deadline_ms = lume_ml_mono_ms() + timeout_ms;
    if (rq->https) snprintf(c.pin.expected_fp, sizeof(c.pin.expected_fp), "%s", rq->pin_fp);

    uint16_t port = rq->https ? https_port : http_port;
    uint8_t *req = NULL;
    size_t req_len = 0u;
    if (is_canceled(c.cancel)) return -ECANCELED;
    const char *connect_ip = rq->host->connect_ip[0] != '\0' ? rq->host->connect_ip : NULL;
    rc = connect_host(&c, rq->host->address, connect_ip, port);
    if (rc != 0) goto done;
    if (rq->https) {
        rc = tls_start(&c, rq);
        if (rc != 0) goto done;
    }

    {
        const char *addr = rq->host->address;
        bool v6 = strchr(addr, ':') != NULL;
        size_t cap = strlen(rq->target) + strlen(addr) + 160u;
        req = malloc(cap);
        if (!req) { rc = -ENOMEM; goto done; }
        int n = snprintf((char *)req, cap,
                         "GET %s HTTP/1.1\r\nHost: %s%s%s:%u\r\nUser-Agent: LumeWorkspace\r\nConnection: close\r\n\r\n",
                         rq->target, v6 ? "[" : "", addr, v6 ? "]" : "", (unsigned)port);
        if (n <= 0 || (size_t)n >= cap) { rc = -EIO; goto done; }
        req_len = (size_t)n;
    }
    rc = conn_send(&c, req, req_len);
    if (rc != 0) goto done;
    if (rq->response_wait_ms != 0u) c.deadline_ms = lume_ml_mono_ms() + rq->response_wait_ms;
    rc = read_response(&c, out);
    if (rc == 0) {
        snprintf(out->peer_ip, sizeof(out->peer_ip), "%s", c.peer_ip);
        if (rq->https) {
            memcpy(out->cert_der, c.pin.der, c.pin.der_len);
            out->cert_der_len = c.pin.der_len;
        }
    }

done:
    if (req) {
        lume_ml_secure_zero(req, req_len ? req_len : 1u); /* the target can carry the remote-input key */
        free(req);
    }
    /* Not SSL_shutdown: close_notify is optional with Connection: close, and waiting for the
     * peer's would only add latency. */
    SSL_free(c.ssl); /* also frees the two BIOs once they are attached */
    if (!c.bios_owned_by_ssl) {
        BIO_free(c.rbio);
        BIO_free(c.wbio);
    }
    SSL_CTX_free(c.ctx);
    if (c.fd >= 0) close(c.fd);
    ERR_clear_error();
    if (rc != 0) gs_http_response_free(out);
    return rc;
}

void gs_http_response_free(GsHttpResponse *r) {
    if (!r) return;
    free(r->body);
    memset(r, 0, sizeof(*r));
}
