/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * lume-rtc-selftest: offline end-to-end harness and benchmark for the rtc/
 * receive path (Linux).
 *
 *   Annex-B file or synthetic stream
 *     --AU channel--> lume-decode-worker (one process per tile)
 *     --frame channel--> ingress bridge --> FrameIngress pool (3 slots)
 *     --> simulated renderer: consume at vsync, hold for GPU scanout, release
 *
 * A feeder thread per tile stands in for MiniRTC plus the remote encoder: it
 * paces AUs at the stream frame rate, answers IDR requests by jumping to the
 * next key AU after --idr-delay-ms, and sends nothing while the tile is hidden.
 *
 * Correctness invariants (leaks, pool bound, zero traffic while hidden,
 * recovery after every resume) are always enforced. Performance gates
 * (decode + handoff p99, resume latency, hardware decode only) are enforced
 * with --gates, meant for the target box.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "lume_annexb.h"
#include "lume_frame_ingress.h"
#include "lume_hist.h"
#include "lume_ingress_bridge.h"
#include "lume_rtc_wire.h"
#include "lume_tile_qos.h"

extern char** environ;

#define MAX_TILES 4
#define FOCUS_READY_P99_US 10000u /* decode + handoff gate, ADR-001 */
#define RESUME_MAX_US 150000u     /* hidden -> visible gate, ADR-001 A3 */
#define RESUME_GIVE_UP_US 1000000u

typedef struct TileCfg {
    uint32_t fps, width, height;
    uint32_t vis_ms, hid_ms; /* 0/0 = always visible; else cycles visible/hidden */
    bool focus;              /* focus-class stream (else peripheral) */
} TileCfg;

typedef struct Opts {
    const char* worker;
    const char* backend;
    const char* codec_name;
    uint32_t codec;
    const char* scenario;
    const char* focus_file;
    const char* periph_file;
    const char* json;
    uint32_t duration_s;
    uint32_t idr_delay_ms;
    uint32_t decode_us;
    uint32_t vsync_hz;
    uint32_t drop_every; /* simulate network loss: skip every Nth AU */
    bool gates;
    int verify; /* -1 = scenario default */
    TileCfg tiles[MAX_TILES];
    int n_tiles;
} Opts;

typedef struct Tile {
    uint32_t id;
    TileCfg cfg;
    uint8_t* data;
    size_t len;
    LumeAu* aus;
    long n_aus;
    long* keys;
    long n_keys;

    int au_fd;
    pid_t pid;
    LumeFramePool* pool;
    LumeIngressBridge* bridge;
    pthread_t feeder;
    bool feeder_started;

    pthread_mutex_t mu; /* visible/stop: renderer writes, feeder reads */
    pthread_cond_t cv;
    bool visible;
    bool stop;

    /* feeder thread only (read after join) */
    uint64_t aus_sent, aus_eagain, aus_lost, bytes_sent, idr_seen;
    uint64_t aus_fragmented; /* sent AUs larger than LUME_WIRE_MAX_FRAG */

    /* renderer (main thread) only */
    bool shown;
    LumeFrameToken cur, prev;
    uint64_t displayed, verify_n, verify_fail;
    uint32_t max_in_flight;
    bool resuming;
    uint64_t resume_t0;
    uint32_t resumes, resume_misses;
    LumeHist dec, disp, resume;
    uint64_t last_ticks;

    /* teardown results */
    LumeWireStats ws;
    bool ws_ok;
    int wstatus;
    LumeFramePoolStats ps;
    LumeIngressBridgeStats bs;
    int bridge_rc;
} Tile;

static Opts g;

static uint64_t sat_sub(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }

static void sleep_until_us(uint64_t t) {
    struct timespec ts = {(time_t)(t / 1000000u), (long)(t % 1000000u) * 1000L};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
    }
}

/* ---- streams --------------------------------------------------------------- */

/* Structurally valid Annex-B (parameter sets + IDR every gop, two slices per
 * picture) with filler payload: enough for the splitter, the worker's IDR gate
 * and the null backend, not for a real decoder. Each IDR is ~180 KB, larger
 * than LUME_WIRE_MAX_FRAG, so every run exercises fragment reassembly. */
#define SYNTH_KEY_SLICE 90000u
_Static_assert(2u * SYNTH_KEY_SLICE > LUME_WIRE_MAX_FRAG, "synthetic IDR must span several fragments");
static uint8_t* synth_stream(uint32_t codec, uint32_t frames, uint32_t gop, size_t* out_len) {
    static const uint8_t sc[4] = {0, 0, 0, 1};
    static const uint8_t h264_ps[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0xAC, 0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80};
    static const uint8_t h265_ps[] = {0, 0, 0, 1, 0x40, 0x01, 0x0C, 0x01, 0, 0, 0, 1, 0x42, 0x01, 0x01,
                                      0x01, 0x60, 0, 0, 0, 1, 0x44, 0x01, 0xC1, 0x72};
    size_t cap = (size_t)frames * (2u * (SYNTH_KEY_SLICE + 7u) + 64u);
    uint8_t* b = malloc(cap);
    size_t n = 0;
    if (b == NULL) {
        return NULL;
    }
    for (uint32_t i = 0; i < frames; ++i) {
        bool key = (i % gop) == 0;
        size_t slice = key ? SYNTH_KEY_SLICE : 4500u + (i % 7u) * 250u;
        if (key) {
            const uint8_t* ps = codec == LUME_CODEC_H265 ? h265_ps : h264_ps;
            size_t ps_len = codec == LUME_CODEC_H265 ? sizeof h265_ps : sizeof h264_ps;
            memcpy(b + n, ps, ps_len);
            n += ps_len;
        }
        for (int s = 0; s < 2; ++s) {
            memcpy(b + n, sc, 4);
            n += 4;
            if (codec == LUME_CODEC_H265) {
                b[n++] = key ? 0x26 : 0x02; /* IDR_W_RADL : TRAIL_R */
                b[n++] = 0x01;
                b[n++] = s == 0 ? 0xAF : 0x2F; /* first_slice_segment_in_pic_flag */
            } else {
                b[n++] = key ? 0x65 : 0x41;
                b[n++] = s == 0 ? 0x88 : 0x3C; /* first_mb_in_slice == 0 : != 0 */
            }
            memset(b + n, 0x5A, slice);
            n += slice;
        }
    }
    *out_len = n;
    return b;
}

