/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Runs the real lume-miracast binary. In v0.6.0 receiving a session is not enabled:
 * --serve must refuse with exit status 3 and say so, instead of listening on loopback
 * and printing a source.request for a session that can never start.
 *
 * Usage: test_serve_not_enabled <path/to/lume-miracast>
 */
#define _POSIX_C_SOURCE 200809L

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
    if (argc != 2) {
        fprintf(stderr, "usage: %s <lume-miracast>\n", argv[0]);
        return 2;
    }
    char out[4096];

    /* An unusual port: if --serve ever listens again this must not collide with a real 7250. */
    char a_serve[] = "--serve", a_port[] = "--listen-port", a_portv[] = "47251";
    char *serve_argv[] = { argv[1], a_serve, a_port, a_portv, NULL };
    int rc = run_capture(serve_argv, out, sizeof(out), 5000);
    CHECK(rc != -1); /* -1: it was still serving after 5 s */
    CHECK(rc == 3);
    CHECK(strstr(out, "not enabled in v0.6.0") != NULL);
    CHECK(strstr(out, "source.request") == NULL);
    CHECK(strstr(out, "adapter.heartbeat") == NULL);

    char a_help[] = "--help";
    char *help_argv[] = { argv[1], a_help, NULL };
    rc = run_capture(help_argv, out, sizeof(out), 5000);
    CHECK(rc == 0);
    CHECK(strstr(out, "not enabled in v0.6.0") != NULL);

    /* The protocol self-test is untouched. */
    char a_self[] = "--self-test";
    char *self_argv[] = { argv[1], a_self, NULL };
    rc = run_capture(self_argv, out, sizeof(out), 20000);
    CHECK(rc == 0);
    CHECK(strstr(out, "\"ok\":true") != NULL);

    if (g_failures != 0) {
        fprintf(stderr, "test_serve_not_enabled: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_serve_not_enabled: OK\n");
    return 0;
}
