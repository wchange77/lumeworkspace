/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Drives the real lume-stream and lume-dlna-dmr binaries the way a peer would.
 * In v0.6.0 neither has a media pipeline behind it, so a caller must get an explicit
 * "not enabled" failure: never an "ok" ack, never a SOAP success.
 *
 * Usage: test_daemons_not_enabled <path/to/lume-stream> <path/to/lume-dlna-dmr>
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_stream_dlna.h"
#include "lume_stream_handoff.h"
#include "stream_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(expr)                                                               \
    do {                                                                          \
        if (!(expr)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
            g_failures++;                                                         \
        }                                                                         \
    } while (0)

static const char *short_tmp_dir(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || tmp[0] == '\0' || strlen(tmp) > 48u) tmp = "/tmp";
    return tmp;
}

/* Starts `argv[0]` with stdin/stdout on /dev/null and stderr in `stderr_path`. */
static pid_t spawn_daemon(char *const argv[], const char *stderr_path) {
    pid_t pid = fork();
    if (pid != 0) return pid;
    int err_fd = open(stderr_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    int nul_fd = open("/dev/null", O_RDWR);
    if (err_fd < 0 || nul_fd < 0) _exit(126);
    (void)dup2(nul_fd, STDIN_FILENO);
    (void)dup2(nul_fd, STDOUT_FILENO);
    (void)dup2(err_fd, STDERR_FILENO);
    execv(argv[0], argv);
    _exit(127);
}

/* SIGTERM, then wait up to 5 s (SIGKILL after that). Returns the exit code, or -1. */
static int stop_daemon(pid_t pid) {
    if (pid <= 0) return -1;
    (void)kill(pid, SIGTERM);
    uint64_t deadline = lume_stream_mono_ms() + 5000u;
    for (;;) {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        if (r < 0) return -1;
        if (lume_stream_mono_ms() >= deadline) {
            (void)kill(pid, SIGKILL);
            (void)waitpid(pid, &st, 0);
            return -1;
        }
        lume_stream_sleep_ms(20u);
    }
}

static bool file_contains(const char *path, const char *needle) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char buf[4096];
    size_t n = fread(buf, 1u, sizeof(buf) - 1u, f);
    fclose(f);
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

static void test_lume_stream_refuses_handoff(const char *bin) {
    char sock_path[96], err_path[96];
    snprintf(sock_path, sizeof(sock_path), "%s/lume_sd_%u.sock", short_tmp_dir(),
             (unsigned)(getpid() & 0xFFFFu));
    snprintf(err_path, sizeof(err_path), "%s/lume_sd_%u.err", short_tmp_dir(),
             (unsigned)(getpid() & 0xFFFFu));
    (void)unlink(sock_path);

    char arg_handoff[] = "--handoff-unix";
    char *argv[] = { (char *)bin, arg_handoff, sock_path, NULL };
    pid_t pid = spawn_daemon(argv, err_path);
    CHECK(pid > 0);

    const char *play_msg =
        "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"play\","
        "\"url\":\"https://media.example/video.m3u8\",\"pos\":0.0,\"rate\":1.0,\"tile_id\":9003,\"epoch\":1}";
    char ack[256];
    ack[0] = '\0';
    int rc = -ENOENT;
    uint64_t deadline = lume_stream_mono_ms() + 5000u;
    while (lume_stream_mono_ms() < deadline) {
        rc = lume_handoff_send_line(sock_path, play_msg, ack, sizeof(ack));
        if (rc == 0) break;
        lume_stream_sleep_ms(50u);
    }
    CHECK(rc == 0);
    CHECK(strstr(ack, "\"ok\":true") == NULL);
    CHECK(strstr(ack, "\"ok\":false") != NULL);
    CHECK(strstr(ack, "\"error_code\":\"not_enabled\"") != NULL);

    CHECK(stop_daemon(pid) == 0);
    CHECK(file_contains(err_path, "not enabled in v0.6.0"));
    (void)unlink(err_path);
    (void)unlink(sock_path);
}

static uint16_t pick_free_loopback_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0u;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    (void)inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    socklen_t slen = sizeof(sa);
    uint16_t port = 0u;
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0 &&
        getsockname(fd, (struct sockaddr *)&sa, &slen) == 0) {
        port = ntohs(sa.sin_port);
    }
    close(fd);
    return port;
}