static uint8_t* load_file(const char* path, size_t* out_len) {
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    uint8_t* buf = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long sz = ftell(f);
        if (sz > 0 && fseek(f, 0, SEEK_SET) == 0 && (buf = malloc((size_t)sz)) != NULL) {
            if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
                free(buf);
                buf = NULL;
            } else {
                *out_len = (size_t)sz;
            }
        }
    }
    fclose(f);
    return buf;
}

static bool prepare_stream(Tile* t) {
    const char* file = t->cfg.focus ? g.focus_file : g.periph_file;
    if (file != NULL) {
        t->data = load_file(file, &t->len);
        if (t->data == NULL) {
            fprintf(stderr, "selftest: cannot read %s\n", file);
            return false;
        }
    } else {
        t->data = synth_stream(g.codec, t->cfg.fps * 2u, t->cfg.fps, &t->len);
    }
    t->n_aus = t->data ? lume_annexb_split(t->data, t->len, g.codec, &t->aus) : -1;
    if (t->n_aus <= 0) {
        fprintf(stderr, "selftest: tile %u: no access units\n", t->id);
        return false;
    }
    t->keys = malloc((size_t)t->n_aus * sizeof *t->keys);
    if (t->keys == NULL) {
        return false;
    }
    for (long i = 0; i < t->n_aus; ++i) {
        if (t->aus[i].key) {
            t->keys[t->n_keys++] = i;
        }
    }
    if (t->n_keys == 0 || !t->aus[0].key) {
        fprintf(stderr, "selftest: tile %u: stream must start with an IDR/IRAP access unit\n", t->id);
        return false;
    }
    return true;
}

static long next_key(const Tile* t, long pos) {
    for (long i = 0; i < t->n_keys; ++i) {
        if (t->keys[i] >= pos) {
            return t->keys[i];
        }
    }
    return t->keys[0]; /* wrap */
}

/* ---- processes ------------------------------------------------------------- */

static bool spawn_tile(Tile* t) {
    int au[2], fr[2];
    if (lume_wire_socketpair(au) != 0) {
        return false;
    }
    if (lume_wire_socketpair(fr) != 0) {
        close(au[0]);
        close(au[1]);
        return false;
    }
    /* Move the child ends above 10 so dup2 onto 3/4 always clears CLOEXEC. */
    int c_au = fcntl(au[1], F_DUPFD_CLOEXEC, 10);
    int c_fr = fcntl(fr[1], F_DUPFD_CLOEXEC, 10);
    close(au[1]);
    close(fr[1]);

    char tile[16], w[16], h[16], dus[16];
    snprintf(tile, sizeof tile, "%u", t->id);
    snprintf(w, sizeof w, "%u", t->cfg.width);
    snprintf(h, sizeof h, "%u", t->cfg.height);
    snprintf(dus, sizeof dus, "%u", g.decode_us);
    char* argv[] = {(char*)g.worker, "--backend", (char*)g.backend, "--codec", (char*)g.codec_name,
                    "--tile", tile, "--width", w, "--height", h, "--decode-us", dus, NULL};
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, c_au, 3);
    posix_spawn_file_actions_adddup2(&fa, c_fr, 4);
    int rc = (c_au < 0 || c_fr < 0) ? EBADF : posix_spawn(&t->pid, g.worker, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (c_au >= 0) {
        close(c_au);
    }
    if (c_fr >= 0) {
        close(c_fr);
    }
    if (rc != 0) {
        fprintf(stderr, "selftest: cannot start %s: %s\n", g.worker, strerror(rc));
        close(au[0]);
        close(fr[0]);
        t->pid = 0;
        return false;
    }
    t->au_fd = au[0];
    if (lume_frame_pool_create(t->id, LUME_FRAME_POOL_MAX_IN_FLIGHT, &t->pool) != LUME_POOL_OK ||
        lume_ingress_bridge_start(t->pool, t->id, fr[0], &t->bridge) != 0) {
        close(fr[0]);
        return false;
    }
    return true;
}

static void send_ctrl(Tile* t, uint32_t cmd, uint32_t arg) {
    LumeWireCtrl c;
    memset(&c, 0, sizeof c);
    lume_wire_hdr(&c.h, LUME_WIRE_CTRL, t->id, 0);
    c.cmd = cmd;
    c.arg = arg;
    /* Control must not be lost; the feeder may wait briefly here. */
    for (int i = 0; i < 100 && lume_wire_send(t->au_fd, &c, sizeof c, -1) == -EAGAIN; ++i) {
        usleep(1000);
    }
}

/* ---- feeder: MiniRTC + remote encoder stand-in ------------------------------ */

