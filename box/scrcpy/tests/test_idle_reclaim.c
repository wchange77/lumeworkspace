/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Process-level regression test for the lume-scrcpy idle reclaim (Contract 6):
 * runs the real binary against a mock ADB server, a mock scrcpy-server tunnel
 * and a mock LAU1 receiver on loopback.
 *
 *  - A tile that is on screen must not be reclaimed because the phone shows a
 *    static picture (no video packets) and nobody sends input, whether the hub
 *    bus is attached on stdin or the adapter was started from a terminal.
 *  - Once an attached hub bus has closed, nobody can evict the tile any more:
 *    the adapter is reclaimed after --idle-timeout-ms.
 *  - An adapter with no tile (consent request never answered) is reclaimed
 *    after --idle-timeout-ms.
 */
#define _XOPEN_SOURCE 700 /* posix_openpt() */

#include "lume_scrcpy_adapter.h"
#include "lume_scrcpy_protocol.h"
#include "lume_scrcpy_uhid.h"
#include "scrcpy_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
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
/* Deadline for an expected exit. Generous for a loaded CI runner; an adapter that
 * is wrongly kept alive never exits, so the check stays meaningful. */
#define EXIT_DEADLINE_MS (IDLE_TIMEOUT_MS + 10000u)

typedef enum StdinKind {
    STDIN_HUB_BUS, /* pipe held open by the test, like the hub's Contract 3 bus */
    STDIN_TERMINAL, /* a tty: started by hand, there is no bus */
    STDIN_HUB_PIPE, /* --hub-pipe --uhid directly on pipes, simulating supervised TLS pipe */
    STDIN_TLS
} StdinKind;

