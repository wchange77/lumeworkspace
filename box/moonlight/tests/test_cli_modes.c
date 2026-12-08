/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Runs the real lume-moonlight binary. Only a live build (moonlight-common-c and libopus
 * linked) may claim auth_strength "cryptographic"; a build without them must say it cannot
 * stream, and nothing it prints may claim "cryptographic".
 *
 * Usage: test_cli_modes <path/to/lume-moonlight> <path/to/adapter-manifest.json>
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_ml_backend.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(expr)                                                               \
    do {                                                                          \
        if (!(expr)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
            g_failures++;                                                         \
        }                                                                         \
    } while (0)

static long long mono_ms(void) {
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000L);
}

/* Runs argv with stdout+stderr captured into out. Returns the exit status, or -1 when the
 * process had to be killed because it was still running after timeout_ms. */
static int run_capture(char *const argv[], char *out, size_t cap, int timeout_ms) {
    out[0] = '\0';
    int pfd[2];
    if (pipe(pfd) != 0) return -2;
    pid_t pid = fork();
    if (pid < 0) return -2;
    if (pid == 0) {
        int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) (void)dup2(nul, STDIN_FILENO);
        (void)dup2(pfd[1], STDOUT_FILENO);
        (void)dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]);
        close(pfd[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(pfd[1]);

    size_t total = 0u;
    long long deadline = mono_ms() + timeout_ms;
    bool killed = false;
    for (;;) {
        long long rem = deadline - mono_ms();
        if (rem <= 0) {
            (void)kill(pid, SIGKILL);
            killed = true;
            break;
        }
        struct pollfd p = { pfd[0], POLLIN, 0 };
        int pr = poll(&p, 1, (int)rem);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) continue;
        char tmp[512];
        ssize_t n = read(pfd[0], tmp, sizeof(tmp));
        if (n <= 0) break; /* EOF: the process closed its output, i.e. exited */
        if (total + (size_t)n < cap) {
            memcpy(out + total, tmp, (size_t)n);
            total += (size_t)n;
            out[total] = '\0';
        }
    }
    close(pfd[0]);
    int st = 0;
    (void)waitpid(pid, &st, 0);
    if (killed) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -2;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s <lume-moonlight> <adapter-manifest.json>\n", argv[0]);
        return 2;
    }
    char out[4096];

    const bool live = lume_ml_has_limelight_backend();

    /* No mode given: usage error. A build that cannot stream says so. */
    char *bare_argv[] = { argv[1], NULL };
    int rc = run_capture(bare_argv, out, sizeof(out), 5000);
    CHECK(rc == 2);
    CHECK(strstr(out, "Usage:") != NULL);
    CHECK((strstr(out, "cannot stream") != NULL) == !live);

    char a_help[] = "--help";
    char *help_argv[] = { argv[1], a_help, NULL };
    rc = run_capture(help_argv, out, sizeof(out), 5000);
    CHECK(rc == 0);
    CHECK(strstr(out, "--pair") != NULL);
    CHECK(strstr(out, "--run") != NULL);
    CHECK((strstr(out, "cannot stream") != NULL) == !live);

    /* The self-test passes and describes itself as a mock run in every build. */
    char a_self[] = "--self-test";
    char *self_argv[] = { argv[1], a_self, NULL };
    rc = run_capture(self_argv, out, sizeof(out), 30000);
    CHECK(rc == 0);
    CHECK(strstr(out, "\"ok\":true") != NULL);
    CHECK(strstr(out, "\"enabled\":false") != NULL);
    CHECK(strstr(out, "\"auth_strength\":\"cryptographic\"") == NULL);

    /* --manifest validates and exits 0; only a live build prints "cryptographic". */
    char a_manifest[] = "--manifest";
    char *mf_argv[] = { argv[1], a_manifest, argv[2], NULL };
    rc = run_capture(mf_argv, out, sizeof(out), 5000);
    CHECK(rc == 0);
    CHECK(strstr(out, "\"adapter\":\"moonlight\"") != NULL);
    if (live) {
        CHECK(strstr(out, "\"auth_strength\":\"cryptographic\"") != NULL);
    } else {
        CHECK(strstr(out, "\"auth_strength\":\"none\"") != NULL);
        CHECK(strstr(out, "\"auth_strength\":\"cryptographic\"") == NULL);
        CHECK(strstr(out, "cannot stream") != NULL);
    }

    /* Unknown modes are usage errors. */
    char a_bogus[] = "--bogus";
    char *bogus_argv[] = { argv[1], a_bogus, NULL };
    rc = run_capture(bogus_argv, out, sizeof(out), 5000);
    CHECK(rc == 2);

    if (g_failures != 0) {
        fprintf(stderr, "test_cli_modes: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_cli_modes: OK\n");
    return 0;
}
