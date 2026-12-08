/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * lume-capture: Isolated Contract 6 on-demand ingress adapter process for
 * Linux V4L2 UVC dongles, RK3588 native HDMI-RX DMA-BUF capture, Virtual/Mock
 * CI mode, and automatic ESP32-S3 TinyUSB physical HID binding.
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

#include "capture_internal.h"
#include "lume_adapter_sandbox.h"
#include "lume_capture_backend.h"
#include "lume_capture_esp_hid.h"
#include "lume_capture_lifecycle.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop_flag = 0;

static void handle_stop_signal(int sig) {
    (void)sig;
    g_stop_flag = 1;
}

static void print_usage(FILE* out) {
    fprintf(out,
            "Usage:\n"
            "  lume-capture --manifest\n"
            "  lume-capture --list-devices [--json]\n"
            "  lume-capture --probe-esp-hid [--json]\n"
            "  lume-capture --self-test [--sandbox off|best-effort|strict]\n"
            "  lume-capture --run --backend virtual|v4l2|hdmirx --tile-id N\n"
            "               [--device /dev/video0] [--width W] [--height H]\n"
            "               [--pixfmt nv12|yuyv|rgba8|h264] [--idle-timeout-ms MS]\n"
            "               [--esp-hid auto|none|/dev/...] [--local-unix PATH]\n"
            "               [--lau1-host HOST --lau1-port PORT]\n"
            "               [--sandbox off|best-effort|strict]\n");
}

static int parse_u32_arg(const char* s, uint32_t* out) {
    if (!s || s[0] == '\0' || !out) {
        return -EINVAL;
    }
    char* end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v > UINT32_MAX) {
        return -EINVAL;
    }
    *out = (uint32_t)v;
    return 0;
}

static int cmd_print_manifest(void) {
    printf("{\n"
           "  \"adapter\": \"%s\",\n"
           "  \"activation\": \"on_demand\",\n"
           "  \"isolation\": \"separate_process\",\n"
           "  \"idle_timeout_ms\": %u,\n"
           "  \"heartbeat_interval_ms\": %u,\n"
           "  \"max_rss_mb\": %u,\n"
           "  \"max_fds\": %u,\n"
           "  \"auth_strength\": \"%s\"\n"
           "}\n",
           LUME_CAPTURE_ADAPTER_NAME,
           LUME_CAPTURE_DEFAULT_IDLE_TIMEOUT_MS,
           LUME_CAPTURE_DEFAULT_HEARTBEAT_MS,
           LUME_CAPTURE_DEFAULT_MAX_RSS_MB,
           LUME_CAPTURE_DEFAULT_MAX_FDS,
           LUME_CAPTURE_AUTH_STRENGTH);
    return 0;
}

static int cmd_list_devices(bool as_json) {
    LumeCaptureDeviceInfo devs[LUME_CAPTURE_MAX_DEVICES];
    size_t count = 0u;
    int rc = lume_capture_enumerate_devices(devs, LUME_CAPTURE_MAX_DEVICES, &count);
    if (rc != 0) {
        fprintf(stderr, "lume-capture: device enumeration failed (%d)\n", rc);
        return 1;
    }
    if (as_json) {
        printf("{\"devices\":[");
        for (size_t i = 0u; i < count; ++i) {
            char esc_card[256];
            char esc_drv[128];
            (void)lume_capture_json_escape(esc_card, sizeof(esc_card), devs[i].card, strlen(devs[i].card));
            (void)lume_capture_json_escape(esc_drv, sizeof(esc_drv), devs[i].driver, strlen(devs[i].driver));
            printf("%s{\"path\":\"%s\",\"driver\":\"%s\",\"card\":\"%s\",\"hdmirx\":%s,"
                   "\"mplane\":%s,\"nv12\":%s,\"yuyv\":%s,\"h264\":%s}",
                   i ? "," : "",
                   devs[i].dev_path, esc_drv, esc_card,
                   devs[i].is_hdmirx ? "true" : "false",
                   devs[i].supports_mplane ? "true" : "false",
                   devs[i].supports_nv12 ? "true" : "false",
                   devs[i].supports_yuyv ? "true" : "false",
                   devs[i].supports_h264 ? "true" : "false");
        }
        printf("]}\n");
    } else {
        if (count == 0u) {
            printf("No V4L2/HDMI-RX capture devices detected.\n");
        }
        for (size_t i = 0u; i < count; ++i) {
            printf("%s  driver=%s  card=%s  hdmirx=%d  mplane=%d\n",
                   devs[i].dev_path, devs[i].driver, devs[i].card,
                   devs[i].is_hdmirx ? 1 : 0, devs[i].supports_mplane ? 1 : 0);
        }
    }
    return 0;
}

