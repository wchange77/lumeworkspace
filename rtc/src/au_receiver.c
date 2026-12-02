/* SPDX-License-Identifier: GPL-3.0-only */
/* LAU1 network AU receiver; format and semantics in lume_au_receiver.h. */

#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1 /* SO_NOSIGPIPE */
#endif
#include "lume_au_receiver.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "lume_rtc_wire.h" /* LUME_CODEC_* */

#define RX_SLOTS 3       /* UDP AUs in reassembly at once */
#define RX_BATCH 64      /* datagrams per wake-up before polling again */
#define RX_RCVBUF (1024 * 1024)
#define FRAG_WORDS (65536u / 64u) /* one bit per possible fragment */
#define KEY_REQUEST_BYTES (LUME_AU_HEADER_BYTES + 8u)
/* Another stream_id may take over only after the current one has been
 * silent this long (or on a new TCP connection): a stray packet cannot. */
#define RX_STREAM_HOLD_US 500000u

#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0 /* macOS: SO_NOSIGPIPE on the socket instead */
#endif

/* ---- wire helpers ------------------------------------------------------------- */

static void put16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put32(uint8_t* p, uint32_t v) {
    put16(p, (uint16_t)(v >> 16));
    put16(p + 2, (uint16_t)v);
}

static void put64(uint8_t* p, uint64_t v) {
    put32(p, (uint32_t)(v >> 32));
    put32(p + 4, (uint32_t)v);
}

