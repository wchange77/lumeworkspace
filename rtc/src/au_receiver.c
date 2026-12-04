/* SPDX-License-Identifier: GPL-3.0-only */
/* LAU1 network AU receiver; format and semantics in lume_au_receiver.h. */

#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1 /* SO_NOSIGPIPE */
#endif
#include "au_wire.h"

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

#define RX_SLOTS 3       /* partial or complete UDP AUs held at once */
#define RX_BATCH 64      /* datagrams per wake-up before polling again */
#define RX_BATCH_US 2000u
#define RX_RCVBUF (1024 * 1024)
#define FRAG_WORDS (65536u / 64u) /* one bit per possible fragment */
/* Another stream_id may take over only after the current one has been
 * silent this long (or on a new TCP connection): a stray packet cannot. */
#define RX_STREAM_HOLD_US 500000u

#ifdef LUME_AU_RECEIVER_TEST_HOOK
/* Test-only seam (never defined in product builds): runs in on_fragment()
 * right after the visibility check has let a fragment through. */
void (*lume_au_receiver_test_hook)(LumeAuReceiver* rx, uint64_t seq);
#define TEST_HOOK(rx, seq)                              \
    do {                                                \
        if (lume_au_receiver_test_hook != NULL) {       \
            lume_au_receiver_test_hook((rx), (seq));    \
        }                                               \
    } while (0)
#else
#define TEST_HOOK(rx, seq) ((void)0)
#endif

/* ---- receiver ------------------------------------------------------------------ */

typedef struct RxSlot {
    bool used;
    uint8_t codec;
    uint64_t seq; /* sender seq */
    uint32_t au_len;
    uint16_t frag_count;
    uint16_t frag_size;
    uint32_t got;
    uint64_t capture_us;
    uint64_t complete_us;
    uint64_t due_us;
    bool waited;
    uint8_t* buf; /* max_au bytes */
    uint64_t bits[FRAG_WORDS];
} RxSlot;

struct LumeAuReceiver {
    LumeAuTransport transport;
    uint32_t tile_id;
    uint32_t codec;
    bool codec_any;
    LumeAuCodecFn on_codec;
    void* on_codec_ctx;
    uint32_t max_au;
    uint16_t port;
    int fd;      /* UDP socket or TCP listener */
    int conn;    /* TCP: the current connection, or -1 */
    int wake[2]; /* self-pipe: stop and key requests */
    pthread_t thread;
    bool running;
    atomic_bool quit;
    atomic_int visibility;
    /* Bumped by every hide, after visibility is stored: reassembly begun
     * before it never completes after the wake. */
    atomic_uint hide_gen;
    LumeAuSinkFn sink;
    void* sink_ctx;