static int cmd_probe_esp_hid(bool as_json) {
    LumeEspHidDeviceInfo devs[LUME_CAPTURE_ESP_HID_MAX_DEVS];
    size_t count = 0u;
    int rc = lume_capture_esp_hid_discover(NULL, devs, LUME_CAPTURE_ESP_HID_MAX_DEVS, &count);
    if (rc != 0) {
        fprintf(stderr, "lume-capture: esp-hid probe failed (%d)\n", rc);
        return 1;
    }
    if (as_json) {
        printf("{\"esp_hid_devices\":[");
        for (size_t i = 0u; i < count; ++i) {
            char esc_prod[256];
            (void)lume_capture_json_escape(esc_prod, sizeof(esc_prod), devs[i].product, strlen(devs[i].product));
            printf("%s{\"path\":\"%s\",\"vid\":\"0x%04x\",\"pid\":\"0x%04x\",\"product\":\"%s\",\"score\":%u}",
                   i ? "," : "",
                   devs[i].dev_path, (unsigned)devs[i].vid, (unsigned)devs[i].pid,
                   esc_prod, (unsigned)devs[i].match_score);
        }
        printf("]}\n");
    } else {
        if (count == 0u) {
            printf("No ESP32-S3 TinyUSB HID serial devices detected.\n");
        }
        for (size_t i = 0u; i < count; ++i) {
            printf("%s  vid=0x%04x  pid=0x%04x  score=%u  product=%s\n",
                   devs[i].dev_path, (unsigned)devs[i].vid, (unsigned)devs[i].pid,
                   (unsigned)devs[i].match_score, devs[i].product);
        }
    }
    return 0;
}

static int cmd_self_test(void) {
    LumeCaptureLifecycle lc;
    LumeCaptureLifecycleConfig lcfg;
    lume_capture_lifecycle_default_config(&lcfg);
    uint64_t t0 = lume_capture_now_ms();
    if (lume_capture_lifecycle_init(&lc, &lcfg, t0) != 0) {
        return 1;
    }
    if (lume_capture_lifecycle_mark_ready(&lc, t0) != 0) {
        return 1;
    }
    if (lume_capture_lifecycle_tile_attached(&lc, t0) != 0) {
        return 1;
    }

    LumeFramePool* pool = NULL;
    if (lume_frame_pool_create(1u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) != LUME_POOL_OK) {
        return 1;
    }
    LumeCaptureSessionConfig scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.tile_id = 1u;
    scfg.backend = LUME_CAPTURE_BACKEND_VIRTUAL;
    scfg.width = 1920u;
    scfg.height = 1080u;
    scfg.pixfmt = LUME_CAPTURE_PIXFMT_NV12;

    LumeCaptureSession* sess = NULL;
    if (lume_capture_session_create(&scfg, pool, &sess) != 0 ||
        lume_capture_session_start(sess) != 0) {
        lume_frame_pool_destroy(pool);
        return 1;
    }

    if (lume_capture_virtual_produce_frame(sess, 1000000u) != 0) {
        lume_capture_session_mark_bus_evicted(sess);
        lume_capture_session_destroy(sess);
        lume_frame_pool_destroy(pool);
        return 1;
    }

    LumeFrameDescriptor fd;
    LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
    if (lume_frame_pool_consume_latest(pool, &fd, &tok) != LUME_POOL_OK ||
        lume_frame_pool_release(pool, tok) != LUME_POOL_OK) {
        lume_capture_session_mark_bus_evicted(sess);
        lume_capture_session_destroy(sess);
        lume_frame_pool_destroy(pool);
        return 1;
    }

    lume_capture_session_mark_bus_evicted(sess);
    if (lume_capture_session_destroy(sess) != 0) {
        lume_frame_pool_destroy(pool);
        return 1;
    }
    lume_frame_pool_destroy(pool);

    LumeCaptureResourceUsage usage;
    (void)lume_capture_probe_resources(&lcfg, &usage);
    char hb[512];
    (void)lume_capture_lifecycle_tile_detached(&lc, t0 + 10u);
    (void)lume_capture_lifecycle_begin_drain(&lc, t0 + 20u);
    (void)lume_capture_lifecycle_finish_stop(&lc, t0 + 30u);
    if (lume_capture_lifecycle_format_heartbeat(&lc, t0 + 30u, usage.rss_mb, usage.open_fds,
                                                hb, sizeof(hb), NULL) != 0) {
        return 1;
    }
    printf("%s\n", hb);
    return 0;
}