static void* feeder_main(void* arg) {
    Tile* t = arg;
    const uint64_t period = 1000000u / t->cfg.fps;
    uint64_t seq = 1, next = lume_wire_now_us();
    long pos = 0;
    bool was_visible = true, idr_pending = false, hold_until_idr = false;
    uint64_t idr_ready = 0;

    for (;;) {
        pthread_mutex_lock(&t->mu);
        bool stop = t->stop, visible = t->visible;
        if (!stop && !visible && !was_visible) {
            pthread_cond_wait(&t->cv, &t->mu);
            pthread_mutex_unlock(&t->mu);
            continue;
        }
        pthread_mutex_unlock(&t->mu);
        if (stop) {
            break;
        }
        uint64_t now = lume_wire_now_us();
        if (!visible) { /* just hidden: in-band PAUSE after the last AU, then silence */
            send_ctrl(t, LUME_CTRL_PAUSE, 0);
            was_visible = false;
            idr_pending = false;
            continue;
        }
        if (!was_visible) { /* resumed: the encoder restarts with an IDR */
            send_ctrl(t, LUME_CTRL_RESUME, t->cfg.focus ? LUME_TILE_FOCUS : LUME_TILE_PERIPHERAL);
            was_visible = true;
            idr_pending = hold_until_idr = true;
            idr_ready = now + (uint64_t)g.idr_delay_ms * 1000u;
            next = now;
        }

        sleep_until_us(next);
        next += period;
        now = lume_wire_now_us();
        if (now > next + period) {
            next = now + period; /* fell behind: no catch-up burst */
        }

        for (;;) { /* IDR requests from the worker (would become RTCP PLI) */
            union {
                LumeWireIdrRequest r;
                uint8_t raw[256];
            } u;
            ssize_t n = lume_wire_recv(t->au_fd, &u, sizeof u, NULL, MSG_DONTWAIT);
            if (n <= 0) {
                break;
            }
            if (n == (ssize_t)sizeof u.r && u.r.h.type == LUME_WIRE_IDR_REQUEST) {
                t->idr_seen++;
                if (!idr_pending) {
                    idr_pending = true;
                    idr_ready = now + (uint64_t)g.idr_delay_ms * 1000u;
                }
            }
        }
        if (idr_pending && now >= idr_ready) {
            pos = next_key(t, pos);
            idr_pending = hold_until_idr = false;
        }
        if (hold_until_idr) {
            continue;
        }
        const LumeAu* au = &t->aus[pos];
        if (g.drop_every != 0 && seq % g.drop_every == 0) {
            seq++; /* lost on the network: the worker sees the gap */
            t->aus_lost++;
            pos = (pos + 1) % t->n_aus;
            continue;
        }
        int rc = lume_wire_send_au(t->au_fd, t->id, seq++, now, g.codec, t->data + au->off, au->len);
        if (rc == 0) {
            t->aus_sent++;
            t->bytes_sent += au->len;
            t->aus_fragmented += au->len > LUME_WIRE_MAX_FRAG;
        } else {
            t->aus_eagain++;
        }
        pos = (pos + 1) % t->n_aus; /* wraps onto AU 0, an IDR */
    }
    return NULL;
}

/* ---- renderer ---------------------------------------------------------------- */

static void verify_frame(Tile* t, const LumeFrameDescriptor* d) {
    t->verify_n++;
    int fd = (int)d->native_handle;
    if (d->handle_kind == LUME_HANDLE_CPU_SHM) {
        void* p = mmap(NULL, sizeof(uint64_t), PROT_READ, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED || memcmp(p, &d->frame_seq, sizeof(uint64_t)) != 0) {
            t->verify_fail++;
        }
        if (p != MAP_FAILED) {
            munmap(p, sizeof(uint64_t));
        }
    } else {
        struct stat st;
        if (fstat(fd, &st) != 0) {
            t->verify_fail++;
        }
    }
}

static void set_visible(Tile* t, bool v, uint64_t now) {
    if (v == t->shown) {
        return;
    }
    t->shown = v;
    if (!v) {
        pthread_mutex_lock(&t->mu);
        t->visible = false;
        pthread_cond_signal(&t->cv);
        pthread_mutex_unlock(&t->mu);
        lume_frame_pool_pause(t->pool, NULL);
        /* The renderer keeps a small freeze-frame copy, then returns every
         * decoder buffer: 0 DMA-BUFs pinned while hidden. */
        if (t->prev) {
            lume_frame_pool_release(t->pool, t->prev);
        }
        if (t->cur) {
            lume_frame_pool_release(t->pool, t->cur);
        }
        t->prev = t->cur = LUME_FRAME_TOKEN_INVALID;
        if (t->resuming) {
            t->resume_misses++;
            t->resuming = false;
        }
    } else {
        lume_frame_pool_resume(t->pool);
        t->resuming = true;
        t->resume_t0 = now;
        pthread_mutex_lock(&t->mu);
        t->visible = true;
        pthread_cond_signal(&t->cv);
        pthread_mutex_unlock(&t->mu);
    }
}

static void render_tile(Tile* t, uint64_t now) {
    if (!t->shown) {
        return;
    }
    if (t->prev) { /* scanout of the frame before last has finished */
        lume_frame_pool_release(t->pool, t->prev);
        t->prev = LUME_FRAME_TOKEN_INVALID;
    }
    LumeFrameDescriptor d;
    LumeFrameToken tok;
    if (lume_frame_pool_consume_latest(t->pool, &d, &tok) == LUME_POOL_OK) {
        uint64_t at = lume_wire_now_us();
        lume_hist_add(&t->dec, sat_sub(d.decode_done_ts_us, d.capture_ts_us));
        lume_hist_add(&t->disp, sat_sub(at, d.capture_ts_us));
        if (g.verify > 0) {
            verify_frame(t, &d);
        }
        if (t->resuming) {
            lume_hist_add(&t->resume, at - t->resume_t0);
            t->resumes++;
            t->resuming = false;
        }
        t->displayed++;
        t->prev = t->cur;
        t->cur = tok;
    } else if (t->resuming && now - t->resume_t0 > RESUME_GIVE_UP_US) {
        t->resume_misses++;
        t->resuming = false;
    }
    LumeFramePoolStats ps;
    if (lume_frame_pool_get_stats(t->pool, &ps) == LUME_POOL_OK && ps.in_flight > t->max_in_flight) {
        t->max_in_flight = ps.in_flight;
    }
}

/* ---- system sampling (CPU, temperature, memory, fds) ------------------------ */

typedef struct SysAgg {
    uint64_t busy, total, self_ticks, t_us;
    double cpu_sum, cpu_max, worker_sum, temp_max;
    long rss_self_start, rss_self_end, rss_worker_max;
    long rss_workers_start, rss_workers_end; /* sum over workers, after the first 10 s warm-up */
    uint32_t n;
} SysAgg;