typedef struct Session {
    pid_t pid;
    int bus_wr;     /* our end of the child's stdin: bus pipe writer or pty master */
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

static void write_pipe_str(int fd, const char *s) {
    size_t len = strlen(s);
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, s + off, len - off);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        CHECK(n > 0);
        off += (size_t)n;
    }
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
static void start_session(Session *s, StdinKind stdin_kind, const char *req_id) {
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
    (void)snprintf(idle_s, sizeof(idle_s), "%u",
                   (stdin_kind == STDIN_TLS || stdin_kind == STDIN_HUB_PIPE) ? 10000u : IDLE_TIMEOUT_MS);

    char *argv[48];
    int argc = 0;
    if (stdin_kind == STDIN_TLS) {
        argv[argc++] = getenv("LUME_SCRCPY_HUB_BIN");
        argv[argc++] = (char *)"scrcpy";
        argv[argc++] = (char *)"--address";
        argv[argc++] = getenv("LUME_SCRCPY_TEST_ADDRESS");
        argv[argc++] = (char *)"--pin";
        argv[argc++] = getenv("LUME_SCRCPY_TEST_PIN");
        argv[argc++] = (char *)"--identity";
        argv[argc++] = getenv("LUME_SCRCPY_TEST_IDENTITY");
        for (int i = 0; i < argc; i++) CHECK(argv[i] != NULL);
        argv[argc++] = (char *)"--adapter";
        argv[argc++] = (char *)LUME_SCRCPY_BIN;
        argv[argc++] = (char *)"--";
        argv[argc++] = (char *)"--uhid";
    } else {
        argv[argc++] = (char *)LUME_SCRCPY_BIN;
        if (stdin_kind == STDIN_HUB_PIPE) {
            argv[argc++] = (char *)"--hub-pipe";
            argv[argc++] = (char *)"--uhid";
        }
    }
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

    int child_stdin = -1;
    int our_end = -1;
    if (stdin_kind == STDIN_TERMINAL) {
        our_end = posix_openpt(O_RDWR | O_NOCTTY);
        CHECK(our_end >= 0);
        CHECK(grantpt(our_end) == 0);
        CHECK(unlockpt(our_end) == 0);
        const char *slave = ptsname(our_end);
        CHECK(slave != NULL);
        child_stdin = open(slave, O_RDWR | O_NOCTTY);
        CHECK(child_stdin >= 0);
    } else {
        int bus[2];
        CHECK(pipe(bus) == 0);
        child_stdin = bus[0];
        our_end = bus[1];
    }
    int out[2];
    CHECK(pipe(out) == 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        (void)dup2(child_stdin, STDIN_FILENO);
        (void)dup2(out[1], STDOUT_FILENO);
        close(child_stdin);
        close(our_end);
        close(out[0]);
        close(out[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(child_stdin);
    close(out[1]);
    s->pid = pid;
    s->bus_wr = our_end;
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
    if (s->bus_wr >= 0) {
        close(s->bus_wr);
    }
    close(s->out_rd);
    close(s->adb_listen);
    close(s->shell_fd);
    close(s->video_fd);
    close(s->ctrl_fd);
    close(s->lau1_fd);
    g_session = NULL;
}

/* Static phone screen and no input for three idle timeouts: the tile must survive,
 * and the session must still stop cleanly when asked to. */
static void expect_static_tile_survives(StdinKind stdin_kind) {
    Session s;
    start_session(&s, stdin_kind, NULL);
    CHECK(wait_for_output(&s, "\"type\":\"tile.upsert\"", STEP_TIMEOUT_MS));

    int rc = wait_exit(&s, 3u * IDLE_TIMEOUT_MS);
    if (rc != -1) {
        fprintf(stderr, "lume-scrcpy (stdin: %s) exited (%d) while its tile was active; stdout:\n%s\n",
                stdin_kind == STDIN_TERMINAL ? "terminal" : "hub bus", rc, s.out);
    }
    CHECK(rc == -1);
    CHECK(strstr(s.out, "\"state\":\"idle\"") == NULL);
    CHECK(strstr(s.out, "\"state\":\"active\"") != NULL);

    CHECK(kill(s.pid, SIGTERM) == 0);
    CHECK(wait_exit(&s, EXIT_DEADLINE_MS) == 0);
    end_session(&s);
}

static void test_active_tile_with_static_screen_is_not_reclaimed(void) {
    expect_static_tile_survives(STDIN_HUB_BUS);
}

/* Started by hand from a terminal (as in docs/HIL_CHECKLIST.md): no bus to lose. */
static void test_terminal_launch_with_static_screen_is_not_reclaimed(void) {
    expect_static_tile_survives(STDIN_TERMINAL);
}

/* One more frame from the phone. The adapter may already have exited, so a failed
 * write is not an error here (SIGPIPE is ignored in main). */
static void send_moving_frame(int fd, uint64_t pts_us) {
    static const uint8_t k_frame[] = { 0x00u, 0x00u, 0x00u, 0x01u, 0x65u, 0x88u, 0x84u, 0x01u, 0xAAu };
    LumeScrcpyPacketHeader hdr = {
        .pts_us = pts_us,
        .packet_size = (uint32_t)sizeof(k_frame),
        .is_config = false,
        .is_key_frame = true
    };
    uint8_t raw[LUME_SCRCPY_PACKET_HEADER_SIZE];
    CHECK(lume_scrcpy_encode_packet_header(&hdr, raw) == 0);
    if (lume_scrcpy_write_exact(fd, raw, sizeof(raw)) == 0) {
        (void)lume_scrcpy_write_exact(fd, k_frame, sizeof(k_frame));
    }
}

/* The hub dies: its bus closes while the phone and the LAU1 peer stay connected.
 * Nobody can evict the tile any more, so it must not linger, whether the phone
 * screen is static or keeps sending frames. */
static void expect_reclaimed_after_bus_loss(bool moving_screen) {
    Session s;
    start_session(&s, STDIN_HUB_BUS, NULL);
    CHECK(wait_for_output(&s, "\"type\":\"tile.upsert\"", STEP_TIMEOUT_MS));

    close(s.bus_wr);
    s.bus_wr = -1;
    uint64_t t_closed = lume_scrcpy_monotonic_ms();
    uint64_t pts_us = 200000u;
    int rc = -1;
    while (rc == -1 && lume_scrcpy_monotonic_ms() - t_closed < EXIT_DEADLINE_MS) {
        if (moving_screen) {
            send_moving_frame(s.video_fd, pts_us);
            pts_us += 100000u;
        }
        rc = wait_exit(&s, 100u);
    }
    uint64_t elapsed = lume_scrcpy_monotonic_ms() - t_closed;
    if (rc != 0) {
        fprintf(stderr, "lume-scrcpy (%s screen) still running (%d) %llu ms after its bus closed; stdout:\n%s\n",
                moving_screen ? "moving" : "static", rc, (unsigned long long)elapsed, s.out);
    }
    CHECK(rc == 0);
    /* Reclaimed by the idle timeout, not killed by the bus loss itself. */
    CHECK(elapsed >= IDLE_TIMEOUT_MS / 2u);
    pump_stdout(&s, 0);
    CHECK(strstr(s.out, "\"state\":\"idle\"") != NULL);
    end_session(&s);
}

static void test_active_tile_is_reclaimed_after_bus_loss(void) {
    expect_reclaimed_after_bus_loss(false);
}

static void test_moving_screen_does_not_outlive_a_lost_bus(void) {
    expect_reclaimed_after_bus_loss(true);
}

static void test_unanswered_consent_request_is_reclaimed(void) {
    Session s;
    start_session(&s, STDIN_HUB_BUS, "req-idle-1");
    CHECK(wait_for_output(&s, "\"type\":\"source.request\"", STEP_TIMEOUT_MS));

    /* Nobody answers the consent card: no tile, so the adapter must give up. */
    CHECK(wait_exit(&s, EXIT_DEADLINE_MS) == 0);
    pump_stdout(&s, 0);
    CHECK(strstr(s.out, "\"type\":\"tile.upsert\"") == NULL);
    CHECK(strstr(s.out, "\"state\":\"idle\"") != NULL);
    end_session(&s);
}

static void expect_ctrl(int fd, const uint8_t *expected, size_t len) {
    uint8_t actual[256];
    CHECK(len <= sizeof(actual));
    CHECK(readable_within(fd, STEP_TIMEOUT_MS));
    CHECK(lume_scrcpy_read_exact(fd, actual, len) == 0);
    CHECK(memcmp(actual, expected, len) == 0);
}

static void test_tls_loopback(void) {
    Session s;
    start_session(&s, STDIN_TLS, NULL);
    lume_scrcpy_socket_configure(s.ctrl_fd, STEP_TIMEOUT_MS);
    const uint8_t reset[] = { LUME_SCRCPY_CTRL_RESET_VIDEO };
    expect_ctrl(s.ctrl_fd, reset, sizeof(reset));
    uint8_t msg[256];
    size_t len = 0u;
    CHECK(lume_scrcpy_ctrl_encode_start_app("com.android.settings", msg, sizeof(msg), &len) == 0);
    expect_ctrl(s.ctrl_fd, msg, len);
    CHECK(lume_scrcpy_ctrl_encode_uhid_create_keyboard(NULL, msg, sizeof(msg), &len) == 0);
    expect_ctrl(s.ctrl_fd, msg, len);
    CHECK(lume_scrcpy_ctrl_encode_uhid_create_mouse(NULL, msg, sizeof(msg), &len) == 0);
    expect_ctrl(s.ctrl_fd, msg, len);
    expect_ctrl(s.ctrl_fd, reset, sizeof(reset));

    /* Hub input must reach the phone, then FIFO must clear it before destroying UHID. */
    const uint8_t pressed[] = { LUME_SCRCPY_CTRL_UHID_INPUT, 0, 1, 0, 8, 0, 0, 4, 0, 0, 0, 0, 0 };
    const uint8_t released[] = { LUME_SCRCPY_CTRL_UHID_INPUT, 0, 1, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0 };
    const uint8_t destroyed[] = { LUME_SCRCPY_CTRL_UHID_DESTROY, 0, 1, LUME_SCRCPY_CTRL_UHID_DESTROY, 0, 2 };
    expect_ctrl(s.ctrl_fd, pressed, sizeof(pressed));
    expect_ctrl(s.ctrl_fd, released, sizeof(released));
    expect_ctrl(s.ctrl_fd, destroyed, sizeof(destroyed));
    CHECK(wait_exit(&s, EXIT_DEADLINE_MS) == 0);
    end_session(&s);
    puts("scrcpy TLS loopback: key down, release, UHID_DESTROY");
}

static void wait_for_ack_after(Session *s, size_t out_before) {
    uint64_t ack_deadline = lume_scrcpy_monotonic_ms() + STEP_TIMEOUT_MS;
    while (strstr(s->out + out_before, "\"type\":\"ack\",\"ok\":true") == NULL) {
        CHECK(lume_scrcpy_monotonic_ms() < ack_deadline);
        pump_stdout(s, 20);
    }
}

/* Starts a --hub-pipe --uhid session through consent approval, source.attach,
 * focus QoS, and one held keyboard key (HID usage 4). */
static void start_attached_hub_pipe_session(Session *s, const char *req_id) {
    start_session(s, STDIN_HUB_PIPE, req_id);
    lume_scrcpy_socket_configure(s->ctrl_fd, STEP_TIMEOUT_MS);
    lume_scrcpy_socket_configure(s->video_fd, STEP_TIMEOUT_MS);
    CHECK(wait_for_output(s, "\"type\":\"source.request\"", STEP_TIMEOUT_MS));

    char decision[256];
    int n = snprintf(decision, sizeof(decision),
                     "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"%s\",\"action\":\"allow\"}\n",
                     req_id);
    CHECK(n > 0 && (size_t)n < sizeof(decision));
    write_pipe_str(s->bus_wr, decision);

    const uint8_t reset[] = { LUME_SCRCPY_CTRL_RESET_VIDEO };
    expect_ctrl(s->ctrl_fd, reset, sizeof(reset));
    uint8_t msg[256];
    size_t len = 0u;
    CHECK(lume_scrcpy_ctrl_encode_start_app("com.android.settings", msg, sizeof(msg), &len) == 0);
    expect_ctrl(s->ctrl_fd, msg, len);
    CHECK(lume_scrcpy_ctrl_encode_uhid_create_keyboard(NULL, msg, sizeof(msg), &len) == 0);
    expect_ctrl(s->ctrl_fd, msg, len);
    CHECK(lume_scrcpy_ctrl_encode_uhid_create_mouse(NULL, msg, sizeof(msg), &len) == 0);
    expect_ctrl(s->ctrl_fd, msg, len);
    CHECK(wait_for_output(s, "\"type\":\"source.attach\"", STEP_TIMEOUT_MS));

    write_pipe_str(s->bus_wr,
                   "{\"v\":1,\"type\":\"ack\",\"ok\":true}\n"
                   "{\"v\":1,\"type\":\"tile.qos\",\"tile_id\":2,\"visibility\":\"focus\"}\n");
    expect_ctrl(s->ctrl_fd, reset, sizeof(reset));
    CHECK(wait_for_output(s, "\"type\":\"ack\",\"ok\":true", STEP_TIMEOUT_MS));

    size_t out_before = s->out_len;
    write_pipe_str(s->bus_wr, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":2,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":4,\"down\":true}\n");
    const uint8_t pressed[] = { LUME_SCRCPY_CTRL_UHID_INPUT, 0, 1, 0, 8, 0, 0, 4, 0, 0, 0, 0, 0 };
    expect_ctrl(s->ctrl_fd, pressed, sizeof(pressed));
    wait_for_ack_after(s, out_before);
}

/* Silent half-open TCP disconnect in --hub-pipe mode: stdin stays open (no EOF),
 * video keeps arriving, but Hub stops sending source.ping. The adapter must release
 * held UHID keys, destroy UHID, and exit within LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS
 * (far sooner than the 10 s --idle-timeout-ms). Also verifies >4 KiB escaped text
 * frames do not spuriously disconnect hub_pipe. */
static void test_hub_pipe_silent_idle_releases_uhid_and_exits(void) {
    Session s;
    start_attached_hub_pipe_session(&s, "req-hub-silent");

    /* Verify a >4 KiB JSON-escaped text frame is accepted. */
    char big_text[LUME_SCRCPY_BUS_LINE_MAX];
    const char *prefix = "{\"v\":1,\"type\":\"input.event\",\"tile_id\":2,\"kind\":\"text\",\"nx\":0,\"ny\":0,\"code\":0,\"down\":false,\"text\":\"";
    const char *suffix = "\"}\n";
    size_t pos = strlen(prefix);
    memcpy(big_text, prefix, pos);
    for (size_t i = 0u; i < 1024u; i++) {
        memcpy(big_text + pos, "\\u0026", 6u);
        pos += 6u;
    }
    memcpy(big_text + pos, suffix, strlen(suffix) + 1u);
    CHECK(strlen(big_text) > 4096u && strlen(big_text) < LUME_SCRCPY_BUS_LINE_MAX);
    size_t out_before = s.out_len;
    write_pipe_str(s.bus_wr, big_text);
    wait_for_ack_after(&s, out_before);

    /* Go silent on bus_wr (keep pipe open, no EOF) while video frames keep arriving. */
    uint64_t t_silent = lume_scrcpy_monotonic_ms();
    const uint8_t released[] = { LUME_SCRCPY_CTRL_UHID_INPUT, 0, 1, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0 };
    const uint8_t destroyed[] = { LUME_SCRCPY_CTRL_UHID_DESTROY, 0, 1, LUME_SCRCPY_CTRL_UHID_DESTROY, 0, 2 };
    uint64_t pts_us = 200000u;
    while (!readable_within(s.ctrl_fd, 100)) {
        CHECK(lume_scrcpy_monotonic_ms() - t_silent < LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS + 4000u);
        send_moving_frame(s.video_fd, pts_us);
        pts_us += 100000u;
    }
    expect_ctrl(s.ctrl_fd, released, sizeof(released));
    expect_ctrl(s.ctrl_fd, destroyed, sizeof(destroyed));
    int rc = wait_exit(&s, 4000u);
    uint64_t elapsed = lume_scrcpy_monotonic_ms() - t_silent;
    CHECK(rc == 1);
    CHECK(elapsed >= LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS / 2u);
    CHECK(elapsed < 8000u); /* well below 10 s --idle-timeout-ms */
    end_session(&s);
}

/* Regression test: Hub stays silent (pipe open, no pings) while the scrcpy server
 * trickles a multi-kilobyte video packet in small chunks every ~150 ms. Because
 * the entire packet read is bounded by one monotonic deadline (never reset per
 * recv()), the adapter must still release UHID, destroy UHID, and exit within ~2.5 s. */
static void test_hub_pipe_trickle_media_releases_uhid_and_exits(void) {
    Session s;
    start_attached_hub_pipe_session(&s, "req-hub-trickle");

    enum { TRICKLE_PAYLOAD = 8192u, TRICKLE_CHUNK = 128u };
    uint8_t trickle_pkt[LUME_SCRCPY_PACKET_HEADER_SIZE + TRICKLE_PAYLOAD];
    LumeScrcpyPacketHeader hdr = {
        .pts_us = 200000u,
        .packet_size = TRICKLE_PAYLOAD,
        .is_config = false,
        .is_key_frame = true
    };
    CHECK(lume_scrcpy_encode_packet_header(&hdr, trickle_pkt) == 0);
    memset(trickle_pkt + LUME_SCRCPY_PACKET_HEADER_SIZE, 0xAA, TRICKLE_PAYLOAD);
    trickle_pkt[LUME_SCRCPY_PACKET_HEADER_SIZE + 0] = 0x00u;
    trickle_pkt[LUME_SCRCPY_PACKET_HEADER_SIZE + 1] = 0x00u;
    trickle_pkt[LUME_SCRCPY_PACKET_HEADER_SIZE + 2] = 0x00u;
    trickle_pkt[LUME_SCRCPY_PACKET_HEADER_SIZE + 3] = 0x01u;
    trickle_pkt[LUME_SCRCPY_PACKET_HEADER_SIZE + 4] = 0x65u;

    const uint8_t released[] = { LUME_SCRCPY_CTRL_UHID_INPUT, 0, 1, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0 };
    const uint8_t destroyed[] = { LUME_SCRCPY_CTRL_UHID_DESTROY, 0, 1, LUME_SCRCPY_CTRL_UHID_DESTROY, 0, 2 };

    uint64_t t_silent = lume_scrcpy_monotonic_ms();
    size_t sent = 0u;
    size_t first = LUME_SCRCPY_PACKET_HEADER_SIZE + TRICKLE_CHUNK;
    if (lume_scrcpy_write_exact(s.video_fd, trickle_pkt, first) == 0) {
        sent = first;
    }
    while (!readable_within(s.ctrl_fd, 150)) {
        CHECK(lume_scrcpy_monotonic_ms() - t_silent < LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS + 500u);
        if (sent < sizeof(trickle_pkt)) {
            size_t n = sizeof(trickle_pkt) - sent;
            if (n > TRICKLE_CHUNK) {
                n = TRICKLE_CHUNK;
            }
            if (lume_scrcpy_write_exact(s.video_fd, trickle_pkt + sent, n) == 0) {
                sent += n;
            }
        }
    }
    expect_ctrl(s.ctrl_fd, released, sizeof(released));
    expect_ctrl(s.ctrl_fd, destroyed, sizeof(destroyed));
    int rc = wait_exit(&s, 2500u);
    uint64_t elapsed = lume_scrcpy_monotonic_ms() - t_silent;
    CHECK(rc == 1);
    CHECK(elapsed <= LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS + 500u);
    end_session(&s);
}

/* Positive keepalive test: Hub sends source.ping every 250 ms for > 2.5 s while
 * the session is active and a key is held. The session must stay alive (no early
 * exit or UHID release), and only after pings stop must it release UHID and exit
 * within the Hub idle deadline. */
static void test_hub_pipe_source_ping_keeps_alive_until_stopped(void) {
    Session s;
    start_attached_hub_pipe_session(&s, "req-hub-ping");

    uint64_t t_keepalive = lume_scrcpy_monotonic_ms();
    uint64_t pts_us = 200000u;
    while (lume_scrcpy_monotonic_ms() - t_keepalive < 2600u) {
        CHECK(wait_exit(&s, 250u) == -1);
        CHECK(!readable_within(s.ctrl_fd, 0));
        send_moving_frame(s.video_fd, pts_us);
        pts_us += 250000u;
        size_t out_before = s.out_len;
        write_pipe_str(s.bus_wr, "{\"v\":1,\"type\":\"source.ping\"}\n");
        wait_for_ack_after(&s, out_before);
    }
    CHECK(wait_exit(&s, 0u) == -1);
    CHECK(!readable_within(s.ctrl_fd, 0));

    /* Stop sending pings (keep pipe open): UHID must release/destroy and exit within ~2.5 s. */
    uint64_t t_stopped = lume_scrcpy_monotonic_ms();
    const uint8_t released[] = { LUME_SCRCPY_CTRL_UHID_INPUT, 0, 1, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0 };
    const uint8_t destroyed[] = { LUME_SCRCPY_CTRL_UHID_DESTROY, 0, 1, LUME_SCRCPY_CTRL_UHID_DESTROY, 0, 2 };
    expect_ctrl(s.ctrl_fd, released, sizeof(released));
    expect_ctrl(s.ctrl_fd, destroyed, sizeof(destroyed));
    int rc = wait_exit(&s, 2500u);
    uint64_t elapsed = lume_scrcpy_monotonic_ms() - t_stopped;
    CHECK(rc == 1);
    CHECK(elapsed >= LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS / 2u);
    CHECK(elapsed <= LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS + 1000u);
    end_session(&s);
}

/* Silent half-open TCP disconnect right after source.attach (before Hub acks attach). */
static void test_hub_pipe_silent_before_attach_ack_exits(void) {
    Session s;
    start_session(&s, STDIN_HUB_PIPE, "req-hub-noack");
    lume_scrcpy_socket_configure(s.ctrl_fd, STEP_TIMEOUT_MS);
    CHECK(wait_for_output(&s, "\"type\":\"source.request\"", STEP_TIMEOUT_MS));

    write_pipe_str(s.bus_wr, "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-hub-noack\",\"action\":\"allow\"}\n");
    const uint8_t reset[] = { LUME_SCRCPY_CTRL_RESET_VIDEO };
    expect_ctrl(s.ctrl_fd, reset, sizeof(reset));
    uint8_t msg[256];
    size_t len = 0u;
    CHECK(lume_scrcpy_ctrl_encode_start_app("com.android.settings", msg, sizeof(msg), &len) == 0);
    expect_ctrl(s.ctrl_fd, msg, len);
    CHECK(lume_scrcpy_ctrl_encode_uhid_create_keyboard(NULL, msg, sizeof(msg), &len) == 0);
    expect_ctrl(s.ctrl_fd, msg, len);
    CHECK(lume_scrcpy_ctrl_encode_uhid_create_mouse(NULL, msg, sizeof(msg), &len) == 0);
    expect_ctrl(s.ctrl_fd, msg, len);
    CHECK(wait_for_output(&s, "\"type\":\"source.attach\"", STEP_TIMEOUT_MS));

    uint64_t t_silent = lume_scrcpy_monotonic_ms();
    const uint8_t destroyed[] = { LUME_SCRCPY_CTRL_UHID_DESTROY, 0, 1, LUME_SCRCPY_CTRL_UHID_DESTROY, 0, 2 };
    expect_ctrl(s.ctrl_fd, destroyed, sizeof(destroyed));
    int rc = wait_exit(&s, 4000u);
    uint64_t elapsed = lume_scrcpy_monotonic_ms() - t_silent;
    CHECK(rc == 1);
    CHECK(elapsed >= LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS / 2u);
    CHECK(elapsed < 8000u);
    end_session(&s);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc == 2 && strcmp(argv[1], "--tls-loopback") == 0) {
        test_tls_loopback();
        return 0;
    }
    test_active_tile_with_static_screen_is_not_reclaimed();
    test_terminal_launch_with_static_screen_is_not_reclaimed();
    test_active_tile_is_reclaimed_after_bus_loss();
    test_moving_screen_does_not_outlive_a_lost_bus();
    test_unanswered_consent_request_is_reclaimed();
    test_hub_pipe_silent_idle_releases_uhid_and_exits();
    test_hub_pipe_silent_before_attach_ack_exits();
    test_hub_pipe_trickle_media_releases_uhid_and_exits();
    test_hub_pipe_source_ping_keeps_alive_until_stopped();
    printf("test_idle_reclaim OK\n");
    return 0;
}
