/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * lume-decode-worker: one isolated hardware-decode process per tile
 * (ADR-001 A1). Wire protocol: include/lume_rtc_wire.h.
 *
 *   main thread    AU channel: reassemble AUs, gate to IDR after loss/resume,
 *                  feed the decoder, retry IDR requests, answer CTRL
 *   output thread  decoder -> FRAME (+fd) to the renderer's ingress bridge
 *   release thread RELEASE from the bridge -> recycle decoder buffer
 *
 * There is deliberately no software decoder: when the hardware backend fails
 * the worker reports errors (and asks for an IDR) or exits so the supervisor
 * can restart it. `--backend null` exists for tests only.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "decode_backend.h"
#include "lume_annexb.h"
#include "lume_frame_ingress.h"
#include "lume_rtc_wire.h"

#define MAX_OUT 6u /* pool capacity (3) + frames in transit; beyond this, drop */
#define TS_RING 64u

typedef struct OutSlot {
    uint64_t seq;
    void* priv;
    bool used;
} OutSlot;

typedef struct Worker {
    const LumeDecBackend* be;
    void* dec;
    uint32_t tile;
    uint32_t codec;
    int au_fd;
    int frame_fd;
    atomic_bool quit;

    pthread_mutex_t mu; /* guards everything below */
    bool paused;
    bool gate;            /* discard AUs until the next IRAP */
    uint64_t min_out_seq; /* frames from AUs before the gate opened are stale */
    uint32_t idr_reason;
    uint32_t idr_attempt; /* 0 = no outstanding IDR request */
    uint64_t idr_deadline_us;
    OutSlot out[MAX_OUT];
    uint32_t outstanding;
    uint64_t ts_seq[TS_RING];
    uint64_t ts_val[TS_RING];
    LumeWireStats st;
} Worker;

typedef struct Reasm {
    uint8_t* buf;
    size_t cap;
    size_t have;
    uint32_t len;
    uint64_t seq;
    uint64_t ts;
    bool active;
    uint64_t expect_seq;
    bool have_expect;
} Reasm;

static void request_idr_locked(Worker* w) {
    LumeWireIdrRequest m;
    memset(&m, 0, sizeof m);
    lume_wire_hdr(&m.h, LUME_WIRE_IDR_REQUEST, w->tile, 0);
    m.reason = w->idr_reason;
    m.attempt = ++w->idr_attempt;
    uint32_t wait_ms = (w->idr_attempt < LUME_WIRE_IDR_FAST_ATTEMPTS) ? LUME_WIRE_IDR_RETRY_MS
                                                                      : LUME_WIRE_IDR_SLOW_RETRY_MS;
    w->idr_deadline_us = lume_wire_now_us() + (uint64_t)wait_ms * 1000u;
    w->st.idr_requests++;
    (void)lume_wire_send(w->au_fd, &m, sizeof m, -1); /* best effort; retried on deadline */
}

/* Starts an IDR outage unless one is already being retried. Never while
 * hidden: a paused tile sends nothing upstream. */
static void close_gate_locked(Worker* w, uint32_t reason) {
    if (w->paused) {
        return;
    }
    w->gate = true;
    if (w->idr_attempt == 0) {
        w->idr_reason = reason;
        request_idr_locked(w);
    }
}

static void malformed(Worker* w) {
    pthread_mutex_lock(&w->mu);
    w->st.aus_malformed++;
    pthread_mutex_unlock(&w->mu);
}

static void on_au(Worker* w, Reasm* r, const uint8_t* au, size_t len, uint64_t seq, uint64_t ts) {
    if (r->have_expect && seq < r->expect_seq) {
        /* seq is strictly increasing on the channel. A repeated or backwards
         * one would alias a frame still in flight (RELEASE matches by seq) and
         * could pull min_out_seq back, so it never reaches the decoder. */
        malformed(w);
        return;
    }
    bool key = lume_annexb_is_key(au, len, w->codec);
    bool gap = r->have_expect && seq != r->expect_seq;
    r->expect_seq = seq + 1;
    r->have_expect = true;

    pthread_mutex_lock(&w->mu);
    if (w->paused) {
        w->st.aus_while_paused++;
        pthread_mutex_unlock(&w->mu);
        return;
    }
    if (gap) {
        close_gate_locked(w, LUME_IDR_GAP);
    }
    if (w->gate) {
        if (!key) {
            w->st.aus_gated++;
            pthread_mutex_unlock(&w->mu);
            return;
        }
        w->gate = false;
        w->idr_attempt = 0;
        w->min_out_seq = seq;
    }
    w->ts_seq[seq % TS_RING] = seq;
    w->ts_val[seq % TS_RING] = ts;
    pthread_mutex_unlock(&w->mu);

    int rc = w->be->put_au(w->dec, au, len, seq);

    pthread_mutex_lock(&w->mu);
    if (rc == 0) {
        w->st.aus_decoded++;
    } else {
        w->st.decode_errors++;
        close_gate_locked(w, LUME_IDR_DECODE_ERROR);
    }
    pthread_mutex_unlock(&w->mu);
}

