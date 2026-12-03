/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * lume-ehid-sim: POSIX PTY simulator for the ESP32-S3 physical HID dongle
 * speaking the exact `lume-esp-hid-v1` binary protocol via liblume_ehid.a.
 *
 * Usage:
 *   lume-ehid-sim --self-test   Runs an automated master/slave PTY protocol test.
 *   lume-ehid-sim --pty         Opens a PTY, prints the slave path, and serves
 *                               `lumehub -hid-serial <path>` until SIGINT/SIGTERM.
 */

#define _XOPEN_SOURCE 700

#include "lume_ehid_bridge.h"
#include "lume_ehid_frame.h"
#include "lume_ehid_hid.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

typedef struct SimStats {
    uint32_t frames_ok;
    uint32_t frames_resync;
    uint32_t reports_emitted;
    uint32_t naks_sent;
    uint32_t release_all_count;
} SimStats;

typedef struct SimContext {
    int master_fd;
    atomic_bool stop;
    LumeEhidState hid;
    SimStats stats;
} SimContext;

static atomic_bool g_sig_stop = false;

static void on_signal(int sig) {
    (void)sig;
    atomic_store(&g_sig_stop, true);
}

static int set_raw_termios(int fd) {
    struct termios tio;
    if (tcgetattr(fd, &tio) != 0) {
        return -1;
    }
    tio.c_iflag &= (tcflag_t)~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    tio.c_oflag &= (tcflag_t)~OPOST;
    tio.c_lflag &= (tcflag_t)~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    tio.c_cflag &= (tcflag_t)~(CSIZE | PARENB);
    tio.c_cflag |= CS8;
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    return tcsetattr(fd, TCSANOW, &tio);
}

static int write_all_fd(int fd, const uint8_t* buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static void send_frame(int fd, uint8_t cmd, const uint8_t* payload, size_t len) {
    uint8_t out[LUME_EHID_MAX_FRAME];
    size_t n = lume_ehid_frame_build(cmd, payload, len, out, sizeof out);
    if (n > 0u) {
        (void)write_all_fd(fd, out, n);
    }
}

static void handle_frame(SimContext* ctx, uint8_t cmd, const uint8_t* data, size_t len) {
    ctx->stats.frames_ok++;
    if (cmd == LUME_EHID_CMD_STATUS_REQ) {
        uint8_t status[4];
        status[0] = 1u; /* usb_ready */
        status[1] = ctx->hid.rel_buttons;
        status[2] = ctx->hid.abs_buttons;
        status[3] = (uint8_t)(ctx->stats.reports_emitted & 0xFFu);
        send_frame(ctx->master_fd, LUME_EHID_CMD_STATUS, status, sizeof status);
        return;
    }
    if (cmd == LUME_EHID_CMD_ECHO_REQ) {
        if (len > 64u) {
            uint8_t nak[2] = {cmd, LUME_EHID_NAK_BAD_LENGTH};
            ctx->stats.naks_sent++;
            send_frame(ctx->master_fd, LUME_EHID_CMD_NAK, nak, sizeof nak);
            return;
        }
        send_frame(ctx->master_fd, LUME_EHID_CMD_ECHO_REPLY, data, len);
        return;
    }
    if (cmd == LUME_EHID_CMD_HEARTBEAT) {
        send_frame(ctx->master_fd, LUME_EHID_CMD_HEARTBEAT, data, len);
        return;
    }

    LumeEhidUsbReport reports[LUME_EHID_MAX_REPORTS_PER_FRAME];
    uint8_t nak = LUME_EHID_NAK_OK;
    bool handled = false;
    int rc = lume_ehid_hid_map(&ctx->hid, cmd, data, len, reports, &nak, &handled);
    if (nak != LUME_EHID_NAK_OK) {
        uint8_t nak_payload[2] = {cmd, nak};
        ctx->stats.naks_sent++;
        send_frame(ctx->master_fd, LUME_EHID_CMD_NAK, nak_payload, sizeof nak_payload);
        return;
    }
    if (handled && rc > 0) {
        ctx->stats.reports_emitted += (uint32_t)rc;
        if (cmd == LUME_EHID_CMD_RELEASE_ALL) {
            ctx->stats.release_all_count++;
        }
    }
}

static void* sim_worker(void* arg) {
    SimContext* ctx = (SimContext*)arg;
    const char* hello = LUME_EHID_PROTO_NAME;
    send_frame(ctx->master_fd, LUME_EHID_CMD_HELLO, (const uint8_t*)hello, strlen(hello));

    uint8_t rx[1024];
    size_t rx_len = 0u;
    while (!atomic_load(&ctx->stop) && !atomic_load(&g_sig_stop)) {
        struct pollfd pfd;
        pfd.fd = ctx->master_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 25);
        if (pr <= 0) {
            continue;
        }
        if ((pfd.revents & (POLLERR | POLLHUP)) != 0 && (pfd.revents & POLLIN) == 0) {
            continue;
        }
        if (rx_len >= sizeof rx) {
            rx_len = 0u;
        }
        ssize_t n = read(ctx->master_fd, rx + rx_len, sizeof rx - rx_len);
        if (n <= 0) {
            continue;
        }
        rx_len += (size_t)n;

        size_t off = 0u;
        while (off < rx_len) {
            uint8_t cmd = 0u;
            const uint8_t* payload = NULL;
            size_t plen = 0u;
            int consumed = lume_ehid_frame_parse(rx + off, rx_len - off, &cmd, &payload, &plen);
            if (consumed > 0) {
                handle_frame(ctx, cmd, payload, plen);
                off += (size_t)consumed;
            } else if (consumed == 0) {
                break;
            } else {
                ctx->stats.frames_resync++;
                off += 1u;
            }
        }
        if (off > 0u) {
            if (off < rx_len) {
                memmove(rx, rx + off, rx_len - off);
            }
            rx_len -= off;
        }
    }
    return NULL;
}