static bool read_cpu(uint64_t* busy, uint64_t* total) {
    unsigned long long v[8] = {0};
    FILE* f = fopen("/proc/stat", "r");
    if (f == NULL) {
        return false;
    }
    int k = fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5],
                   &v[6], &v[7]);
    fclose(f);
    if (k < 4) {
        return false;
    }
    *total = 0;
    for (int i = 0; i < 8; ++i) {
        *total += v[i];
    }
    *busy = *total - v[3] - v[4]; /* minus idle, iowait */
    return true;
}

static uint64_t proc_ticks(pid_t pid) {
    char path[64], line[1024];
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    FILE* f = fopen(path, "r");
    if (f == NULL) {
        return 0;
    }
    size_t n = fread(line, 1, sizeof line - 1, f);
    fclose(f);
    line[n] = '\0';
    const char* p = strrchr(line, ')');
    unsigned long long ut = 0, stt = 0;
    if (p == NULL || sscanf(p + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &stt) != 2) {
        return 0;
    }
    return ut + stt;
}

static long rss_kb(pid_t pid) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/statm", (int)pid);
    FILE* f = fopen(path, "r");
    long pages = 0, rss = 0;
    if (f == NULL) {
        return 0;
    }
    if (fscanf(f, "%ld %ld", &pages, &rss) != 2) {
        rss = 0;
    }
    fclose(f);
    return rss * (sysconf(_SC_PAGESIZE) / 1024);
}

static double max_temp_c(void) {
    glob_t gl;
    double best = -1.0;
    if (glob("/sys/class/thermal/thermal_zone*/temp", 0, NULL, &gl) != 0) {
        return best;
    }
    for (size_t i = 0; i < gl.gl_pathc; ++i) {
        FILE* f = fopen(gl.gl_pathv[i], "r");
        long mc = 0;
        if (f != NULL) {
            if (fscanf(f, "%ld", &mc) == 1 && mc / 1000.0 > best) {
                best = mc / 1000.0;
            }
            fclose(f);
        }
    }
    globfree(&gl);
    return best;
}

static int count_fds(void) {
    DIR* d = opendir("/proc/self/fd");
    int n = 0;
    if (d == NULL) {
        return -1;
    }
    for (struct dirent* e; (e = readdir(d)) != NULL;) {
        n += e->d_name[0] != '.';
    }
    closedir(d);
    return n - 1; /* the DIR's own fd */
}

static void sample(SysAgg* a, Tile** tiles, int nt, FILE* json, uint64_t t0) {
    uint64_t busy = 0, total = 0, now = lume_wire_now_us();
    double hz = (double)sysconf(_SC_CLK_TCK);
    bool cpu_ok = read_cpu(&busy, &total);
    uint64_t self = proc_ticks(getpid());
    double dt = (double)(now - a->t_us) / 1e6;
    double cpu = (cpu_ok && total > a->total) ? 100.0 * (double)(busy - a->busy) / (double)(total - a->total) : 0;
    double self_cpu = dt > 0 ? 100.0 * (double)(self - a->self_ticks) / hz / dt : 0;
    double temp = max_temp_c();
    double worker_cpu[MAX_TILES] = {0};
    long worker_rss[MAX_TILES] = {0};
    double worker_total = 0;
    for (int i = 0; i < nt; ++i) {
        uint64_t ticks = proc_ticks(tiles[i]->pid);
        worker_cpu[i] = dt > 0 ? 100.0 * (double)sat_sub(ticks, tiles[i]->last_ticks) / hz / dt : 0;
        tiles[i]->last_ticks = ticks;
        worker_rss[i] = rss_kb(tiles[i]->pid);
        worker_total += worker_cpu[i];
        if (worker_rss[i] > a->rss_worker_max) {
            a->rss_worker_max = worker_rss[i];
        }
    }
    long self_rss = rss_kb(getpid());
    long workers_rss = 0;
    for (int i = 0; i < nt; ++i) {
        workers_rss += worker_rss[i];
    }
    if (a->n == 10 || (a->n > 0 && a->rss_workers_start == 0)) {
        a->rss_workers_start = workers_rss; /* re-based once warm-up is over */
    }
    a->rss_workers_end = workers_rss;
    if (a->n > 0) { /* first call only establishes the baseline */
        a->cpu_sum += cpu;
        a->worker_sum += worker_total;
        if (cpu > a->cpu_max) {
            a->cpu_max = cpu;
        }
    } else {
        a->rss_self_start = self_rss;
    }
    if (temp > a->temp_max) {
        a->temp_max = temp;
    }
    a->rss_self_end = self_rss;
    if (json != NULL && a->n > 0) {
        fprintf(json, "{\"type\":\"sample\",\"t_s\":%.1f,\"cpu_pct\":%.1f,\"self_cpu_pct\":%.1f,\"temp_c\":%.1f,"
                      "\"rss_self_kb\":%ld,\"fds\":%d,\"tiles\":[",
                (double)(now - t0) / 1e6, cpu, self_cpu, temp, self_rss, count_fds());
        for (int i = 0; i < nt; ++i) {
            fprintf(json, "%s{\"id\":%u,\"worker_cpu_pct\":%.1f,\"worker_rss_kb\":%ld,\"shown\":%llu,\"visible\":%d}",
                    i ? "," : "", tiles[i]->id, worker_cpu[i], worker_rss[i],
                    (unsigned long long)tiles[i]->displayed, tiles[i]->shown ? 1 : 0);
        }
        fprintf(json, "]}\n");
        fflush(json);
    }
    a->busy = busy;
    a->total = total;
    a->self_ticks = self;
    a->t_us = now;
    a->n++;
}

/* ---- teardown and report ---------------------------------------------------- */

