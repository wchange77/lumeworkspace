/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_scrcpy_adb.h"
#include "lume_scrcpy_adapter.h"
#include "lume_scrcpy_gop_queue.h"
#include "lume_scrcpy_protocol.h"
#include "lume_scrcpy_uhid.h"
#include "scrcpy_internal.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop_requested = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop_requested = 1;
}

static void sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
        if (g_stop_requested) {
            break;
        }
    }
}

static int parse_u16(const char *s, uint16_t *out) {
    if (!s || s[0] == '\0' || !out) {
        return -EINVAL;
    }
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v == 0ul || v > 65535ul) {
        return -EINVAL;
    }
    *out = (uint16_t)v;
    return 0;
}

static int parse_u32(const char *s, uint32_t *out, int base) {
    if (!s || s[0] == '\0' || !out) {
        return -EINVAL;
    }
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, base);
    if (errno != 0 || !end || *end != '\0' || v > UINT32_MAX) {
        return -EINVAL;
    }
    *out = (uint32_t)v;
    return 0;
}

static void print_usage(FILE *out) {
    fprintf(out,
            "Usage:\n"
            "  lume-scrcpy --list-devices [--adb-host HOST] [--adb-port PORT]\n"
            "  lume-scrcpy --list-apps --serial SERIAL [--adb-host HOST] [--adb-port PORT] [--server-version VER]\n"
            "  lume-scrcpy --new-display WxH/DPI --start-app PKG --serial SERIAL\n"
            "              --tile-id N (--lau1-host HOST --lau1-port PORT | --lau1-unix PATH)\n"
            "              [--uhid] [--screen-off] [--codec h264|h265] [--audio]\n"
            "              [--scid 8HEX] [--forward-port PORT] [--adb-host HOST] [--adb-port PORT]\n"
            "              [--server-version VER] [--req-id ID] [--idle-timeout-ms 30000]\n"
            "              [--heartbeat-interval-ms 2000]\n"
            "  lume-scrcpy --help\n");
}

static int cmd_list_devices(const LumeScrcpyAdbEndpoint *ep) {
    LumeScrcpyDevice devices[32];
    size_t count = 0u;
    char err[256] = {0};

    int rc = lume_scrcpy_adb_list_devices(ep, devices, 32u, &count, err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "lume-scrcpy: list-devices failed (%d): %s\n", rc, err);
        return 1;
    }

    for (size_t i = 0u; i < count; i++) {
        char esc_serial[LUME_SCRCPY_SERIAL_MAX * 2u];
        char esc_model[LUME_SCRCPY_META_FIELD_MAX * 2u];
        char esc_prod[LUME_SCRCPY_META_FIELD_MAX * 2u];
        (void)lume_scrcpy_json_escape(esc_serial, sizeof(esc_serial), devices[i].serial, strlen(devices[i].serial));
        (void)lume_scrcpy_json_escape(esc_model, sizeof(esc_model), devices[i].model, strlen(devices[i].model));
        (void)lume_scrcpy_json_escape(esc_prod, sizeof(esc_prod), devices[i].product, strlen(devices[i].product));
        printf("{\"serial\":\"%s\",\"state\":\"%s\",\"transport\":\"%s\",\"model\":\"%s\",\"product\":\"%s\"}\n",
               esc_serial,
               lume_scrcpy_device_state_str(devices[i].state),
               lume_scrcpy_transport_str(devices[i].transport),
               esc_model,
               esc_prod);
    }
    return 0;
}

static int cmd_list_apps(const LumeScrcpyAdbEndpoint *ep, const char *serial, const char *ver) {
    if (!serial || !lume_scrcpy_validate_serial(serial)) {
        fprintf(stderr, "lume-scrcpy: --list-apps requires a valid --serial\n");
        return 2;
    }
    const size_t max_apps = 512u;
    LumeScrcpyAppEntry *apps = (LumeScrcpyAppEntry *)calloc(max_apps, sizeof(*apps));
    if (!apps) {
        return 1;
    }
    size_t count = 0u;
    char err[256] = {0};

    int rc = lume_scrcpy_adb_list_apps(ep, serial, ver, apps, max_apps, &count, err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "lume-scrcpy: list-apps failed (%d): %s\n", rc, err);
        free(apps);
        return 1;
    }

    for (size_t i = 0u; i < count; i++) {
        char esc_label[LUME_SCRCPY_APP_LABEL_MAX * 2u];
        (void)lume_scrcpy_json_escape(
            esc_label, sizeof(esc_label), apps[i].display_label, strlen(apps[i].display_label));
        printf("{\"package\":\"%s\",\"label\":\"%s\",\"system\":%s}\n",
               apps[i].package_name,
               esc_label,
               apps[i].is_system ? "true" : "false");
    }
    free(apps);
    return 0;
}

static int ctrl_socket_write(void *ctx, const uint8_t *data, size_t len) {
    int fd = *(int *)ctx;
    if (fd < 0) {
        return -ENOTCONN;
    }
    return lume_scrcpy_write_exact(fd, data, len);
}

static void reclaim_gop_queue_cb(void *ctx) {
    LumeLau1GopQueue *q = (LumeLau1GopQueue *)ctx;
    if (q) {
        lume_lau1_gop_queue_destroy(q);
    }
}

static bool is_transient_tunnel_err(int rc) {
    return rc == -ECONNRESET || rc == -EPIPE || rc == -ECONNREFUSED ||
           rc == -ETIMEDOUT || rc == -EAGAIN || rc == -EWOULDBLOCK;
}