static int open_pty_pair(int* out_master, char* slave_path, size_t cap) {
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0) {
        return -1;
    }
    if (grantpt(m) != 0 || unlockpt(m) != 0) {
        close(m);
        return -1;
    }
    const char* name = ptsname(m);
    if (name == NULL || strlen(name) + 1u > cap) {
        close(m);
        return -1;
    }
    (void)set_raw_termios(m);
    memcpy(slave_path, name, strlen(name) + 1u);
    *out_master = m;
    return 0;
}

static int read_one_frame(int fd, uint8_t* out_cmd, uint8_t* out_payload, size_t* out_len, int timeout_ms) {
    uint8_t buf[512];
    size_t len = 0u;
    int waited = 0;
    while (waited < timeout_ms) {
        struct pollfd pfd = {fd, POLLIN, 0};
        int pr = poll(&pfd, 1, 20);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (pr == 0) {
            waited += 20;
            continue;
        }
        ssize_t n = read(fd, buf + len, sizeof buf - len);
        if (n <= 0) {
            return -1;
        }
        len += (size_t)n;
        const uint8_t* p = NULL;
        size_t plen = 0u;
        int rc = lume_ehid_frame_parse(buf, len, out_cmd, &p, &plen);
        if (rc > 0) {
            if (plen > 0u && out_payload != NULL) {
                memcpy(out_payload, p, plen);
            }
            if (out_len != NULL) {
                *out_len = plen;
            }
            return 0;
        }
        if (rc < 0) {
            return -1;
        }
    }
    return -1;
}