static void soap_post(uint16_t port, const char *action, const char *body, char *out, size_t cap) {
    out[0] = '\0';
    int fd = -1;
    uint64_t deadline = lume_stream_mono_ms() + 5000u;
    while (lume_stream_mono_ms() < deadline) {
        fd = lume_stream_tcp_connect("127.0.0.1", port, 500u);
        if (fd >= 0) break;
        lume_stream_sleep_ms(50u);
    }
    CHECK(fd >= 0);
    if (fd < 0) return;

    char req[2048];
    int n = snprintf(req, sizeof(req),
                     "POST /AVTransport/control HTTP/1.1\r\n"
                     "Host: 127.0.0.1\r\n"
                     "SOAPACTION: \"urn:schemas-upnp-org:service:AVTransport:1#%s\"\r\n"
                     "Content-Type: text/xml; charset=\"utf-8\"\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n\r\n%s",
                     action, strlen(body), body);
    CHECK(n > 0 && (size_t)n < sizeof(req));
    CHECK(lume_stream_write_all(fd, req, (size_t)n) == 0);
    size_t total = 0u;
    while (total + 1u < cap) {
        ssize_t r = read(fd, out + total, cap - 1u - total);
        if (r <= 0) break;
        total += (size_t)r;
    }
    out[total] = '\0';
    close(fd);
}

static void test_lume_dlna_dmr_refuses_cast(const char *bin) {
    char err_path[96], port_str[16];
    snprintf(err_path, sizeof(err_path), "%s/lume_dd_%u.err", short_tmp_dir(),
             (unsigned)(getpid() & 0xFFFFu));
    uint16_t port = pick_free_loopback_port();
    CHECK(port != 0u);
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    char arg_bind[] = "--bind", arg_addr[] = "127.0.0.1", arg_port[] = "--port";
    char *argv[] = { (char *)bin, arg_bind, arg_addr, arg_port, port_str, NULL };
    pid_t pid = spawn_daemon(argv, err_path);
    CHECK(pid > 0);

    char resp[4096];
    soap_post(port, "SetAVTransportURI",
              "<s:Envelope><s:Body><u:SetAVTransportURI>"
              "<InstanceID>0</InstanceID>"
              "<CurrentURI>https://media.example/movie.mp4</CurrentURI>"
              "</u:SetAVTransportURI></s:Body></s:Envelope>",
              resp, sizeof(resp));
    CHECK(strstr(resp, "SetAVTransportURIResponse") == NULL);
    CHECK(strstr(resp, " 500 ") != NULL);
    CHECK(strstr(resp, "<errorCode>501</errorCode>") != NULL);
    CHECK(strstr(resp, LUME_DLNA_NOT_ENABLED_DESC) != NULL);

    soap_post(port, "Play",
              "<s:Envelope><s:Body><u:Play><InstanceID>0</InstanceID><Speed>1</Speed></u:Play>"
              "</s:Body></s:Envelope>",
              resp, sizeof(resp));
    CHECK(strstr(resp, "PlayResponse") == NULL);
    CHECK(strstr(resp, "<errorCode>501</errorCode>") != NULL);

    CHECK(stop_daemon(pid) == 0);
    CHECK(file_contains(err_path, "not enabled in v0.6.0"));
    (void)unlink(err_path);
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s <lume-stream> <lume-dlna-dmr>\n", argv[0]);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    test_lume_stream_refuses_handoff(argv[1]);
    test_lume_dlna_dmr_refuses_cast(argv[2]);
    if (g_failures != 0) {
        fprintf(stderr, "test_daemons_not_enabled: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_daemons_not_enabled: OK\n");
    return 0;
}