static void on_runtime_source_change(void* ctx, const LumeCaptureSourceChangeEvent* ev) {
    LumeCaptureEspHidBinder* binder = (LumeCaptureEspHidBinder*)ctx;
    if (ev && !ev->signal_present && binder) {
        /* Anti-Stuck-Key Hard Invariant on HDMI-RX / capture signal loss. */
        (void)lume_capture_esp_hid_on_capture_signal_lost(binder);
    }
}

static void emit_heartbeat(LumeCaptureLifecycle* lc, uint64_t now_ms) {
    LumeCaptureResourceUsage usage;
    (void)lume_capture_probe_resources(&lc->cfg, &usage);
    char line[512];
    if (lume_capture_lifecycle_format_heartbeat(lc, now_ms, usage.rss_mb, usage.open_fds,
                                                line, sizeof(line), NULL) == 0) {
        printf("%s\n", line);
        fflush(stdout);
    }
}

/* The hub bus (stdin) is the only way input.event / input.release_all can reach
 * this process. Once it is gone nobody can release what is still held, so drop
 * every key and button now and stop feeding the dongle's 1 s host watchdog: if
 * this write is lost, the firmware releases on its own. */
static void on_bus_lost(LumeCaptureLifecycle* lc,
                        LumeCaptureEspHidBinder* binder,
                        bool* hid_keepalive) {
    (void)lume_capture_esp_hid_release_all(binder, LUME_ESPHID_RELEASE_TEARDOWN);
    *hid_keepalive = false;
    (void)lume_capture_lifecycle_tile_detached(lc, lume_capture_now_ms());
}

static bool path_has_dot_segments(const char* path) {
    const char* p = path;
    while (*p != '\0') {
        while (*p == '/') {
            ++p;
        }
        if (*p == '\0') {
            break;
        }
        const char* seg = p;
        while (*p != '\0' && *p != '/') {
            ++p;
        }
        size_t slen = (size_t)(p - seg);
        if ((slen == 1u && seg[0] == '.') ||
            (slen == 2u && seg[0] == '.' && seg[1] == '.')) {
            return true;
        }
    }
    return false;
}

static bool is_ambient_shared_dir(const char* canon_dir) {
    if (!canon_dir || canon_dir[0] != '/') {
        return true;
    }
    static const char* const k_ambient[] = {
        "/",
        "/tmp",
        "/var/tmp",
        "/private/tmp",
        "/dev",
        "/dev/shm",
        "/run",
        "/var/run",
        "/private/var/run",
        "/home",
        "/Users"
    };
    for (size_t i = 0u; i < (sizeof(k_ambient) / sizeof(k_ambient[0])); ++i) {
        if (strcmp(canon_dir, k_ambient[i]) == 0) {
            return true;
        }
    }
    /* Reject top-level /run/user/<uid> (require a dedicated subdir). */
    if (strncmp(canon_dir, "/run/user/", 10u) == 0 && strchr(canon_dir + 10u, '/') == NULL) {
        return true;
    }
    const char* home = getenv("HOME");
    if (home && home[0] != '\0') {
        char canon_home[PATH_MAX];
        if (realpath(home, canon_home) != NULL && strcmp(canon_dir, canon_home) == 0) {
            return true;
        }
        if (strcmp(canon_dir, home) == 0) {
            return true;
        }
    }
    return false;
}

