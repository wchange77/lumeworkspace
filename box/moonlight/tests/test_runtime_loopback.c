/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * --run end to end, loopback only: the real runtime, adapter, pipelines and hub client against a
 * fake hub (real Ed25519 verification), a fake GameStream host (function pointers), the mock
 * backend and real receivers (LAU1 over TCP, a LAF1 AF_UNIX server). No network, no real host.
 * D2 (SOCK_SEQPACKET + memfd) is Linux-only and covered by the video loopback test; here video
 * leaves over LAU1.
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

#include "cli.h"
#include "fake_hub.h"
#include "lume_au_receiver.h"
#if defined(__linux__)
#include "lume_local_media_transport.h"
#endif
#include "lume_ml_pairing.h"
#include "lume_rtc_wire.h"
#include "ml_internal.h"
#include "runtime.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <openssl/rand.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifdef LUME_HAVE_OPUS
#include <opus.h>
#endif

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

#define TILE 7u
#define HOST_ID "pc-test"
#define APP_ID 881448767u
#define KEY_W 87

static void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* ---- Fake GameStream host (function pointers with the shapes of lume_ml_gs_*) ---- */

typedef struct HostFake {
    pthread_mutex_t mu;
    int identity_calls, serverinfo_calls, find_app_calls, launch_calls;
    int serverinfo_rc, find_app_rc, launch_rc;
    uint8_t cert[40];
    size_t cert_len;
    char client_fp[LUME_ML_SHA256_HEX_LEN + 1u];
    char pinned_fp_seen[LUME_ML_SHA256_HEX_LEN + 1u];
    uint32_t current_game, codec_support;
    bool paired;
    char unique_id[LUME_ML_HOST_ID_MAX + 1u];
    bool launch_wait_cancel;
    bool launch_return_ok_on_cancel;
    atomic_int launch_entered;
    LumeMlGsLaunchRequest launch;
    char launch_query[96];
    char title_seen[64];
    char resolved_ip[LUME_ML_GS_IP_MAX];
    char rtsp_url[128];
    char find_app_addr[128];
    char find_app_connect_ip[LUME_ML_GS_IP_MAX];
    char launch_addr[128];
    char launch_connect_ip[LUME_ML_GS_IP_MAX];
} HostFake;

static HostFake g_host = { .mu = PTHREAD_MUTEX_INITIALIZER };
static const uint8_t k_server_cert[] = "SERVER-CERT-RUNTIME-TEST";
static const uint8_t k_client_cert[] = "CLIENT-CERT-RUNTIME-TEST";

static void host_reset(void) {
    pthread_mutex_lock(&g_host.mu);
    g_host.identity_calls = g_host.serverinfo_calls = g_host.find_app_calls = g_host.launch_calls = 0;
    g_host.serverinfo_rc = g_host.find_app_rc = g_host.launch_rc = 0;
    memcpy(g_host.cert, k_server_cert, sizeof(k_server_cert) - 1u);
    g_host.cert_len = sizeof(k_server_cert) - 1u;
    (void)lume_ml_cert_fingerprint_hex(k_client_cert, sizeof(k_client_cert) - 1u, g_host.client_fp);
    g_host.pinned_fp_seen[0] = '\0';
    g_host.current_game = 0u;
    g_host.codec_support = LUME_ML_SCM_H264 | LUME_ML_SCM_HEVC;
    g_host.paired = true;
    snprintf(g_host.unique_id, sizeof(g_host.unique_id), "%s", HOST_ID);
    g_host.launch_wait_cancel = false;
    g_host.launch_return_ok_on_cancel = false;
    atomic_store(&g_host.launch_entered, 0);
    memset(&g_host.launch, 0, sizeof(g_host.launch));
    g_host.launch_query[0] = '\0';
    g_host.title_seen[0] = '\0';
    g_host.resolved_ip[0] = '\0';
    g_host.rtsp_url[0] = '\0';
    g_host.find_app_addr[0] = '\0';
    g_host.find_app_connect_ip[0] = '\0';
    g_host.launch_addr[0] = '\0';
    g_host.launch_connect_ip[0] = '\0';
    pthread_mutex_unlock(&g_host.mu);
}

static int fake_identity_fp(const LumeMlGsIdentity *id, char out[LUME_ML_SHA256_HEX_LEN + 1u]) {
    (void)id;
    pthread_mutex_lock(&g_host.mu);
    g_host.identity_calls++;
    memcpy(out, g_host.client_fp, sizeof(g_host.client_fp));
    pthread_mutex_unlock(&g_host.mu);
    return 0;
}

static int fake_serverinfo(const LumeMlGsHost *host, const LumeMlGsIdentity *id, const char *expected_fp,
                           LumeMlGsServerInfo *out) {
    (void)host; (void)id;
    pthread_mutex_lock(&g_host.mu);
    g_host.serverinfo_calls++;
    snprintf(g_host.pinned_fp_seen, sizeof(g_host.pinned_fp_seen), "%s", expected_fp ? expected_fp : "");
    int rc = g_host.serverinfo_rc;
    if (rc == 0) {
        memset(out, 0, sizeof(*out));
        snprintf(out->unique_id, sizeof(out->unique_id), "%s", g_host.unique_id);
        snprintf(out->hostname, sizeof(out->hostname), "%s", "Sunshine Test PC");
        snprintf(out->app_version, sizeof(out->app_version), "%s", "7.1.431.-1");
        snprintf(out->gfe_version, sizeof(out->gfe_version), "%s", "3.23.0.74");
        out->codec_mode_support = g_host.codec_support;
        out->current_game = g_host.current_game;
        out->paired = g_host.paired;
        memcpy(out->server_cert_der, g_host.cert, g_host.cert_len);
        out->server_cert_der_len = g_host.cert_len;
        snprintf(out->resolved_ip, sizeof(out->resolved_ip), "%s", g_host.resolved_ip);
    }
    pthread_mutex_unlock(&g_host.mu);
    return rc;
}

static int fake_find_app(const LumeMlGsHost *host, const LumeMlGsIdentity *id, const char *expected_fp,
                         const char *title, uint32_t *app_id_out) {
    (void)id; (void)expected_fp;
    pthread_mutex_lock(&g_host.mu);
    g_host.find_app_calls++;
    snprintf(g_host.find_app_addr, sizeof(g_host.find_app_addr), "%s", host ? host->address : "");
    snprintf(g_host.find_app_connect_ip, sizeof(g_host.find_app_connect_ip), "%s", host ? host->connect_ip : "");
    if (title) snprintf(g_host.title_seen, sizeof(g_host.title_seen), "%s", title);
    int rc = g_host.find_app_rc;
    if (rc == 0) *app_id_out = APP_ID;
    pthread_mutex_unlock(&g_host.mu);
    return rc;
}

static int fake_launch(const LumeMlGsHost *host, const LumeMlGsIdentity *id, const char *expected_fp,
                       const LumeMlGsLaunchRequest *req, LumeMlGsLaunchResult *out) {
    (void)id; (void)expected_fp;
    pthread_mutex_lock(&g_host.mu);
    g_host.launch_calls++;
    snprintf(g_host.launch_addr, sizeof(g_host.launch_addr), "%s", host ? host->address : "");
    snprintf(g_host.launch_connect_ip, sizeof(g_host.launch_connect_ip), "%s", host ? host->connect_ip : "");
    g_host.launch = *req;
    snprintf(g_host.launch_query, sizeof(g_host.launch_query), "%s", req->extra_query ? req->extra_query : "(null)");
    g_host.launch.extra_query = g_host.launch_query;
    int rc = g_host.launch_rc;
    bool wait_cancel = g_host.launch_wait_cancel;
    bool ok_on_cancel = g_host.launch_return_ok_on_cancel;
    char rtsp_url[128];
    snprintf(rtsp_url, sizeof(rtsp_url), "%s",
             g_host.rtsp_url[0] ? g_host.rtsp_url : "rtsp://127.0.0.1:48010");
    pthread_mutex_unlock(&g_host.mu);

    atomic_store(&g_host.launch_entered, 1);
    if (wait_cancel) {
        bool canceled = false;
        for (int w = 0; w < 2000; w++) {
            if (req->cancel_flag && __atomic_load_n(req->cancel_flag, __ATOMIC_ACQUIRE) != 0) {
                canceled = true;
                break;
            }
            sleep_ms(10);
        }
        if (!canceled) return -ETIMEDOUT;
        if (!ok_on_cancel) return -ECANCELED;
        snprintf(out->rtsp_session_url, sizeof(out->rtsp_session_url), "%s", rtsp_url);
        return 0;
    }

    if (rc == 0) snprintf(out->rtsp_session_url, sizeof(out->rtsp_session_url), "%s", rtsp_url);
    return rc;
}

static const LumeMlRuntimeHostOps k_fake_ops = { fake_identity_fp, fake_serverinfo, fake_find_app, fake_launch };

static int host_serverinfo_calls(void) {
    pthread_mutex_lock(&g_host.mu);
    int n = g_host.serverinfo_calls;
    pthread_mutex_unlock(&g_host.mu);
    return n;
}

static int host_launch_calls(void) {
    pthread_mutex_lock(&g_host.mu);
    int n = g_host.launch_calls;
    pthread_mutex_unlock(&g_host.mu);
    return n;
}

/* ---- Event sink: the runtime's JSON lines, collected from a pipe ---- */

typedef struct EventSink {
    int rd;
    pthread_t th;
    pthread_mutex_t mu;
    char buf[8192];
    size_t len;
} EventSink;

static void *ev_main(void *arg) {
    EventSink *s = (EventSink *)arg;
    char tmp[512];
    for (;;) {
        ssize_t n = read(s->rd, tmp, sizeof(tmp));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        pthread_mutex_lock(&s->mu);
        size_t room = sizeof(s->buf) - 1u - s->len;
        size_t cp = (size_t)n < room ? (size_t)n : room;
        memcpy(s->buf + s->len, tmp, cp);
        s->len += cp;
        s->buf[s->len] = '\0';
        pthread_mutex_unlock(&s->mu);
    }
    return NULL;
}

static bool ev_has(EventSink *s, const char *needle) {
    pthread_mutex_lock(&s->mu);
    bool hit = strstr(s->buf, needle) != NULL;
    pthread_mutex_unlock(&s->mu);
    return hit;
}