static int connect_and_read_dummy_with_retry(const char *host,
                                             uint16_t port,
                                             uint32_t max_wait_ms,
                                             int *out_fd) {
    uint64_t deadline = lume_scrcpy_monotonic_ms() + (uint64_t)max_wait_ms;
    int last_err = -ETIMEDOUT;

    while (!g_stop_requested) {
        uint64_t now = lume_scrcpy_monotonic_ms();
        if (now >= deadline) {
            break;
        }
        uint64_t rem = deadline - now;
        uint32_t attempt_timeout = (rem > 1000u) ? 1000u : (uint32_t)rem;
        if (attempt_timeout < 50u) {
            attempt_timeout = 50u;
        }

        int fd = -1;
        int rc = lume_scrcpy_tcp_connect(host, port, attempt_timeout, &fd);
        if (rc == 0) {
            rc = lume_scrcpy_read_dummy_byte(fd);
            if (rc == 0) {
                *out_fd = fd;
                return 0;
            }
            close(fd);
            if (!is_transient_tunnel_err(rc)) {
                return rc;
            }
        } else if (!is_transient_tunnel_err(rc)) {
            return rc;
        }

        last_err = rc;
        if (lume_scrcpy_monotonic_ms() >= deadline) {
            break;
        }
        sleep_ms(50u);
    }
    return last_err;
}

static int connect_tunnel_with_retry(const char *host,
                                     uint16_t port,
                                     uint32_t max_wait_ms,
                                     int *out_fd) {
    uint64_t deadline = lume_scrcpy_monotonic_ms() + (uint64_t)max_wait_ms;
    int last_err = -ETIMEDOUT;

    while (!g_stop_requested) {
        uint64_t now = lume_scrcpy_monotonic_ms();
        if (now >= deadline) {
            break;
        }
        uint64_t rem = deadline - now;
        uint32_t attempt_timeout = (rem > 1000u) ? 1000u : (uint32_t)rem;
        if (attempt_timeout < 50u) {
            attempt_timeout = 50u;
        }
        int rc = lume_scrcpy_tcp_connect(host, port, attempt_timeout, out_fd);
        if (rc == 0) {
            return 0;
        }
        if (!is_transient_tunnel_err(rc)) {
            return rc;
        }
        last_err = rc;
        if (lume_scrcpy_monotonic_ms() >= deadline) {
            break;
        }
        sleep_ms(50u);
    }
    return last_err;
}

/* Non-blocking drain for device-to-client control messages or shell log output.
 * Returns 0 if still open, or -1 on EOF/error. */