static void on_fragment(Worker* w, Reasm* r, const uint8_t* msg, size_t n) {
    const LumeWireAu* m = (const LumeWireAu*)(const void*)msg;
    size_t plen = n - sizeof *m;
    bool ok = n > sizeof *m && m->h.tile_id == w->tile && m->codec == w->codec && m->au_len > 0 &&
              m->au_len <= LUME_WIRE_MAX_AU && (uint64_t)m->frag_off + plen <= m->au_len;
    if (ok && (m->flags & LUME_AU_FLAG_FIRST)) {
        if (r->active) {
            malformed(w); /* previous AU never completed; the seq gap triggers an IDR */
        }
        r->active = false;
        ok = m->frag_off == 0;
        if (ok && r->cap < m->au_len) {
            uint8_t* nb = realloc(r->buf, m->au_len);
            ok = nb != NULL;
            if (ok) {
                r->buf = nb;
                r->cap = m->au_len;
            }
        }
        if (ok) {
            r->active = true;
            r->have = 0;
            r->len = m->au_len;
            r->seq = m->h.seq;
            r->ts = m->capture_ts_us;
        }
    } else if (ok) {
        ok = r->active && m->h.seq == r->seq && m->frag_off == r->have && m->au_len == r->len;
    }
    if (!ok) {
        r->active = false;
        malformed(w);
        return;
    }
    memcpy(r->buf + m->frag_off, msg + sizeof *m, plen);
    r->have += plen;
    if (m->flags & LUME_AU_FLAG_LAST) {
        r->active = false;
        if (r->have == r->len) {
            on_au(w, r, r->buf, r->len, r->seq, r->ts);
        } else {
            malformed(w);
        }
    }
}

static void on_ctrl(Worker* w, Reasm* r, const LumeWireCtrl* c) {
    pthread_mutex_lock(&w->mu);
    if (c->cmd == LUME_CTRL_PAUSE && !w->paused) {
        w->paused = true;
        w->gate = true;
        w->idr_attempt = 0;
        w->min_out_seq = UINT64_MAX; /* nothing decoded before the pause may surface later */
        r->active = false;
    } else if (c->cmd == LUME_CTRL_RESUME && w->paused) {
        w->paused = false;
        w->idr_attempt = 0;
        close_gate_locked(w, LUME_IDR_RESUME);
    } else if (c->cmd == LUME_CTRL_STATS) {
        LumeWireStats s = w->st;
        s.outstanding = w->outstanding;
        s.paused = w->paused ? 1u : 0u;
        lume_wire_hdr(&s.h, LUME_WIRE_STATS, w->tile, 0);
        snprintf(s.backend, sizeof s.backend, "%s", w->be->name);
        (void)lume_wire_send(w->au_fd, &s, sizeof s, -1);
    }
    pthread_mutex_unlock(&w->mu);
}