static bool ev_wait(EventSink *s, const char *needle, int timeout_ms) {
    for (int waited = 0; waited <= timeout_ms; waited += 5) {
        if (ev_has(s, needle)) return true;
        sleep_ms(5);
    }
    pthread_mutex_lock(&s->mu);
    fprintf(stderr, "event wait for %s failed; events so far: %s\n", needle, s->buf);
    pthread_mutex_unlock(&s->mu);
    return false;
}

/* ---- Receivers ---- */

typedef struct AuCap {
    pthread_mutex_t mu;
    size_t n;
    struct {
        size_t len;
        uint8_t head[48];
    } au[32];
} AuCap;

static int au_sink(void *ctx, uint64_t seq, uint64_t capture_ts_us, const uint8_t *au, size_t len) {
    (void)seq; (void)capture_ts_us;
    AuCap *c = (AuCap *)ctx;
    pthread_mutex_lock(&c->mu);
    if (c->n < sizeof(c->au) / sizeof(c->au[0])) {
        c->au[c->n].len = len;
        memcpy(c->au[c->n].head, au, len < 48u ? len : 48u);
        c->n++;
    }
    pthread_mutex_unlock(&c->mu);
    return 0;
}

static size_t au_count(AuCap *c) {
    pthread_mutex_lock(&c->mu);
    size_t n = c->n;
    pthread_mutex_unlock(&c->mu);
    return n;
}

typedef struct Laf1Pkt {
    uint32_t magic, sample_rate, tile_id, frames, data_bytes;
    uint16_t version;
    uint8_t codec, channels;
    uint64_t pts_us;
    int16_t first_samples[4];
    double mean_sq;
} Laf1Pkt;

typedef struct Laf1Server {
    int listen_fd;
    char path[192];
    pthread_t th;
    atomic_bool stop;
    pthread_mutex_t mu;
    Laf1Pkt pkt[64];
    size_t n;
} Laf1Server;

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool read_full(int fd, uint8_t *buf, size_t n, Laf1Server *s) {
    size_t off = 0u;
    while (off < n) {
        if (atomic_load(&s->stop)) return false;
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 50);
        if (pr < 0 && errno != EINTR) return false;
        if (pr <= 0) continue;
        ssize_t r = read(fd, buf + off, n - off);
        if (r <= 0) return false;
        off += (size_t)r;
    }
    return true;
}

static void *laf1_main(void *arg) {
    Laf1Server *s = (Laf1Server *)arg;
    while (!atomic_load(&s->stop)) {
        struct pollfd pfd = { s->listen_fd, POLLIN, 0 };
        if (poll(&pfd, 1, 50) <= 0) continue;
        int fd = accept(s->listen_fd, NULL, NULL);
        if (fd < 0) continue;
        for (;;) {
            uint8_t hdr[32];
            if (!read_full(fd, hdr, sizeof(hdr), s)) break;
            Laf1Pkt p;
            memset(&p, 0, sizeof(p));
            p.magic = le32(hdr);
            p.version = (uint16_t)(hdr[4] | (hdr[5] << 8));
            p.codec = hdr[6];
            p.channels = hdr[7];
            p.sample_rate = le32(hdr + 8);
            p.tile_id = le32(hdr + 12);
            p.frames = le32(hdr + 16);
            p.data_bytes = le32(hdr + 20);
            p.pts_us = (uint64_t)le32(hdr + 24) | ((uint64_t)le32(hdr + 28) << 32);
            if (p.data_bytes == 0u || p.data_bytes > 65536u) break;
            uint8_t *payload = (uint8_t *)malloc(p.data_bytes);
            if (!payload || !read_full(fd, payload, p.data_bytes, s)) {
                free(payload);
                break;
            }
            size_t samples = p.data_bytes / 2u;
            double acc = 0.0;
            for (size_t i = 0u; i < samples; i++) {
                int16_t v = (int16_t)(payload[2u * i] | (payload[2u * i + 1u] << 8));
                if (i < 4u) p.first_samples[i] = v;
                acc += (double)v * (double)v;
            }
            p.mean_sq = samples ? acc / (double)samples : 0.0;
            free(payload);
            pthread_mutex_lock(&s->mu);
            if (s->n < sizeof(s->pkt) / sizeof(s->pkt[0])) s->pkt[s->n++] = p;
            pthread_mutex_unlock(&s->mu);
        }
        close(fd);
    }
    return NULL;
}

static size_t laf1_count(Laf1Server *s) {
    pthread_mutex_lock(&s->mu);
    size_t n = s->n;
    pthread_mutex_unlock(&s->mu);
    return n;
}

static bool laf1_wait(Laf1Server *s, size_t at_least, int timeout_ms) {
    for (int waited = 0; waited <= timeout_ms; waited += 5) {
        if (laf1_count(s) >= at_least) return true;
        sleep_ms(5);
    }
    return false;
}

/* ---- Fixture ---- */

typedef struct Fx {
    char root[160], hub_sock[192], key_path[192], state_dir[192];
    uint8_t seed[32];
    FakeHub *hub;
    LumeMlMockBackend mock;
    LumeMlBackendOps ops;
    LumeAuReceiver *rx;
    AuCap cap;
    Laf1Server laf;
    EventSink ev;
    int ctl_rd, ctl_wr, ev_wr;
    volatile sig_atomic_t stop;
    LumeMlRuntimeConfig cfg;
    LumeMlRuntimeResult res;
    int rc;
    pthread_t run_th;
    bool run_started;
    atomic_int done;
    bool laf_started, ev_started;
} Fx;

typedef struct FxOpts {
    FakeHubOptions hub;
    bool trusted;           /* host id is in the trust store */
    bool key_file;          /* write a valid 32-byte hub key (else a 31-byte file) */
    bool skip_hub;          /* nothing listens on the hub socket */
} FxOpts;

static FxOpts fx_default_opts(void) {
    FxOpts o;
    memset(&o, 0, sizeof(o));
    o.trusted = true;
    o.key_file = true;
    return o;
}

static LumeMlAdapterManifest g_manifest;

static int fx_setup(Fx *fx, const FxOpts *o) {
    memset(fx, 0, sizeof(*fx));
    host_reset();
    const char *base = getenv("TMPDIR");
    if (!base || base[0] == '\0') base = "/tmp";
    snprintf(fx->root, sizeof(fx->root), "%s/lmlrt_XXXXXX", base);
    CHECK(mkdtemp(fx->root) != NULL);
    snprintf(fx->hub_sock, sizeof(fx->hub_sock), "%s/hub.sock", fx->root);
    snprintf(fx->key_path, sizeof(fx->key_path), "%s/hub.key", fx->root);
    snprintf(fx->state_dir, sizeof(fx->state_dir), "%s/state", fx->root);
    snprintf(fx->laf.path, sizeof(fx->laf.path), "%s/audio.sock", fx->root);

    CHECK(RAND_bytes(fx->seed, sizeof(fx->seed)) == 1);
    int kfd = open(fx->key_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(kfd >= 0);
    size_t klen = o->key_file ? 32u : 31u;
    CHECK(write(kfd, fx->seed, klen) == (ssize_t)klen);
    close(kfd);
    if (!o->skip_hub) {
        fx->hub = fake_hub_start(fx->hub_sock, fx->seed, &o->hub);
        CHECK(fx->hub != NULL);
    }

    LumeMlTrustStore store;
    CHECK(lume_ml_trust_store_init(&store, fx->state_dir) == 0);
    if (o->trusted) {
        LumeMlTrustedHost h;
        memset(&h, 0, sizeof(h));
        snprintf(h.host_id, sizeof(h.host_id), "%s", HOST_ID);
        snprintf(h.label, sizeof(h.label), "%s", "Sunshine Test PC");
        CHECK(lume_ml_cert_fingerprint_hex(k_client_cert, sizeof(k_client_cert) - 1u, h.client_cert_fp) == 0);
        CHECK(lume_ml_cert_fingerprint_hex(k_server_cert, sizeof(k_server_cert) - 1u, h.server_cert_fp) == 0);
        h.paired_epoch_sec = 1733356800ULL;
        CHECK(lume_ml_trust_store_upsert(&store, &h) == 0);
    }

    lume_ml_mock_backend_init(&fx->mock, NULL, &fx->ops);
    snprintf(fx->mock.launch_query, sizeof(fx->mock.launch_query), "%s", "&lume=1");

    pthread_mutex_init(&fx->cap.mu, NULL);
    LumeAuReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.transport = LUME_AU_TRANSPORT_TCP;
    rcfg.bind_addr = "127.0.0.1";
    rcfg.tile_id = TILE;
    rcfg.codec = LUME_CODEC_H264;
    CHECK(lume_au_receiver_create(&rcfg, &fx->rx) == 0);
    CHECK(lume_au_receiver_start(fx->rx, au_sink, &fx->cap) == 0);

    pthread_mutex_init(&fx->laf.mu, NULL);
    atomic_init(&fx->laf.stop, false);
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    CHECK(strlen(fx->laf.path) < sizeof(un.sun_path));
    memcpy(un.sun_path, fx->laf.path, strlen(fx->laf.path) + 1u);
    fx->laf.listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fx->laf.listen_fd >= 0);
    CHECK(bind(fx->laf.listen_fd, (struct sockaddr *)&un, sizeof(un)) == 0);
    CHECK(listen(fx->laf.listen_fd, 4) == 0);
    CHECK(pthread_create(&fx->laf.th, NULL, laf1_main, &fx->laf) == 0);
    fx->laf_started = true;

    int cp[2], ep[2];
    CHECK(pipe(cp) == 0 && pipe(ep) == 0);
    fx->ctl_rd = cp[0];
    fx->ctl_wr = cp[1];
    fx->ev.rd = ep[0];
    fx->ev_wr = ep[1];
    pthread_mutex_init(&fx->ev.mu, NULL);
    CHECK(pthread_create(&fx->ev.th, NULL, ev_main, &fx->ev) == 0);
    fx->ev_started = true;

    LumeMlRuntimeConfig *c = &fx->cfg;
    memset(c, 0, sizeof(*c));
    c->host_address = "127.0.0.1";
    c->host_id = HOST_ID;
    c->state_dir = fx->state_dir;
    c->tile_id = TILE;
    c->hub_socket = fx->hub_sock;
    c->hub_keyfile = fx->key_path;
    c->lau1_host = "127.0.0.1";
    c->lau1_port = lume_au_receiver_port(fx->rx);
    c->audio_socket = fx->laf.path;
    c->codec = LUME_ML_CODEC_H264;
    c->consent_timeout_ms = 5000u;
    c->heartbeat_interval_ms = 500u;
    c->backend = &fx->ops;
    c->host_ops = &k_fake_ops;
    c->identity = NULL; /* opaque to the runtime, only handed to the fake host */
    c->control_fd = fx->ctl_rd;
    c->events_fd = fx->ev_wr;
    c->stop_flag = &fx->stop;
    return 0;
}