static int drain_nonblock_fd(int fd) {
    uint8_t discard[512];
    for (;;) {
        ssize_t got = recv(fd, discard, sizeof(discard), MSG_DONTWAIT);
        if (got > 0) {
            continue;
        }
        if (got == 0) {
            return -1;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        return -1;
    }
}

typedef struct SessionParams {
    const LumeScrcpyAdbEndpoint *ep;
    const LumeScrcpyLaunchConfig *launch_cfg;
    uint32_t tile_id;
    const char *lau1_unix;
    const char *lau1_host;
    uint16_t lau1_port;
    uint16_t forward_port;
    const char *req_id;
    uint32_t idle_timeout_ms;
    uint32_t heartbeat_interval_ms;
    bool uhid_enabled;
    bool screen_off;
    bool hub_pipe;
} SessionParams;

static void emit_adapter_heartbeat(const SessionParams *sp, LumeScrcpyLifecycleState state,
                                   uint64_t idle_ms,
                                   uint32_t active_tiles) {
    uint32_t rss_mb = 0u;
    uint32_t open_fds = 0u;
    lume_scrcpy_probe_process_resources(&rss_mb, &open_fds);
    char hb_json[320];
    if (lume_scrcpy_bus_build_adapter_heartbeat(
            state,
            LUME_SCRCPY_DEFAULT_AUTH_STRENGTH,
            idle_ms,
            rss_mb,
            open_fds,
            active_tiles,
            hb_json,
            sizeof(hb_json),
            NULL) == 0) {
        /* The Hub may have closed the pipe after the eviction ack. */
        FILE *out = sp->hub_pipe && (state == LUME_SCRCPY_LIFECYCLE_DRAINING ||
                                    state == LUME_SCRCPY_LIFECYCLE_STOPPED) ? stderr : stdout;
        fprintf(out, "%s\n", hb_json);
        fflush(out);
    }
}

static int emit_tile(const SessionParams *sp, const char *label, const LumeScrcpyVideoMeta *meta,
                     bool audio_active) {
    char json[512];
    int rc = sp->hub_pipe
        ? lume_scrcpy_bus_build_source_attach(sp->tile_id, label, meta->width, meta->height,
                                              audio_active, json, sizeof(json))
        : lume_scrcpy_bus_build_tile_upsert(sp->tile_id, label, meta->width, meta->height, true,
                                            audio_active, json, sizeof(json), NULL);
    if (rc != 0) {
        return rc;
    }
    return puts(json) == EOF || fflush(stdout) == EOF ? -EPIPE : 0;
}

static int apply_hub_command(LumeScrcpyAdapter *adapter, const LumeScrcpyBusMsg *msg,
                             LumeLau1GopQueue *queue, bool *video_paused) {
    int rc = 0;
    if (msg->type == LUME_SCRCPY_BUS_MSG_TILE_QOS) {
        if (msg->data.tile_qos.tile_id != adapter->tile_id) {
            return -EINVAL;
        }
        if (msg->data.tile_qos.hidden) {
            lume_lau1_gop_queue_pause(queue);
        } else if (*video_paused) {
            queue->awaiting_irap = true;
            rc = lume_scrcpy_adapter_reset_video(adapter);
        }
        *video_paused = msg->data.tile_qos.hidden;
    } else if (msg->type != LUME_SCRCPY_BUS_MSG_SOURCE_PING) {
        rc = lume_scrcpy_adapter_handle_msg(adapter, msg);
    }
    if (puts(rc == 0 ? "{\"v\":1,\"type\":\"ack\",\"ok\":true}"
                     : "{\"v\":1,\"type\":\"ack\",\"ok\":false}") == EOF || fflush(stdout) == EOF) {
        return -EPIPE;
    }
    return rc;
}

static int open_lau1_channel(const SessionParams *sp, int *out_fd, LumeLau1SocketKind *out_kind) {
    *out_fd = -1;
    *out_kind = LUME_LAU1_SOCK_TCP;

    if (sp->lau1_unix && sp->lau1_unix[0] != '\0') {
        int rc = lume_scrcpy_unix_seqpacket_connect(sp->lau1_unix, out_fd);
        if (rc == 0) {
            *out_kind = LUME_LAU1_SOCK_UNIX_SEQPACKET;
            return 0;
        }
        if (sp->lau1_port == 0u) {
            return rc;
        }
        /* Clean fallback to non-blocking TCP when SOCK_SEQPACKET is unsupported on host OS. */
    }

    if (sp->lau1_port == 0u || !lume_scrcpy_validate_host(sp->lau1_host)) {
        return -EINVAL;
    }
    int rc = lume_scrcpy_tcp_connect(sp->lau1_host, sp->lau1_port, 5000u, out_fd);
    if (rc != 0) {
        return rc;
    }
    lume_scrcpy_socket_clear_timeouts(*out_fd);
    (void)lume_scrcpy_socket_set_nonblock(*out_fd, true);
    *out_kind = LUME_LAU1_SOCK_TCP;
    return 0;
}

static bool has_non_whitespace(const char *s) {
    if (!s) {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        if (*p > 0x20u && *p != 0x7fu) {
            return true;
        }
    }
    return false;
}

#define LUME_SCRCPY_HUB_PACKET_TIMEOUT_MS 500u

/* Computes one absolute monotonic deadline for a complete media packet read in
 * hub_pipe mode: at most LUME_SCRCPY_HUB_PACKET_TIMEOUT_MS and never past the
 * active Hub idle deadline. Returns false if the Hub idle deadline has expired. */
static bool hub_packet_deadline_ms(bool upsert_emitted,
                                   uint64_t last_hub_rx_ms,
                                   uint64_t *deadline_out) {
    uint64_t now = lume_scrcpy_monotonic_ms();
    uint64_t deadline = now + (uint64_t)LUME_SCRCPY_HUB_PACKET_TIMEOUT_MS;
    if (upsert_emitted) {
        uint64_t hub_idle = (now >= last_hub_rx_ms) ? (now - last_hub_rx_ms) : 0u;
        if (hub_idle >= (uint64_t)LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS) {
            return false;
        }
        uint64_t hub_deadline = now + ((uint64_t)LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS - hub_idle);
        if (hub_deadline < deadline) {
            deadline = hub_deadline;
        }
    }
    *deadline_out = deadline;
    return true;
}

static int run_session(const SessionParams *sp) {
    char server_cmd[LUME_SCRCPY_CMD_MAX];
    int rc = lume_scrcpy_build_server_cmd(sp->launch_cfg, server_cmd, sizeof(server_cmd), NULL);
    if (rc != 0) {
        fprintf(stderr, "lume-scrcpy: invalid launch configuration (%d)\n", rc);
        return 2;
    }
    if (sp->req_id && sp->req_id[0] != '\0') {
        char req_probe[512];
        if (lume_scrcpy_bus_build_source_request(
                sp->req_id, sp->launch_cfg->serial, sp->launch_cfg->start_app,
                req_probe, sizeof(req_probe), NULL) != 0) {
            fprintf(stderr, "lume-scrcpy: invalid --req-id\n");
            return 2;
        }
    }

    char err[256] = {0};
    rc = lume_scrcpy_adb_forward_scrcpy(
        sp->ep, sp->launch_cfg->serial, sp->forward_port, sp->launch_cfg->scid, err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "lume-scrcpy: adb forward failed (%d): %s\n", rc, err);
        return 1;
    }

    int shell_fd = -1;
    int video_fd = -1;
    int audio_fd = -1;
    int ctrl_fd = -1;
    int lau1_fd = -1;
    LumeLau1SocketKind lau1_kind = LUME_LAU1_SOCK_TCP;
    uint8_t *pkt_buf = NULL;
    LumeLau1GopQueue gop_q;
    bool gop_q_init = false;
    bool video_paused = sp->hub_pipe;
    bool hub_attached = false;
    LumeScrcpyAdapter adapter;
    bool adapter_init = false;
    bool display_powered_off = false;
    bool upsert_emitted = false;
    int exit_code = 1;

    rc = lume_scrcpy_adb_shell_open(sp->ep, sp->launch_cfg->serial, server_cmd, &shell_fd, err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "lume-scrcpy: launching scrcpy-server failed (%d): %s\n", rc, err);
        goto cleanup;
    }

    const char *tunnel_host =
        (sp->ep->host && sp->ep->host[0] != '\0') ? sp->ep->host : LUME_SCRCPY_ADB_DEFAULT_HOST;

    /* Upstream scrcpy forward-tunnel startup: retry TCP connect + dummy byte together. */
    rc = connect_and_read_dummy_with_retry(tunnel_host, sp->forward_port, 5000u, &video_fd);
    if (rc != 0) {
        fprintf(stderr, "lume-scrcpy: video tunnel handshake failed (%d)\n", rc);
        goto cleanup;
    }

    if (sp->launch_cfg->audio) {
        rc = connect_tunnel_with_retry(tunnel_host, sp->forward_port, 3000u, &audio_fd);
        if (rc != 0) {
            fprintf(stderr, "lume-scrcpy: audio tunnel connect failed (%d)\n", rc);
            goto cleanup;
        }
    }

    rc = connect_tunnel_with_retry(tunnel_host, sp->forward_port, 3000u, &ctrl_fd);
    if (rc != 0) {
        fprintf(stderr, "lume-scrcpy: control tunnel connect failed (%d)\n", rc);
        goto cleanup;
    }

    /* Grant full 5 s handshake budget for virtual-display + MediaCodec metadata headers
     * regardless of how much time the dummy-byte retry loop consumed. */
    lume_scrcpy_socket_configure(video_fd, 5000u);
    if (audio_fd >= 0) {
        lume_scrcpy_socket_configure(audio_fd, 5000u);
    }

    char device_name[LUME_SCRCPY_DEVICE_NAME_SIZE + 1u];
    rc = lume_scrcpy_read_device_meta(video_fd, device_name);
    if (rc != 0) {
        fprintf(stderr, "lume-scrcpy: failed reading device metadata (%d)\n", rc);
        goto cleanup;
    }

    LumeScrcpyVideoMeta vmeta;
    rc = lume_scrcpy_read_video_meta(video_fd, &vmeta);
    if (rc != 0) {
        fprintf(stderr, "lume-scrcpy: failed reading video codec metadata (%d)\n", rc);
        goto cleanup;
    }

    bool audio_active = false;
    if (audio_fd >= 0) {
        LumeScrcpyAudioMeta ameta;
        int arc = lume_scrcpy_read_audio_meta(audio_fd, &ameta);
        if (arc != 0 ||
            ameta.codec_id == LUME_SCRCPY_AUDIO_DISABLED ||
            ameta.codec_id == LUME_SCRCPY_AUDIO_ERROR) {
            close(audio_fd);
            audio_fd = -1;
            audio_active = false;
        } else {
            audio_active = true;
        }
    }

    /* Clear short handshake SO_RCVTIMEO/SO_SNDTIMEO so idle screens or cold app starts
     * never abort with spurious -EAGAIN; poll() governs all event-loop timing. */
    if (sp->hub_pipe) {
        /* Media packet reads enforce one total deadline via lume_scrcpy_read_packet_deadline();
         * keep socket timeouts as defense-in-depth so ADB I/O never stalls Hub commands. */
        lume_scrcpy_socket_configure(video_fd, LUME_SCRCPY_HUB_PACKET_TIMEOUT_MS);
        lume_scrcpy_socket_configure(ctrl_fd, 300u);
    } else {
        lume_scrcpy_socket_clear_timeouts(video_fd);
        lume_scrcpy_socket_clear_timeouts(ctrl_fd);
    }
    lume_scrcpy_socket_clear_timeouts(shell_fd);
    if (audio_fd >= 0) {
        if (sp->hub_pipe) {
            lume_scrcpy_socket_configure(audio_fd, LUME_SCRCPY_HUB_PACKET_TIMEOUT_MS);
        } else {
            lume_scrcpy_socket_clear_timeouts(audio_fd);
        }
    }

    rc = open_lau1_channel(sp, &lau1_fd, &lau1_kind);
    if (rc != 0) {
        fprintf(stderr, "lume-scrcpy: failed connecting LAU1 channel (%d)\n", rc);
        goto cleanup;
    }

    LumeScrcpyLau1Bridge bridge;
    uint32_t stream_id = sp->launch_cfg->scid != 0u ? sp->launch_cfg->scid : 0x53435201u;
    rc = lume_scrcpy_lau1_bridge_init(&bridge, sp->tile_id, stream_id, vmeta.codec_id);
    if (rc != 0) {
        fprintf(stderr, "lume-scrcpy: unsupported video codec for LAU1 (%d)\n", rc);
        goto cleanup;
    }

    rc = lume_lau1_gop_queue_init(
        &gop_q, LUME_SCRCPY_GOP_QUEUE_DEFAULT_MAX_FRAMES, LUME_SCRCPY_GOP_QUEUE_DEFAULT_MAX_BYTES);
    if (rc != 0) {
        goto cleanup;
    }
    gop_q_init = true;

    rc = lume_scrcpy_adapter_init(
        &adapter, sp->tile_id, sp->req_id, sp->uhid_enabled, ctrl_socket_write, &ctrl_fd);
    if (rc != 0) {
        goto cleanup;
    }
    adapter_init = true;
    lume_scrcpy_adapter_set_reclaim_cb(&adapter, reclaim_gop_queue_cb, &gop_q);
    emit_adapter_heartbeat(sp, LUME_SCRCPY_LIFECYCLE_STARTING, 0u, 0u);

    const char *label = has_non_whitespace(device_name) ? device_name : sp->launch_cfg->start_app;
    if (sp->req_id && sp->req_id[0] != '\0') {
        char req_json[512];
        if (lume_scrcpy_bus_build_source_request(
                sp->req_id, sp->launch_cfg->serial, label, req_json, sizeof(req_json), NULL) != 0 ||
            puts(req_json) == EOF || fflush(stdout) == EOF) {
            goto cleanup;
        }
    }

    if (adapter.state == LUME_SCRCPY_ADAPTER_ACTIVE) {
        if (sp->launch_cfg->start_app && sp->launch_cfg->start_app[0] != '\0') {
            rc = lume_scrcpy_adapter_start_app(&adapter, sp->launch_cfg->start_app);
            if (rc != 0) {
                fprintf(stderr, "lume-scrcpy: START_APP failed (%d)\n", rc);
                goto cleanup;
            }
        }
        if (sp->uhid_enabled) {
            rc = lume_scrcpy_adapter_open_uhid(&adapter);
            if (rc != 0) {
                fprintf(stderr, "lume-scrcpy: UHID_CREATE failed (%d)\n", rc);
                goto cleanup;
            }
        }
        if (sp->screen_off) {
            if (lume_scrcpy_adapter_set_display_power(&adapter, false) == 0) {
                display_powered_off = true;
            }
        }
        if (emit_tile(sp, label, &vmeta, audio_active) != 0) {
            goto cleanup;
        }
        upsert_emitted = true;
    }

    pkt_buf = (uint8_t *)malloc(LUME_SCRCPY_MAX_PACKET_SIZE);
    if (!pkt_buf) {
        goto cleanup;
    }

    char stdin_line[LUME_SCRCPY_BUS_LINE_MAX];
    size_t stdin_used = 0u;
    bool stdin_discard_until_nl = false;
    bool stdin_open = !isatty(STDIN_FILENO);
    bool bus_lost = false; /* a hub bus was attached on stdin and has gone away */
    uint64_t last_activity_ms = lume_scrcpy_monotonic_ms();
    uint64_t last_heartbeat_ms = last_activity_ms;
    uint64_t last_hub_rx_ms = last_activity_ms;
    if (adapter.state == LUME_SCRCPY_ADAPTER_ACTIVE) {
        emit_adapter_heartbeat(sp, LUME_SCRCPY_LIFECYCLE_ACTIVE, 0u, 1u);
    }

    while (!g_stop_requested &&
           (adapter.state == LUME_SCRCPY_ADAPTER_ACTIVE ||
            adapter.state == LUME_SCRCPY_ADAPTER_CONSENT_PENDING)) {
        uint64_t loop_now = lume_scrcpy_monotonic_ms();
        if (sp->hub_pipe && upsert_emitted) {
            uint64_t hub_idle = (loop_now >= last_hub_rx_ms) ? (loop_now - last_hub_rx_ms) : 0u;
            if (hub_idle >= (uint64_t)LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS) {
                goto cleanup;
            }
        }
        /* Contract 6 reclaims an idle adapter, i.e. one with no active tile. A tile
         * that is on screen is not idle just because the phone shows a static picture
         * (no video packets) and nobody sends input. Once the hub bus is lost nobody
         * can evict the tile any more, so from then on it is reclaimed like an idle
         * adapter. A launch from a terminal never had a bus to lose. */
        if (adapter.state == LUME_SCRCPY_ADAPTER_ACTIVE && !bus_lost) {
            last_activity_ms = loop_now;
        }
        uint64_t idle_elapsed = (loop_now >= last_activity_ms) ? (loop_now - last_activity_ms) : 0u;
        if (sp->idle_timeout_ms > 0u && idle_elapsed >= (uint64_t)sp->idle_timeout_ms) {
            emit_adapter_heartbeat(sp, LUME_SCRCPY_LIFECYCLE_IDLE, idle_elapsed, 0u);
            break;
        }
        if (loop_now >= last_heartbeat_ms &&
            (loop_now - last_heartbeat_ms) >= (uint64_t)sp->heartbeat_interval_ms) {
            LumeScrcpyLifecycleState hb_state = lume_scrcpy_adapter_lifecycle_state(&adapter);
            uint32_t active_tiles = (adapter.state == LUME_SCRCPY_ADAPTER_ACTIVE) ? 1u : 0u;
            emit_adapter_heartbeat(sp, hb_state, idle_elapsed, active_tiles);
            last_heartbeat_ms = loop_now;
        }

        struct pollfd pfds[6];
        nfds_t nfds = 0u;

        int idx_video = (int)nfds;
        pfds[nfds].fd = video_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        int idx_lau1 = (int)nfds;
        pfds[nfds].fd = lau1_fd;
        pfds[nfds].events = POLLIN | (!lume_lau1_gop_queue_is_empty(&gop_q) ? POLLOUT : 0);
        pfds[nfds].revents = 0;
        nfds++;

        int idx_ctrl = (int)nfds;
        pfds[nfds].fd = ctrl_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        int idx_shell = -1;
        if (shell_fd >= 0) {
            idx_shell = (int)nfds;
            pfds[nfds].fd = shell_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int idx_audio = -1;
        if (audio_fd >= 0) {
            idx_audio = (int)nfds;
            pfds[nfds].fd = audio_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int idx_stdin = -1;
        if (stdin_open) {
            idx_stdin = (int)nfds;
            pfds[nfds].fd = STDIN_FILENO;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int poll_timeout_ms = 250;
        if (sp->hub_pipe && upsert_emitted) {
            uint64_t now = lume_scrcpy_monotonic_ms();
            uint64_t hub_idle = (now >= last_hub_rx_ms) ? (now - last_hub_rx_ms) : 0u;
            if (hub_idle >= (uint64_t)LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS) {
                goto cleanup;
            }
            uint64_t remain = (uint64_t)LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS - hub_idle;
            if (remain < (uint64_t)poll_timeout_ms) {
                poll_timeout_ms = remain > 0u ? (int)remain : 1;
            }
        }
        if (sp->idle_timeout_ms > 0u) {
            uint64_t now = lume_scrcpy_monotonic_ms();
            uint64_t elapsed = (now >= last_activity_ms) ? (now - last_activity_ms) : 0u;
            if (elapsed >= (uint64_t)sp->idle_timeout_ms) {
                emit_adapter_heartbeat(sp, LUME_SCRCPY_LIFECYCLE_IDLE, elapsed, 0u);
                break;
            }
            uint64_t remain = (uint64_t)sp->idle_timeout_ms - elapsed;
            if (remain < (uint64_t)poll_timeout_ms) {
                poll_timeout_ms = remain > 0u ? (int)remain : 1;
            }
        }
        int prc = poll(pfds, nfds, poll_timeout_ms);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (prc == 0) {
            continue;
        }

        /* 1. LAU1 downstream channel: non-blocking flush + KEY_REQUEST -> RESET_VIDEO */
        if ((pfds[idx_lau1].revents & (POLLERR | POLLNVAL)) != 0) {
            break;
        }
        if ((pfds[idx_lau1].revents & POLLIN) != 0) {
            LumeScrcpyLau1KeyRequest kreq;
            int krc = lume_scrcpy_lau1_try_read_key_request(&bridge, lau1_fd, &kreq);
            if (krc < 0) {
                break;
            }
            if (krc == 1 && adapter.state == LUME_SCRCPY_ADAPTER_ACTIVE) {
                (void)lume_scrcpy_adapter_reset_video(&adapter);
            }
        }
        if ((pfds[idx_lau1].revents & POLLHUP) != 0) {
            break;
        }
        if ((pfds[idx_lau1].revents & POLLOUT) != 0 && !lume_lau1_gop_queue_is_empty(&gop_q)) {
            int frc = lume_lau1_gop_queue_flush_nb(&gop_q, lau1_fd, lau1_kind);
            if (frc < 0) {
                break;
            }
        }

        /* 2. Control socket: drain device messages and detect server disconnect */
        if ((pfds[idx_ctrl].revents & (POLLERR | POLLNVAL)) != 0) {
            break;
        }
        if ((pfds[idx_ctrl].revents & (POLLIN | POLLHUP)) != 0) {
            if (drain_nonblock_fd(ctrl_fd) != 0) {
                break;
            }
        }

        /* 3. Shell socket: drain logs and detect scrcpy-server process exit */
        if (idx_shell >= 0) {
            if ((pfds[idx_shell].revents & (POLLERR | POLLNVAL)) != 0) {
                close(shell_fd);
                shell_fd = -1;
            } else if ((pfds[idx_shell].revents & (POLLIN | POLLHUP)) != 0) {
                if (drain_nonblock_fd(shell_fd) != 0) {
                    close(shell_fd);
                    shell_fd = -1;
                }
            }
        }

        /* 4. Contract 3 bus on the local supervisor pipe or standalone stdin.
         * Process before blocking media packet reads so Hub pings/commands refresh
         * last_hub_rx_ms and evictions/disconnects take effect immediately. */
        if (idx_stdin >= 0) {
            if ((pfds[idx_stdin].revents & (POLLERR | POLLNVAL)) != 0) {
                stdin_open = false;
                bus_lost = true;
            } else if ((pfds[idx_stdin].revents & (POLLIN | POLLHUP)) != 0) {
                ssize_t got;
                do {
                    got = read(STDIN_FILENO,
                               stdin_line + stdin_used,
                               sizeof(stdin_line) - 1u - stdin_used);
                } while (got < 0 && errno == EINTR);

                if (got <= 0) {
                    if (got == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                        stdin_open = false;
                        bus_lost = true;
                    }
                } else {
                    last_activity_ms = lume_scrcpy_monotonic_ms();
                    stdin_used += (size_t)got;

                    while (stdin_used > 0u) {
                        char *nl = (char *)memchr(stdin_line, '\n', stdin_used);
                        if (!nl) {
                            if (stdin_used >= sizeof(stdin_line) - 1u) {
                                if (sp->hub_pipe) goto cleanup;
                                /* Line exceeds buffer limit: discard remainder until '\n'. */
                                stdin_discard_until_nl = true;
                                stdin_used = 0u;
                            }
                            break;
                        }
                        size_t line_len = (size_t)(nl - stdin_line);
                        if (!stdin_discard_until_nl) {
                            /* Reject lines containing embedded NUL bytes. */
                            if (memchr(stdin_line, '\0', line_len) == NULL) {
                                *nl = '\0';
                                LumeScrcpyAdapterState prev_state = adapter.state;
                                LumeScrcpyBusMsg msg;
                                rc = lume_scrcpy_bus_parse_line(stdin_line, &msg);
                                if (rc == 0 && sp->hub_pipe && msg.type == LUME_SCRCPY_BUS_MSG_ACK) {
                                    if (!upsert_emitted || hub_attached || !msg.data.ack_ok) {
                                        goto cleanup;
                                    }
                                    hub_attached = true;
                                } else if (rc == 0 && sp->hub_pipe &&
                                           msg.type != LUME_SCRCPY_BUS_MSG_SOURCE_DECISION) {
                                    if (!hub_attached) {
                                        goto cleanup;
                                    }
                                    rc = apply_hub_command(&adapter, &msg, &gop_q, &video_paused);
                                } else if (rc == 0) {
                                    rc = lume_scrcpy_adapter_handle_msg(&adapter, &msg);
                                }
                                if (sp->hub_pipe && rc != 0) {
                                    goto cleanup;
                                }
                                if (sp->hub_pipe) {
                                    last_hub_rx_ms = lume_scrcpy_monotonic_ms();
                                }
                                if (prev_state == LUME_SCRCPY_ADAPTER_CONSENT_PENDING &&
                                    adapter.state == LUME_SCRCPY_ADAPTER_ACTIVE) {
                                    /* Gate forwarder to a fresh IDR and request encoder reset so no
                                     * orphan P-frames leak after consent approval. */
                                    gop_q.awaiting_irap = true;
                                    (void)lume_scrcpy_adapter_reset_video(&adapter);
                                    if (sp->launch_cfg->start_app && sp->launch_cfg->start_app[0] != '\0') {
                                        rc = lume_scrcpy_adapter_start_app(&adapter, sp->launch_cfg->start_app);
                                        if (sp->hub_pipe && rc != 0) goto cleanup;
                                    }
                                    if (sp->uhid_enabled) {
                                        rc = lume_scrcpy_adapter_open_uhid(&adapter);
                                        if (sp->hub_pipe && rc != 0) goto cleanup;
                                    }
                                    if (sp->screen_off && !display_powered_off) {
                                        if (lume_scrcpy_adapter_set_display_power(&adapter, false) == 0) {
                                            display_powered_off = true;
                                        }
                                    }
                                    if (!upsert_emitted) {
                                        if (emit_tile(sp, label, &vmeta, audio_active) != 0) goto cleanup;
                                        upsert_emitted = true;
                                        last_hub_rx_ms = lume_scrcpy_monotonic_ms();
                                    }
                                    emit_adapter_heartbeat(sp, LUME_SCRCPY_LIFECYCLE_ACTIVE, 0u, 1u);
                                    last_heartbeat_ms = lume_scrcpy_monotonic_ms();
                                }
                            } else if (sp->hub_pipe) {
                                goto cleanup;
                            }
                        } else {
                            stdin_discard_until_nl = false;
                        }
                        size_t consumed = line_len + 1u;
                        stdin_used -= consumed;
                        if (stdin_used > 0u) {
                            memmove(stdin_line, nl + 1, stdin_used);
                        }
                    }
                }
            }
        }
        if (sp->hub_pipe && bus_lost) {
            goto cleanup;
        }

        if (adapter.state != LUME_SCRCPY_ADAPTER_ACTIVE &&
            adapter.state != LUME_SCRCPY_ADAPTER_CONSENT_PENDING) {
            break;
        }

        /* 5. Audio socket: drain audio packets so server never back-pressures */
        if (idx_audio >= 0) {
            if ((pfds[idx_audio].revents & (POLLERR | POLLNVAL | POLLHUP)) != 0 &&
                (pfds[idx_audio].revents & POLLIN) == 0) {
                close(audio_fd);
                audio_fd = -1;
            } else if ((pfds[idx_audio].revents & POLLIN) != 0) {
                LumeScrcpyPacketHeader ahdr;
                int arc;
                if (sp->hub_pipe) {
                    uint64_t pkt_deadline = 0u;
                    if (!hub_packet_deadline_ms(upsert_emitted, last_hub_rx_ms, &pkt_deadline)) {
                        goto cleanup;
                    }
                    arc = lume_scrcpy_read_packet_deadline(
                        audio_fd, &ahdr, pkt_buf, LUME_SCRCPY_MAX_PACKET_SIZE, pkt_deadline);
                } else {
                    arc = lume_scrcpy_read_packet(
                        audio_fd, &ahdr, pkt_buf, LUME_SCRCPY_MAX_PACKET_SIZE);
                }
                if (arc != 0) {
                    close(audio_fd);
                    audio_fd = -1;
                    if (sp->hub_pipe && upsert_emitted) {
                        uint64_t now = lume_scrcpy_monotonic_ms();
                        uint64_t hub_idle = (now >= last_hub_rx_ms) ? (now - last_hub_rx_ms) : 0u;
                        if (hub_idle >= (uint64_t)LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS) {
                            goto cleanup;
                        }
                    }
                }
            }
        }

        /* 6. Video socket: read scrcpy packet -> enqueue into latest-GOP queue -> flush non-blocking */
        if ((pfds[idx_video].revents & (POLLERR | POLLNVAL)) != 0) {
            break;
        }
        if ((pfds[idx_video].revents & POLLIN) != 0) {
            LumeScrcpyPacketHeader phdr;
            int vrc;
            if (sp->hub_pipe) {
                uint64_t pkt_deadline = 0u;
                if (!hub_packet_deadline_ms(upsert_emitted, last_hub_rx_ms, &pkt_deadline)) {
                    goto cleanup;
                }
                vrc = lume_scrcpy_read_packet_deadline(
                    video_fd, &phdr, pkt_buf, LUME_SCRCPY_MAX_PACKET_SIZE, pkt_deadline);
            } else {
                vrc = lume_scrcpy_read_packet(
                    video_fd, &phdr, pkt_buf, LUME_SCRCPY_MAX_PACKET_SIZE);
            }
            if (vrc != 0) {
                if (sp->hub_pipe && vrc == -ETIMEDOUT) {
                    goto cleanup;
                }
                break;
            }
            /* A moving phone screen is activity only while a hub can still evict this tile.
             * Once the bus is gone nothing may hold the idle clock, or the adapter would
             * outlive its hub for as long as the picture keeps changing. */
            if (!bus_lost) {
                last_activity_ms = lume_scrcpy_monotonic_ms();
            }
            if (adapter.state == LUME_SCRCPY_ADAPTER_ACTIVE && !video_paused) {
                int qrc = lume_scrcpy_lau1_bridge_enqueue(&bridge, &gop_q, &phdr, pkt_buf);
                if (qrc < 0 && qrc != -EMSGSIZE) {
                    break;
                }
                int frc = lume_lau1_gop_queue_flush_nb(&gop_q, lau1_fd, lau1_kind);
                if (frc < 0) {
                    break;
                }
            } else if (phdr.is_config) {
                /* Cache CONFIG even while awaiting consent so first post-approval IDR has SPS/PPS. */
                size_t dummy_len = 0u;
                (void)lume_scrcpy_lau1_bridge_frame(&bridge, &phdr, pkt_buf, NULL, 0u, &dummy_len);
            }
        } else if ((pfds[idx_video].revents & POLLHUP) != 0) {
            break;
        }
    }

    exit_code = 0;

cleanup:
    if (adapter_init) {
        emit_adapter_heartbeat(sp, LUME_SCRCPY_LIFECYCLE_DRAINING, 0u, 0u);
    }
    if (adapter_init && ctrl_fd >= 0) {
        (void)lume_scrcpy_adapter_close_uhid(&adapter);
        if (display_powered_off) {
            (void)lume_scrcpy_adapter_set_display_power(&adapter, true);
        }
    }
    if (lau1_fd >= 0) {
        close(lau1_fd);
    }
    if (adapter_init) {
        lume_scrcpy_adapter_mark_bus_evicted(&adapter);
        lume_scrcpy_adapter_mark_render_frames_released(&adapter);
        (void)lume_scrcpy_adapter_try_reclaim(&adapter);
        emit_adapter_heartbeat(sp, LUME_SCRCPY_LIFECYCLE_STOPPED, 0u, 0u);
    }
    if (gop_q_init) {
        lume_lau1_gop_queue_destroy(&gop_q);
    }
    free(pkt_buf);
    if (ctrl_fd >= 0) close(ctrl_fd);
    if (audio_fd >= 0) close(audio_fd);
    if (video_fd >= 0) close(video_fd);
    if (shell_fd >= 0) close(shell_fd);
    (void)lume_scrcpy_adb_killforward(sp->ep, sp->launch_cfg->serial, sp->forward_port, NULL, 0u);
    return exit_code;
}

int main(int argc, char **argv) {
    bool do_list_devices = false;
    bool do_list_apps = false;
    const char *adb_host = LUME_SCRCPY_ADB_DEFAULT_HOST;
    uint16_t adb_port = LUME_SCRCPY_ADB_DEFAULT_PORT;
    const char *serial = NULL;
    const char *server_version = LUME_SCRCPY_SERVER_DEFAULT_VERSION;
    const char *new_display = NULL;
    const char *start_app = NULL;
    uint32_t tile_id = 0u;
    const char *lau1_unix = NULL;
    const char *lau1_host = "127.0.0.1";
    uint16_t lau1_port = 0u;
    uint16_t forward_port = 27183u;
    uint32_t scid = 0x12345678u;
    const char *req_id = NULL;
    uint32_t idle_timeout_ms = LUME_SCRCPY_DEFAULT_IDLE_TIMEOUT_MS;
    uint32_t heartbeat_interval_ms = LUME_SCRCPY_DEFAULT_HEARTBEAT_MS;
    bool uhid = false;
    bool screen_off = false;
    bool audio = false;
    bool hub_pipe = false;
    LumeScrcpyVideoCodecArg vcodec = LUME_SCRCPY_VCODEC_H264;

    if (argc <= 1) {
        print_usage(stderr);
        return 2;
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(stdout);
            return 0;
        } else if (strcmp(argv[i], "--list-devices") == 0) {
            do_list_devices = true;
        } else if (strcmp(argv[i], "--list-apps") == 0) {
            do_list_apps = true;
        } else if (strcmp(argv[i], "--uhid") == 0) {
            uhid = true;
        } else if (strcmp(argv[i], "--screen-off") == 0) {
            screen_off = true;
        } else if (strcmp(argv[i], "--audio") == 0) {
            audio = true;
        } else if (strcmp(argv[i], "--hub-pipe") == 0) {
            hub_pipe = true;
        } else if (strcmp(argv[i], "--adb-host") == 0 && i + 1 < argc) {
            adb_host = argv[++i];
        } else if (strcmp(argv[i], "--adb-port") == 0 && i + 1 < argc) {
            if (parse_u16(argv[++i], &adb_port) != 0) {
                fprintf(stderr, "lume-scrcpy: invalid --adb-port\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--serial") == 0 && i + 1 < argc) {
            serial = argv[++i];
        } else if (strcmp(argv[i], "--server-version") == 0 && i + 1 < argc) {
            server_version = argv[++i];
        } else if (strcmp(argv[i], "--new-display") == 0 && i + 1 < argc) {
            new_display = argv[++i];
        } else if (strcmp(argv[i], "--start-app") == 0 && i + 1 < argc) {
            start_app = argv[++i];
        } else if (strcmp(argv[i], "--tile-id") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &tile_id, 10) != 0 || tile_id == 0u) {
                fprintf(stderr, "lume-scrcpy: invalid --tile-id\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--lau1-unix") == 0 && i + 1 < argc) {
            lau1_unix = argv[++i];
        } else if (strcmp(argv[i], "--lau1-host") == 0 && i + 1 < argc) {
            lau1_host = argv[++i];
        } else if (strcmp(argv[i], "--lau1-port") == 0 && i + 1 < argc) {
            if (parse_u16(argv[++i], &lau1_port) != 0) {
                fprintf(stderr, "lume-scrcpy: invalid --lau1-port\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--forward-port") == 0 && i + 1 < argc) {
            if (parse_u16(argv[++i], &forward_port) != 0) {
                fprintf(stderr, "lume-scrcpy: invalid --forward-port\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--scid") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &scid, 16) != 0 || !lume_scrcpy_validate_scid(scid)) {
                fprintf(stderr, "lume-scrcpy: invalid --scid (must be 31-bit hex)\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--req-id") == 0 && i + 1 < argc) {
            req_id = argv[++i];
        } else if (strcmp(argv[i], "--idle-timeout-ms") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &idle_timeout_ms, 10) != 0 ||
                !lume_scrcpy_validate_idle_timeout_ms(idle_timeout_ms)) {
                fprintf(stderr,
                        "lume-scrcpy: --idle-timeout-ms out of Contract 6 bounds (%u..%u)\n",
                        LUME_SCRCPY_MIN_IDLE_TIMEOUT_MS,
                        LUME_SCRCPY_MAX_IDLE_TIMEOUT_MS);
                return 2;
            }
        } else if (strcmp(argv[i], "--heartbeat-interval-ms") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &heartbeat_interval_ms, 10) != 0 ||
                !lume_scrcpy_validate_heartbeat_interval_ms(heartbeat_interval_ms)) {
                fprintf(stderr,
                        "lume-scrcpy: --heartbeat-interval-ms out of Contract 6 bounds (%u..%u)\n",
                        LUME_SCRCPY_MIN_HEARTBEAT_MS,
                        LUME_SCRCPY_MAX_HEARTBEAT_MS);
                return 2;
            }
        } else if (strcmp(argv[i], "--codec") == 0 && i + 1 < argc) {
            const char *c = argv[++i];
            if (strcmp(c, "h264") == 0) {
                vcodec = LUME_SCRCPY_VCODEC_H264;
            } else if (strcmp(c, "h265") == 0) {
                vcodec = LUME_SCRCPY_VCODEC_H265;
            } else {
                fprintf(stderr, "lume-scrcpy: invalid --codec (expected h264 or h265)\n");
                return 2;
            }
        } else {
            fprintf(stderr, "lume-scrcpy: unknown or incomplete option: %s\n", argv[i]);
            print_usage(stderr);
            return 2;
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif

    LumeScrcpyAdbEndpoint ep;
    ep.host = adb_host;
    ep.port = adb_port;
    ep.timeout_ms = LUME_SCRCPY_ADB_DEFAULT_TIMEOUT_MS;

    if (hub_pipe) {
        struct stat input, output;
        if (do_list_devices || do_list_apps || !req_id || req_id[0] == '\0' ||
            fstat(STDIN_FILENO, &input) != 0 || !S_ISFIFO(input.st_mode) ||
            fstat(STDOUT_FILENO, &output) != 0 || !S_ISFIFO(output.st_mode) ||
            (lau1_port != 0u && strcmp(lau1_host, "127.0.0.1") != 0)) {
            fprintf(stderr, "lume-scrcpy: Hub mode requires supervisor pipes, consent and local LAU1\n");
            return 2;
        }
    }

    if (do_list_devices) {
        return cmd_list_devices(&ep);
    }
    if (do_list_apps) {
        return cmd_list_apps(&ep, serial, server_version);
    }

    bool has_lau1_dst = (lau1_unix && lau1_unix[0] != '\0') ||
                        (lau1_port != 0u && lume_scrcpy_validate_host(lau1_host));
    if (!new_display || !start_app || !serial || tile_id == 0u || !has_lau1_dst) {
        fprintf(stderr,
                "lume-scrcpy: streaming mode requires --new-display, --start-app, --serial, "
                "--tile-id, and either --lau1-unix or --lau1-host/--lau1-port\n");
        print_usage(stderr);
        return 2;
    }

    LumeScrcpyLaunchConfig launch_cfg;
    launch_cfg.serial = serial;
    launch_cfg.server_version = server_version;
    launch_cfg.scid = scid;
    launch_cfg.audio = audio;
    launch_cfg.video_codec = vcodec;
    launch_cfg.new_display = new_display;
    launch_cfg.start_app = start_app;

    SessionParams sp;
    sp.ep = &ep;
    sp.launch_cfg = &launch_cfg;
    sp.tile_id = tile_id;
    sp.lau1_unix = lau1_unix;
    sp.lau1_host = lau1_host;
    sp.lau1_port = lau1_port;
    sp.forward_port = forward_port;
    sp.req_id = req_id;
    sp.idle_timeout_ms = idle_timeout_ms;
    sp.heartbeat_interval_ms = heartbeat_interval_ms;
    sp.uhid_enabled = uhid;
    sp.screen_off = screen_off;
    sp.hub_pipe = hub_pipe;

    return run_session(&sp);
}
