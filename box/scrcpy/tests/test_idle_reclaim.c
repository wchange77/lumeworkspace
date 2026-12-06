/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Process-level regression test for the lume-scrcpy idle reclaim (Contract 6):
 * runs the real binary against a mock ADB server, a mock scrcpy-server tunnel
 * and a mock LAU1 receiver on loopback.
 *
 *  - A tile that is on screen must not be reclaimed because the phone shows a
 *    static picture (no video packets) and nobody sends input.
 *  - An adapter with no tile (consent request never answered) is still
 *    reclaimed after --idle-timeout-ms.
 */
#define _POSIX_C_SOURCE 200809L

#include "lume_scrcpy_adapter.h"
#include "lume_scrcpy_protocol.h"
#include "scrcpy_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define IDLE_TIMEOUT_MS 1000u
#define STEP_TIMEOUT_MS 5000

typedef struct Session {
    pid_t pid;
    int bus_wr;     /* child's stdin (hub bus), kept open */
    int out_rd;     /* child's stdout */
    int adb_listen;
    int shell_fd;
    int video_fd;
    int ctrl_fd;
    int lau1_fd;
    char out[16384];
    size_t out_len;
} Session;

static Session *g_session;

static void fail(const char *file, int line, const char *what) {
    fprintf(stderr, "FAIL %s:%d: %s\n", file, line, what);
    if (g_session && g_session->pid > 0) {
        (void)kill(g_session->pid, SIGKILL);
    }
    abort();
}