static void *run_main(void *arg) {
    Fx *fx = (Fx *)arg;
    fx->rc = lume_ml_runtime_run(&fx->cfg, &fx->res);
    atomic_store(&fx->done, 1);
    return NULL;
}

static void fx_start(Fx *fx) {
    /* ASan's own memory would trip the production 128 MB cap; the cap is not exercised here. */
    lume_ml_manifest_init_default(&g_manifest);
    g_manifest.max_rss_mb = LUME_ML_RSS_MAX_MB;
    g_manifest.max_fds = 4096u;
    fx->cfg.manifest = &g_manifest;
    atomic_store(&fx->done, 0);
    fx->run_started = pthread_create(&fx->run_th, NULL, run_main, fx) == 0;
}

static bool fx_wait_done(Fx *fx, int timeout_ms) {
    for (int waited = 0; waited <= timeout_ms; waited += 5) {
        if (atomic_load(&fx->done)) {
            pthread_join(fx->run_th, NULL);
            fx->run_started = false;
            close(fx->ev_wr); /* the event reader sees EOF once the runtime is gone */
            fx->ev_wr = -1;
            pthread_join(fx->ev.th, NULL);
            fx->ev_started = false;
            return true;
        }
        sleep_ms(5);
    }
    return false;
}

static void fx_teardown(Fx *fx) {
    if (fx->run_started) {
        fx->stop = 1;
        (void)fx_wait_done(fx, 10000);
    }
    if (fx->ev_started) {
        if (fx->ev_wr >= 0) close(fx->ev_wr);
        pthread_join(fx->ev.th, NULL);
    }
    if (fx->ev.rd > 0) close(fx->ev.rd);
    if (fx->ctl_rd > 0) close(fx->ctl_rd);
    if (fx->ctl_wr > 0) close(fx->ctl_wr);
    if (fx->laf_started) {
        atomic_store(&fx->laf.stop, true);
        pthread_join(fx->laf.th, NULL);
    }
    if (fx->laf.listen_fd > 0) close(fx->laf.listen_fd);
    if (fx->rx) {
        lume_au_receiver_stop(fx->rx);
        lume_au_receiver_destroy(fx->rx);
    }
    fake_hub_stop(fx->hub);
    lume_ml_mock_backend_destroy(&fx->mock);
    char p[256];
    snprintf(p, sizeof(p), "%s/audio.sock", fx->root);
    (void)unlink(p);
    (void)unlink(fx->key_path);
    snprintf(p, sizeof(p), "%s/trusted_hosts.tsv", fx->state_dir);
    (void)unlink(p);
    (void)rmdir(fx->state_dir);
    (void)rmdir(fx->root);
}

static void ctl_send(Fx *fx, const char *line) {
    char buf[1024];
    int n = snprintf(buf, sizeof(buf), "%s\n", line);
    if (n > 0 && fx->ctl_wr > 0) (void)!write(fx->ctl_wr, buf, (size_t)n);
}

static bool get_req_id(Fx *fx, char *out, size_t cap) {
    pthread_mutex_lock(&fx->ev.mu);
    const char *p = strstr(fx->ev.buf, "\"req_id\":\"");
    bool ok = false;
    if (p) {
        p += strlen("\"req_id\":\"");
        const char *q = strchr(p, '"');
        if (q && (size_t)(q - p) < cap) {
            memcpy(out, p, (size_t)(q - p));
            out[q - p] = '\0';
            ok = true;
        }
    }
    pthread_mutex_unlock(&fx->ev.mu);
    return ok;
}

static void send_decision(Fx *fx, const char *action) {
    char req[96], line[256];
    if (!get_req_id(fx, req, sizeof(req))) return;
    snprintf(line, sizeof(line),
             "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"%s\",\"action\":\"%s\",\"base_rev\":0}", req, action);
    ctl_send(fx, line);
}

/* Consent pending, allow, streaming reached. */
static int drive_to_streaming(Fx *fx) {
    fx_start(fx);
    CHECK(ev_wait(&fx->ev, "\"event\":\"consent.pending\"", 5000));
    send_decision(fx, "allow");
    CHECK(ev_wait(&fx->ev, "\"event\":\"streaming\"", 5000));
    CHECK(fake_hub_wait(fx->hub, "\"type\":\"source.attach\"", 1, 2000));
    return 0;
}

/* ---- Mock backend inspection ---- */

static long mock_find(Fx *fx, LumeMlMockEventKind kind, int32_t a, int32_t b) {
    long idx = -1;
    pthread_mutex_lock(&fx->mock.mu);
    for (size_t i = 0u; i < fx->mock.event_count; i++) {
        const LumeMlMockEvent *e = &fx->mock.events[i];
        if (e->kind == kind && (a < 0 || e->a == a) && (b < 0 || e->b == b)) {
            idx = (long)i;
            break;
        }
    }
    pthread_mutex_unlock(&fx->mock.mu);
    return idx;
}

static bool mock_wait(Fx *fx, LumeMlMockEventKind kind, int32_t a, int32_t b, int timeout_ms) {
    for (int waited = 0; waited <= timeout_ms; waited += 5) {
        if (mock_find(fx, kind, a, b) >= 0) return true;
        sleep_ms(5);
    }
    return false;
}

#define QOS_FOCUS \
    "{\"v\":1,\"type\":\"tile.qos\",\"tile_id\":7,\"visibility\":\"focus\"," \
    "\"target_fps\":60,\"max_width\":1920,\"max_bitrate_kbps\":20000,\"base_rev\":1}"
#define QOS_HIDDEN \
    "{\"v\":1,\"type\":\"tile.qos\",\"tile_id\":7,\"visibility\":\"hidden\"," \
    "\"target_fps\":1,\"max_width\":640,\"max_bitrate_kbps\":100,\"base_rev\":2}"
#define KEY_W_DOWN \
    "{\"v\":1,\"type\":\"input.event\",\"tile_id\":7,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":87,\"down\":true}"

/* ---- Tests ---- */

static int test_state_table(void) {
    CHECK(lume_ml_rt_transition_allowed(LUME_ML_RT_STARTING, LUME_ML_RT_AWAIT_CONSENT));
    CHECK(lume_ml_rt_transition_allowed(LUME_ML_RT_AWAIT_CONSENT, LUME_ML_RT_LAUNCHING));
    CHECK(lume_ml_rt_transition_allowed(LUME_ML_RT_LAUNCHING, LUME_ML_RT_CONNECTING));
    CHECK(lume_ml_rt_transition_allowed(LUME_ML_RT_CONNECTING, LUME_ML_RT_STREAMING));
    CHECK(lume_ml_rt_transition_allowed(LUME_ML_RT_STREAMING, LUME_ML_RT_DRAINING));
    CHECK(lume_ml_rt_transition_allowed(LUME_ML_RT_DRAINING, LUME_ML_RT_STOPPED));
    CHECK(lume_ml_rt_transition_allowed(LUME_ML_RT_AWAIT_CONSENT, LUME_ML_RT_DRAINING));
    CHECK(!lume_ml_rt_transition_allowed(LUME_ML_RT_AWAIT_CONSENT, LUME_ML_RT_STREAMING));
    CHECK(!lume_ml_rt_transition_allowed(LUME_ML_RT_STREAMING, LUME_ML_RT_CONNECTING));
    CHECK(!lume_ml_rt_transition_allowed(LUME_ML_RT_STOPPED, LUME_ML_RT_STARTING));
    CHECK(!lume_ml_rt_transition_allowed(LUME_ML_RT_DRAINING, LUME_ML_RT_STREAMING));
    for (int s = 0; s < LUME_ML_RT_STATE_COUNT; s++) {
        CHECK(!lume_ml_rt_transition_allowed((LumeMlRtState)s, (LumeMlRtState)s));
    }
    CHECK(lume_ml_rt_reason_exit_status(LUME_ML_RT_REASON_EVICTED) == 0);
    CHECK(lume_ml_rt_reason_exit_status(LUME_ML_RT_REASON_HOST_DISCONNECTED) == 1);
    CHECK(lume_ml_rt_reason_exit_status(LUME_ML_RT_REASON_CERT_MISMATCH) == 3);
    CHECK(lume_ml_rt_reason_exit_status(LUME_ML_RT_REASON_NOT_ENABLED) == 2);
    return 0;
}

static int test_cli_refusals(void) {
    /* Without moonlight-common-c --run refuses at once (not_enabled, 2); in a live build a bad
     * command line is a usage error (2). Neither touches anything. */
    char *argv_bad[] = { (char *)"--bogus" };
    CHECK(lume_ml_cli_run(1, argv_bad) == 2);
    CHECK(lume_ml_cli_run(0, NULL) == 2);
    return 0;
}