static int run_self_test(void) {
    int master_fd = -1;
    char slave_name[128];
    if (open_pty_pair(&master_fd, slave_name, sizeof slave_name) != 0) {
        perror("open_pty_pair");
        return 1;
    }
    int slave_fd = open(slave_name, O_RDWR | O_NOCTTY);
    if (slave_fd < 0) {
        perror("open(slave)");
        close(master_fd);
        return 1;
    }
    (void)set_raw_termios(slave_fd);

    SimContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.master_fd = master_fd;
    atomic_store(&ctx.stop, false);
    lume_ehid_hid_init(&ctx.hid);

    pthread_t th;
    assert(pthread_create(&th, NULL, sim_worker, &ctx) == 0);

    /* 1. Verify initial HELLO frame. */
    uint8_t cmd = 0u;
    uint8_t payload[LUME_EHID_MAX_PAYLOAD];
    size_t plen = 0u;
    assert(read_one_frame(slave_fd, &cmd, payload, &plen, 1000) == 0);
    assert(cmd == LUME_EHID_CMD_HELLO);
    assert(plen == strlen(LUME_EHID_PROTO_NAME));
    assert(memcmp(payload, LUME_EHID_PROTO_NAME, plen) == 0);

    /* 2. ECHO roundtrip. */
    const uint8_t msg[] = "lume-pty-ok";
    send_frame(slave_fd, LUME_EHID_CMD_ECHO_REQ, msg, sizeof msg - 1u);
    assert(read_one_frame(slave_fd, &cmd, payload, &plen, 1000) == 0);
    assert(cmd == LUME_EHID_CMD_ECHO_REPLY && plen == sizeof msg - 1u);
    assert(memcmp(payload, msg, plen) == 0);

    /* 3. Garbage resync + Contract 3 bridge pointer + mouse press + RELEASE_ALL. */
    const uint8_t garbage[] = {0xFFu, 0x00u, 0x57u, 0x00u};
    assert(write_all_fd(slave_fd, garbage, sizeof garbage) == 0);

    LumeEhidBridge bridge;
    lume_ehid_bridge_init(&bridge);
    uint8_t frame[LUME_EHID_MAX_FRAME];
    size_t flen = 0u;

    LumeBusInputEvent ev_abs = {1u, LUME_INPUT_POINTER_ABS, 0.5, 0.5, 0u, false};
    assert(lume_ehid_bridge_translate(&bridge, &ev_abs, frame, sizeof frame, &flen) == LUME_EHID_BRIDGE_OK);
    assert(write_all_fd(slave_fd, frame, flen) == 0);

    LumeBusInputEvent ev_btn = {1u, LUME_INPUT_MOUSE_BTN, 0.0, 0.0, 0u, true};
    assert(lume_ehid_bridge_translate(&bridge, &ev_btn, frame, sizeof frame, &flen) == LUME_EHID_BRIDGE_OK);
    assert(write_all_fd(slave_fd, frame, flen) == 0);

    /* STATUS should show mouse button currently held (bit 0). */
    send_frame(slave_fd, LUME_EHID_CMD_STATUS_REQ, NULL, 0u);
    assert(read_one_frame(slave_fd, &cmd, payload, &plen, 1000) == 0);
    assert(cmd == LUME_EHID_CMD_STATUS && plen == 4u && payload[0] == 1u && payload[2] == 1u);

    /* Focus lost -> RELEASE_ALL must clear buttons to 0. */
    assert(lume_ehid_bridge_focus_lost(&bridge, frame, sizeof frame, &flen) == LUME_EHID_BRIDGE_OK);
    assert(write_all_fd(slave_fd, frame, flen) == 0);
    send_frame(slave_fd, LUME_EHID_CMD_STATUS_REQ, NULL, 0u);
    assert(read_one_frame(slave_fd, &cmd, payload, &plen, 1000) == 0);
    assert(cmd == LUME_EHID_CMD_STATUS && plen == 4u && payload[1] == 0u && payload[2] == 0u);

    /* 4. Malformed KEYBOARD payload length -> NAK with BAD_LENGTH. */
    const uint8_t bad_kbd[2] = {0x01u, 0x02u};
    send_frame(slave_fd, LUME_EHID_CMD_KEYBOARD, bad_kbd, sizeof bad_kbd);
    assert(read_one_frame(slave_fd, &cmd, payload, &plen, 1000) == 0);
    assert(cmd == LUME_EHID_CMD_NAK && plen == 2u);
    assert(payload[0] == LUME_EHID_CMD_KEYBOARD && payload[1] == LUME_EHID_NAK_BAD_LENGTH);

    atomic_store(&ctx.stop, true);
    pthread_join(th, NULL);
    close(slave_fd);
    close(master_fd);

    assert(ctx.stats.frames_resync == sizeof garbage);
    assert(ctx.stats.naks_sent == 1u);
    assert(ctx.stats.release_all_count == 1u);
    assert(ctx.stats.reports_emitted >= 4u);
    printf("[hw/esp-hid] PTY SIM SELF-TEST PASSED (frames=%u resync=%u reports=%u naks=%u release_all=%u)\n",
           ctx.stats.frames_ok, ctx.stats.frames_resync, ctx.stats.reports_emitted,
           ctx.stats.naks_sent, ctx.stats.release_all_count);
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2 || strcmp(argv[1], "--help") == 0) {
        fprintf(stderr, "Usage: lume-ehid-sim [--self-test | --pty]\n");
        return 2;
    }
    if (strcmp(argv[1], "--self-test") == 0) {
        return run_self_test();
    }
    if (strcmp(argv[1], "--pty") == 0) {
        int master_fd = -1;
        char slave_name[128];
        if (open_pty_pair(&master_fd, slave_name, sizeof slave_name) != 0) {
            perror("open_pty_pair");
            return 1;
        }
        signal(SIGINT, on_signal);
        signal(SIGTERM, on_signal);
        printf("%s\n", slave_name);
        fflush(stdout);

        SimContext ctx;
        memset(&ctx, 0, sizeof ctx);
        ctx.master_fd = master_fd;
        atomic_store(&ctx.stop, false);
        lume_ehid_hid_init(&ctx.hid);
        sim_worker(&ctx);
        close(master_fd);
        return 0;
    }
    fprintf(stderr, "Unknown flag: %s\n", argv[1]);
    return 2;
}