static int resolve_local_unix_sandbox_rw(const char* local_unix, char* out, size_t out_cap) {
    if (!local_unix || local_unix[0] != '/' || !out || out_cap < 2u) {
        return -EINVAL;
    }
    size_t ulen = strlen(local_unix);
    if (ulen == 0u || ulen >= PATH_MAX || local_unix[ulen - 1u] == '/' ||
        path_has_dot_segments(local_unix)) {
        return -EINVAL;
    }

    /* lume-capture is an AF_UNIX client (connect() + anonymous memfd_create()).
     * When the receiver socket already exists, allowlist ONLY that socket inode
     * (never its parent directory). */
    struct stat st;
    if (lstat(local_unix, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            return -EINVAL;
        }
        if (ulen >= out_cap) {
            return -ENAMETOOLONG;
        }
        memcpy(out, local_unix, ulen + 1u);
        return 0;
    }
    if (errno != ENOENT) {
        return -errno;
    }

    /* Socket does not exist yet: canonicalize parent directory and refuse
     * shared/ambient directories (require a dedicated runtime subdir). */
    const char* slash = strrchr(local_unix, '/');
    if (!slash || slash == local_unix) {
        return -EINVAL;
    }
    size_t plen = (size_t)(slash - local_unix);
    while (plen > 1u && local_unix[plen - 1u] == '/') {
        --plen;
    }
    if (plen == 0u || (plen == 1u && local_unix[0] == '/')) {
        return -EINVAL;
    }
    char parent[PATH_MAX];
    if (plen >= sizeof(parent)) {
        return -ENAMETOOLONG;
    }
    memcpy(parent, local_unix, plen);
    parent[plen] = '\0';

    char canon_dir[PATH_MAX];
    if (!realpath(parent, canon_dir)) {
        return -errno;
    }
    if (is_ambient_shared_dir(canon_dir)) {
        return -EINVAL;
    }
    size_t clen = strlen(canon_dir);
    if (clen >= out_cap) {
        return -ENAMETOOLONG;
    }
    memcpy(out, canon_dir, clen + 1u);
    return 0;
}

static int apply_capture_sandbox(LumeSandboxMode mode,
                                 LumeCaptureBackendKind backend,
                                 const char* device_path,
                                 const char* local_unix,
                                 int keep_hid_fd) {
    if (mode == LUME_SANDBOX_MODE_OFF) {
        return 0;
    }

    LumeSandboxConfig scfg;
    lume_sandbox_default_config(&scfg);
    scfg.mode = mode;
    scfg.max_open_fds = LUME_CAPTURE_DEFAULT_MAX_FDS;

    const char* rw_paths[4];
    size_t rw_count = 0u;
    char unix_rw[PATH_MAX];

    /* Only allowlist --device for real V4L2/HDMI-RX backends (never virtual). */
    if (backend != LUME_CAPTURE_BACKEND_VIRTUAL && device_path && device_path[0] != '\0') {
        rw_paths[rw_count++] = device_path;
    }
    if (local_unix && local_unix[0] != '\0') {
        int drc = resolve_local_unix_sandbox_rw(local_unix, unix_rw, sizeof(unix_rw));
        if (drc != 0) {
            fprintf(stderr, "lume-capture: refusing sandbox RW for --local-unix '%s' (%d)\n",
                    local_unix, drc);
            return drc;
        }
        rw_paths[rw_count++] = unix_rw;
    }

    int keep_fds[2];
    size_t keep_count = 0u;
    if (keep_hid_fd > 2) {
        keep_fds[keep_count++] = keep_hid_fd;
    }

    scfg.rw_paths = rw_paths;
    scfg.rw_path_count = rw_count;
    scfg.keep_fds = keep_fds;
    scfg.keep_fd_count = keep_count;

    LumeSandboxReport rep;
    int rc = lume_sandbox_apply(&scfg, &rep);
    if (rc != 0) {
        char json[1024];
        if (lume_sandbox_format_report_json(&rep, json, sizeof(json)) == 0) {
            fprintf(stderr, "lume-capture: sandbox failed (%d: %s): %s\n",
                    rc, strerror(-rc), json);
        } else {
            fprintf(stderr, "lume-capture: sandbox failed (%d: %s)\n", rc, strerror(-rc));
        }
        return rc;
    }
    return 0;
}