    /* Receive thread only. */
    struct sockaddr_storage peer;
    socklen_t peer_len;
    unsigned seen_hide_gen; /* hide_gen whose discard has been done */
    bool resync;            /* hidden since the last AU: the next one starts a fresh floor */
    bool have_stream;
    uint32_t stream_id;
    uint64_t stream_last_us;  /* last packet of the current stream (0: may be replaced now) */
    uint64_t stream_floor;    /* sender seqs below the stream's first one are late */
    bool have_stream_last;    /* an AU of the current stream was delivered */
    uint64_t last_sender_seq; /* its sender seq; echoed in key-frame requests */
    bool have_last;
    uint64_t last_seq; /* last delivered seq: dense, our own numbering */
    uint64_t prev_capture_us, prev_complete_us;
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
    LumeAuPacingStats pacing;
    bool req_pending;
    uint32_t req_reason, req_attempt;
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
static void reset_estimator(LumeAuReceiver* rx) {
    rx->prev_capture_us = rx->prev_complete_us = 0;
    pthread_mutex_lock(&rx->mu);
    rx->pacing.interval_us = rx->pacing.jitter_us = rx->pacing.target_wait_us = 0;
    pthread_mutex_unlock(&rx->mu);
}

static bool stream_accept(LumeAuReceiver* rx, const LumeAuHeader* h,
                          const struct sockaddr_storage* from, socklen_t len, uint64_t now) {
    bool same_peer = from == NULL || (len == rx->peer_len && memcmp(from, &rx->peer, len) == 0);
    if (rx->have_stream && h->stream_id == rx->stream_id && same_peer) {
        return true;
    }
    if (rx->have_stream && now - rx->stream_last_us < RX_STREAM_HOLD_US) {
        return false;
    }
    abandon_slots_below(rx, 0, true);
    reset_estimator(rx);
    rx->have_stream = true;
    rx->stream_id = h->stream_id;
    rx->stream_last_us = now;
    rx->stream_floor = h->seq;
    rx->have_stream_last = false;
    rx->last_sender_seq = 0;
    if (rx->codec_any) {
        rx->codec = 0;
    }
    if (from != NULL) {
        rx->peer = *from;
        rx->peer_len = len;
    }
    STAT_ADD(rx, streams, 1);
    return true;
}

static uint64_t gap_budget(const LumeAuReceiver* rx) {
    bool peripheral = atomic_load(&rx->visibility) == LUME_TILE_PERIPHERAL;
    uint64_t floor = peripheral ? 8000u : 4000u;
    uint64_t cap = peripheral ? 40000u : 20000u;
    uint64_t target = floor + 2u * rx->pacing.jitter_us;
    return target < cap ? target : cap;
}

static void record_pacing(LumeAuReceiver* rx, uint64_t capture_us, uint64_t complete_us, uint64_t now) {
    pthread_mutex_lock(&rx->mu);
    if (rx->prev_complete_us != 0 && complete_us > rx->prev_complete_us) {
        uint64_t elapsed = complete_us - rx->prev_complete_us;
        uint64_t* interval = &rx->pacing.interval_us;
        *interval = *interval == 0 ? elapsed : *interval - *interval / 8u + elapsed / 8u;
        if (rx->prev_capture_us != 0 && capture_us > rx->prev_capture_us) {
            uint64_t sent = capture_us - rx->prev_capture_us;
            uint64_t variation = sent > elapsed ? sent - elapsed : elapsed - sent;
            if (sent <= 250000u && elapsed <= 250000u) {
                uint64_t* jitter = &rx->pacing.jitter_us;
                *jitter = (7u * *jitter + variation) / 8u;
            }
        }
    }
    rx->prev_capture_us = capture_us;
    rx->prev_complete_us = complete_us;
    rx->pacing.target_wait_us = rx->transport == LUME_AU_TRANSPORT_UDP ? gap_budget(rx) : 0;
    if (now - complete_us > rx->pacing.wait_max_us) {
        rx->pacing.wait_max_us = now - complete_us;
    }
    pthread_mutex_unlock(&rx->mu);
}

static void deliver(LumeAuReceiver* rx, const LumeAuHeader* h, const uint8_t* au, uint64_t complete_us) {
    if (rx->codec_any && h->codec != rx->codec) {
        if (rx->on_codec != NULL && rx->on_codec(rx->on_codec_ctx, h->codec) != 0) {
            rx->codec = 0;
            STAT_ADD(rx, rejected_mismatch, 1);
            if (rx->transport == LUME_AU_TRANSPORT_TCP) {
                close_conn(rx);
            }
            return;
        }
        rx->codec = h->codec;
        rx->have_stream_last = false;
    }
    /* Our own dense numbering, never the sender's: the decoder turns seq into
     * a nanosecond timestamp, so it must stay small whatever the sender does.
     * +1 for the next AU of the stream; +2 after a gap or a new stream, so the
     * ingress gates to the next IRAP. */
    uint64_t sender_seq = h->seq;
    bool consecutive = rx->have_stream_last && sender_seq - rx->last_sender_seq == 1u;
    uint64_t seq = rx->have_last ? rx->last_seq + (consecutive ? 1u : 2u) : 1u;
    rx->have_last = true;
    rx->last_seq = seq;
    rx->have_stream_last = true;
    rx->last_sender_seq = sender_seq;
    abandon_slots_below(rx, sender_seq, false); /* overtaken: the ingress will see the gap */
    record_pacing(rx, h->capture_ts_us, complete_us, mono_us());
    int rc = rx->sink(rx->sink_ctx, seq, complete_us, au, h->au_len);
    pthread_mutex_lock(&rx->mu);
    rx->st.aus_delivered++;
    rx->st.aus_sink_refused += rc != 0;
    pthread_mutex_unlock(&rx->mu);
}

/* Drops everything in reassembly if a hide happened since the last call. */
static void discard_paused_slots(LumeAuReceiver* rx) {
    unsigned g = atomic_load(&rx->hide_gen);
    if (g != rx->seen_hide_gen) {
        rx->seen_hide_gen = g;
        abandon_slots_below(rx, 0, true);
        reset_estimator(rx);
        rx->resync = true;
    }
}

static void count_hidden(LumeAuReceiver* rx, uint64_t now) {
    rx->stream_last_us = now;
    pthread_mutex_lock(&rx->mu);
    rx->pacing.packets_hidden++;
    pthread_mutex_unlock(&rx->mu);
}

/* Deliver contiguous AUs immediately. A complete AU beyond a hole waits for
 * the gap budget unless the bounded window is full. */
static uint64_t drain_udp(LumeAuReceiver* rx, bool pressure) {
    while (!atomic_load(&rx->quit)) {
        discard_paused_slots(rx); /* every round: a hide + wake can land in the sink */
        if (atomic_load(&rx->visibility) == LUME_TILE_HIDDEN) {
            abandon_slots_below(rx, 0, true); /* nothing pre-hide may wait for the wake */
            break;
        }
        RxSlot* next = NULL;
        uint64_t earliest = UINT64_MAX;
        uint64_t budget = gap_budget(rx);
        for (int i = 0; i < RX_SLOTS; ++i) {
            RxSlot* s = &rx->slots[i];
            if (s->used && s->got == s->frag_count) {
                if (next == NULL || s->seq < next->seq) {
                    next = s;
                }
                uint64_t tier_due = s->complete_us + budget;
                uint64_t due = s->due_us < tier_due ? s->due_us : tier_due;
                if (due < earliest) {
                    earliest = due;
                }
            }
        }
        if (next == NULL) {
            break;
        }
        bool gap = rx->have_stream_last ? next->seq - rx->last_sender_seq != 1u : next->seq != rx->stream_floor;
        uint64_t now = mono_us();
        if (gap && !pressure && now < earliest) {
            return earliest;
        }
        pthread_mutex_lock(&rx->mu);
        rx->pacing.expired_gaps += gap;
        rx->pacing.reordered_aus += !gap && next->waited;
        pthread_mutex_unlock(&rx->mu);
        next->used = false;
        LumeAuHeader h = {.codec = next->codec, .seq = next->seq, .capture_ts_us = next->capture_us, .au_len = next->au_len};
        deliver(rx, &h, next->buf, next->complete_us);
        pressure = false; /* one AU freed enough space for the incoming one */
    }
    return UINT64_MAX;
}

/* One valid fragment (UDP) or whole AU (TCP) for this tile, within max_au. */
static void on_fragment(LumeAuReceiver* rx, const LumeAuHeader* h, const uint8_t* p, uint32_t n,
                        const struct sockaddr_storage* from, socklen_t from_len) {
    discard_paused_slots(rx);
    unsigned gen = rx->seen_hide_gen; /* read before the visibility check below */
    uint64_t now = mono_us();
    if (!stream_accept(rx, h, from, from_len, now)) {
        STAT_ADD(rx, rejected_mismatch, 1);
        return;
    }
    if (atomic_load(&rx->visibility) == LUME_TILE_HIDDEN) {
        count_hidden(rx, now);
        return;
    }
    TEST_HOOK(rx, h->seq);
    if (rx->resync) {
        /* First AU after a wake: the ingress gates to the next IRAP anyway, so
         * do not hold it for the gap budget against the pre-hide seqs. */
        rx->resync = false;
        rx->have_stream_last = false;
        rx->stream_floor = h->seq;
    }
    /* Late: in sender seq space, within this stream. */
    if (h->seq < rx->stream_floor || (rx->have_stream_last && h->seq <= rx->last_sender_seq)) {
        STAT_ADD(rx, late_packets, 1);
        return;
    }
    if (rx->transport == LUME_AU_TRANSPORT_TCP) {
        rx->stream_last_us = now;
        deliver(rx, h, p, now);
        return;
    }
    RxSlot* s = NULL;
    for (int i = 0; i < RX_SLOTS && s == NULL; ++i) {
        if (rx->slots[i].used && rx->slots[i].seq == h->seq) {
            s = &rx->slots[i];
        }
    }
    if (s != NULL &&
        (s->codec != h->codec || s->au_len != h->au_len || s->frag_count != h->frag_count ||
         s->frag_size != h->frag_size)) {
        STAT_ADD(rx, rejected_malformed, 1); /* disagrees with the AU's earlier fragments */
        return;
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
            drain_udp(rx, true);
            if (rx->seen_hide_gen != gen || atomic_load(&rx->visibility) == LUME_TILE_HIDDEN) {
                count_hidden(rx, now); /* a hide landed after the check above: pre-hide */
                return;
            }
            if (rx->have_stream_last && h->seq <= rx->last_sender_seq) {
                STAT_ADD(rx, late_packets, 1);
                return;
            }
            for (int i = 0; i < RX_SLOTS && s == NULL; ++i) {
                if (!rx->slots[i].used) {
                    s = &rx->slots[i];
                }
            }
            if (s == NULL && h->seq < oldest->seq) {
                STAT_ADD(rx, late_packets, 1); /* older than everything in progress */
                return;
            }
            if (s == NULL) {
                s = oldest;
                STAT_ADD(rx, aus_incomplete, 1);
            }
        }
        s->used = true;
        s->codec = h->codec;
        s->seq = h->seq;
        s->au_len = h->au_len;
        s->frag_count = h->frag_count;
        s->frag_size = h->frag_size;
        s->capture_us = h->capture_ts_us;
        s->got = 0;
        memset(s->bits, 0, ((h->frag_count + 63u) / 64u) * sizeof s->bits[0]);
    }
    uint64_t bit = 1ull << (h->frag_index % 64u);
    if (s->bits[h->frag_index / 64u] & bit) {
        STAT_ADD(rx, duplicate_packets, 1);
        return;
    }
    s->bits[h->frag_index / 64u] |= bit;
    memcpy(s->buf + (size_t)h->frag_index * s->frag_size, p, n);
    rx->stream_last_us = now;
    if (++s->got == s->frag_count) {
        s->complete_us = now;
        s->due_us = now + gap_budget(rx);
        s->waited = h->seq != (rx->have_stream_last ? rx->last_sender_seq + 1u : rx->stream_floor);
        drain_udp(rx, false);
    }
}