static void* output_main(void* arg) {
    Worker* w = arg;
    while (!atomic_load(&w->quit)) {
        LumeDecFrame f;
        memset(&f, 0, sizeof f);
        int r = w->be->get_frame(w->dec, &f, 20);
        if (r == 0) {
            continue;
        }
        if (r < 0) {
            pthread_mutex_lock(&w->mu);
            w->st.decode_errors++;
            close_gate_locked(w, LUME_IDR_DECODE_ERROR);
            pthread_mutex_unlock(&w->mu);
            continue;
        }
        uint64_t done = lume_wire_now_us();
        int slot = -1;
        pthread_mutex_lock(&w->mu);
        bool drop = w->paused || f.seq < w->min_out_seq;
        for (uint32_t i = 0; !drop && i < MAX_OUT; ++i) {
            if (w->out[i].used && w->out[i].seq == f.seq) {
                drop = true; /* decoder repeated a seq: it would alias that frame's RELEASE */
            } else if (!w->out[i].used && slot < 0) {
                slot = (int)i;
            }
        }
        drop = drop || slot < 0;
        if (!drop) {
            w->out[slot].seq = f.seq;
            w->out[slot].priv = f.priv;
            w->out[slot].used = true;
            w->outstanding++;
        } else {
            w->st.frames_dropped++;
        }
        uint64_t ts = (w->ts_seq[f.seq % TS_RING] == f.seq) ? w->ts_val[f.seq % TS_RING] : done;
        pthread_mutex_unlock(&w->mu);
        if (drop) {
            w->be->release(w->dec, f.priv);
            continue;
        }

        LumeWireFrame m;
        memset(&m, 0, sizeof m);
        lume_wire_hdr(&m.h, LUME_WIRE_FRAME, w->tile, f.seq);
        m.capture_ts_us = ts;
        m.decode_done_ts_us = done;
        m.modifier = f.modifier;
        m.width = f.width;
        m.height = f.height;
        m.stride[0] = f.stride[0];
        m.stride[1] = f.stride[1];
        m.offset[0] = f.offset[0];
        m.offset[1] = f.offset[1];
        m.format = f.format;
        m.handle_kind = f.handle_kind;
        int rc = lume_wire_send(w->frame_fd, &m, sizeof m, f.fd);

        /* The bridge may already have sent a RELEASE for this seq (a misbehaving
         * or racing peer), in which case release_main owns the buffer now. */
        bool mine = false;
        pthread_mutex_lock(&w->mu);
        if (rc == 0) {
            w->st.frames_sent++;
        } else {
            w->st.frames_dropped++;
            mine = w->out[slot].used && w->out[slot].priv == f.priv;
            if (mine) {
                w->out[slot].used = false;
                w->outstanding--;
            }
        }
        pthread_mutex_unlock(&w->mu);
        if (mine) {
            w->be->release(w->dec, f.priv);
        }
    }
    return NULL;
}

static void* release_main(void* arg) {
    Worker* w = arg;
    for (;;) {
        LumeWireRelease m;
        ssize_t n = lume_wire_recv(w->frame_fd, &m, sizeof m, NULL, 0);
        if (n == -EPROTO || n == -EMSGSIZE) {
            continue;
        }
        if (n <= 0) {
            break; /* bridge gone or shutting down */
        }
        if (n != (ssize_t)sizeof m || m.h.version != LUME_WIRE_VERSION || m.h.type != LUME_WIRE_RELEASE ||
            m.h.tile_id != w->tile) {
            continue;
        }
        void* priv = NULL;
        pthread_mutex_lock(&w->mu);
        for (uint32_t i = 0; i < MAX_OUT; ++i) {
            if (w->out[i].used && w->out[i].seq == m.h.seq) {
                priv = w->out[i].priv;
                w->out[i].used = false;
                w->outstanding--;
                break;
            }
        }
        pthread_mutex_unlock(&w->mu);
        if (priv != NULL) {
            w->be->release(w->dec, priv);
        }
    }
    return NULL;
}

static void run(Worker* w) {
    const size_t cap = sizeof(LumeWireAu) + LUME_WIRE_MAX_FRAG;
    uint8_t* msg = malloc(cap);
    Reasm r;
    memset(&r, 0, sizeof r);
    if (msg == NULL) {
        return;
    }

    pthread_mutex_lock(&w->mu);
    close_gate_locked(w, LUME_IDR_START); /* a (re)started worker needs an IDR */
    pthread_mutex_unlock(&w->mu);

    for (;;) {
        int timeout = -1;
        pthread_mutex_lock(&w->mu);
        if (w->gate && !w->paused && w->idr_attempt > 0) {
            uint64_t now = lume_wire_now_us();
            if (now >= w->idr_deadline_us) {
                request_idr_locked(w);
            }
            timeout = (int)((w->idr_deadline_us - now) / 1000u) + 1;
        }
        pthread_mutex_unlock(&w->mu);

        struct pollfd p = {w->au_fd, POLLIN, 0};
        int pr = poll(&p, 1, timeout);
        if (pr < 0 && errno != EINTR) {
            break;
        }
        if (pr <= 0) {
            continue;
        }
        ssize_t n = lume_wire_recv(w->au_fd, msg, cap, NULL, MSG_DONTWAIT);
        if (n == -EAGAIN) {
            continue;
        }
        if (n == -EPROTO || n == -EMSGSIZE) {
            malformed(w);
            continue;
        }
        if (n <= 0) {
            break; /* RTC side closed the channel: shut down */
        }
        const LumeWireHdr* h = (const LumeWireHdr*)(const void*)msg;
        if ((size_t)n < sizeof *h || h->version != LUME_WIRE_VERSION) {
            malformed(w);
        } else if (h->type == LUME_WIRE_AU) {
            on_fragment(w, &r, msg, (size_t)n);
        } else if (h->type == LUME_WIRE_CTRL && n == (ssize_t)sizeof(LumeWireCtrl)) {
            on_ctrl(w, &r, (const LumeWireCtrl*)(const void*)msg);
        } else {
            malformed(w);
        }
    }
    free(r.buf);
    free(msg);
}