int main(int argc, char** argv) {
    bool do_manifest = false;
    bool do_list = false;
    bool do_probe_hid = false;
    bool do_selftest = false;
    bool do_run = false;
    bool as_json = false;
    LumeSandboxMode sandbox_mode = LUME_SANDBOX_MODE_OFF;

    LumeCaptureBackendKind backend = LUME_CAPTURE_BACKEND_VIRTUAL;
    LumeCapturePixFmt pixfmt = LUME_CAPTURE_PIXFMT_NV12;
    const char* device_path = NULL;
    const char* esp_hid_arg = "auto";
    const char* local_unix = NULL;
    const char* lau1_host = NULL;
    uint32_t lau1_port = 0u;
    uint32_t tile_id = 1u;
    uint32_t width = 1920u;
    uint32_t height = 1080u;
    uint32_t idle_timeout_ms = LUME_CAPTURE_DEFAULT_IDLE_TIMEOUT_MS;

    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage(stdout);
            return 0;
        } else if (strcmp(arg, "--manifest") == 0) {
            do_manifest = true;
        } else if (strcmp(arg, "--list-devices") == 0) {
            do_list = true;
        } else if (strcmp(arg, "--probe-esp-hid") == 0) {
            do_probe_hid = true;
        } else if (strcmp(arg, "--self-test") == 0) {
            do_selftest = true;
        } else if (strcmp(arg, "--run") == 0) {
            do_run = true;
        } else if (strcmp(arg, "--json") == 0) {
            as_json = true;
        } else if (strcmp(arg, "--backend") == 0 && i + 1 < argc) {
            const char* b = argv[++i];
            if (strcmp(b, "virtual") == 0) {
                backend = LUME_CAPTURE_BACKEND_VIRTUAL;
            } else if (strcmp(b, "v4l2") == 0) {
                backend = LUME_CAPTURE_BACKEND_V4L2_UVC;
            } else if (strcmp(b, "hdmirx") == 0) {
                backend = LUME_CAPTURE_BACKEND_RK3588_HDMIRX;
            } else {
                fprintf(stderr, "lume-capture: unknown backend %s\n", b);
                return 2;
            }
        } else if (strcmp(arg, "--pixfmt") == 0 && i + 1 < argc) {
            const char* pf = argv[++i];
            if (strcmp(pf, "nv12") == 0) {
                pixfmt = LUME_CAPTURE_PIXFMT_NV12;
            } else if (strcmp(pf, "yuyv") == 0) {
                pixfmt = LUME_CAPTURE_PIXFMT_YUYV;
            } else if (strcmp(pf, "rgba8") == 0) {
                pixfmt = LUME_CAPTURE_PIXFMT_RGBA8;
            } else if (strcmp(pf, "h264") == 0) {
                pixfmt = LUME_CAPTURE_PIXFMT_H264;
            } else {
                fprintf(stderr, "lume-capture: unknown pixfmt %s\n", pf);
                return 2;
            }
        } else if (strcmp(arg, "--device") == 0 && i + 1 < argc) {
            device_path = argv[++i];
        } else if (strcmp(arg, "--esp-hid") == 0 && i + 1 < argc) {
            esp_hid_arg = argv[++i];
        } else if (strcmp(arg, "--local-unix") == 0 && i + 1 < argc) {
            local_unix = argv[++i];
        } else if (strcmp(arg, "--lau1-host") == 0 && i + 1 < argc) {
            lau1_host = argv[++i];
        } else if (strcmp(arg, "--lau1-port") == 0 && i + 1 < argc) {
            if (parse_u32_arg(argv[++i], &lau1_port) != 0 || lau1_port > 65535u) {
                return 2;
            }
        } else if (strcmp(arg, "--tile-id") == 0 && i + 1 < argc) {
            if (parse_u32_arg(argv[++i], &tile_id) != 0 || tile_id == 0u) {
                return 2;
            }
        } else if (strcmp(arg, "--width") == 0 && i + 1 < argc) {
            if (parse_u32_arg(argv[++i], &width) != 0 || width == 0u) {
                return 2;
            }
        } else if (strcmp(arg, "--height") == 0 && i + 1 < argc) {
            if (parse_u32_arg(argv[++i], &height) != 0 || height == 0u) {
                return 2;
            }
        } else if (strcmp(arg, "--idle-timeout-ms") == 0 && i + 1 < argc) {
            if (parse_u32_arg(argv[++i], &idle_timeout_ms) != 0) {
                return 2;
            }
        } else if (strcmp(arg, "--sandbox") == 0 && i + 1 < argc) {
            if (lume_sandbox_parse_mode(argv[++i], &sandbox_mode) != 0) {
                fprintf(stderr, "lume-capture: invalid --sandbox mode %s\n", argv[i]);
                return 2;
            }
        } else {
            fprintf(stderr, "lume-capture: unknown argument %s\n", arg);
            print_usage(stderr);
            return 2;
        }
    }

    if (do_manifest) {
        return cmd_print_manifest();
    }
    if (do_list) {
        return cmd_list_devices(as_json);
    }
    if (do_probe_hid) {
        return cmd_probe_esp_hid(as_json);
    }
    if (do_selftest) {
        if (apply_capture_sandbox(sandbox_mode, LUME_CAPTURE_BACKEND_VIRTUAL, NULL, NULL, -1) != 0) {
            return 1;
        }
        return cmd_self_test();
    }
    if (!do_run) {
        print_usage(stderr);
        return 2;
    }

    signal(SIGINT, handle_stop_signal);
    signal(SIGTERM, handle_stop_signal);
    signal(SIGPIPE, SIG_IGN);

    LumeCaptureLifecycle lc;
    LumeCaptureLifecycleConfig lcfg;
    lume_capture_lifecycle_default_config(&lcfg);
    lcfg.idle_timeout_ms = idle_timeout_ms;
    uint64_t now_ms = lume_capture_now_ms();
    if (lume_capture_lifecycle_init(&lc, &lcfg, now_ms) != 0) {
        fprintf(stderr, "lume-capture: invalid lifecycle config\n");
        return 2;
    }
    emit_heartbeat(&lc, now_ms);

    /* Validate backend/device contract BEFORE mutating irreversible sandbox state. */
    if (backend != LUME_CAPTURE_BACKEND_VIRTUAL) {
        if (!device_path || !lume_capture_validate_video_dev_path(device_path)) {
            fprintf(stderr,
                    "lume-capture: backend requires a valid /dev/videoN --device path\n");
            return 2;
        }
    }

    LumeCaptureEspHidBinder hid_binder;
    lume_capture_esp_hid_init(&hid_binder, NULL);
    if (strcmp(esp_hid_arg, "none") != 0) {
        const char* explicit_hid = (strcmp(esp_hid_arg, "auto") == 0) ? NULL : esp_hid_arg;
        (void)lume_capture_esp_hid_auto_bind(&hid_binder, tile_id, explicit_hid);
    }

    if (apply_capture_sandbox(sandbox_mode,
                              backend,
                              device_path,
                              local_unix,
                              hid_binder.open ? hid_binder.serial_fd : -1) != 0) {
        lume_capture_esp_hid_close(&hid_binder);
        return 1;
    }

    LumeFramePool* pool = NULL;
    if (lume_frame_pool_create(tile_id, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) != LUME_POOL_OK) {
        lume_capture_esp_hid_close(&hid_binder);
        return 1;
    }

    LumeCaptureSessionConfig scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.tile_id = tile_id;
    scfg.backend = backend;
    scfg.device_path = device_path;
    scfg.width = width;
    scfg.height = height;
    scfg.pixfmt = pixfmt;
    scfg.on_source_change = on_runtime_source_change;
    scfg.on_source_change_ctx = &hid_binder;
    scfg.local_media_unix_path = local_unix;
    scfg.lau1_tcp_host = lau1_host;
    scfg.lau1_tcp_port = (uint16_t)lau1_port;

    LumeCaptureSession* sess = NULL;
    int rc = lume_capture_session_create(&scfg, pool, &sess);
    if (rc == 0) {
        rc = lume_capture_session_start(sess);
    }
    if (rc != 0) {
        fprintf(stderr, "lume-capture: failed starting capture session (%d)\n", rc);
        if (sess) {
            lume_capture_session_mark_bus_evicted(sess);
            (void)lume_capture_session_destroy(sess);
        }
        lume_frame_pool_destroy(pool);
        lume_capture_esp_hid_close(&hid_binder);
        return 1;
    }

    now_ms = lume_capture_now_ms();
    (void)lume_capture_lifecycle_mark_ready(&lc, now_ms);
    (void)lume_capture_lifecycle_tile_attached(&lc, now_ms);
    emit_heartbeat(&lc, now_ms);

    bool stdin_open = !isatty(STDIN_FILENO);
    const size_t line_cap = 65536u; /* Contract 3 MaxLineBytes */
    char* line_buf = (char*)malloc(line_cap);
    if (!line_buf) {
        lume_capture_esp_hid_close(&hid_binder);
        lume_capture_session_mark_bus_evicted(sess);
        lume_frame_pool_destroy(pool);
        (void)lume_capture_session_destroy(sess);
        return 1;
    }
    size_t line_used = 0u;
    bool discard_until_nl = false;
    uint64_t last_hid_hb_ms = now_ms;
    bool hid_keepalive = true;
    uint64_t last_virtual_h264_ms = 0u;
    uint64_t virtual_h264_seq = 0u;

    while (!g_stop_flag) {
        now_ms = lume_capture_now_ms();
        bool should_drain = false;
        (void)lume_capture_lifecycle_tick(&lc, now_ms, &should_drain);
        if (should_drain) {
            break;
        }
        if (lume_capture_lifecycle_heartbeat_due(&lc, now_ms)) {
            emit_heartbeat(&lc, now_ms);
        }
        if (hid_keepalive && hid_binder.open) {
            (void)lume_capture_esp_hid_poll_replies(&hid_binder);
            if (now_ms >= last_hid_hb_ms && (now_ms - last_hid_hb_ms) >= 250u) {
                (void)lume_capture_esp_hid_send_heartbeat(&hid_binder);
                last_hid_hb_ms = now_ms;
            }
        }

        if (backend == LUME_CAPTURE_BACKEND_VIRTUAL &&
            pixfmt == LUME_CAPTURE_PIXFMT_H264 &&
            (local_unix != NULL || (lau1_host != NULL && lau1_port != 0u)) &&
            (virtual_h264_seq == 0u ||
             (now_ms >= last_virtual_h264_ms && (now_ms - last_virtual_h264_ms) >= 33u))) {
            static const uint8_t k_virt_idr[] = {
                0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1E, 0xD9, 0x00, 0xA0, 0x47, 0xFE, 0x88,
                0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x3C, 0x80,
                0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x33, 0xFF, 0xFE, 0xF6, 0xF0, 0x80
            };
            static const uint8_t k_virt_p[] = {
                0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x22, 0x10, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66
            };
            bool is_key = (virtual_h264_seq % 30u) == 0u;
            const uint8_t* au = is_key ? k_virt_idr : k_virt_p;
            size_t au_len = is_key ? sizeof(k_virt_idr) : sizeof(k_virt_p);
            uint64_t ts_us = now_ms * 1000ULL;
            (void)lume_capture_virtual_produce_h264_au(sess, au, au_len, ts_us, ts_us, is_key);
            virtual_h264_seq++;
            last_virtual_h264_ms = now_ms;
        }

        if (backend != LUME_CAPTURE_BACKEND_VIRTUAL) {
            int prc = lume_capture_session_poll_once(sess, stdin_open ? 20 : 50);
            if (prc < 0 && prc != -EAGAIN && prc != -EBUSY) {
                break;
            }
        }

        if (stdin_open) {
            struct pollfd pfd;
            pfd.fd = STDIN_FILENO;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int stdin_timeout = (backend == LUME_CAPTURE_BACKEND_VIRTUAL) ? 50 : 0;
            int prc;
            do {
                prc = poll(&pfd, 1, stdin_timeout);
            } while (prc < 0 && errno == EINTR && !g_stop_flag);
            if (prc > 0) {
                if ((pfd.revents & (POLLERR | POLLNVAL)) != 0) {
                    stdin_open = false;
                    on_bus_lost(&lc, &hid_binder, &hid_keepalive);
                } else if ((pfd.revents & (POLLIN | POLLHUP)) != 0) {
                    ssize_t got;
                    do {
                        got = read(STDIN_FILENO, line_buf + line_used, line_cap - 1u - line_used);
                    } while (got < 0 && errno == EINTR);
                    if (got <= 0) {
                        if (got == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                            stdin_open = false;
                            on_bus_lost(&lc, &hid_binder, &hid_keepalive);
                        }
                    } else {
                        line_used += (size_t)got;
                        while (line_used > 0u) {
                            char* nl = (char*)memchr(line_buf, '\n', line_used);
                            if (!nl) {
                                if (line_used >= line_cap - 1u) {
                                    /* Oversized Contract 3 line: discard remainder until '\n'. */
                                    discard_until_nl = true;
                                    line_used = 0u;
                                }
                                break;
                            }
                            size_t line_len = (size_t)(nl - line_buf);
                            if (!discard_until_nl) {
                                if (memchr(line_buf, '\0', line_len) == NULL) {
                                    *nl = '\0';
                                    (void)lume_capture_esp_hid_handle_bus_line(&hid_binder, line_buf);
                                    if (lume_capture_bus_is_evict_for_tile(line_buf, tile_id)) {
                                        g_stop_flag = 1;
                                    }
                                }
                            } else {
                                discard_until_nl = false;
                            }
                            size_t consumed = line_len + 1u;
                            line_used -= consumed;
                            if (line_used > 0u) {
                                memmove(line_buf, nl + 1, line_used);
                            }
                        }
                    }
                }
            }
        } else if (backend == LUME_CAPTURE_BACKEND_VIRTUAL) {
            struct pollfd dummy;
            memset(&dummy, 0, sizeof(dummy));
            (void)poll(&dummy, 0, 50);
        }
    }

    free(line_buf);

    now_ms = lume_capture_now_ms();
    (void)lume_capture_lifecycle_begin_drain(&lc, now_ms);
    emit_heartbeat(&lc, now_ms);

    lume_capture_esp_hid_close(&hid_binder);
    lume_capture_session_mark_bus_evicted(sess);
    lume_frame_pool_destroy(pool);
    (void)lume_capture_session_destroy(sess);

    if (lc.active_tiles > 0u) {
        (void)lume_capture_lifecycle_tile_detached(&lc, lume_capture_now_ms());
    }
    now_ms = lume_capture_now_ms();
    (void)lume_capture_lifecycle_finish_stop(&lc, now_ms);
    emit_heartbeat(&lc, now_ms);
    return 0;
}