static bool query_stats(Tile* t, LumeWireStats* out, uint32_t timeout_ms) {
    LumeWireCtrl c;
    memset(&c, 0, sizeof c);
    lume_wire_hdr(&c.h, LUME_WIRE_CTRL, t->id, 0);
    c.cmd = LUME_CTRL_STATS;
    if (lume_wire_send(t->au_fd, &c, sizeof c, -1) != 0) {
        return false;
    }
    uint64_t deadline = lume_wire_now_us() + (uint64_t)timeout_ms * 1000u;
    while (lume_wire_now_us() < deadline) {
        struct pollfd p = {t->au_fd, POLLIN, 0};
        if (poll(&p, 1, 50) <= 0) {
            continue;
        }
        union {
            LumeWireStats s;
            uint8_t raw[256];
        } u;
        ssize_t n = lume_wire_recv(t->au_fd, &u, sizeof u, NULL, MSG_DONTWAIT);
        if (n == 0 || (n < 0 && n != -EAGAIN)) {
            return false;
        }
        if (n == (ssize_t)sizeof u.s && u.s.h.type == LUME_WIRE_STATS) {
            *out = u.s;
            return true;
        }
    }
    return false;
}

static void teardown(Tile** tiles, int nt) {
    for (int i = 0; i < nt; ++i) {
        Tile* t = tiles[i];
        if (t->feeder_started) {
            pthread_mutex_lock(&t->mu);
            t->stop = true;
            pthread_cond_signal(&t->cv);
            pthread_mutex_unlock(&t->mu);
            pthread_join(t->feeder, NULL);
        }
    }
    for (int i = 0; i < nt; ++i) {
        Tile* t = tiles[i];
        lume_ingress_bridge_stop(t->bridge); /* no more submits; releases still flow */
        if (t->pool != NULL) {
            if (t->prev) {
                lume_frame_pool_release(t->pool, t->prev);
            }
            if (t->cur) {
                lume_frame_pool_release(t->pool, t->cur);
            }
            lume_frame_pool_get_stats(t->pool, &t->ps);
            lume_frame_pool_destroy(t->pool); /* drains the pending frame via release_cb */
            t->pool = NULL;
        }
    }
    for (int i = 0; i < nt; ++i) {
        Tile* t = tiles[i];
        for (int k = 0; k < 25 && t->pid > 0; ++k) { /* releases may still be in flight */
            t->ws_ok = query_stats(t, &t->ws, 500);
            if (!t->ws_ok || t->ws.outstanding == 0) {
                break;
            }
            usleep(20000);
        }
        if (t->au_fd >= 0) {
            close(t->au_fd); /* EOF: the worker shuts down */
            t->au_fd = -1;
        }
        if (t->pid > 0) {
            waitpid(t->pid, &t->wstatus, 0);
        }
        if (t->bridge != NULL) {
            lume_ingress_bridge_get_stats(t->bridge, &t->bs);
            t->bridge_rc = lume_ingress_bridge_destroy(t->bridge);
            if (t->bridge_rc == 0) {
                t->bridge = NULL;
            }
        }
    }
}

typedef struct Report {
    int failed;
    FILE* json;
    bool first;
} Report;

static void check(Report* r, bool ok, bool enforced, const char* name, const char* fmt, ...)
    __attribute__((format(printf, 5, 6)));