static void usage(void) {
    fprintf(stderr,
            "usage: lume-decode-worker --backend rkmpp|null --codec h264|h265 --tile N\n"
            "                          [--au-fd 3] [--frame-fd 4]\n"
            "                          [--width W --height H --decode-us N]  (null backend)\n");
}

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    Worker w;
    memset(&w, 0, sizeof w);
    w.au_fd = 3;
    w.frame_fd = 4;
    w.gate = true;
    w.min_out_seq = UINT64_MAX;
    LumeDecOpts opts;
    memset(&opts, 0, sizeof opts);
    const char* backend = NULL;
    const char* codec = NULL;
    bool have_tile = false;

    for (int i = 1; i + 1 < argc; i += 2) {
        const char* k = argv[i];
        const char* v = argv[i + 1];
        unsigned long n = strtoul(v, NULL, 10);
        if (!strcmp(k, "--backend")) {
            backend = v;
        } else if (!strcmp(k, "--codec")) {
            codec = v;
        } else if (!strcmp(k, "--tile")) {
            w.tile = (uint32_t)n;
            have_tile = true;
        } else if (!strcmp(k, "--au-fd")) {
            w.au_fd = (int)n;
        } else if (!strcmp(k, "--frame-fd")) {
            w.frame_fd = (int)n;
        } else if (!strcmp(k, "--width")) {
            opts.width = (uint32_t)n;
        } else if (!strcmp(k, "--height")) {
            opts.height = (uint32_t)n;
        } else if (!strcmp(k, "--decode-us")) {
            opts.decode_us = (uint32_t)n;
        } else {
            usage();
            return 2;
        }
    }
    if (codec != NULL && !strcmp(codec, "h264")) {
        w.codec = LUME_CODEC_H264;
    } else if (codec != NULL && !strcmp(codec, "h265")) {
        w.codec = LUME_CODEC_H265;
    }
    if (backend != NULL && !strcmp(backend, "null")) {
        w.be = &lume_backend_null;
    }
#ifdef LUME_HAVE_RKMPP
    if (backend != NULL && !strcmp(backend, "rkmpp")) {
        w.be = &lume_backend_rkmpp;
    }
#endif
    if (w.be == NULL || w.codec == 0 || !have_tile || (argc % 2) != 1) {
        if (backend != NULL && w.be == NULL) {
            fprintf(stderr, "lume-decode-worker: backend '%s' not built into this binary\n", backend);
        }
        usage();
        return 2;
    }
    opts.codec = w.codec;
    snprintf(w.st.backend, sizeof w.st.backend, "%s", w.be->name);

    int rc = w.be->open(&opts, &w.dec);
    if (rc != 0) {
        fprintf(stderr, "lume-decode-worker: %s backend open failed: %s\n", w.be->name, strerror(-rc));
        return 1;
    }
    pthread_mutex_init(&w.mu, NULL);
    atomic_init(&w.quit, false);
    pthread_t out_thread, rel_thread;
    if (pthread_create(&out_thread, NULL, output_main, &w) != 0) {
        w.be->close(w.dec);
        return 1;
    }
    if (pthread_create(&rel_thread, NULL, release_main, &w) != 0) {
        atomic_store(&w.quit, true);
        pthread_join(out_thread, NULL);
        w.be->close(w.dec);
        return 1;
    }

    run(&w);

    atomic_store(&w.quit, true);
    pthread_join(out_thread, NULL);
    shutdown(w.frame_fd, SHUT_RDWR);
    pthread_join(rel_thread, NULL);
    for (uint32_t i = 0; i < MAX_OUT; ++i) {
        if (w.out[i].used) {
            w.be->release(w.dec, w.out[i].priv);
            w.out[i].used = false;
        }
    }
    w.be->close(w.dec);
    pthread_mutex_destroy(&w.mu);
    close(w.au_fd);
    close(w.frame_fd);
    return 0;
}