#define CHECK(cond)                                  \
    do {                                             \
        if (!(cond)) {                               \
            fail(__FILE__, __LINE__, #cond);         \
        }                                            \
    } while (0)

static int open_loopback_listener(uint16_t *port_out) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    int one = 1;
    CHECK(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    CHECK(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    addr.sin_port = 0;
    CHECK(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    CHECK(listen(fd, 8) == 0);
    socklen_t len = (socklen_t)sizeof(addr);
    CHECK(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    *port_out = ntohs(addr.sin_port);
    return fd;
}

static bool readable_within(int fd, int timeout_ms) {
    struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
    int prc;
    do {
        prc = poll(&pfd, 1, timeout_ms);
    } while (prc < 0 && errno == EINTR);
    return prc > 0;
}

static int accept_within(int listen_fd, int timeout_ms) {
    CHECK(readable_within(listen_fd, timeout_ms));
    int fd = accept(listen_fd, NULL, NULL);
    CHECK(fd >= 0);
    return fd;
}

static void send_str(int fd, const char *s) {
    CHECK(lume_scrcpy_write_exact(fd, (const uint8_t *)s, strlen(s)) == 0);
}

/* Reads one ADB host request ("%04x" length + body). */
static void read_adb_cmd(int fd, char *out, size_t out_cap) {
    char hex[5] = {0};
    CHECK(lume_scrcpy_read_exact(fd, (uint8_t *)hex, 4u) == 0);
    unsigned long len = strtoul(hex, NULL, 16);
    CHECK(len > 0ul && len < out_cap);
    CHECK(lume_scrcpy_read_exact(fd, (uint8_t *)out, (size_t)len) == 0);
    out[len] = '\0';
}

/* Answers one "host-serial:<serial>:forward|killforward:..." request. */
static void serve_adb_forward(int adb_listen, const char *verb) {
    int fd = accept_within(adb_listen, STEP_TIMEOUT_MS);
    char cmd[2048];
    read_adb_cmd(fd, cmd, sizeof(cmd));
    CHECK(strstr(cmd, verb) != NULL);
    send_str(fd, "OKAY");
    close(fd);
}

static void send_scrcpy_pkt(int fd, bool is_config, bool is_key, uint64_t pts_us,
                            const uint8_t *payload, size_t payload_len) {
    LumeScrcpyPacketHeader hdr = {
        .pts_us = pts_us,
        .packet_size = (uint32_t)payload_len,
        .is_config = is_config,
        .is_key_frame = is_key
    };
    uint8_t raw[LUME_SCRCPY_PACKET_HEADER_SIZE];
    CHECK(lume_scrcpy_encode_packet_header(&hdr, raw) == 0);
    CHECK(lume_scrcpy_write_exact(fd, raw, sizeof(raw)) == 0);
    CHECK(lume_scrcpy_write_exact(fd, payload, payload_len) == 0);
}

/* Appends whatever the adapter printed within timeout_ms to s->out. */
static void pump_stdout(Session *s, int timeout_ms) {
    if (!readable_within(s->out_rd, timeout_ms)) {
        return;
    }
    ssize_t got = read(s->out_rd, s->out + s->out_len, sizeof(s->out) - 1u - s->out_len);
    if (got > 0) {
        s->out_len += (size_t)got;
        s->out[s->out_len] = '\0';
    }
}

static bool wait_for_output(Session *s, const char *needle, uint64_t timeout_ms) {
    uint64_t deadline = lume_scrcpy_monotonic_ms() + timeout_ms;
    while (strstr(s->out, needle) == NULL) {
        if (lume_scrcpy_monotonic_ms() >= deadline) {
            return false;
        }
        pump_stdout(s, 20);
    }
    return true;
}

/* Starts lume-scrcpy and walks it through ADB forward, scrcpy-server launch, the
 * tunnel handshake, one CONFIG + key frame, and the LAU1 connect. After that the
 * mock phone stays silent: a static screen. */
static void start_session(Session *s, const char *req_id) {
    memset(s, 0, sizeof(*s));
    g_session = s;

    uint16_t adb_port = 0u;
    uint16_t tunnel_port = 0u;
    uint16_t lau1_port = 0u;
    s->adb_listen = open_loopback_listener(&adb_port);
    int tunnel_listen = open_loopback_listener(&tunnel_port);
    int lau1_listen = open_loopback_listener(&lau1_port);

    char adb_port_s[8];
    char tunnel_port_s[8];
    char lau1_port_s[8];
    char idle_s[16];
    (void)snprintf(adb_port_s, sizeof(adb_port_s), "%u", (unsigned)adb_port);
    (void)snprintf(tunnel_port_s, sizeof(tunnel_port_s), "%u", (unsigned)tunnel_port);
    (void)snprintf(lau1_port_s, sizeof(lau1_port_s), "%u", (unsigned)lau1_port);
    (void)snprintf(idle_s, sizeof(idle_s), "%u", (unsigned)IDLE_TIMEOUT_MS);

    char *argv[32];
    int argc = 0;
    argv[argc++] = (char *)LUME_SCRCPY_BIN;
    argv[argc++] = (char *)"--adb-host";
    argv[argc++] = (char *)"127.0.0.1";
    argv[argc++] = (char *)"--adb-port";
    argv[argc++] = adb_port_s;
    argv[argc++] = (char *)"--serial";
    argv[argc++] = (char *)"emulator-5554";
    argv[argc++] = (char *)"--new-display";
    argv[argc++] = (char *)"1280x720/240";
    argv[argc++] = (char *)"--start-app";
    argv[argc++] = (char *)"com.android.settings";
    argv[argc++] = (char *)"--tile-id";
    argv[argc++] = (char *)"2";
    argv[argc++] = (char *)"--lau1-host";
    argv[argc++] = (char *)"127.0.0.1";
    argv[argc++] = (char *)"--lau1-port";
    argv[argc++] = lau1_port_s;
    argv[argc++] = (char *)"--forward-port";
    argv[argc++] = tunnel_port_s;
    argv[argc++] = (char *)"--idle-timeout-ms";
    argv[argc++] = idle_s;
    argv[argc++] = (char *)"--heartbeat-interval-ms";
    argv[argc++] = (char *)"500";
    if (req_id) {
        argv[argc++] = (char *)"--req-id";
        argv[argc++] = (char *)req_id;
    }
    argv[argc] = NULL;

    int bus[2];
    int out[2];
    CHECK(pipe(bus) == 0);
    CHECK(pipe(out) == 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        (void)dup2(bus[0], STDIN_FILENO);
        (void)dup2(out[1], STDOUT_FILENO);
        close(bus[0]);
        close(bus[1]);
        close(out[0]);
        close(out[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(bus[0]);
    close(out[1]);
    s->pid = pid;
    s->bus_wr = bus[1];
    s->out_rd = out[0];

    /* adb forward tcp:<port> localabstract:scrcpy_<scid> */
    serve_adb_forward(s->adb_listen, ":forward:");

    /* adb shell CLASSPATH=... app_process ... (kept open: it is the server's log stream) */
    s->shell_fd = accept_within(s->adb_listen, STEP_TIMEOUT_MS);
    char cmd[2048];
    read_adb_cmd(s->shell_fd, cmd, sizeof(cmd));
    CHECK(strncmp(cmd, "host:transport:", 15u) == 0);
    send_str(s->shell_fd, "OKAY");
    read_adb_cmd(s->shell_fd, cmd, sizeof(cmd));
    CHECK(strncmp(cmd, "shell:", 6u) == 0);
    send_str(s->shell_fd, "OKAY");

    /* scrcpy-server tunnel: video socket (dummy byte), then control socket. */
    s->video_fd = accept_within(tunnel_listen, STEP_TIMEOUT_MS);
    uint8_t dummy = 0x00u;
    CHECK(lume_scrcpy_write_exact(s->video_fd, &dummy, 1u) == 0);
    s->ctrl_fd = accept_within(tunnel_listen, STEP_TIMEOUT_MS);
    close(tunnel_listen);

    uint8_t dev_meta[LUME_SCRCPY_DEVICE_NAME_SIZE];
    memset(dev_meta, 0, sizeof(dev_meta));
    memcpy(dev_meta, "Pixel 8 Pro", 11u);
    CHECK(lume_scrcpy_write_exact(s->video_fd, dev_meta, sizeof(dev_meta)) == 0);
    uint8_t vmeta[LUME_SCRCPY_VIDEO_META_SIZE];
    lume_scrcpy_put_be32(vmeta + 0, LUME_SCRCPY_CODEC_H264);
    lume_scrcpy_put_be32(vmeta + 4, 1280u);
    lume_scrcpy_put_be32(vmeta + 8, 720u);
    CHECK(lume_scrcpy_write_exact(s->video_fd, vmeta, sizeof(vmeta)) == 0);

    static const uint8_t k_sps_pps[] = {
        0x00u, 0x00u, 0x00u, 0x01u, 0x67u, 0x64u, 0x00u, 0x28u,
        0x00u, 0x00u, 0x00u, 0x01u, 0x68u, 0xEEu, 0x3Cu, 0x80u
    };
    static const uint8_t k_idr[] = { 0x00u, 0x00u, 0x00u, 0x01u, 0x65u, 0x88u, 0x84u, 0x01u, 0xAAu };
    send_scrcpy_pkt(s->video_fd, true, false, 0u, k_sps_pps, sizeof(k_sps_pps));
    send_scrcpy_pkt(s->video_fd, false, true, 100000u, k_idr, sizeof(k_idr));

    s->lau1_fd = accept_within(lau1_listen, STEP_TIMEOUT_MS);
    close(lau1_listen);
}

/* Waits for the adapter to exit, answering its final "adb forward --remove".
 * Returns the exit status, or -1 if it is still running after timeout_ms. */
static int wait_exit(Session *s, uint64_t timeout_ms) {
    uint64_t deadline = lume_scrcpy_monotonic_ms() + timeout_ms;
    for (;;) {
        int status = 0;
        pid_t got = waitpid(s->pid, &status, WNOHANG);
        CHECK(got >= 0);
        if (got == s->pid) {
            s->pid = 0;
            return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
        }
        if (lume_scrcpy_monotonic_ms() >= deadline) {
            return -1;
        }
        pump_stdout(s, 0);
        if (readable_within(s->adb_listen, 20)) {
            serve_adb_forward(s->adb_listen, ":killforward:");
        }
    }
}

static void end_session(Session *s) {
    close(s->bus_wr);
    close(s->out_rd);
    close(s->adb_listen);
    close(s->shell_fd);
    close(s->video_fd);
    close(s->ctrl_fd);
    close(s->lau1_fd);
    g_session = NULL;
}

static void test_active_tile_with_static_screen_is_not_reclaimed(void) {
    Session s;
    start_session(&s, NULL);
    CHECK(wait_for_output(&s, "\"type\":\"tile.upsert\"", STEP_TIMEOUT_MS));

    /* Static phone screen and no input for three idle timeouts. */
    int rc = wait_exit(&s, 3u * IDLE_TIMEOUT_MS);
    if (rc != -1) {
        fprintf(stderr, "lume-scrcpy exited (%d) while its tile was active; stdout:\n%s\n", rc, s.out);
    }
    CHECK(rc == -1);
    CHECK(strstr(s.out, "\"state\":\"idle\"") == NULL);
    CHECK(strstr(s.out, "\"state\":\"active\"") != NULL);

    /* Still a live session: it stops cleanly when asked to. */
    CHECK(kill(s.pid, SIGTERM) == 0);
    CHECK(wait_exit(&s, STEP_TIMEOUT_MS) == 0);
    end_session(&s);
}

static void test_unanswered_consent_request_is_reclaimed(void) {
    Session s;
    start_session(&s, "req-idle-1");
    CHECK(wait_for_output(&s, "\"type\":\"source.request\"", STEP_TIMEOUT_MS));

    /* Nobody answers the consent card: no tile, so the adapter must give up. */
    CHECK(wait_exit(&s, IDLE_TIMEOUT_MS + 3000u) == 0);
    pump_stdout(&s, 0);
    CHECK(strstr(s.out, "\"type\":\"tile.upsert\"") == NULL);
    CHECK(strstr(s.out, "\"state\":\"idle\"") != NULL);
    end_session(&s);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    test_active_tile_with_static_screen_is_not_reclaimed();
    test_unanswered_consent_request_is_reclaimed();
    printf("test_idle_reclaim OK\n");
    return 0;
}
