/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * POSIX PTY simulator for the ESP32-S3 dongle. --pty prints a slave path
 * for lumehub -hid-serial and serves it until SIGINT/SIGTERM.
 */

#define _XOPEN_SOURCE 700

#include "lume_ehid_bridge.h"
#include "lume_ehid_hid.h"

#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

typedef struct SimContext {
    int master_fd;
    atomic_bool stop;
    atomic_bool disconnected;
    LumeEhidSession session;
} SimContext;

static volatile sig_atomic_t g_sig_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_sig_stop = 1;
}

static uint32_t monotonic_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        perror("clock_gettime");
        exit(1);
    }
    return (uint32_t)((uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u);
}

static int set_raw_termios(int fd)
{
    struct termios tio;
    if (tcgetattr(fd, &tio) != 0) {
        return -1;
    }
    tio.c_iflag &= (tcflag_t)~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON | IXOFF);
    tio.c_oflag &= (tcflag_t)~OPOST;
    tio.c_lflag &= (tcflag_t)~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    tio.c_cflag &= (tcflag_t)~(CSIZE | PARENB);
    tio.c_cflag |= CS8;
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    return tcsetattr(fd, TCSANOW, &tio);
}

static int write_all_fd(int fd, const uint8_t* buf, size_t len)
{
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int send_frame(int fd, uint8_t cmd, const uint8_t* payload, size_t len)
{
    uint8_t out[LUME_EHID_MAX_FRAME];
    size_t n = lume_ehid_frame_build(cmd, payload, len, out, sizeof out);
    return n == 0u ? -1 : write_all_fd(fd, out, n);
}

static bool accept_report(void* ctx, const LumeEhidUsbReport* report)
{
    (void)ctx;
    (void)report;
    return true;
}

static void* sim_worker(void* arg)
{
    SimContext* ctx = arg;
    const uint8_t* hello = (const uint8_t*)LUME_EHID_PROTO_NAME;
    const size_t hello_len = sizeof LUME_EHID_PROTO_NAME - 1u;
    const struct timespec poll_pause = {0, 20000000L};
    (void)send_frame(ctx->master_fd, LUME_EHID_CMD_HELLO, hello, hello_len);

    while (!atomic_load(&ctx->stop) && !g_sig_stop) {
        struct pollfd pfd = {ctx->master_fd, POLLIN, 0};
        int ready = poll(&pfd, 1, 20);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if ((pfd.revents & (POLLERR | POLLHUP)) != 0) {
            if (!atomic_load(&ctx->disconnected)) {
                lume_ehid_session_disconnect(&ctx->session);
                (void)tcflush(ctx->master_fd, TCIOFLUSH);
                atomic_store(&ctx->disconnected, true);
            }
            (void)nanosleep(&poll_pause, NULL);
            continue;
        }
        if (atomic_exchange(&ctx->disconnected, false)) {
            (void)send_frame(ctx->master_fd, LUME_EHID_CMD_HELLO, hello, hello_len);
        }
        if (lume_ehid_session_poll(&ctx->session, monotonic_ms(), accept_report, NULL)) {
            (void)tcflush(ctx->master_fd, TCIFLUSH);
            continue;
        }
        if ((pfd.revents & POLLIN) == 0) {
            continue;
        }

        uint8_t rx[128];
        ssize_t n = read(ctx->master_fd, rx, sizeof rx);
        for (ssize_t i = 0; i < n; ++i) {
            LumeEhidReply reply;
            if (lume_ehid_session_byte(&ctx->session, monotonic_ms(), rx[i], true,
                                       accept_report, NULL, &reply)) {
                (void)send_frame(ctx->master_fd, reply.cmd, reply.data, reply.len);
            }
        }
    }
    return NULL;
}

static int open_pty_pair(char* slave_path, size_t cap)
{
    int m = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (m < 0) {
        return -1;
    }
    if (grantpt(m) != 0 || unlockpt(m) != 0 || set_raw_termios(m) != 0) {
        close(m);
        return -1;
    }
    const char* name = ptsname(m);
    if (name == NULL || strlen(name) + 1u > cap) {
        close(m);
        return -1;
    }
    memcpy(slave_path, name, strlen(name) + 1u);
    return m;
}

static int open_slave(const char* name)
{
    int fd = open(name, O_RDWR | O_NOCTTY);
    if (fd >= 0 && set_raw_termios(fd) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static LumeEhidReply read_response(int fd)
{
    uint32_t start = monotonic_ms();
    LumeEhidStream rx = {0};
    LumeEhidReply reply = {0};
    while ((uint32_t)(monotonic_ms() - start) < 1000u) {
        struct pollfd pfd = {fd, POLLIN, 0};
        int ready = poll(&pfd, 1, 20);
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        assert(ready >= 0);
        if (ready == 0) {
            continue;
        }
        uint8_t byte;
        assert(read(fd, &byte, 1u) == 1);
        const uint8_t* payload = NULL;
        int consumed = lume_ehid_stream_byte(&rx, byte, &reply.cmd, &payload, &reply.len);
        assert(consumed >= 0);
        if (consumed > 0) {
            assert(reply.len <= sizeof reply.data);
            memcpy(reply.data, payload, reply.len);
            return reply;
        }
    }
    assert(!"Timed out waiting for a dongle response");
    return reply;
}

static void expect_hello(int fd)
{
    LumeEhidReply hello = read_response(fd);
    assert(hello.cmd == LUME_EHID_CMD_HELLO && hello.len == sizeof LUME_EHID_PROTO_NAME - 1u);
    assert(memcmp(hello.data, LUME_EHID_PROTO_NAME, hello.len) == 0);
}

static LumeEhidReply request_status(int fd)
{
    assert(send_frame(fd, LUME_EHID_CMD_STATUS_REQ, NULL, 0u) == 0);
    LumeEhidReply status = read_response(fd);
    assert(status.cmd == LUME_EHID_CMD_STATUS && status.len == 4u && status.data[0] == 1u);
    return status;
}

static void expect_nak(int fd, uint8_t cmd, uint8_t reason)
{
    LumeEhidReply nak = read_response(fd);
    assert(nak.cmd == LUME_EHID_CMD_NAK && nak.len == 2u);
    assert(nak.data[0] == cmd && nak.data[1] == reason);
}

static void test_raw_frames(int fd)
{
    // Raw serial preserves line endings, flow-control bytes and frame magic.
    const uint8_t msg[] = {'L', '\r', '\n', 0x11u, 0x13u, 0x57u, 0xABu};
    uint8_t train[64] = {0xFFu, 0x57u, 0x00u, 0x57u};
    size_t len = 4u;
    len += lume_ehid_frame_build(LUME_EHID_CMD_ECHO_REQ, msg, sizeof msg, train + len, sizeof train - len);
    len += lume_ehid_frame_build(LUME_EHID_CMD_HEARTBEAT, NULL, 0u, train + len, sizeof train - len);
    assert(write_all_fd(fd, train, len) == 0);
    LumeEhidReply echo = read_response(fd);
    assert(echo.cmd == LUME_EHID_CMD_ECHO_REPLY && echo.len == sizeof msg);
    assert(memcmp(echo.data, msg, echo.len) == 0);
    LumeEhidReply heartbeat = read_response(fd);
    assert(heartbeat.cmd == LUME_EHID_CMD_HEARTBEAT && heartbeat.len == 0u);

    const uint8_t press[] = {1u, 1u, 0u, 0u, 0u};
    uint8_t nested[16];
    size_t nested_len = lume_ehid_frame_build(LUME_EHID_CMD_REL, press, sizeof press, nested, sizeof nested);
    len = lume_ehid_frame_build(LUME_EHID_CMD_ECHO_REQ, nested, nested_len, train, sizeof train);
    train[len - 1u] ^= 0x01u;
    assert(write_all_fd(fd, train, len) == 0);
    LumeEhidReply status = request_status(fd);
    assert(status.data[1] == 0u && status.data[2] == 0u && status.data[3] == 0u);

    assert(send_frame(fd, LUME_EHID_CMD_HEARTBEAT, msg, 1u) == 0);
    expect_nak(fd, LUME_EHID_CMD_HEARTBEAT, LUME_EHID_NAK_BAD_LENGTH);
    assert(send_frame(fd, LUME_EHID_CMD_STATUS_REQ, msg, 1u) == 0);
    expect_nak(fd, LUME_EHID_CMD_STATUS_REQ, LUME_EHID_NAK_BAD_LENGTH);
}

static int run_self_test(void)
{
    char slave_name[128];
    int master = open_pty_pair(slave_name, sizeof slave_name);
    assert(master >= 0);
    int slave = open_slave(slave_name);
    assert(slave >= 0);
    SimContext ctx = {.master_fd = master};

    pthread_t thread;
    assert(pthread_create(&thread, NULL, sim_worker, &ctx) == 0);
    expect_hello(slave);
    test_raw_frames(slave);

    LumeEhidBridge bridge = {0};
    LumeBusInputEvent click = {1u, LUME_INPUT_MOUSE_BTN, 0, 0, 0, true};
    uint8_t frame[LUME_EHID_MAX_FRAME];
    size_t len = 0u;
    assert(lume_ehid_bridge_translate(&bridge, &click, frame, sizeof frame, &len) == LUME_EHID_BRIDGE_OK);
    assert(write_all_fd(slave, frame, 3u) == 0);
    assert(write_all_fd(slave, frame + 3u, len - 3u) == 0);
    LumeEhidReply status = request_status(slave);
    assert(status.data[1] == 1u && status.data[2] == 0u && status.data[3] == 1u);
    assert(write_all_fd(slave, frame, 3u) == 0);

    // A real PTY close/reopen exercises the transport boundary.
    assert(close(slave) == 0);
    uint32_t start = monotonic_ms();
    const struct timespec pause = {0, 5000000L};
    while (!atomic_load(&ctx.disconnected)) {
        assert((uint32_t)(monotonic_ms() - start) < 1000u);
        (void)nanosleep(&pause, NULL);
    }
    slave = open_slave(slave_name);
    assert(slave >= 0);
    expect_hello(slave);
    assert(write_all_fd(slave, frame + 3u, len - 3u) == 0);
    status = request_status(slave);
    assert(status.data[1] == 0u && status.data[2] == 0u && status.data[3] == 4u);
    assert(write_all_fd(slave, frame, len) == 0);
    expect_nak(slave, LUME_EHID_CMD_HID_REPORT, LUME_EHID_NAK_NOT_READY);

    assert(lume_ehid_bridge_release_all(&bridge, 0u, frame, sizeof frame, &len) == LUME_EHID_BRIDGE_OK);
    assert(write_all_fd(slave, frame, len) == 0);
    click.tile_id = 2u;
    assert(lume_ehid_bridge_translate(&bridge, &click, frame, sizeof frame, &len) == LUME_EHID_BRIDGE_OK);
    assert(write_all_fd(slave, frame, len) == 0);
    status = request_status(slave);
    assert(status.data[1] == 1u && status.data[2] == 0u && status.data[3] == 8u);

    atomic_store(&ctx.stop, true);
    assert(pthread_join(thread, NULL) == 0);
    close(slave);
    close(master);
    puts("[hw/esp-hid] PTY framing, release and reconnect passed.");
    return 0;
}

int main(int argc, char** argv)
{
    if (argc == 2 && strcmp(argv[1], "--self-test") == 0) {
        return run_self_test();
    }
    if (argc == 2 && strcmp(argv[1], "--pty") == 0) {
        char slave_name[128];
        int master = open_pty_pair(slave_name, sizeof slave_name);
        if (master < 0) {
            perror("open_pty_pair");
            return 1;
        }
        signal(SIGINT, on_signal);
        signal(SIGTERM, on_signal);
        printf("%s\n", slave_name);
        fflush(stdout);
        SimContext ctx = {.master_fd = master};
        sim_worker(&ctx);
        close(master);
        return 0;
    }
    fprintf(stderr, "Usage: lume-ehid-sim [--self-test | --pty]\n");
    return 2;
}