static void check(Report* r, bool ok, bool enforced, const char* name, const char* fmt, ...) {
    char detail[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(detail, sizeof detail, fmt, ap);
    va_end(ap);
    const char* verdict = ok ? "PASS" : (enforced ? "FAIL" : "WARN");
    printf("  [%s] %-22s %s\n", verdict, name, detail);
    if (!ok && enforced) {
        r->failed++;
    }
    if (r->json != NULL) {
        fprintf(r->json, "%s{\"name\":\"%s\",\"ok\":%s,\"enforced\":%s,\"detail\":\"%s\"}", r->first ? "" : ",",
                name, ok ? "true" : "false", enforced ? "true" : "false", detail);
        r->first = false;
    }
}

static int report(Tile** tiles, int nt, const SysAgg* sys, int fds0, int fds1, double secs) {
    Report r = {0, NULL, true};
    FILE* json = g.json ? fopen(g.json, "a") : NULL;

    printf("\nlume-rtc-selftest: scenario=%s backend=%s codec=%s duration=%.1fs idr_delay=%ums\n", g.scenario,
           g.backend, g.codec_name, secs, g.idr_delay_ms);
    printf("tile fps  sent  eagain decoded gated  shown superseded | decode p50/p99 | ready p50/p99/max | "
           "display p50/p99 | resume n/max/miss (ms)\n");
    for (int i = 0; i < nt; ++i) {
        Tile* t = tiles[i];
        printf("%4u %3u %6llu %6llu %7llu %5llu %6llu %10llu | %5.2f %5.2f | %5.2f %5.2f %6.2f | %5.2f %6.2f | "
               "%u/%.1f/%u\n",
               t->id, t->cfg.fps, (unsigned long long)t->aus_sent, (unsigned long long)t->aus_eagain,
               (unsigned long long)t->ws.aus_decoded, (unsigned long long)t->ws.aus_gated,
               (unsigned long long)t->displayed, (unsigned long long)t->ps.superseded_total,
               lume_hist_pct(&t->dec, 50) / 1e3, lume_hist_pct(&t->dec, 99) / 1e3, t->bs.ready_p50_us / 1e3,
               t->bs.ready_p99_us / 1e3, t->bs.ready_max_us / 1e3, lume_hist_pct(&t->disp, 50) / 1e3,
               lume_hist_pct(&t->disp, 99) / 1e3, t->resumes, t->resume.max_us / 1e3, t->resume_misses);
    }
    printf("system: cpu avg %.1f%% max %.1f%% | workers avg %.1f%% of one core | temp max %.1f C | "
           "worker rss max %ld KB, all workers %ld -> %ld KB | harness rss %ld -> %ld KB\n",
           sys->n > 1 ? sys->cpu_sum / (sys->n - 1) : 0.0, sys->cpu_max,
           sys->n > 1 ? sys->worker_sum / (sys->n - 1) : 0.0, sys->temp_max, sys->rss_worker_max,
           sys->rss_workers_start, sys->rss_workers_end, sys->rss_self_start, sys->rss_self_end);

    if (json != NULL) {
        fprintf(json, "{\"type\":\"summary\",\"scenario\":\"%s\",\"backend\":\"%s\",\"codec\":\"%s\","
                      "\"duration_s\":%.1f,\"idr_delay_ms\":%u,\"cpu_avg_pct\":%.1f,\"cpu_max_pct\":%.1f,"
                      "\"worker_cpu_avg_pct\":%.1f,\"temp_max_c\":%.1f,\"worker_rss_max_kb\":%ld,"
                      "\"workers_rss_start_kb\":%ld,\"workers_rss_end_kb\":%ld,\"tiles\":[",
                g.scenario, g.backend, g.codec_name, secs, g.idr_delay_ms,
                sys->n > 1 ? sys->cpu_sum / (sys->n - 1) : 0.0, sys->cpu_max,
                sys->n > 1 ? sys->worker_sum / (sys->n - 1) : 0.0, sys->temp_max, sys->rss_worker_max,
                sys->rss_workers_start, sys->rss_workers_end);
        for (int i = 0; i < nt; ++i) {
            Tile* t = tiles[i];
            fprintf(json,
                    "%s{\"id\":%u,\"fps\":%u,\"focus\":%s,\"aus_sent\":%llu,\"aus_eagain\":%llu,\"aus_decoded\":%llu,"
                    "\"aus_gated\":%llu,\"decode_errors\":%llu,\"idr_requests\":%llu,\"frames_sent\":%llu,"
                    "\"worker_dropped\":%llu,\"bridge_submitted\":%llu,\"bridge_dropped_full\":%llu,"
                    "\"bridge_dropped_paused\":%llu,\"shown\":%llu,\"superseded\":%llu,"
                    "\"decode_p50_us\":%llu,\"decode_p99_us\":%llu,\"ready_p50_us\":%llu,\"ready_p99_us\":%llu,"
                    "\"ready_max_us\":%llu,\"display_p50_us\":%llu,\"display_p99_us\":%llu,"
                    "\"resumes\":%u,\"resume_p50_us\":%llu,\"resume_max_us\":%llu,\"resume_misses\":%u}",
                    i ? "," : "", t->id, t->cfg.fps, t->cfg.focus ? "true" : "false",
                    (unsigned long long)t->aus_sent, (unsigned long long)t->aus_eagain,
                    (unsigned long long)t->ws.aus_decoded, (unsigned long long)t->ws.aus_gated,
                    (unsigned long long)t->ws.decode_errors, (unsigned long long)t->ws.idr_requests,
                    (unsigned long long)t->ws.frames_sent, (unsigned long long)t->ws.frames_dropped,
                    (unsigned long long)t->bs.frames_submitted, (unsigned long long)t->bs.dropped_full,
                    (unsigned long long)t->bs.dropped_paused, (unsigned long long)t->displayed,
                    (unsigned long long)t->ps.superseded_total, (unsigned long long)lume_hist_pct(&t->dec, 50),
                    (unsigned long long)lume_hist_pct(&t->dec, 99), (unsigned long long)t->bs.ready_p50_us,
                    (unsigned long long)t->bs.ready_p99_us, (unsigned long long)t->bs.ready_max_us,
                    (unsigned long long)lume_hist_pct(&t->disp, 50), (unsigned long long)lume_hist_pct(&t->disp, 99),
                    t->resumes, (unsigned long long)lume_hist_pct(&t->resume, 50),
                    (unsigned long long)t->resume.max_us, t->resume_misses);
        }
        fprintf(json, "],\"checks\":[");
        r.json = json;
    }

    printf("checks:\n");
    bool backend_ok = true, exit_ok = true, worker_leak = false, bridge_leak = false, bound_ok = true,
         hidden_ok = true, flow_ok = true, resume_ok = true, verify_ok = true, release_ok = true, errors_ok = true,
         reasm_ok = true;
    uint64_t resume_max = 0, fragmented = 0;
    for (int i = 0; i < nt; ++i) {
        Tile* t = tiles[i];
        backend_ok &= t->ws_ok && strncmp(t->ws.backend, g.backend, sizeof t->ws.backend) == 0;
        exit_ok &= WIFEXITED(t->wstatus) && WEXITSTATUS(t->wstatus) == 0;
        worker_leak |= !t->ws_ok || t->ws.outstanding != 0;
        bridge_leak |= t->bridge_rc != 0 || t->bs.outstanding != 0;
        bound_ok &= t->max_in_flight <= LUME_FRAME_POOL_MAX_IN_FLIGHT;
        hidden_ok &= t->ws.aus_while_paused == 0;
        flow_ok &= t->displayed > 0;
        resume_ok &= t->resume_misses == 0 && (t->cfg.vis_ms == 0 || t->resumes > 0);
        verify_ok &= t->verify_fail == 0;
        release_ok &= t->bs.releases_lost == 0 && t->bs.dropped_invalid == 0;
        errors_ok &= t->ws.decode_errors == 0;
        /* A send that hits EAGAIN after the first fragment leaves one partial
         * AU; anything beyond that is a reassembly bug. */
        reasm_ok &= t->ws.aus_malformed <= t->aus_eagain;
        fragmented += t->aus_fragmented;
        if (t->resume.max_us > resume_max) {
            resume_max = t->resume.max_us;
        }
    }
    check(&r, backend_ok, true, "worker_backend", "every worker reports backend '%s'", g.backend);
    check(&r, exit_ok, true, "worker_exit_clean", "all workers exited with status 0");
    check(&r, !worker_leak, true, "no_leak_worker", "0 frames outstanding in workers after drain");
    check(&r, !bridge_leak, true, "no_leak_bridge", "0 fds held by bridges, all bridges freed");
    check(&r, fds0 == fds1, true, "no_leak_fds", "harness fds %d -> %d", fds0, fds1);
    check(&r, bound_ok, true, "pool_bound", "in-flight frames per tile <= %u", LUME_FRAME_POOL_MAX_IN_FLIGHT);
    check(&r, hidden_ok, true, "hidden_zero_video", "0 AUs reached a worker while its tile was hidden");
    check(&r, flow_ok, true, "frames_flow", "every tile displayed frames");
    check(&r, resume_ok, true, "resume_recovers", "every hidden -> visible transition showed a frame");
    check(&r, release_ok, true, "release_protocol", "0 lost releases, 0 invalid frames");
    /* Synthetic streams always carry multi-fragment IDRs; files may not. */
    bool synthetic = g.focus_file == NULL && g.periph_file == NULL;
    check(&r, reasm_ok && (fragmented > 0 || !synthetic), true, "fragment_reassembly",
          "%llu AUs > %u KB sent as several fragments, 0 malformed at the worker", (unsigned long long)fragmented,
          LUME_WIRE_MAX_FRAG / 1024u);
    if (g.verify > 0) {
        check(&r, verify_ok, true, "zero_copy_identity", "every displayed buffer carried its own frame_seq");
    }
    check(&r, strcmp(g.backend, "rkmpp") == 0, g.gates, "hw_decode_only", "backend=%s (gate needs rkmpp)",
          g.backend);
    check(&r, errors_ok, g.gates, "decode_errors", "0 decoder errors");
    if (g.drop_every != 0) {
        bool recovered = true;
        for (int i = 0; i < nt; ++i) {
            Tile* t = tiles[i];
            /* every loss must have triggered an IDR request and decoding must have resumed */
            recovered &= t->ws.idr_requests >= t->aus_lost / 2 && t->ws.aus_gated > 0 &&
                         t->bs.frames_submitted > t->aus_lost;
        }
        check(&r, recovered, true, "loss_recovers", "every simulated loss gated to an IDR and decoding resumed");
    }
    Tile* focus = tiles[0];
    check(&r, focus->bs.ready_p99_us <= FOCUS_READY_P99_US, g.gates, "focus_ready_p99",
          "decode+handoff p99 %.2f ms (<= %.0f ms)", focus->bs.ready_p99_us / 1e3, FOCUS_READY_P99_US / 1e3);
    double delivered = focus->aus_sent ? (double)focus->bs.frames_submitted / (double)focus->aus_sent : 0;
    check(&r, delivered >= 0.99, g.gates, "focus_delivery", "%.2f%% of sent AUs reached the pool",
          100.0 * delivered);
    bool cycling = false;
    for (int i = 0; i < nt; ++i) {
        cycling |= tiles[i]->cfg.vis_ms != 0;
    }
    if (cycling) {
        check(&r, resume_max <= RESUME_MAX_US, g.gates, "resume_latency", "hidden -> first frame max %.1f ms "
              "(<= %.0f ms, includes %u ms simulated IDR delay)", resume_max / 1e3, RESUME_MAX_US / 1e3,
              g.idr_delay_ms);
    }
    /* Leak / OOM guard for long runs: worker memory flat after warm-up. */
    long rss_limit = sys->rss_workers_start + sys->rss_workers_start / 10 + 2048;
    check(&r, sys->rss_workers_end <= rss_limit, g.gates, "worker_rss_stable", "all workers %ld -> %ld KB after warm-up",
          sys->rss_workers_start, sys->rss_workers_end);
    if (json != NULL) {
        fprintf(json, "],\"pass\":%s}\n", r.failed ? "false" : "true");
        fclose(json);
    }
    printf("%s\n", r.failed ? "RESULT: FAIL" : "RESULT: PASS");
    return r.failed ? 1 : 0;
}

/* ---- main ---------------------------------------------------------------------- */

static bool scenario(const char* name) {
    static const TileCfg focus = {60, 1920, 1080, 0, 0, true};
    static const TileCfg periph = {15, 1280, 720, 0, 0, false};
    TileCfg cyc_focus = focus, cyc_periph = periph;
    g.n_tiles = 0;
    if (!strcmp(name, "ci")) {
        cyc_focus.vis_ms = 600;
        cyc_focus.hid_ms = 400;
        g.tiles[g.n_tiles++] = focus;
        g.tiles[g.n_tiles++] = periph;
        g.tiles[g.n_tiles++] = periph;
        g.tiles[g.n_tiles++] = cyc_focus;
        if (!g.duration_s) g.duration_s = 4;
        if (g.verify < 0) g.verify = 1;
    } else if (!strcmp(name, "focus")) {
        g.tiles[g.n_tiles++] = focus;
        if (!g.duration_s) g.duration_s = 60;
    } else if (!strcmp(name, "resume")) {
        cyc_focus.vis_ms = 1500;
        cyc_focus.hid_ms = 1500;
        g.tiles[g.n_tiles++] = focus;
        g.tiles[g.n_tiles++] = cyc_focus;
        if (!g.duration_s) g.duration_s = 60;
    } else if (!strcmp(name, "soak")) {
        cyc_periph.vis_ms = 5000;
        cyc_periph.hid_ms = 5000;
        g.tiles[g.n_tiles++] = focus;
        g.tiles[g.n_tiles++] = periph;
        g.tiles[g.n_tiles++] = periph;
        g.tiles[g.n_tiles++] = cyc_periph;
        if (!g.duration_s) g.duration_s = 1800;
    } else {
        return false;
    }
    if (g.verify < 0) {
        g.verify = 0;
    }
    return true;
}

static void usage(void) {
    fprintf(stderr,
            "usage: lume-rtc-selftest [--scenario ci|focus|resume|soak] [--backend null|rkmpp]\n"
            "         [--codec h264|h265] [--focus-file F.h264] [--peripheral-file F.h264]\n"
            "         [--duration-s N] [--idr-delay-ms N] [--decode-us N] [--vsync-hz N]\n"
            "         [--drop-every N] [--json out.jsonl] [--gates] [--verify 0|1] [--worker PATH]\n");
}

int main(int argc, char** argv) {
    static char worker_path[4096];
    signal(SIGPIPE, SIG_IGN);
    g.backend = "null";
    g.codec_name = "h264";
    g.scenario = "ci";
    g.vsync_hz = 60;
    g.verify = -1;
    for (int i = 1; i < argc; ++i) {
        const char* k = argv[i];
        if (!strcmp(k, "--gates")) {
            g.gates = true;
            continue;
        }
        if (i + 1 >= argc) {
            usage();
            return 2;
        }
        const char* v = argv[++i];
        unsigned long n = strtoul(v, NULL, 10);
        if (!strcmp(k, "--worker")) g.worker = v;
        else if (!strcmp(k, "--backend")) g.backend = v;
        else if (!strcmp(k, "--codec")) g.codec_name = v;
        else if (!strcmp(k, "--scenario")) g.scenario = v;
        else if (!strcmp(k, "--focus-file")) g.focus_file = v;
        else if (!strcmp(k, "--peripheral-file")) g.periph_file = v;
        else if (!strcmp(k, "--json")) g.json = v;
        else if (!strcmp(k, "--duration-s")) g.duration_s = (uint32_t)n;
        else if (!strcmp(k, "--idr-delay-ms")) g.idr_delay_ms = (uint32_t)n;
        else if (!strcmp(k, "--decode-us")) g.decode_us = (uint32_t)n;
        else if (!strcmp(k, "--vsync-hz")) g.vsync_hz = (uint32_t)n;
        else if (!strcmp(k, "--verify")) g.verify = (int)n;
        else if (!strcmp(k, "--drop-every")) g.drop_every = (uint32_t)n;
        else {
            usage();
            return 2;
        }
    }
    g.codec = !strcmp(g.codec_name, "h265") ? LUME_CODEC_H265 : !strcmp(g.codec_name, "h264") ? LUME_CODEC_H264 : 0;
    if (g.codec == 0 || g.vsync_hz == 0 || !scenario(g.scenario)) {
        usage();
        return 2;
    }
    if (g.periph_file == NULL) {
        g.periph_file = g.focus_file; /* a real stream paced at 15 fps beats filler a decoder rejects */
    }
    if (g.worker == NULL) { /* default: next to this binary */
        ssize_t n = readlink("/proc/self/exe", worker_path, sizeof worker_path - 32);
        if (n <= 0) {
            usage();
            return 2;
        }
        worker_path[n] = '\0';
        char* slash = strrchr(worker_path, '/');
        snprintf(slash ? slash + 1 : worker_path, 32, "lume-decode-worker");
        g.worker = worker_path;
    }
    if (g.json != NULL) { /* start a fresh file */
        FILE* f = fopen(g.json, "w");
        if (f == NULL) {
            fprintf(stderr, "selftest: cannot write %s\n", g.json);
            return 2;
        }
        fclose(f);
    }

    int fds0 = count_fds();
    Tile* tiles[MAX_TILES] = {NULL};
    int nt = 0, rc = 1;
    bool ok = true;
    for (int i = 0; i < g.n_tiles && ok; ++i) {
        Tile* t = calloc(1, sizeof *t);
        if (t == NULL) {
            ok = false;
            break;
        }
        tiles[nt++] = t;
        t->id = (uint32_t)(i + 1);
        t->cfg = g.tiles[i];
        t->au_fd = -1;
        t->visible = t->shown = true;
        pthread_mutex_init(&t->mu, NULL);
        pthread_cond_init(&t->cv, NULL);
        ok = prepare_stream(t) && spawn_tile(t);
    }
    for (int i = 0; ok && i < nt; ++i) { /* handshake: measure the pipeline, not worker start-up */
        ok = query_stats(tiles[i], &tiles[i]->ws, 5000);
        if (!ok) {
            fprintf(stderr, "selftest: tile %u: worker did not answer\n", tiles[i]->id);
        }
    }
    for (int i = 0; ok && i < nt; ++i) {
        ok = pthread_create(&tiles[i]->feeder, NULL, feeder_main, tiles[i]) == 0;
        tiles[i]->feeder_started = ok;
    }

    SysAgg sys;
    memset(&sys, 0, sizeof sys);
    FILE* json = (ok && g.json) ? fopen(g.json, "a") : NULL;
    uint64_t t0 = lume_wire_now_us(), end = t0 + (uint64_t)g.duration_s * 1000000u;
    /* Display vsync runs half a period out of phase with the sources: real
     * panels have arbitrary phase, and lock-step clocks would turn every
     * arrival into a coin toss against the same vsync. */
    uint64_t period = 1000000u / g.vsync_hz, next = t0 + period / 2, next_sample = t0;
    while (ok && lume_wire_now_us() < end) {
        sleep_until_us(next);
        next += period;
        uint64_t now = lume_wire_now_us();
        for (int i = 0; i < nt; ++i) {
            Tile* t = tiles[i];
            if (t->cfg.vis_ms != 0) {
                uint64_t phase = ((now - t0) / 1000u) % (t->cfg.vis_ms + t->cfg.hid_ms);
                set_visible(t, phase < t->cfg.vis_ms, now);
            }
            render_tile(t, now);
        }
        if (now >= next_sample) {
            sample(&sys, tiles, nt, json, t0);
            next_sample += 1000000u;
        }
    }
    if (json != NULL) {
        fclose(json);
    }
    double secs = (double)(lume_wire_now_us() - t0) / 1e6;

    teardown(tiles, nt);
    int fds1 = count_fds();
    if (ok) {
        rc = report(tiles, nt, &sys, fds0, fds1, secs);
    } else {
        fprintf(stderr, "selftest: setup failed\n");
    }
    for (int i = 0; i < nt; ++i) {
        Tile* t = tiles[i];
        if (t->bridge == NULL) { /* a bridge that could not be freed keeps its memory */
            pthread_mutex_destroy(&t->mu);
            pthread_cond_destroy(&t->cv);
        }
        free(t->data);
        free(t->aus);
        free(t->keys);
        if (t->bridge == NULL) {
            free(t);
        }
    }
    return rc;
}