/* Common checks after the header parsed. 0 = accept. */
static int check_au(LumeAuReceiver* rx, const LumeAuHeader* h) {
    if (h->type != LUME_AU_PKT_AU) {
        STAT_ADD(rx, rejected_malformed, 1);
        return -1;
    }
    if (h->tile_id != rx->tile_id || (!rx->codec_any && h->codec != rx->codec)) {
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
    uint64_t end = mono_us() + RX_BATCH_US;
    for (int i = 0; i < RX_BATCH && !atomic_load(&rx->quit) && (i == 0 || mono_us() < end); ++i) {
        struct sockaddr_storage from = {0};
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
        if (m.msg_namelen > 0 && m.msg_namelen <= sizeof from) {
            on_fragment(rx, &h, rx->dgram + LUME_AU_HEADER_BYTES, lume_au_fragment_len(&h), &from, m.msg_namelen);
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
    rx->have_stream = rx->have_stream_last = false;
    rx->last_sender_seq = 0;
    rx->stream_id = 0;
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
        on_fragment(rx, &rx->cur, rx->tcp_buf, rx->cur.au_len, NULL, 0);
        return; /* let the poll loop see stop and key requests between AUs */
    }
}

static void send_key_request(LumeAuReceiver* rx) {
    pthread_mutex_lock(&rx->mu);
    bool udp = rx->transport == LUME_AU_TRANSPORT_UDP;
    if (!rx->req_pending || (udp ? rx->peer_len == 0 : rx->conn < 0)) {
        pthread_mutex_unlock(&rx->mu);
        return; /* kept until a sender shows up */
    }
    LumeAuKeyRequest req = {rx->tile_id, rx->stream_id, rx->last_sender_seq, rx->req_reason, rx->req_attempt};
    uint8_t pkt[KEY_REQUEST_BYTES];
    lume_au_key_request_encode(&req, pkt);
    ssize_t n = udp ? sendto(rx->fd, pkt, sizeof pkt, SEND_FLAGS, (const struct sockaddr*)&rx->peer, rx->peer_len)
                    : send(rx->conn, pkt, sizeof pkt, SEND_FLAGS);
    rx->st.key_requests_sent += (size_t)n == sizeof pkt;
    rx->req_pending = false; /* sent or dropped; QoS retries */
    pthread_mutex_unlock(&rx->mu);
    if (!udp && n > 0 && (size_t)n != sizeof pkt) {
        close_conn(rx); /* a partial message would desynchronise the sender */
    }
}

static void* rx_main(void* arg) {
    LumeAuReceiver* rx = arg;
    while (!atomic_load(&rx->quit)) {
        uint64_t due = rx->transport == LUME_AU_TRANSPORT_UDP ? drain_udp(rx, false) : UINT64_MAX;
        uint64_t now = mono_us();
        int wait_ms = due == UINT64_MAX ? -1 : due <= now ? 0 : (int)((due - now + 999u) / 1000u);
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
        if (poll(p, nfds, wait_ms) < 0) {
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
        (cfg->codec != LUME_CODEC_H264 && cfg->codec != LUME_CODEC_H265 && cfg->codec != LUME_CODEC_ANY) ||
        cfg->max_au > LUME_AU_LIMIT_MAX_AU) {
        return -EINVAL;
    }
    *out = NULL;
    LumeAuReceiver* rx = calloc(1, sizeof *rx);
    if (rx == NULL) {
        return -ENOMEM;
    }
    rx->transport = cfg->transport;
    rx->tile_id = cfg->tile_id;
    rx->codec_any = cfg->codec == LUME_CODEC_ANY;
    rx->codec = rx->codec_any ? 0u : cfg->codec;
    rx->max_au = cfg->max_au != 0 ? cfg->max_au : LUME_AU_DEFAULT_MAX_AU;
    rx->fd = rx->conn = rx->wake[0] = rx->wake[1] = -1;
    atomic_init(&rx->quit, false);
    atomic_init(&rx->visibility, LUME_TILE_FOCUS);
    atomic_init(&rx->hide_gen, 0u);
    int err = pthread_mutex_init(&rx->mu, NULL);
    if (err != 0) {
        free(rx);
        return -err;
    }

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

void lume_au_receiver_set_codec_cb(LumeAuReceiver* rx, LumeAuCodecFn cb, void* ctx) {
    if (rx != NULL && !rx->running) {
        rx->on_codec = cb;
        rx->on_codec_ctx = ctx;
    }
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
    if (atomic_load(&rx->visibility) == LUME_TILE_HIDDEN) {
        pthread_mutex_unlock(&rx->mu);
        return;
    }
    rx->req_pending = true;
    rx->req_reason = reason;
    rx->req_attempt = attempt;
    rx->st.key_requests++;
    pthread_mutex_unlock(&rx->mu);
    wake(rx);
}

void lume_au_receiver_set_visibility(void* ctx, LumeTileVisibility v) {
    LumeAuReceiver* rx = ctx;
    if (rx == NULL || (v != LUME_TILE_HIDDEN && v != LUME_TILE_PERIPHERAL && v != LUME_TILE_FOCUS)) {
        return;
    }
    pthread_mutex_lock(&rx->mu);
    atomic_store(&rx->visibility, (int)v);
    if (v == LUME_TILE_HIDDEN) {
        rx->req_pending = false;
        /* After the store above: whoever sees the new generation sees HIDDEN
         * (or a later wake). */
        atomic_fetch_add(&rx->hide_gen, 1u);
    }
    pthread_mutex_unlock(&rx->mu);
    wake(rx);
}

void lume_au_receiver_get_pacing_stats(LumeAuReceiver* rx, LumeAuPacingStats* out) {
    if (rx != NULL && out != NULL) {
        pthread_mutex_lock(&rx->mu);
        *out = rx->pacing;
        pthread_mutex_unlock(&rx->mu);
    }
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