static uint16_t get16(const uint8_t* p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t get32(const uint8_t* p) {
    return ((uint32_t)get16(p) << 16) | get16(p + 2);
}

static uint64_t get64(const uint8_t* p) {
    return ((uint64_t)get32(p) << 32) | get32(p + 4);
}

void lume_au_header_encode(const LumeAuHeader* h, uint8_t o[LUME_AU_HEADER_BYTES]) {
    put32(o, LUME_AU_MAGIC);
    o[4] = LUME_AU_VERSION;
    o[5] = h->type;
    o[6] = h->codec;
    o[7] = h->flags;
    put32(o + 8, h->tile_id);
    put32(o + 12, h->stream_id);
    put64(o + 16, h->seq);
    put64(o + 24, h->capture_ts_us);
    put32(o + 32, h->au_len);
    put16(o + 36, h->frag_index);
    put16(o + 38, h->frag_count);
    put16(o + 40, h->frag_size);
    put16(o + 42, 0);
}

/* Fragments tile [0, au_len) exactly: no gaps, no overlaps. */
static bool geometry_ok(const LumeAuHeader* h) {
    if (h->au_len == 0 || h->frag_count == 0 || h->frag_index >= h->frag_count) {
        return false;
    }
    if (h->frag_count == 1) {
        return h->frag_size == 0;
    }
    if (h->frag_size == 0) {
        return false;
    }
    uint64_t before_last = (uint64_t)(h->frag_count - 1u) * h->frag_size;
    return before_last < h->au_len && h->au_len <= before_last + h->frag_size;
}

int lume_au_header_decode(const uint8_t* b, size_t len, LumeAuHeader* h) {
    if (b == NULL || h == NULL || len < LUME_AU_HEADER_BYTES || get32(b) != LUME_AU_MAGIC ||
        b[4] != LUME_AU_VERSION || get16(b + 42) != 0) {
        return -EBADMSG;
    }
    memset(h, 0, sizeof *h);
    h->type = b[5];
    h->codec = b[6];
    h->flags = b[7];
    h->tile_id = get32(b + 8);
    h->stream_id = get32(b + 12);
    h->seq = get64(b + 16);
    h->capture_ts_us = get64(b + 24);
    h->au_len = get32(b + 32);
    h->frag_index = get16(b + 36);
    h->frag_count = get16(b + 38);
    h->frag_size = get16(b + 40);
    if ((h->flags & ~LUME_AU_FLAG_KEY) != 0) {
        return -EBADMSG; /* reserved flag bits must be 0 */
    }
    if (h->type == LUME_AU_PKT_AU) {
        bool codec_ok = h->codec == LUME_CODEC_H264 || h->codec == LUME_CODEC_H265;
        return codec_ok && geometry_ok(h) ? 0 : -EBADMSG;
    }
    if (h->type == LUME_AU_PKT_KEY_REQUEST) {
        bool ok = h->au_len == 8 && h->frag_count == 1 && h->frag_index == 0 && h->frag_size == 0;
        return ok ? 0 : -EBADMSG;
    }
    return -EBADMSG;
}

uint32_t lume_au_fragment_len(const LumeAuHeader* h) {
    if (h->frag_count <= 1) {
        return h->au_len;
    }
    if (h->frag_index + 1u < h->frag_count) {
        return h->frag_size;
    }
    return h->au_len - (uint32_t)(h->frag_count - 1u) * h->frag_size;
}

static int send_all(int fd, const uint8_t* p, size_t len) {
    while (len > 0) {
        ssize_t n = send(fd, p, len, SEND_FLAGS);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int lume_au_send(int fd, LumeAuTransport transport, const LumeAuHeader* hin, const uint8_t* au, size_t len,
                 uint32_t frag_size) {
    if (fd < 0 || hin == NULL || au == NULL || len == 0 || len > UINT32_MAX) {
        return -EINVAL;
    }
    LumeAuHeader h = *hin;
    h.type = LUME_AU_PKT_AU;
    h.au_len = (uint32_t)len;
    h.frag_index = 0;
    uint8_t pkt[LUME_AU_MAX_DATAGRAM];
    if (transport == LUME_AU_TRANSPORT_TCP) {
        h.frag_count = 1;
        h.frag_size = 0;
        lume_au_header_encode(&h, pkt);
        int rc = send_all(fd, pkt, LUME_AU_HEADER_BYTES);
        return rc != 0 ? rc : send_all(fd, au, len);
    }
    if (transport != LUME_AU_TRANSPORT_UDP) {
        return -EINVAL;
    }
    if (frag_size == 0) {
        frag_size = LUME_AU_DEFAULT_FRAG;
    }
    if (frag_size > LUME_AU_MAX_DATAGRAM - LUME_AU_HEADER_BYTES) {
        return -EINVAL;
    }
    size_t count = 1u + (len - 1u) / frag_size; /* len >= 1; no overflow near SIZE_MAX */
    if (count > UINT16_MAX) {
        return -EMSGSIZE;
    }
    h.frag_count = (uint16_t)count;
    h.frag_size = count == 1 ? 0 : (uint16_t)frag_size;
    for (size_t i = 0; i < count; ++i) {
        h.frag_index = (uint16_t)i;
        lume_au_header_encode(&h, pkt);
        uint32_t n = lume_au_fragment_len(&h);
        memcpy(pkt + LUME_AU_HEADER_BYTES, au + i * frag_size, n);
        ssize_t sent;
        do {
            sent = send(fd, pkt, LUME_AU_HEADER_BYTES + n, SEND_FLAGS);
        } while (sent < 0 && errno == EINTR);
        if (sent < 0) {
            return -errno;
        }
        if ((size_t)sent != LUME_AU_HEADER_BYTES + n) {
            return -EIO;
        }
    }
    return 0;
}

int lume_au_parse_key_request(const uint8_t* buf, size_t len, LumeAuKeyRequest* out) {
    LumeAuHeader h;
    if (out == NULL || len < KEY_REQUEST_BYTES || lume_au_header_decode(buf, len, &h) != 0 ||
        h.type != LUME_AU_PKT_KEY_REQUEST) {
        return -EBADMSG;
    }
    out->tile_id = h.tile_id;
    out->stream_id = h.stream_id;
    out->last_seq = h.seq;
    out->reason = get32(buf + LUME_AU_HEADER_BYTES);
    out->attempt = get32(buf + LUME_AU_HEADER_BYTES + 4);
    return 0;
}

/* ---- receiver ------------------------------------------------------------------ */

typedef struct RxSlot {
    bool used;
    uint64_t seq; /* sender seq */
    uint32_t au_len;
    uint16_t frag_count;
    uint16_t frag_size;
    uint32_t got;
    uint8_t* buf; /* max_au bytes */
    uint64_t bits[FRAG_WORDS];
} RxSlot;

struct LumeAuReceiver {
    LumeAuTransport transport;
    uint32_t tile_id;
    uint32_t codec;
    uint32_t max_au;
    uint16_t port;
    int fd;      /* UDP socket or TCP listener */
    int conn;    /* TCP: the current connection, or -1 */
    int wake[2]; /* self-pipe: stop and key requests */
    pthread_t thread;
    bool running;
    atomic_bool quit;
    LumeAuSinkFn sink;
    void* sink_ctx;

    /* Receive thread only. */
    struct sockaddr_storage peer; /* UDP: source of the latest accepted packet */
    socklen_t peer_len;
    bool have_stream;
    uint32_t stream_id;
    uint64_t stream_last_us;  /* last packet of the current stream (0: may be replaced now) */
    uint64_t stream_floor;    /* sender seqs below the stream's first one are late */
    bool have_stream_last;    /* an AU of the current stream was delivered */
    uint64_t last_sender_seq; /* its sender seq; echoed in key-frame requests */
    bool have_last;
    uint64_t last_seq; /* last delivered seq: dense, our own numbering */
    RxSlot slots[RX_SLOTS];
    uint8_t dgram[LUME_AU_MAX_DATAGRAM];
    uint8_t hdr[LUME_AU_HEADER_BYTES]; /* TCP message being read */
    size_t hdr_got;
    LumeAuHeader cur;
    bool in_payload;
    size_t pay_got;
    uint8_t* tcp_buf; /* max_au bytes */

    pthread_mutex_t mu; /* guards the stats and the pending request */
    LumeAuReceiverStats st;
    bool req_pending;
    uint32_t req_reason, req_attempt;
    uint64_t req_gen;
};

#define STAT_ADD(rx, field, n)          \
    do {                                \
        pthread_mutex_lock(&(rx)->mu);  \
        (rx)->st.field += (n);          \
        pthread_mutex_unlock(&(rx)->mu); \
    } while (0)

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static int set_flags(int fd) {
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        return -errno;
    }
    return 0;
}

static void wake(LumeAuReceiver* rx) {
    uint8_t b = 1;
    ssize_t r = write(rx->wake[1], &b, 1); /* full pipe: a wake-up is already pending */
    (void)r;
}

static void close_conn(LumeAuReceiver* rx) {
    if (rx->conn < 0) {
        return;
    }
    if (rx->in_payload) {
        STAT_ADD(rx, aus_incomplete, 1); /* cut off mid-AU */
    }
    close(rx->conn);
    rx->conn = -1;
    rx->hdr_got = 0;
    rx->in_payload = false;
}

static void abandon_slots_below(LumeAuReceiver* rx, uint64_t seq, bool all) {
    for (int i = 0; i < RX_SLOTS; ++i) {
        if (rx->slots[i].used && (all || rx->slots[i].seq < seq)) {
            rx->slots[i].used = false;
            STAT_ADD(rx, aus_incomplete, 1);
        }
    }
}

/* false: another stream while the current one is live (a stray packet, or a
 * late one from before a restart). */
static bool stream_accept(LumeAuReceiver* rx, const LumeAuHeader* h) {
    uint64_t now = mono_us();
    if (rx->have_stream && h->stream_id == rx->stream_id) {
        rx->stream_last_us = now;
        return true;
    }
    if (rx->have_stream && now - rx->stream_last_us < RX_STREAM_HOLD_US) {
        return false;
    }
    abandon_slots_below(rx, 0, true);
    rx->have_stream = true;
    rx->stream_id = h->stream_id;
    rx->stream_last_us = now;
    rx->stream_floor = h->seq;
    rx->have_stream_last = false;
    STAT_ADD(rx, streams, 1);
    return true;
}

static void deliver(LumeAuReceiver* rx, uint64_t sender_seq, const uint8_t* au, size_t len) {
    /* Our own dense numbering, never the sender's: the decoder turns seq into
     * a nanosecond timestamp, so it must stay small whatever the sender does.
     * +1 for the next AU of the stream; +2 after a gap or a new stream, so the
     * ingress gates to the next IRAP. */
    uint64_t seq = !rx->have_last ? 1u
                   : rx->have_stream_last && sender_seq == rx->last_sender_seq + 1u ? rx->last_seq + 1u
                                                                                     : rx->last_seq + 2u;
    rx->have_last = true;
    rx->last_seq = seq;
    rx->have_stream_last = true;
    rx->last_sender_seq = sender_seq;
    abandon_slots_below(rx, sender_seq, false); /* overtaken: the ingress will see the gap */
    int rc = rx->sink(rx->sink_ctx, seq, mono_us(), au, len);
    pthread_mutex_lock(&rx->mu);
    rx->st.aus_delivered++;
    rx->st.aus_sink_refused += rc != 0;
    pthread_mutex_unlock(&rx->mu);
}

/* One valid fragment (UDP) or whole AU (TCP) for this tile, within max_au.
 * Returns true if it was used (stored or delivered). */
static bool on_fragment(LumeAuReceiver* rx, const LumeAuHeader* h, const uint8_t* p, uint32_t n) {
    if (!stream_accept(rx, h)) {
        STAT_ADD(rx, rejected_mismatch, 1);
        return false;
    }
    /* Late: in sender seq space, within this stream. */
    if (h->seq < rx->stream_floor || (rx->have_stream_last && h->seq <= rx->last_sender_seq)) {
        STAT_ADD(rx, late_packets, 1);
        return false;
    }
    if (h->frag_count == 1) {
        deliver(rx, h->seq, p, n);
        return true;
    }
    RxSlot* s = NULL;
    for (int i = 0; i < RX_SLOTS && s == NULL; ++i) {
        if (rx->slots[i].used && rx->slots[i].seq == h->seq) {
            s = &rx->slots[i];
        }
    }
    if (s != NULL && (s->au_len != h->au_len || s->frag_count != h->frag_count || s->frag_size != h->frag_size)) {
        STAT_ADD(rx, rejected_malformed, 1); /* disagrees with the AU's earlier fragments */
        return false;
    }
    if (s == NULL) {
        RxSlot* oldest = NULL;
        for (int i = 0; i < RX_SLOTS && s == NULL; ++i) {
            if (!rx->slots[i].used) {
                s = &rx->slots[i];
            } else if (oldest == NULL || rx->slots[i].seq < oldest->seq) {
                oldest = &rx->slots[i];
            }
        }
        if (s == NULL) {
            if (h->seq < oldest->seq) {
                STAT_ADD(rx, late_packets, 1); /* older than everything in progress */
                return false;
            }
            s = oldest; /* evict the oldest: most likely lost */
            STAT_ADD(rx, aus_incomplete, 1);
        }
        s->used = true;
        s->seq = h->seq;
        s->au_len = h->au_len;
        s->frag_count = h->frag_count;
        s->frag_size = h->frag_size;
        s->got = 0;
        memset(s->bits, 0, ((h->frag_count + 63u) / 64u) * sizeof s->bits[0]);
    }
    uint64_t bit = 1ull << (h->frag_index % 64u);
    if (s->bits[h->frag_index / 64u] & bit) {
        STAT_ADD(rx, duplicate_packets, 1);
        return false;
    }
    s->bits[h->frag_index / 64u] |= bit;
    memcpy(s->buf + (size_t)h->frag_index * s->frag_size, p, n);
    if (++s->got == s->frag_count) {
        s->used = false;
        deliver(rx, s->seq, s->buf, s->au_len);
    }
    return true;
}

/* Common checks after the header parsed. 0 = accept. */
static int check_au(LumeAuReceiver* rx, const LumeAuHeader* h) {
    if (h->type != LUME_AU_PKT_AU) {
        STAT_ADD(rx, rejected_malformed, 1);
        return -1;
    }
    if (h->tile_id != rx->tile_id || h->codec != rx->codec) {
        STAT_ADD(rx, rejected_mismatch, 1);
        return -1;
    }
    if (h->au_len > rx->max_au) {
        STAT_ADD(rx, rejected_oversize, 1);
        return -1;
    }
    return 0;
}

static void udp_read(LumeAuReceiver* rx) {
    for (int i = 0; i < RX_BATCH && !atomic_load(&rx->quit); ++i) {
        struct sockaddr_storage from;
        struct iovec iov = {rx->dgram, sizeof rx->dgram};
        struct msghdr m;
        memset(&m, 0, sizeof m);
        m.msg_name = &from;
        m.msg_namelen = sizeof from;
        m.msg_iov = &iov;
        m.msg_iovlen = 1;
        ssize_t n = recvmsg(rx->fd, &m, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return; /* EAGAIN: drained */
        }
        pthread_mutex_lock(&rx->mu);
        rx->st.packets++;
        rx->st.bytes += (uint64_t)n;
        pthread_mutex_unlock(&rx->mu);
        if (m.msg_flags & MSG_TRUNC) {
            STAT_ADD(rx, rejected_oversize, 1);
            continue;
        }
        LumeAuHeader h;
        if (lume_au_header_decode(rx->dgram, (size_t)n, &h) != 0) {
            STAT_ADD(rx, rejected_malformed, 1);
            continue;
        }
        if (check_au(rx, &h) != 0) {
            continue;
        }
        if ((size_t)n - LUME_AU_HEADER_BYTES != lume_au_fragment_len(&h)) {
            STAT_ADD(rx, rejected_malformed, 1);
            continue;
        }
        bool used = on_fragment(rx, &h, rx->dgram + LUME_AU_HEADER_BYTES, (uint32_t)((size_t)n - LUME_AU_HEADER_BYTES));
        if (used && m.msg_namelen > 0 && m.msg_namelen <= sizeof rx->peer) {
            memcpy(&rx->peer, &from, m.msg_namelen); /* key-frame requests go to the live sender only */
            rx->peer_len = m.msg_namelen;
        }
    }
}

static void tcp_accept(LumeAuReceiver* rx) {
    int c = accept(rx->fd, NULL, NULL);
    if (c < 0) {
        return;
    }
    if (set_flags(c) != 0) {
        close(c);
        return;
    }
    int one = 1;
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); /* key requests go out at once */
#ifdef SO_NOSIGPIPE
    setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    close_conn(rx); /* the newest sender wins ... */
    rx->conn = c;
    rx->stream_last_us = 0; /* ... with its own stream_id, at once */
    STAT_ADD(rx, connections, 1);
}

/* Reads until the socket would block or one AU is complete. */
static void tcp_read(LumeAuReceiver* rx) {
    for (;;) {
        uint8_t* dst = rx->in_payload ? rx->tcp_buf + rx->pay_got : rx->hdr + rx->hdr_got;
        size_t want = rx->in_payload ? rx->cur.au_len - rx->pay_got : LUME_AU_HEADER_BYTES - rx->hdr_got;
        ssize_t n = recv(rx->conn, dst, want, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        }
        if (n <= 0) {
            close_conn(rx); /* peer closed, or a socket error */
            return;
        }
        if (!rx->in_payload) {
            rx->hdr_got += (size_t)n;
            if (rx->hdr_got < LUME_AU_HEADER_BYTES) {
                continue;
            }
            if (lume_au_header_decode(rx->hdr, LUME_AU_HEADER_BYTES, &rx->cur) != 0 || rx->cur.frag_count != 1) {
                STAT_ADD(rx, rejected_malformed, 1);
                close_conn(rx); /* a byte stream cannot be resynchronised */
                return;
            }
            if (check_au(rx, &rx->cur) != 0) {
                close_conn(rx);
                return;
            }
            rx->in_payload = true;
            rx->pay_got = 0;
            continue;
        }
        rx->pay_got += (size_t)n;
        if (rx->pay_got < rx->cur.au_len) {
            continue;
        }
        pthread_mutex_lock(&rx->mu);
        rx->st.packets++;
        rx->st.bytes += LUME_AU_HEADER_BYTES + (uint64_t)rx->cur.au_len;
        pthread_mutex_unlock(&rx->mu);
        rx->in_payload = false;
        rx->hdr_got = 0;
        on_fragment(rx, &rx->cur, rx->tcp_buf, rx->cur.au_len);
        return; /* let the poll loop see stop and key requests between AUs */
    }
}

static void send_key_request(LumeAuReceiver* rx) {
    pthread_mutex_lock(&rx->mu);
    bool pending = rx->req_pending;
    uint32_t reason = rx->req_reason, attempt = rx->req_attempt;
    uint64_t gen = rx->req_gen;
    pthread_mutex_unlock(&rx->mu);
    bool udp = rx->transport == LUME_AU_TRANSPORT_UDP;
    if (!pending || (udp ? rx->peer_len == 0 : rx->conn < 0)) {
        return; /* kept until a sender shows up */
    }
    LumeAuHeader h;
    memset(&h, 0, sizeof h);
    h.type = LUME_AU_PKT_KEY_REQUEST;
    h.tile_id = rx->tile_id;
    h.stream_id = rx->stream_id;
    h.seq = rx->last_sender_seq;
    h.au_len = 8;
    h.frag_count = 1;
    uint8_t pkt[KEY_REQUEST_BYTES];
    lume_au_header_encode(&h, pkt);
    put32(pkt + LUME_AU_HEADER_BYTES, reason);
    put32(pkt + LUME_AU_HEADER_BYTES + 4, attempt);
    ssize_t n = udp ? sendto(rx->fd, pkt, sizeof pkt, SEND_FLAGS, (const struct sockaddr*)&rx->peer, rx->peer_len)
                    : send(rx->conn, pkt, sizeof pkt, SEND_FLAGS);
    if (!udp && n > 0 && (size_t)n != sizeof pkt) {
        close_conn(rx); /* a partial message would desynchronise the sender */
    }
    pthread_mutex_lock(&rx->mu);
    rx->st.key_requests_sent += (size_t)n == sizeof pkt;
    if (rx->req_gen == gen) {
        rx->req_pending = false; /* sent or dropped; the QoS controller retries on its own schedule */
    }
    pthread_mutex_unlock(&rx->mu);
}

static void* rx_main(void* arg) {
    LumeAuReceiver* rx = arg;
    while (!atomic_load(&rx->quit)) {
        struct pollfd p[3];
        memset(p, 0, sizeof p);
        nfds_t nfds = 2;
        int conn = rx->conn;
        p[0] = (struct pollfd){rx->wake[0], POLLIN, 0};
        p[1] = (struct pollfd){rx->fd, POLLIN, 0};
        if (conn >= 0) {
            p[2] = (struct pollfd){conn, POLLIN, 0};
            nfds = 3;
        }
        if (poll(p, nfds, -1) < 0) {
            if (errno != EINTR) {
                struct timespec nap = {0, 10000000L};
                nanosleep(&nap, NULL);
            }
            continue;
        }
        if (p[0].revents != 0) {
            uint8_t drain[64];
            while (read(rx->wake[0], drain, sizeof drain) > 0) {
            }
        }
        if (atomic_load(&rx->quit)) {
            break;
        }
        if (rx->transport == LUME_AU_TRANSPORT_UDP) {
            if (p[1].revents != 0) {
                udp_read(rx);
            }
        } else {
            if (nfds == 3 && p[2].revents != 0 && rx->conn == conn) {
                tcp_read(rx);
            }
            if (p[1].revents != 0) {
                tcp_accept(rx);
            }
        }
        send_key_request(rx);
    }
    return NULL;
}

void lume_au_receiver_destroy(LumeAuReceiver* rx) {
    if (rx == NULL) {
        return;
    }
    lume_au_receiver_stop(rx);
    close_conn(rx);
    if (rx->fd >= 0) {
        close(rx->fd);
    }
    for (int i = 0; i < 2; ++i) {
        if (rx->wake[i] >= 0) {
            close(rx->wake[i]);
        }
    }
    for (int i = 0; i < RX_SLOTS; ++i) {
        free(rx->slots[i].buf);
    }
    free(rx->tcp_buf);
    pthread_mutex_destroy(&rx->mu);
    free(rx);
}

int lume_au_receiver_create(const LumeAuReceiverConfig* cfg, LumeAuReceiver** out) {
    if (cfg == NULL || out == NULL ||
        (cfg->transport != LUME_AU_TRANSPORT_UDP && cfg->transport != LUME_AU_TRANSPORT_TCP) ||
        (cfg->codec != LUME_CODEC_H264 && cfg->codec != LUME_CODEC_H265) || cfg->max_au > LUME_AU_LIMIT_MAX_AU) {
        return -EINVAL;
    }
    *out = NULL;
    LumeAuReceiver* rx = calloc(1, sizeof *rx);
    if (rx == NULL) {
        return -ENOMEM;
    }
    rx->transport = cfg->transport;
    rx->tile_id = cfg->tile_id;
    rx->codec = cfg->codec;
    rx->max_au = cfg->max_au != 0 ? cfg->max_au : LUME_AU_DEFAULT_MAX_AU;
    rx->fd = rx->conn = rx->wake[0] = rx->wake[1] = -1;
    atomic_init(&rx->quit, false);
    pthread_mutex_init(&rx->mu, NULL);

    int rc = -ENOMEM;
    bool udp = cfg->transport == LUME_AU_TRANSPORT_UDP;
    for (int i = 0; udp && i < RX_SLOTS; ++i) {
        if ((rx->slots[i].buf = malloc(rx->max_au)) == NULL) {
            goto fail;
        }
    }
    if (!udp && (rx->tcp_buf = malloc(rx->max_au)) == NULL) {
        goto fail;
    }
    if (pipe(rx->wake) != 0) {
        rx->wake[0] = rx->wake[1] = -1;
        rc = -errno;
        goto fail;
    }
    if ((rc = set_flags(rx->wake[0])) != 0 || (rc = set_flags(rx->wake[1])) != 0) {
        goto fail;
    }

    char port[8];
    snprintf(port, sizeof port, "%u", (unsigned)cfg->port);
    struct addrinfo hints, *ai = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = udp ? SOCK_DGRAM : SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICHOST | AI_NUMERICSERV;
    if (getaddrinfo(cfg->bind_addr != NULL ? cfg->bind_addr : "127.0.0.1", port, &hints, &ai) != 0 || ai == NULL) {
        rc = -EINVAL;
        goto fail;
    }
    rx->fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (rx->fd < 0) {
        rc = -errno;
        freeaddrinfo(ai);
        goto fail;
    }
    int one = 1, rcvbuf = RX_RCVBUF;
    if (udp) {
        setsockopt(rx->fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf); /* best effort */
    } else {
        setsockopt(rx->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    }
    rc = bind(rx->fd, ai->ai_addr, ai->ai_addrlen) == 0 && (udp || listen(rx->fd, 4) == 0) ? 0 : -errno;
    freeaddrinfo(ai);
    if (rc != 0 || (rc = set_flags(rx->fd)) != 0) {
        goto fail;
    }
    struct sockaddr_storage local;
    socklen_t len = sizeof local;
    if (getsockname(rx->fd, (struct sockaddr*)&local, &len) != 0) {
        rc = -errno;
        goto fail;
    }
    rx->port = ntohs(local.ss_family == AF_INET6 ? ((struct sockaddr_in6*)&local)->sin6_port
                                                 : ((struct sockaddr_in*)&local)->sin_port);
    *out = rx;
    return 0;

fail:
    lume_au_receiver_destroy(rx);
    return rc;
}

uint16_t lume_au_receiver_port(const LumeAuReceiver* rx) {
    return rx != NULL ? rx->port : 0;
}

int lume_au_receiver_start(LumeAuReceiver* rx, LumeAuSinkFn sink, void* sink_ctx) {
    if (rx == NULL || sink == NULL) {
        return -EINVAL;
    }
    if (rx->running) {
        return -EALREADY;
    }
    rx->sink = sink;
    rx->sink_ctx = sink_ctx;
    atomic_store(&rx->quit, false);
    int rc = pthread_create(&rx->thread, NULL, rx_main, rx);
    if (rc != 0) {
        return -rc;
    }
    rx->running = true;
    return 0;
}

void lume_au_receiver_request_idr(void* p, uint32_t tile_id, uint32_t reason, uint32_t attempt) {
    LumeAuReceiver* rx = p;
    (void)tile_id; /* one receiver per tile: the packet carries rx->tile_id */
    if (rx == NULL) {
        return;
    }
    pthread_mutex_lock(&rx->mu);
    rx->req_pending = true;
    rx->req_reason = reason;
    rx->req_attempt = attempt;
    rx->req_gen++;
    rx->st.key_requests++;
    pthread_mutex_unlock(&rx->mu);
    wake(rx);
}

void lume_au_receiver_get_stats(LumeAuReceiver* rx, LumeAuReceiverStats* out) {
    if (rx == NULL || out == NULL) {
        return;
    }
    pthread_mutex_lock(&rx->mu);
    *out = rx->st;
    pthread_mutex_unlock(&rx->mu);
}

void lume_au_receiver_stop(LumeAuReceiver* rx) {
    if (rx == NULL || !rx->running) {
        return;
    }
    atomic_store(&rx->quit, true);
    wake(rx);
    pthread_join(rx->thread, NULL);
    rx->running = false;
}