static int test_happy_path(void) {
    Fx fx;
    FxOpts o = fx_default_opts();
    CHECK(fx_setup(&fx, &o) == 0);
    fx_start(&fx);

    CHECK(ev_wait(&fx.ev, "\"event\":\"consent.pending\"", 5000));
    CHECK(fake_hub_wait(fx.hub, "\"type\":\"source.request\"", 1, 2000));
    char line[1024];
    CHECK(fake_hub_nth(fx.hub, "\"type\":\"source.request\"", 0, line, sizeof(line), NULL));
    char srv_fp[LUME_ML_SHA256_HEX_LEN + 1u], expect[160];
    CHECK(lume_ml_cert_fingerprint_hex(k_server_cert, sizeof(k_server_cert) - 1u, srv_fp) == 0);
    snprintf(expect, sizeof(expect), "ml-cert:%s", srv_fp);
    if (!strstr(line, "\"auth_strength\":\"cryptographic\"") || !strstr(line, expect)) {
        fprintf(stderr, "source.request was: %s\n", line);
    }
    CHECK(strstr(line, "\"auth_strength\":\"cryptographic\"") != NULL);
    CHECK(strstr(line, expect) != NULL);
    CHECK(strcmp(g_host.pinned_fp_seen, srv_fp) == 0); /* the host was dialed against the pin only */
    CHECK(fake_hub_wait(fx.hub, "\"state\":\"starting\"", 1, 2000));
    sleep_ms(80);
    CHECK(host_launch_calls() == 0); /* nothing is launched or started before consent */
    CHECK(mock_find(&fx, LUME_ML_MOCK_EV_START, -1, -1) < 0);
    CHECK(fake_hub_count(fx.hub, "\"type\":\"source.attach\"") == 0u);

    send_decision(&fx, "allow");
    CHECK(ev_wait(&fx.ev, "\"event\":\"streaming\"", 5000));
    CHECK(fake_hub_wait(fx.hub, "\"type\":\"source.attach\"", 1, 2000));

    /* Launch: once, with the key the stream uses, an IV rebuilt from the key id, the backend's query. */
    CHECK(host_launch_calls() == 1);
    CHECK(g_host.launch.app_id == APP_ID && !g_host.launch.resume);
    CHECK(strcmp(g_host.launch_query, "&lume=1") == 0);
    CHECK(g_host.launch.ri_key_id != 0u);
    pthread_mutex_lock(&fx.mock.mu);
    CHECK(memcmp(fx.mock.last_cfg.aes_key, g_host.launch.ri_key, 16u) == 0);
    uint8_t want_iv[16] = {0};
    lume_ml_put_be32(want_iv, g_host.launch.ri_key_id);
    CHECK(memcmp(fx.mock.last_cfg.aes_iv, want_iv, 16u) == 0);
    CHECK(strcmp(fx.mock.last_rtsp_url, "rtsp://127.0.0.1:48010") == 0);
    CHECK(strcmp(fx.mock.last_gfe_version, "3.23.0.74") == 0);
    CHECK(fx.mock.last_cfg.codec == LUME_ML_CODEC_H264);
    pthread_mutex_unlock(&fx.mock.mu);

    /* Attach: kind moonlight, our tile, label and size; the heartbeat goes active / cryptographic. */
    CHECK(fake_hub_nth(fx.hub, "\"type\":\"source.attach\"", 0, line, sizeof(line), NULL));
    CHECK(strstr(line, "\"kind\":\"moonlight\"") && strstr(line, "\"tile_id\":7,") &&
          strstr(line, "\"width\":1920") && strstr(line, "\"height\":1080") &&
          strstr(line, "\"online\":true") && strstr(line, "\"audio_active\":true") &&
          strstr(line, "\"single_window\":false") && strstr(line, "\"label\":\"Sunshine Test PC\""));
    CHECK(fake_hub_wait(fx.hub, "\"state\":\"active\"", 1, 3000));
    CHECK(fake_hub_nth(fx.hub, "\"state\":\"active\"", 0, line, sizeof(line), NULL));
    CHECK(strstr(line, "\"auth_strength\":\"cryptographic\"") && strstr(line, "\"active_tiles\":1"));
    int ctrl_conn = -1, attach_conn = -2;
    CHECK(fake_hub_nth(fx.hub, "\"type\":\"source.request\"", 0, NULL, 0, &ctrl_conn));
    CHECK(fake_hub_nth(fx.hub, "\"type\":\"source.attach\"", 0, NULL, 0, &attach_conn));
    CHECK(ctrl_conn != attach_conn); /* the attach rides a second authenticated connection */
    CHECK(fake_hub_connections(fx.hub) == 2u);

    /* Hub commands on the attach connection, each acked. */
    CHECK(fake_hub_attach_acks(fx.hub) == 0u);
    CHECK(fake_hub_send_attach(fx.hub, QOS_FOCUS));
    CHECK(fake_hub_wait_attach_acks(fx.hub, 1u, 2000));
    CHECK(fake_hub_send_attach(fx.hub, "{\"v\":1,\"type\":\"source.ping\"}"));
    CHECK(fake_hub_wait_attach_acks(fx.hub, 2u, 2000));
    CHECK(fake_hub_send_attach(fx.hub, "{\"v\":1,\"type\":\"mystery.thing\"}")); /* unknown: acked, ignored */
    CHECK(fake_hub_wait_attach_acks(fx.hub, 3u, 2000));
    CHECK(fake_hub_send_attach(fx.hub, KEY_W_DOWN));
    CHECK(fake_hub_wait_attach_acks(fx.hub, 4u, 2000));
    CHECK(mock_find(&fx, LUME_ML_MOCK_EV_KEY, KEY_W, LUME_ML_KEY_ACTION_DOWN) >= 0);

    /* Video: an IDR with SPS/PPS and P frames reach the LAU1 receiver in order. */
    static const uint8_t k_sps[] = { 0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1F };
    static const uint8_t k_pps[] = { 0, 0, 0, 1, 0x68, 0xCE, 0x3C, 0x80 };
    static const uint8_t k_idr[] = { 0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21 };
    LumeMlBufferEntry e_idr = { k_idr, sizeof(k_idr), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlBufferEntry e_pps = { k_pps, sizeof(k_pps), LUME_ML_BUFFER_TYPE_PPS, &e_idr };
    LumeMlBufferEntry e_sps = { k_sps, sizeof(k_sps), LUME_ML_BUFFER_TYPE_SPS, &e_pps };
    LumeMlDecodeUnit du;
    memset(&du, 0, sizeof(du));
    du.frame_number = 1;
    du.frame_type = LUME_ML_FRAME_TYPE_IDR;
    du.buffer_list = &e_sps;
    CHECK(lume_ml_mock_inject_video(&fx.mock, &du) == LUME_ML_DR_OK);
    for (uint8_t i = 0; i < 3u; i++) {
        uint8_t p[] = { 0, 0, 0, 1, 0x41, 0x9A, (uint8_t)(0xA0u + i), 0x11 };
        LumeMlBufferEntry e = { p, sizeof(p), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
        LumeMlDecodeUnit pd;
        memset(&pd, 0, sizeof(pd));
        pd.frame_number = 2 + i;
        pd.frame_type = LUME_ML_FRAME_TYPE_PFRAME;
        pd.buffer_list = &e;
        CHECK(lume_ml_mock_inject_video(&fx.mock, &pd) == LUME_ML_DR_OK);
    }
    for (int w = 0; w < 400 && au_count(&fx.cap) < 4u; w++) sleep_ms(5);
    CHECK(au_count(&fx.cap) == 4u);
    pthread_mutex_lock(&fx.cap.mu);
    CHECK(fx.cap.au[0].len == sizeof(k_sps) + sizeof(k_pps) + sizeof(k_idr));
    CHECK(memcmp(fx.cap.au[0].head, k_sps, sizeof(k_sps)) == 0);
    CHECK(memcmp(fx.cap.au[0].head + sizeof(k_sps), k_pps, sizeof(k_pps)) == 0);
    CHECK(memcmp(fx.cap.au[0].head + sizeof(k_sps) + sizeof(k_pps), k_idr, sizeof(k_idr)) == 0);
    for (uint8_t i = 0; i < 3u; i++) {
        CHECK(fx.cap.au[1 + i].len == 8u && fx.cap.au[1 + i].head[4] == 0x41 &&
              fx.cap.au[1 + i].head[6] == 0xA0u + i);
    }
    pthread_mutex_unlock(&fx.cap.mu);

    /* The receiver asks for a key frame: the back channel is polled and the next P frame is refused. */
    lume_au_receiver_request_idr(fx.rx, TILE, LUME_IDR_DECODE_ERROR, 1u);
    bool need_idr = false;
    for (int w = 0; w < 200 && !need_idr; w++) {
        uint8_t p[] = { 0, 0, 0, 1, 0x41, 0x9A, 0xEE, 0x11 };
        LumeMlBufferEntry e = { p, sizeof(p), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
        LumeMlDecodeUnit pd;
        memset(&pd, 0, sizeof(pd));
        pd.frame_type = LUME_ML_FRAME_TYPE_PFRAME;
        pd.buffer_list = &e;
        need_idr = lume_ml_mock_inject_video(&fx.mock, &pd) == LUME_ML_DR_NEED_IDR;
        if (!need_idr) sleep_ms(5);
    }
    CHECK(need_idr);

    /* Audio: 48 kHz stereo PCM arrives at the LAF1 server with this tile and rising pts. */
    int16_t pcm[240 * 2];
    for (size_t i = 0; i < 240u; i++) {
        pcm[2u * i] = (int16_t)(1000 + (int)i);
        pcm[2u * i + 1u] = (int16_t)(-1000 - (int)i);
    }
    for (int i = 0; i < 6; i++) {
        CHECK(lume_ml_mock_inject_audio(&fx.mock, (const uint8_t *)pcm, sizeof(pcm), false) == 0);
        sleep_ms(2);
    }
    CHECK(laf1_wait(&fx.laf, 6u, 3000));
    pthread_mutex_lock(&fx.laf.mu);
    for (size_t i = 0; i < 6u; i++) {
        const Laf1Pkt *p = &fx.laf.pkt[i];
        CHECK(p->magic == 0x3146414Cu && p->version == 1u && p->channels == 2u);
        CHECK(p->sample_rate == 48000u && p->tile_id == TILE && p->frames == 240u && p->data_bytes == 960u);
        CHECK(p->first_samples[0] == 1000 && p->first_samples[1] == -1000);
        if (i > 0u) CHECK(p->pts_us > fx.laf.pkt[i - 1u].pts_us);
    }
    size_t pcm_pkts = fx.laf.n;
    pthread_mutex_unlock(&fx.laf.mu);

#ifdef LUME_HAVE_OPUS
    /* Opus from the host is decoded to PCM before it leaves: encode a few 5 ms frames of a square wave. */
    int err = 0;
    OpusEncoder *enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
    CHECK(enc != NULL && err == OPUS_OK);
    CHECK(opus_encoder_ctl(enc, OPUS_SET_BITRATE(128000)) == OPUS_OK);
    for (int f = 0; f < 8; f++) {
        int16_t tone[240 * 2];
        for (size_t i = 0; i < 240u; i++) {
            int16_t v = (((f * 240 + (int)i) / 54) & 1) ? 12000 : -12000;
            tone[2u * i] = tone[2u * i + 1u] = v;
        }
        uint8_t pkt[400];
        int n = opus_encode(enc, tone, 240, pkt, (opus_int32)sizeof(pkt));
        CHECK(n > 0);
        CHECK(lume_ml_mock_inject_audio(&fx.mock, pkt, (size_t)n, true) == 0);
        sleep_ms(2);
    }
    opus_encoder_destroy(enc);
    CHECK(laf1_wait(&fx.laf, pcm_pkts + 8u, 3000));
    pthread_mutex_lock(&fx.laf.mu);
    double peak = 0.0;
    for (size_t i = pcm_pkts; i < pcm_pkts + 8u; i++) {
        const Laf1Pkt *p = &fx.laf.pkt[i];
        CHECK(p->channels == 2u && p->sample_rate == 48000u && p->frames == 240u && p->tile_id == TILE);
        CHECK(p->pts_us > fx.laf.pkt[i - 1u].pts_us);
        if (p->mean_sq > peak) peak = p->mean_sq;
    }
    pthread_mutex_unlock(&fx.laf.mu);
    CHECK(peak > 4.0e6); /* a 12000-peak signal came out, not silence */
#else
    (void)pcm_pkts;
#endif

    /* Evict: the held key is released at the backend strictly before it stops; ack; exit 0. */
    CHECK(fake_hub_send_attach(fx.hub, "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":7,"
                                       "\"reason\":\"operator_close\",\"replaced_by_tile_id\":0}"));
    CHECK(fx_wait_done(&fx, 8000));
    CHECK(fx.rc == 0 && fx.res.reason == LUME_ML_RT_REASON_EVICTED);
    CHECK(ev_has(&fx.ev, "\"event\":\"stopped\",\"reason\":\"evicted\""));
    long up = mock_find(&fx, LUME_ML_MOCK_EV_KEY, KEY_W, LUME_ML_KEY_ACTION_UP);
    long stop = mock_find(&fx, LUME_ML_MOCK_EV_STOP, -1, -1);
    CHECK(up >= 0 && stop >= 0 && up < stop);
    CHECK(fake_hub_attach_acks(fx.hub) >= 5u); /* the evict itself was acked too */
    CHECK(fake_hub_wait(fx.hub, "\"state\":\"draining\"", 1, 1000));
    CHECK(fake_hub_wait(fx.hub, "\"state\":\"stopped\"", 1, 1000));
    CHECK(fake_hub_attach_closed(fx.hub));
    fx_teardown(&fx);
    return 0;
}

static int test_cert_mismatch(void) {
    /* The host's certificate is not the pinned one: refused, no consent request is ever sent. */
    for (int variant = 0; variant < 2; variant++) {
        Fx fx;
        FxOpts o = fx_default_opts();
        CHECK(fx_setup(&fx, &o) == 0);
        if (variant == 0) {
            g_host.serverinfo_rc = -EPERM; /* the pinned-TLS handshake itself refused */
        } else {
            memcpy(g_host.cert, "SOME-OTHER-CERTIFICATE!", 23u); /* handshake passed, wrong certificate */
            g_host.cert_len = 23u;
        }
        fx_start(&fx);
        CHECK(fx_wait_done(&fx, 8000));
        CHECK(fx.rc == 3 && fx.res.reason == LUME_ML_RT_REASON_CERT_MISMATCH);
        CHECK(ev_has(&fx.ev, "\"reason\":\"refused\",\"detail\":\"cert_mismatch\""));
        CHECK(fake_hub_count(fx.hub, "\"type\":\"source.request\"") == 0u);
        CHECK(fake_hub_count(fx.hub, "\"type\":\"source.attach\"") == 0u);
        CHECK(host_launch_calls() == 0);
        CHECK(mock_find(&fx, LUME_ML_MOCK_EV_START, -1, -1) < 0);
        fx_teardown(&fx);
    }
    return 0;
}

static int test_host_id_mismatch(void) {
    /* Valid pinned TLS cert and paired status, but HTTPS /serverinfo reports a different (or
     * empty) unique_id than the pinned trust entry: refused before find_app or Hub consent. */
    static const char *const bad_ids[] = { "SPOOFED-OTHER-HOST", "" };
    for (size_t i = 0; i < sizeof(bad_ids) / sizeof(bad_ids[0]); i++) {
        Fx fx;
        FxOpts o = fx_default_opts();
        CHECK(fx_setup(&fx, &o) == 0);
        pthread_mutex_lock(&g_host.mu);
        snprintf(g_host.unique_id, sizeof(g_host.unique_id), "%s", bad_ids[i]);
        pthread_mutex_unlock(&g_host.mu);
        fx_start(&fx);
        CHECK(fx_wait_done(&fx, 8000));
        CHECK(fx.rc == 3 && fx.res.reason == LUME_ML_RT_REASON_HOST_ID_MISMATCH);
        CHECK(ev_has(&fx.ev, "\"reason\":\"refused\",\"detail\":\"host_id_mismatch\""));
        CHECK(host_serverinfo_calls() == 1);
        pthread_mutex_lock(&g_host.mu);
        int find_calls = g_host.find_app_calls;
        pthread_mutex_unlock(&g_host.mu);
        CHECK(find_calls == 0);
        CHECK(fake_hub_count(fx.hub, "\"type\":\"source.request\"") == 0u);
        CHECK(fake_hub_count(fx.hub, "\"type\":\"source.attach\"") == 0u);
        CHECK(host_launch_calls() == 0);
        CHECK(mock_find(&fx, LUME_ML_MOCK_EV_START, -1, -1) < 0);
        fx_teardown(&fx);
    }
    return 0;
}

static int test_unpaired_and_identity_changed(void) {
    for (int variant = 0; variant < 3; variant++) {
        Fx fx;
        FxOpts o = fx_default_opts();
        o.trusted = (variant != 0);
        CHECK(fx_setup(&fx, &o) == 0);
        if (variant == 1) { /* identity regenerated since pairing */
            (void)lume_ml_cert_fingerprint_hex((const uint8_t *)"another client", 14u, g_host.client_fp);
        }
        if (variant == 2) g_host.paired = false; /* the host forgot this client */
        fx_start(&fx);
        CHECK(fx_wait_done(&fx, 5000));
        CHECK(fx.rc == 3 && fx.res.reason == LUME_ML_RT_REASON_UNPAIRED);
        CHECK(ev_has(&fx.ev, "\"reason\":\"refused\",\"detail\":\"unpaired\""));
        CHECK(fake_hub_count(fx.hub, "\"type\":\"source.request\"") == 0u);
        CHECK(host_launch_calls() == 0);
        CHECK(mock_find(&fx, LUME_ML_MOCK_EV_START, -1, -1) < 0);
        if (variant < 2) { /* refused before anything was contacted */
            CHECK(fake_hub_connections(fx.hub) == 0u);
            CHECK(host_serverinfo_calls() == 0);
        }
        fx_teardown(&fx);
    }
    return 0;
}

static int test_consent_deny_and_timeout(void) {
    for (int variant = 0; variant < 2; variant++) {
        Fx fx;
        FxOpts o = fx_default_opts();
        CHECK(fx_setup(&fx, &o) == 0);
        if (variant == 1) fx.cfg.consent_timeout_ms = 1300u;
        fx_start(&fx);
        CHECK(ev_wait(&fx.ev, "\"event\":\"consent.pending\"", 5000));
        if (variant == 0) {
            /* A decision for another request is ignored; the matching deny ends the session. */
            ctl_send(&fx, "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"someone-else\","
                          "\"action\":\"allow\",\"base_rev\":0}");
            sleep_ms(100);
            CHECK(!atomic_load(&fx.done));
            send_decision(&fx, "deny");
        }
        CHECK(fx_wait_done(&fx, 6000));
        if (variant == 0) {
            CHECK(fx.rc == 3 && fx.res.reason == LUME_ML_RT_REASON_CONSENT_DENIED);
            CHECK(ev_has(&fx.ev, "\"reason\":\"consent_denied\""));
        } else {
            CHECK(fx.rc == 3 && fx.res.reason == LUME_ML_RT_REASON_CONSENT_TIMEOUT);
            CHECK(ev_has(&fx.ev, "\"reason\":\"consent_timeout\""));
            /* Heartbeats kept going while the user thought about it (500 ms interval). */
            CHECK(fake_hub_count(fx.hub, "\"type\":\"adapter.heartbeat\"") >= 3u);
        }
        CHECK(host_launch_calls() == 0);
        CHECK(mock_find(&fx, LUME_ML_MOCK_EV_START, -1, -1) < 0);
        CHECK(fake_hub_count(fx.hub, "\"type\":\"source.attach\"") == 0u);
        fx_teardown(&fx);
    }
    return 0;
}

static int test_launch_failure(void) {
    Fx fx;
    FxOpts o = fx_default_opts();
    CHECK(fx_setup(&fx, &o) == 0);
    g_host.launch_rc = -EIO;
    fx_start(&fx);
    CHECK(ev_wait(&fx.ev, "\"event\":\"consent.pending\"", 5000));
    send_decision(&fx, "allow");
    CHECK(fx_wait_done(&fx, 6000));
    CHECK(fx.rc == 1 && fx.res.reason == LUME_ML_RT_REASON_LAUNCH_FAILED);
    CHECK(ev_has(&fx.ev, "\"reason\":\"launch_failed\""));
    CHECK(host_launch_calls() == 1);
    CHECK(mock_find(&fx, LUME_ML_MOCK_EV_START, -1, -1) < 0); /* fail closed: no backend start */
    CHECK(fake_hub_count(fx.hub, "\"type\":\"source.attach\"") == 0u);
    fx_teardown(&fx);
    return 0;
}

static int test_host_disconnect(void) {
    Fx fx;
    FxOpts o = fx_default_opts();
    CHECK(fx_setup(&fx, &o) == 0);
    CHECK(drive_to_streaming(&fx) == 0);
    CHECK(fake_hub_send_attach(fx.hub, QOS_FOCUS));
    CHECK(fake_hub_send_attach(fx.hub, KEY_W_DOWN));
    CHECK(fake_hub_wait_attach_acks(fx.hub, 2u, 2000));
    CHECK(mock_find(&fx, LUME_ML_MOCK_EV_KEY, KEY_W, LUME_ML_KEY_ACTION_DOWN) >= 0);

    lume_ml_mock_inject_disconnect(&fx.mock, -7);
    CHECK(fx_wait_done(&fx, 8000));
    CHECK(fx.rc == 1 && fx.res.reason == LUME_ML_RT_REASON_HOST_DISCONNECTED && fx.res.code == -7);
    CHECK(ev_has(&fx.ev, "\"reason\":\"host_disconnected\""));
    long up = mock_find(&fx, LUME_ML_MOCK_EV_KEY, KEY_W, LUME_ML_KEY_ACTION_UP);
    long stop = mock_find(&fx, LUME_ML_MOCK_EV_STOP, -1, -1);
    CHECK(up >= 0 && stop >= 0 && up < stop); /* released before the teardown stopped the backend */
    CHECK(fake_hub_attach_closed(fx.hub));
    CHECK(fake_hub_wait(fx.hub, "\"state\":\"stopped\"", 1, 1000));
    fx_teardown(&fx);
    return 0;
}

static int test_hub_rejects_auth(void) {
    Fx fx;
    FxOpts o = fx_default_opts();
    o.hub.reject_auth = true;
    CHECK(fx_setup(&fx, &o) == 0);
    fx_start(&fx);
    CHECK(fx_wait_done(&fx, 5000));
    CHECK(fx.rc == 1 && fx.res.reason == LUME_ML_RT_REASON_HUB_AUTH);
    CHECK(ev_has(&fx.ev, "\"reason\":\"hub_auth\""));
    CHECK(fake_hub_count(fx.hub, "\"type\":\"source.request\"") == 0u);
    CHECK(host_serverinfo_calls() == 0 && host_launch_calls() == 0); /* the host was never contacted */
    CHECK(mock_find(&fx, LUME_ML_MOCK_EV_START, -1, -1) < 0);
    fx_teardown(&fx);
    return 0;
}

static int test_bad_hub_key_and_missing_hub(void) {
    {   /* A key file that is not exactly 32 bytes: no hub contact, no host contact. */
        Fx fx;
        FxOpts o = fx_default_opts();
        o.key_file = false;
        CHECK(fx_setup(&fx, &o) == 0);
        fx_start(&fx);
        CHECK(fx_wait_done(&fx, 5000));
        CHECK(fx.rc == 1 && fx.res.reason == LUME_ML_RT_REASON_HUB_AUTH);
        CHECK(fake_hub_connections(fx.hub) == 0u);
        CHECK(host_serverinfo_calls() == 0);
        fx_teardown(&fx);
    }
    {   /* Nobody listens on the hub socket. */
        Fx fx;
        FxOpts o = fx_default_opts();
        o.skip_hub = true;
        CHECK(fx_setup(&fx, &o) == 0);
        fx_start(&fx);
        CHECK(fx_wait_done(&fx, 5000));
        CHECK(fx.rc == 1 && fx.res.reason == LUME_ML_RT_REASON_HUB_UNAVAILABLE);
        CHECK(host_serverinfo_calls() == 0);
        fx_teardown(&fx);
    }
    return 0;
}

static int test_host_busy_resume_codec(void) {
    {   /* The user is running another app: never touched. */
        Fx fx;
        FxOpts o = fx_default_opts();
        CHECK(fx_setup(&fx, &o) == 0);
        g_host.current_game = 12345u;
        fx_start(&fx);
        CHECK(fx_wait_done(&fx, 5000));
        CHECK(fx.rc == 3 && fx.res.reason == LUME_ML_RT_REASON_HOST_BUSY);
        CHECK(ev_has(&fx.ev, "\"reason\":\"host_busy\""));
        CHECK(host_launch_calls() == 0 && fake_hub_count(fx.hub, "\"type\":\"source.request\"") == 0u);
        fx_teardown(&fx);
    }
    {   /* Our app is already running: resume it. HEVC wanted but the host has none: H.264. */
        Fx fx;
        FxOpts o = fx_default_opts();
        CHECK(fx_setup(&fx, &o) == 0);
        g_host.current_game = APP_ID;
        g_host.codec_support = LUME_ML_SCM_H264;
        fx.cfg.codec = LUME_ML_CODEC_H265;
        fx.cfg.app_title = "Steam Big Picture";
        CHECK(drive_to_streaming(&fx) == 0);
        CHECK(g_host.launch.resume);
        CHECK(strcmp(g_host.title_seen, "Steam Big Picture") == 0);
        pthread_mutex_lock(&fx.mock.mu);
        CHECK(fx.mock.last_cfg.codec == LUME_ML_CODEC_H264);
        pthread_mutex_unlock(&fx.mock.mu);
        ctl_send(&fx, "QUIT");
        CHECK(fx_wait_done(&fx, 8000));
        CHECK(fx.rc == 0 && fx.res.reason == LUME_ML_RT_REASON_QUIT);
        CHECK(mock_find(&fx, LUME_ML_MOCK_EV_STOP, -1, -1) >= 0);
        fx_teardown(&fx);
    }
    {   /* HEVC wanted and available; an explicit app id skips the app list; a signal ends it. */
        Fx fx;
        FxOpts o = fx_default_opts();
        CHECK(fx_setup(&fx, &o) == 0);
        fx.cfg.codec = LUME_ML_CODEC_H265;
        fx.cfg.has_app_id = true;
        fx.cfg.app_id = 4242u;
        CHECK(drive_to_streaming(&fx) == 0);
        CHECK(g_host.find_app_calls == 0 && g_host.launch.app_id == 4242u);
        pthread_mutex_lock(&fx.mock.mu);
        CHECK(fx.mock.last_cfg.codec == LUME_ML_CODEC_H265);
        pthread_mutex_unlock(&fx.mock.mu);
        fx.stop = 1;
        CHECK(fx_wait_done(&fx, 8000));
        CHECK(fx.rc == 0 && fx.res.reason == LUME_ML_RT_REASON_QUIT);
        fx_teardown(&fx);
    }
    return 0;
}

static int test_abort_during_connect(void) {
    Fx fx;
    FxOpts o = fx_default_opts();
    CHECK(fx_setup(&fx, &o) == 0);
    fx.mock.start_delay_ms = 20000u; /* the connect hangs */
    fx_start(&fx);
    CHECK(ev_wait(&fx.ev, "\"event\":\"consent.pending\"", 5000));
    send_decision(&fx, "allow");
    for (int w = 0; w < 400 && host_launch_calls() == 0; w++) sleep_ms(5);
    CHECK(host_launch_calls() == 1);
    sleep_ms(150); /* now inside start_connection */
    ctl_send(&fx, "QUIT");
    uint64_t t0 = lume_ml_mono_ms();
    CHECK(fx_wait_done(&fx, 6000));
    CHECK(lume_ml_mono_ms() - t0 < 3000u); /* aborted, not waited out */
    CHECK(fx.rc == 0 && fx.res.reason == LUME_ML_RT_REASON_QUIT);
    CHECK(mock_find(&fx, LUME_ML_MOCK_EV_INTERRUPT, -1, -1) >= 0);
    CHECK(fake_hub_count(fx.hub, "\"type\":\"source.attach\"") == 0u);
    fx_teardown(&fx);
    return 0;
}

static int test_abort_during_launch(void) {
    /* 1. QUIT during a blocking HTTPS /launch wakes promptly and never connects the backend. */
    {
        Fx fx;
        FxOpts o = fx_default_opts();
        CHECK(fx_setup(&fx, &o) == 0);
        g_host.launch_wait_cancel = true;
        fx_start(&fx);
        CHECK(ev_wait(&fx.ev, "\"event\":\"consent.pending\"", 5000));
        send_decision(&fx, "allow");
        for (int w = 0; w < 400 && !atomic_load(&g_host.launch_entered); w++) sleep_ms(5);
        CHECK(atomic_load(&g_host.launch_entered) == 1);
        uint64_t t0 = lume_ml_mono_ms();
        ctl_send(&fx, "QUIT");
        CHECK(fx_wait_done(&fx, 5000));
        CHECK(lume_ml_mono_ms() - t0 < 2000u);
        CHECK(fx.rc == 0 && fx.res.reason == LUME_ML_RT_REASON_QUIT);
        CHECK(mock_find(&fx, LUME_ML_MOCK_EV_START, -1, -1) < 0);
        CHECK(fake_hub_count(fx.hub, "\"type\":\"source.attach\"") == 0u);
        fx_teardown(&fx);
    }
    /* 2. Hub disconnect during a blocking HTTPS /resume cancels promptly and never connects. */
    {
        Fx fx;
        FxOpts o = fx_default_opts();
        CHECK(fx_setup(&fx, &o) == 0);
        g_host.current_game = APP_ID; /* triggers /resume instead of /launch */
        g_host.launch_wait_cancel = true;
        fx_start(&fx);
        CHECK(ev_wait(&fx.ev, "\"event\":\"consent.pending\"", 5000));
        send_decision(&fx, "allow");
        for (int w = 0; w < 400 && !atomic_load(&g_host.launch_entered); w++) sleep_ms(5);
        CHECK(atomic_load(&g_host.launch_entered) == 1);
        uint64_t t0 = lume_ml_mono_ms();
        fake_hub_stop(fx.hub);
        fx.hub = NULL;
        CHECK(fx_wait_done(&fx, 5000));
        CHECK(lume_ml_mono_ms() - t0 < 2000u);
        CHECK(fx.rc == 1 && fx.res.reason == LUME_ML_RT_REASON_HUB_LOST);
        CHECK(g_host.launch.resume);
        CHECK(mock_find(&fx, LUME_ML_MOCK_EV_START, -1, -1) < 0);
        fx_teardown(&fx);
    }
    /* 3. Race: even if /launch returns 0 right as QUIT arrives, never enter streaming connect. */
    {
        Fx fx;
        FxOpts o = fx_default_opts();
        CHECK(fx_setup(&fx, &o) == 0);
        g_host.launch_wait_cancel = true;
        g_host.launch_return_ok_on_cancel = true;
        fx_start(&fx);
        CHECK(ev_wait(&fx.ev, "\"event\":\"consent.pending\"", 5000));
        send_decision(&fx, "allow");
        for (int w = 0; w < 400 && !atomic_load(&g_host.launch_entered); w++) sleep_ms(5);
        CHECK(atomic_load(&g_host.launch_entered) == 1);
        uint64_t t0 = lume_ml_mono_ms();
        ctl_send(&fx, "QUIT");
        CHECK(fx_wait_done(&fx, 5000));
        CHECK(lume_ml_mono_ms() - t0 < 2000u);
        CHECK(fx.rc == 0 && fx.res.reason == LUME_ML_RT_REASON_QUIT);
        CHECK(mock_find(&fx, LUME_ML_MOCK_EV_START, -1, -1) < 0);
        CHECK(fake_hub_count(fx.hub, "\"type\":\"source.attach\"") == 0u);
        fx_teardown(&fx);
    }
    return 0;
}

static int test_runtime_reuses_resolved_ip(void) {
    for (int is_resume = 0; is_resume < 2; is_resume++) {
        Fx fx;
        FxOpts o = fx_default_opts();
        CHECK(fx_setup(&fx, &o) == 0);
        fx.cfg.host_address = "unresolvable.lume.invalid";
        pthread_mutex_lock(&g_host.mu);
        snprintf(g_host.resolved_ip, sizeof(g_host.resolved_ip), "127.0.0.1");
        if (is_resume) g_host.current_game = APP_ID;
        pthread_mutex_unlock(&g_host.mu);

        CHECK(drive_to_streaming(&fx) == 0);
        pthread_mutex_lock(&g_host.mu);
        CHECK(strcmp(g_host.find_app_addr, "unresolvable.lume.invalid") == 0);
        CHECK(strcmp(g_host.find_app_connect_ip, "127.0.0.1") == 0);
        CHECK(strcmp(g_host.launch_addr, "unresolvable.lume.invalid") == 0);
        CHECK(strcmp(g_host.launch_connect_ip, "127.0.0.1") == 0);
        CHECK(g_host.launch.resume == (is_resume != 0));
        pthread_mutex_unlock(&g_host.mu);
        pthread_mutex_lock(&fx.mock.mu);
        CHECK(strcmp(fx.mock.last_server_address, "127.0.0.1") == 0);
        CHECK(fx.mock.last_cfg.streaming_remotely == LUME_ML_STREAM_CFG_LOCAL);
        pthread_mutex_unlock(&fx.mock.mu);

        ctl_send(&fx, "QUIT");
        CHECK(fx_wait_done(&fx, 8000));
        CHECK(fx.rc == 0 && fx.res.reason == LUME_ML_RT_REASON_QUIT);
        fx_teardown(&fx);
    }
    return 0;
}

static int ipv6_loopback_unused_port(uint16_t *port_out) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_flags = AI_ADDRCONFIG;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    if (getaddrinfo("::1", NULL, &hints, &res) != 0 || !res) {
        if (res) freeaddrinfo(res);
        return -1;
    }
    freeaddrinfo(res);

    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in6 sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin6_family = AF_INET6;
    sa.sin6_addr.s6_addr[15] = 1u; /* ::1 */
    sa.sin6_port = 0;
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    socklen_t slen = sizeof(sa);
    if (getsockname(fd, (struct sockaddr *)&sa, &slen) != 0) {
        close(fd);
        return -1;
    }
    uint16_t port = ntohs(sa.sin6_port);
    close(fd);
    if (port == 0u || port == 48010u) return -1;
    *port_out = port;
    return 0;
}

static int test_ipv6_non_auto_and_cancel(void) {
    /* 1. IPv6 resolved_ip values (loopback, ULA, scoped link-local, global) never reach the
     * backend as STREAM_CFG_AUTO (which would trigger synchronous ipv4only.arpa. DNS). */
    static const struct {
        const char *ip;
        int want_mode;
    } k_v6[] = {
        { "::1", LUME_ML_STREAM_CFG_LOCAL },
        { "fd12:3456:789a::1", LUME_ML_STREAM_CFG_LOCAL },
        { "fe80::1%lo0", LUME_ML_STREAM_CFG_LOCAL },
        { "2001:db8::1", LUME_ML_STREAM_CFG_REMOTE },
    };
    for (size_t i = 0u; i < sizeof(k_v6) / sizeof(k_v6[0]); i++) {
        Fx fx;
        FxOpts o = fx_default_opts();
        CHECK(fx_setup(&fx, &o) == 0);
        fx.cfg.host_address = "unresolvable.lume.invalid";
        pthread_mutex_lock(&g_host.mu);
        snprintf(g_host.resolved_ip, sizeof(g_host.resolved_ip), "%s", k_v6[i].ip);
        snprintf(g_host.rtsp_url, sizeof(g_host.rtsp_url), "rtsp://[::1]:48010");
        pthread_mutex_unlock(&g_host.mu);

        CHECK(drive_to_streaming(&fx) == 0);
        pthread_mutex_lock(&fx.mock.mu);
        CHECK(strcmp(fx.mock.last_server_address, k_v6[i].ip) == 0);
        CHECK(fx.mock.last_cfg.streaming_remotely != LUME_ML_STREAM_CFG_AUTO);
        CHECK(fx.mock.last_cfg.streaming_remotely == k_v6[i].want_mode);
        pthread_mutex_unlock(&fx.mock.mu);

        ctl_send(&fx, "QUIT");
        CHECK(fx_wait_done(&fx, 8000));
        CHECK(fx.rc == 0 && fx.res.reason == LUME_ML_RT_REASON_QUIT);
        fx_teardown(&fx);
    }

    /* 2. Cancellation (QUIT during IPv6 connect, Hub disconnect during IPv6 launch) exits promptly. */
    {
        Fx fx;
        FxOpts o = fx_default_opts();
        CHECK(fx_setup(&fx, &o) == 0);
        fx.cfg.host_address = "unresolvable.lume.invalid";
        pthread_mutex_lock(&g_host.mu);
        snprintf(g_host.resolved_ip, sizeof(g_host.resolved_ip), "::1");
        snprintf(g_host.rtsp_url, sizeof(g_host.rtsp_url), "rtsp://[::1]:48010");
        pthread_mutex_unlock(&g_host.mu);
        fx.mock.start_delay_ms = 20000u;
        fx_start(&fx);
        CHECK(ev_wait(&fx.ev, "\"event\":\"consent.pending\"", 5000));
        send_decision(&fx, "allow");
        for (int w = 0; w < 400 && host_launch_calls() == 0; w++) sleep_ms(5);
        CHECK(host_launch_calls() == 1);
        sleep_ms(150);
        uint64_t t0 = lume_ml_mono_ms();
        ctl_send(&fx, "QUIT");
        CHECK(fx_wait_done(&fx, 6000));
        CHECK(lume_ml_mono_ms() - t0 < 3000u);
        CHECK(fx.rc == 0 && fx.res.reason == LUME_ML_RT_REASON_QUIT);
        CHECK(mock_find(&fx, LUME_ML_MOCK_EV_INTERRUPT, -1, -1) >= 0);
        CHECK(fake_hub_count(fx.hub, "\"type\":\"source.attach\"") == 0u);
        fx_teardown(&fx);
    }
    {
        Fx fx;
        FxOpts o = fx_default_opts();
        CHECK(fx_setup(&fx, &o) == 0);
        fx.cfg.host_address = "unresolvable.lume.invalid";
        pthread_mutex_lock(&g_host.mu);
        snprintf(g_host.resolved_ip, sizeof(g_host.resolved_ip), "fd12:3456:789a::1");
        g_host.launch_wait_cancel = true;
        pthread_mutex_unlock(&g_host.mu);
        fx_start(&fx);
        CHECK(ev_wait(&fx.ev, "\"event\":\"consent.pending\"", 5000));
        send_decision(&fx, "allow");
        for (int w = 0; w < 400 && !atomic_load(&g_host.launch_entered); w++) sleep_ms(5);
        CHECK(atomic_load(&g_host.launch_entered) == 1);
        uint64_t t0 = lume_ml_mono_ms();
        fake_hub_stop(fx.hub);
        fx.hub = NULL;
        CHECK(fx_wait_done(&fx, 5000));
        CHECK(lume_ml_mono_ms() - t0 < 2000u);
        CHECK(fx.rc == 1 && fx.res.reason == LUME_ML_RT_REASON_HUB_LOST);
        CHECK(mock_find(&fx, LUME_ML_MOCK_EV_START, -1, -1) < 0);
        fx_teardown(&fx);
    }

    /* 3. Live moonlight-common-c backend over IPv6 (::1): QUIT and Hub disconnect interrupt
     * LiStartConnection promptly with STREAM_CFG_LOCAL (no ipv4only.arpa. DNS probe). */
    uint16_t unused_port = 0u;
    if (lume_ml_has_limelight_backend() && ipv6_loopback_unused_port(&unused_port) == 0) {
        LumeMlBackendOps li_ops;
        CHECK(lume_ml_limelight_backend_init(&li_ops) == 0);
        for (int by_hub_loss = 0; by_hub_loss < 2; by_hub_loss++) {
            Fx fx;
            FxOpts o = fx_default_opts();
            CHECK(fx_setup(&fx, &o) == 0);
            fx.cfg.backend = &li_ops;
            fx.cfg.host_address = "unresolvable.lume.invalid";
            pthread_mutex_lock(&g_host.mu);
            snprintf(g_host.resolved_ip, sizeof(g_host.resolved_ip), "::1");
            snprintf(g_host.rtsp_url, sizeof(g_host.rtsp_url), "rtsp://[::1]:%u", (unsigned)unused_port);
            pthread_mutex_unlock(&g_host.mu);

            fx_start(&fx);
            CHECK(ev_wait(&fx.ev, "\"event\":\"consent.pending\"", 5000));
            send_decision(&fx, "allow");
            for (int w = 0; w < 400 && host_launch_calls() == 0; w++) sleep_ms(5);
            CHECK(host_launch_calls() == 1);
            sleep_ms(250); /* inside real LiStartConnection RTSP retry window on [::1]:unused_port */

            uint64_t t0 = lume_ml_mono_ms();
            if (by_hub_loss) {
                fake_hub_stop(fx.hub);
                fx.hub = NULL;
            } else {
                ctl_send(&fx, "QUIT");
            }
            CHECK(fx_wait_done(&fx, 6000));
            CHECK(lume_ml_mono_ms() - t0 < 3000u);
            if (by_hub_loss) {
                CHECK(fx.rc == 1 && fx.res.reason == LUME_ML_RT_REASON_HUB_LOST);
            } else {
                CHECK(fx.rc == 0 && fx.res.reason == LUME_ML_RT_REASON_QUIT);
                CHECK(fake_hub_count(fx.hub, "\"type\":\"source.attach\"") == 0u);
            }
            fx_teardown(&fx);
        }
    }
    return 0;
}

static int test_hub_loss_and_control_close(void) {
    {   /* The hub goes away while streaming: held input is released, exit 1. */
        Fx fx;
        FxOpts o = fx_default_opts();
        CHECK(fx_setup(&fx, &o) == 0);
        CHECK(drive_to_streaming(&fx) == 0);
        fake_hub_stop(fx.hub);
        fx.hub = NULL;
        CHECK(fx_wait_done(&fx, 8000));
        CHECK(fx.rc == 1 && fx.res.reason == LUME_ML_RT_REASON_HUB_LOST);
        CHECK(mock_find(&fx, LUME_ML_MOCK_EV_STOP, -1, -1) >= 0);
        fx_teardown(&fx);
    }
    {   /* The parent closes our stdin during the consent wait: nothing can decide any more. */
        Fx fx;
        FxOpts o = fx_default_opts();
        CHECK(fx_setup(&fx, &o) == 0);
        fx_start(&fx);
        CHECK(ev_wait(&fx.ev, "\"event\":\"consent.pending\"", 5000));
        close(fx.ctl_wr);
        fx.ctl_wr = -1;
        CHECK(fx_wait_done(&fx, 5000));
        CHECK(fx.res.reason == LUME_ML_RT_REASON_CONTROL_CLOSED);
        CHECK(host_launch_calls() == 0 && mock_find(&fx, LUME_ML_MOCK_EV_START, -1, -1) < 0);
        fx_teardown(&fx);
    }
    return 0;
}

static int test_input_gating_and_reset(void) {
    Fx fx;
    FxOpts o = fx_default_opts();
    CHECK(fx_setup(&fx, &o) == 0);
    CHECK(drive_to_streaming(&fx) == 0);
    /* A fresh connection is focused; blur it first: input is acked but never reaches the host,
     * and a garbage line gets no ok:true ack. */
    CHECK(fake_hub_send_attach(fx.hub, QOS_HIDDEN));
    CHECK(fake_hub_send_attach(fx.hub, KEY_W_DOWN));
    CHECK(fake_hub_wait_attach_acks(fx.hub, 2u, 2000));
    CHECK(fake_hub_send_attach(fx.hub, "this is not json"));
    sleep_ms(100);
    CHECK(fake_hub_attach_acks(fx.hub) == 2u);
    CHECK(mock_find(&fx, LUME_ML_MOCK_EV_KEY, KEY_W, -1) < 0);
    CHECK(fake_hub_send_attach(fx.hub, QOS_FOCUS));
    CHECK(fake_hub_send_attach(fx.hub, KEY_W_DOWN));
    CHECK(mock_wait(&fx, LUME_ML_MOCK_EV_KEY, KEY_W, LUME_ML_KEY_ACTION_DOWN, 2000));
    /* source.reset releases what is held. */
    CHECK(fake_hub_send_attach(fx.hub, "{\"v\":1,\"type\":\"source.reset\"}"));
    CHECK(mock_wait(&fx, LUME_ML_MOCK_EV_KEY, KEY_W, LUME_ML_KEY_ACTION_UP, 2000));
    /* Blurring again: the next key press is refused. */
    CHECK(fake_hub_send_attach(fx.hub, QOS_HIDDEN));
    CHECK(fake_hub_send_attach(fx.hub, KEY_W_DOWN));
    sleep_ms(100);
    pthread_mutex_lock(&fx.mock.mu);
    size_t downs = 0;
    for (size_t i = 0; i < fx.mock.event_count; i++) {
        if (fx.mock.events[i].kind == LUME_ML_MOCK_EV_KEY && fx.mock.events[i].b == LUME_ML_KEY_ACTION_DOWN) downs++;
    }
    pthread_mutex_unlock(&fx.mock.mu);
    CHECK(downs == 1u);
    ctl_send(&fx, "QUIT");
    CHECK(fx_wait_done(&fx, 8000));
    CHECK(fx.rc == 0);
    fx_teardown(&fx);
    return 0;
}

#if defined(__linux__)
/* D2 on Linux: with --media-socket the session's video goes over SOCK_SEQPACKET + memfd to the real
 * rtc/ local media receiver (the box's own path), not over LAU1. */
typedef struct D2Cap {
    pthread_mutex_t mu;
    uint32_t count;
    uint8_t first[32];
    size_t first_len;
} D2Cap;

static int d2_sink(void *ctx, uint64_t seq, uint64_t capture_ts_us, uint64_t media_pts_us, const uint8_t *au,
                   size_t len) {
    (void)seq;
    (void)capture_ts_us;
    (void)media_pts_us;
    D2Cap *c = (D2Cap *)ctx;
    pthread_mutex_lock(&c->mu);
    if (c->count == 0u) {
        c->first_len = len < sizeof(c->first) ? len : sizeof(c->first);
        memcpy(c->first, au, c->first_len);
    }
    c->count++;
    pthread_mutex_unlock(&c->mu);
    return 0;
}

static int test_d2_video_linux(void) {
    Fx fx;
    FxOpts o = fx_default_opts();
    CHECK(fx_setup(&fx, &o) == 0);
    char d2_path[200];
    snprintf(d2_path, sizeof(d2_path), "%s/d2.sock", fx.root);
    LumeLocalMediaReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.socket_path = d2_path;
    rcfg.tile_id = TILE;
    rcfg.codec = LUME_CODEC_H264;
    rcfg.ring_slots = 4u;
    LumeLocalMediaReceiver *d2 = NULL;
    CHECK(lume_local_media_receiver_create(&rcfg, &d2) == 0);
    D2Cap cap = { .mu = PTHREAD_MUTEX_INITIALIZER };
    CHECK(lume_local_media_receiver_start_pts(d2, d2_sink, &cap) == 0);
    fx.cfg.lau1_host = NULL;
    fx.cfg.lau1_port = 0u;
    fx.cfg.media_socket = d2_path;
    CHECK(drive_to_streaming(&fx) == 0);

    static const uint8_t k_sps[] = { 0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1F };
    static const uint8_t k_pps[] = { 0, 0, 0, 1, 0x68, 0xCE, 0x3C, 0x80 };
    static const uint8_t k_idr[] = { 0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21 };
    LumeMlBufferEntry e_idr = { k_idr, sizeof(k_idr), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlBufferEntry e_pps = { k_pps, sizeof(k_pps), LUME_ML_BUFFER_TYPE_PPS, &e_idr };
    LumeMlBufferEntry e_sps = { k_sps, sizeof(k_sps), LUME_ML_BUFFER_TYPE_SPS, &e_pps };
    LumeMlDecodeUnit du;
    memset(&du, 0, sizeof(du));
    du.frame_number = 1;
    du.frame_type = LUME_ML_FRAME_TYPE_IDR;
    du.buffer_list = &e_sps;
    /* The D2 connection is made right after the attach; resend the IDR until it is up. */
    for (int w = 0; w < 200; w++) {
        CHECK(lume_ml_mock_inject_video(&fx.mock, &du) == LUME_ML_DR_OK);
        pthread_mutex_lock(&cap.mu);
        uint32_t n = cap.count;
        pthread_mutex_unlock(&cap.mu);
        if (n > 0u) break;
        sleep_ms(10);
    }
    uint8_t p[] = { 0, 0, 0, 1, 0x41, 0x9A, 0xA0, 0x11 };
    LumeMlBufferEntry e = { p, sizeof(p), LUME_ML_BUFFER_TYPE_PICDATA, NULL };
    LumeMlDecodeUnit pd;
    memset(&pd, 0, sizeof(pd));
    pd.frame_number = 1000;
    pd.frame_type = LUME_ML_FRAME_TYPE_PFRAME;
    pd.buffer_list = &e;
    pthread_mutex_lock(&cap.mu);
    uint32_t before = cap.count;
    pthread_mutex_unlock(&cap.mu);
    CHECK(before > 0u);
    CHECK(lume_ml_mock_inject_video(&fx.mock, &pd) == LUME_ML_DR_OK);
    uint32_t after = before;
    for (int w = 0; w < 400 && after == before; w++) {
        sleep_ms(5);
        pthread_mutex_lock(&cap.mu);
        after = cap.count;
        pthread_mutex_unlock(&cap.mu);
    }
    CHECK(after > before);
    pthread_mutex_lock(&cap.mu);
    CHECK(cap.first_len >= sizeof(k_sps) && memcmp(cap.first, k_sps, sizeof(k_sps)) == 0);
    pthread_mutex_unlock(&cap.mu);
    CHECK(au_count(&fx.cap) == 0u); /* nothing went to LAU1 */

    CHECK(fake_hub_send_attach(fx.hub, "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":7,"
                                       "\"reason\":\"operator_close\",\"replaced_by_tile_id\":0}"));
    CHECK(fx_wait_done(&fx, 8000));
    CHECK(fx.rc == 0 && fx.res.reason == LUME_ML_RT_REASON_EVICTED);
    lume_local_media_receiver_stop(d2);
    lume_local_media_receiver_destroy(d2);
    (void)unlink(d2_path);
    fx_teardown(&fx);
    return 0;
}
#endif

int main(void) {
    (void)signal(SIGPIPE, SIG_IGN);
    if (test_state_table() != 0) return 1;
    if (test_cli_refusals() != 0) return 1;
    if (test_happy_path() != 0) return 1;
    if (test_cert_mismatch() != 0) return 1;
    if (test_host_id_mismatch() != 0) return 1;
    if (test_unpaired_and_identity_changed() != 0) return 1;
    if (test_consent_deny_and_timeout() != 0) return 1;
    if (test_launch_failure() != 0) return 1;
    if (test_host_disconnect() != 0) return 1;
    if (test_hub_rejects_auth() != 0) return 1;
    if (test_bad_hub_key_and_missing_hub() != 0) return 1;
    if (test_host_busy_resume_codec() != 0) return 1;
    if (test_abort_during_connect() != 0) return 1;
    if (test_abort_during_launch() != 0) return 1;
    if (test_runtime_reuses_resolved_ip() != 0) return 1;
    if (test_ipv6_non_auto_and_cancel() != 0) return 1;
    if (test_hub_loss_and_control_close() != 0) return 1;
    if (test_input_gating_and_reset() != 0) return 1;
#if defined(__linux__)
    if (test_d2_video_linux() != 0) return 1;
#endif
    printf("test_runtime_loopback: PASS\n");
    return 0;
}
