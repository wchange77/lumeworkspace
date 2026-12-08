/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The real lume-moonlight binary end to end, loopback only: --pair against the GameStream host
 * stand-in (real pairing cryptography), then --run with the fake hub. The other tests cover the
 * GameStream client (test_gamestream) and the runtime with fakes (test_runtime_loopback); this one
 * proves they are wired together in the shipped binary: the pairing --pair writes is the one --run
 * trusts, the host's certificate pin is enforced on the run path, consent comes before /launch,
 * and a host that does not stream (the stand-in has no RTSP) ends fail-closed, never "active".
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

#include "fake_hub.h"
#include "gs_host_stub.h"
#include "lume_ml_adapter.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/rand.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

static const char *g_bin;

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* A child with stdin and stdout on pipes; stderr goes to the test log. */
typedef struct Child {
    pid_t pid;
    int in_wr, out_rd;
    char out[16384];
    size_t len;
    int exit_code;
} Child;

static int child_start(Child *c, char *const argv[]) {
    memset(c, 0, sizeof(*c));
    int in[2], out[2];
    if (pipe(in) != 0) return -1;
    if (pipe(out) != 0) return -1;
    c->pid = fork();
    if (c->pid < 0) return -1;
    if (c->pid == 0) {
        dup2(in[0], STDIN_FILENO);
        dup2(out[1], STDOUT_FILENO);
        close(in[0]);
        close(in[1]);
        close(out[0]);
        close(out[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    c->in_wr = in[1];
    c->out_rd = out[0];
    return 0;
}

/* Reads stdout until needle appears (or, with needle NULL, until EOF); false on timeout. */
static bool child_read_until(Child *c, const char *needle, int timeout_ms) {
    uint64_t deadline = mono_ms() + (uint64_t)timeout_ms;
    for (;;) {
        c->out[c->len] = '\0';
        if (needle && strstr(c->out, needle)) return true;
        if (c->out_rd < 0) return needle == NULL;
        uint64_t now = mono_ms();
        if (now >= deadline) return false;
        struct pollfd p = {.fd = c->out_rd, .events = POLLIN};
        int r = poll(&p, 1, (int)(deadline - now));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        ssize_t n = read(c->out_rd, c->out + c->len, sizeof(c->out) - 1u - c->len);
        if (n <= 0 || c->len + (size_t)n + 1u >= sizeof(c->out)) {
            if (n > 0) c->len += (size_t)n;
            close(c->out_rd);
            c->out_rd = -1;
            continue;
        }
        c->len += (size_t)n;
    }
}

/* Waits for EOF and exit; kills the child after timeout_ms. Returns the exit code (128+sig if killed). */
static int child_finish(Child *c, int timeout_ms) {
    bool eof = child_read_until(c, NULL, timeout_ms);
    if (!eof) kill(c->pid, SIGKILL);
    if (c->out_rd >= 0) close(c->out_rd);
    if (c->in_wr >= 0) close(c->in_wr);
    c->out_rd = c->in_wr = -1;
    int status = 0;
    waitpid(c->pid, &status, 0);
    c->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    c->out[c->len] = '\0';
    return c->exit_code;
}

typedef struct Fx {
    char root[160], state[192], hub_sock[192], hub_key[192];
    char http[8], https[8];
    uint8_t seed[32];
    GsStub *stub;
    FakeHub *hub;
} Fx;

static int fx_setup(Fx *fx) {
    memset(fx, 0, sizeof(*fx));
    const char *base = getenv("TMPDIR");
    if (!base || base[0] == '\0') base = "/tmp";
    snprintf(fx->root, sizeof(fx->root), "%s/lmle_XXXXXX", base);
    CHECK(mkdtemp(fx->root) != NULL);
    snprintf(fx->state, sizeof(fx->state), "%s/state", fx->root);
    snprintf(fx->hub_sock, sizeof(fx->hub_sock), "%s/hub.sock", fx->root);
    snprintf(fx->hub_key, sizeof(fx->hub_key), "%s/hub.key", fx->root);
    CHECK(RAND_bytes(fx->seed, sizeof(fx->seed)) == 1);
    int fd = open(fx->hub_key, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, fx->seed, sizeof(fx->seed)) == (ssize_t)sizeof(fx->seed));
    close(fd);
    GsStubConfig cfg = {.typed_pin = "4821", .hostname = "Study PC"};
    fx->stub = gs_stub_start(&cfg);
    CHECK(fx->stub != NULL);
    snprintf(fx->http, sizeof(fx->http), "%u", (unsigned)gs_stub_http_port(fx->stub));
    snprintf(fx->https, sizeof(fx->https), "%u", (unsigned)gs_stub_https_port(fx->stub));
    fx->hub = fake_hub_start(fx->hub_sock, fx->seed, NULL);
    CHECK(fx->hub != NULL);
    return 0;
}

static void fx_teardown(Fx *fx) {
    fake_hub_stop(fx->hub);
    gs_stub_stop(fx->stub);
    gs_stub_release_shared_keys();
    /* The state dir holds client.key, client.crt and trusted_hosts.tsv (see lume_ml_gamestream.h). */
    static const char *const k_state_files[] = {"client.key", "client.crt", "trusted_hosts.tsv"};
    char p[256];
    for (size_t i = 0; i < sizeof(k_state_files) / sizeof(k_state_files[0]); i++) {
        snprintf(p, sizeof(p), "%s/%s", fx->state, k_state_files[i]);
        (void)unlink(p);
    }
    (void)rmdir(fx->state);
    (void)unlink(fx->hub_sock);
    (void)unlink(fx->hub_key);
    (void)rmdir(fx->root);
}

/* Runs lume-moonlight --run against the fixture with the given host id; stdin stays open. */
static int run_start(Fx *fx, Child *c, const char *host_id) {
    char *argv[] = {(char *)g_bin, "--run", "--host", "127.0.0.1", "--http-port", fx->http, "--https-port", fx->https,
                    "--host-id", (char *)host_id, "--state-dir", fx->state, "--tile-id", "4",
                    "--hub-socket", fx->hub_sock, "--hub-keyfile", fx->hub_key, "--lau1", "127.0.0.1:9",
                    "--consent-timeout-ms", "10000", "--heartbeat-interval-ms", "500", NULL};
    return child_start(c, argv);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s PATH_TO_lume-moonlight\n", argv[0]);
        return 2;
    }
    g_bin = argv[1];
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    const bool live = lume_ml_has_limelight_backend();

    Fx fx;
    if (fx_setup(&fx) != 0) return 1;

    /* 1. Pair through the CLI, with the PIN the host's user typed. */
    Child c;
    {
        char *pair_argv[] = {(char *)g_bin, "--pair", "--host", "127.0.0.1", "--http-port", fx.http, "--https-port",
                             fx.https, "--state-dir", fx.state, "--pin", "4821", "--name", "LumeBox", NULL};
        CHECK(child_start(&c, pair_argv) == 0);
        CHECK(child_finish(&c, 60000) == 0);
        CHECK(strstr(c.out, "\"event\":\"pair.done\"") != NULL);
        CHECK(strstr(c.out, "\"host_id\":\"" GS_STUB_UNIQUE_ID "\"") != NULL);
        CHECK(gs_stub_paired_count(fx.stub) == 1u);
        printf("PASS pair through the CLI\n");
    }
    const uint32_t https_before = gs_stub_https_requests_parsed(fx.stub);

    if (!live) {
        /* A build without moonlight-common-c refuses --run before touching host or hub. */
        CHECK(run_start(&fx, &c, GS_STUB_UNIQUE_ID) == 0);
        CHECK(child_finish(&c, 30000) == 2);
        CHECK(strstr(c.out, "\"reason\":\"not_enabled\"") != NULL);
        CHECK(fake_hub_connections(fx.hub) == 0u);
        CHECK(gs_stub_https_requests_parsed(fx.stub) == https_before);
        printf("PASS --run refuses in a build that cannot stream\n");
        fx_teardown(&fx);
        printf("ALL PASS (pair-only build)\n");
        return 0;
    }

    /* 2. A host id that was never paired: refused before hub or host is contacted. */
    CHECK(run_start(&fx, &c, "SOME-OTHER-HOST") == 0);
    CHECK(child_finish(&c, 30000) == 3);
    CHECK(strstr(c.out, "\"detail\":\"unpaired\"") != NULL);
    CHECK(fake_hub_connections(fx.hub) == 0u);
    CHECK(gs_stub_https_requests_parsed(fx.stub) == https_before);
    printf("PASS unpaired host refused before anything is contacted\n");

    /* 3. The host now presents another certificate: TLS refused, the hub never hears of it. */
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_HTTPS_CERT_DIFFERS, 0, NULL);
    CHECK(run_start(&fx, &c, GS_STUB_UNIQUE_ID) == 0);
    CHECK(child_finish(&c, 30000) == 3);
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_NONE, 0, NULL);
    CHECK(strstr(c.out, "\"detail\":\"cert_mismatch\"") != NULL);
    CHECK(fake_hub_count(fx.hub, "\"type\":\"source.request\"") == 0u);
    CHECK(gs_stub_https_requests_parsed(fx.stub) == https_before);
    printf("PASS changed host certificate refused, no source.request\n");

    /* 3b. Valid pinned certificate, but HTTPS /serverinfo reports a different uniqueid: refused
     * before submitting consent to the hub. */
    gs_stub_set_https_unique_id(fx.stub, "SPOOFED-RUNTIME-HOST-ID");
    CHECK(run_start(&fx, &c, GS_STUB_UNIQUE_ID) == 0);
    CHECK(child_finish(&c, 30000) == 3);
    gs_stub_set_https_unique_id(fx.stub, NULL);
    CHECK(strstr(c.out, "\"reason\":\"refused\",\"detail\":\"host_id_mismatch\"") != NULL);
    CHECK(fake_hub_count(fx.hub, "\"type\":\"source.request\"") == 0u);
    printf("PASS mismatched HTTPS host_id refused, no source.request\n");

    /* 4. Consent, then /launch with the stream's key; the stand-in has no RTSP, so the session must end
     * as connect_failed: never attached, never "active". */
    uint64_t t0 = mono_ms();
    CHECK(run_start(&fx, &c, GS_STUB_UNIQUE_ID) == 0);
    CHECK(child_read_until(&c, "\"event\":\"consent.pending\"", 30000));
    printf("  [%llu ms] consent.pending\n", (unsigned long long)(mono_ms() - t0));
    CHECK(fake_hub_wait(fx.hub, "\"type\":\"source.request\"", 1u, 5000));
    char req[2048];
    CHECK(fake_hub_nth(fx.hub, "\"type\":\"source.request\"", 0u, req, sizeof(req), NULL));
    CHECK(strstr(req, "\"cryptographic\"") != NULL);
    char server_fp[65];
    gs_stub_server_cert_fp(fx.stub, server_fp);
    char peer[96];
    snprintf(peer, sizeof(peer), "ml-cert:%s", server_fp);
    CHECK(strstr(req, peer) != NULL);
    GsStubLaunch launch;
    CHECK(!gs_stub_last_launch(fx.stub, &launch)); /* nothing launched before consent */

    const char *rq = strstr(c.out, "\"req_id\":\"");
    CHECK(rq != NULL);
    rq += strlen("\"req_id\":\"");
    const char *rq_end = strchr(rq, '"');
    CHECK(rq_end != NULL && rq_end - rq < 64);
    char decision[256];
    int n = snprintf(decision, sizeof(decision),
                     "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"%.*s\",\"action\":\"allow\",\"base_rev\":0}\n",
                     (int)(rq_end - rq), rq);
    CHECK(write(c.in_wr, decision, (size_t)n) == n);
    printf("  [%llu ms] allow sent\n", (unsigned long long)(mono_ms() - t0));
    int code = child_finish(&c, 60000);
    printf("  [%llu ms] exited\n", (unsigned long long)(mono_ms() - t0));
    printf("  --run output:\n%s", c.out);
    CHECK(code == 1);
    CHECK(strstr(c.out, "\"reason\":\"connect_failed\"") != NULL);
    CHECK(strstr(c.out, "\"event\":\"streaming\"") == NULL);
    CHECK(gs_stub_last_launch(fx.stub, &launch));
    CHECK(launch.count == 1u && !launch.resume);
    CHECK(launch.app_id == GS_STUB_APP_DESKTOP_ID);
    CHECK(strlen(launch.rikey) == 32u && launch.rikeyid_value != 0);
    CHECK(gs_stub_bad_requests(fx.stub) == 0u);
    CHECK(fake_hub_count(fx.hub, "\"type\":\"source.attach\"") == 0u);
    CHECK(fake_hub_count(fx.hub, "\"state\":\"active\"") == 0u);
    printf("PASS consent, pinned /launch, then fail-closed when the host does not stream\n");

    /* 5. moonlight-common-c retries a refused RTSP connect for 10 s (the host may still be starting
     * the stream): QUIT in that window must interrupt the real LiStartConnection, not wait it out. */
    t0 = mono_ms();
    CHECK(run_start(&fx, &c, GS_STUB_UNIQUE_ID) == 0);
    CHECK(child_read_until(&c, "\"event\":\"consent.pending\"", 30000));
    rq = strstr(c.out, "\"req_id\":\"");
    CHECK(rq != NULL);
    rq += strlen("\"req_id\":\"");
    rq_end = strchr(rq, '"');
    CHECK(rq_end != NULL && rq_end - rq < 64);
    n = snprintf(decision, sizeof(decision),
                 "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"%.*s\",\"action\":\"allow\",\"base_rev\":0}\n",
                 (int)(rq_end - rq), rq);
    CHECK(write(c.in_wr, decision, (size_t)n) == n);
    uint64_t launch_deadline = mono_ms() + 10000u;
    while ((!gs_stub_last_launch(fx.stub, &launch) || launch.count < 2u) && mono_ms() < launch_deadline) {
        struct timespec ts = {0, 20 * 1000000L};
        nanosleep(&ts, NULL);
    }
    CHECK(launch.count == 2u);
    struct timespec settle = {1, 0}; /* well inside the 10 s retry window */
    nanosleep(&settle, NULL);
    uint64_t quit_at = mono_ms();
    CHECK(write(c.in_wr, "QUIT\n", 5) == 5);
    code = child_finish(&c, 30000);
    uint64_t quit_ms = mono_ms() - quit_at;
    printf("  [%llu ms] exited %llu ms after QUIT\n", (unsigned long long)(mono_ms() - t0), (unsigned long long)quit_ms);
    CHECK(code == 0);
    CHECK(strstr(c.out, "\"reason\":\"quit\"") != NULL);
    CHECK(quit_ms < 3000u);
    CHECK(fake_hub_count(fx.hub, "\"type\":\"source.attach\"") == 0u);
    CHECK(fake_hub_count(fx.hub, "\"state\":\"active\"") == 0u);
    printf("PASS QUIT interrupts the real connect\n");

    /* 6. Stalled HTTPS /launch: QUIT must abort the in-flight HTTPS request promptly instead of
     * waiting out the 10 s request timeout, and never enter streaming. */
    t0 = mono_ms();
    uint32_t launches_before = gs_stub_request_count(fx.stub, "/launch", true);
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_STALL, 0, "/launch");
    CHECK(run_start(&fx, &c, GS_STUB_UNIQUE_ID) == 0);
    CHECK(child_read_until(&c, "\"event\":\"consent.pending\"", 30000));
    rq = strstr(c.out, "\"req_id\":\"");
    CHECK(rq != NULL);
    rq += strlen("\"req_id\":\"");
    rq_end = strchr(rq, '"');
    CHECK(rq_end != NULL && rq_end - rq < 64);
    n = snprintf(decision, sizeof(decision),
                 "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"%.*s\",\"action\":\"allow\",\"base_rev\":0}\n",
                 (int)(rq_end - rq), rq);
    CHECK(write(c.in_wr, decision, (size_t)n) == n);
    launch_deadline = mono_ms() + 10000u;
    while (gs_stub_request_count(fx.stub, "/launch", true) <= launches_before && mono_ms() < launch_deadline) {
        struct timespec ts = {0, 20 * 1000000L};
        nanosleep(&ts, NULL);
    }
    CHECK(gs_stub_request_count(fx.stub, "/launch", true) > launches_before);
    quit_at = mono_ms();
    CHECK(write(c.in_wr, "QUIT\n", 5) == 5);
    code = child_finish(&c, 30000);
    quit_ms = mono_ms() - quit_at;
    printf("  [%llu ms] exited %llu ms after QUIT during stalled /launch\n",
           (unsigned long long)(mono_ms() - t0), (unsigned long long)quit_ms);
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_NONE, 0, NULL);
    CHECK(code == 0);
    CHECK(strstr(c.out, "\"reason\":\"quit\"") != NULL);
    CHECK(quit_ms < 3000u);
    CHECK(fake_hub_count(fx.hub, "\"type\":\"source.attach\"") == 0u);
    CHECK(fake_hub_count(fx.hub, "\"state\":\"active\"") == 0u);
    printf("PASS QUIT aborts stalled HTTPS /launch promptly\n");

    fx_teardown(&fx);
    printf("ALL PASS (live build)\n");
    return 0;
}
