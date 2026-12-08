/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * ESP32-S3 TinyUSB (hw/esp-hid) auto-discovery, path validation, Contract 3
 * input.event binary wire encoding, and Anti-Stuck-Key RELEASE_ALL invariant tests.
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

#include "lume_capture_esp_hid.h"
#include "lume_ehid_frame.h"
#include "lume_ehid_hid.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(expr)                                                           \
    do {                                                                      \
        if (!(expr)) {                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);   \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

static void write_text_file(const char* path, const char* content) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    if (fd >= 0) {
        size_t len = strlen(content);
        ssize_t n = write(fd, content, len);
        CHECK(n == (ssize_t)len);
        close(fd);
    }
}

static void test_path_validation_security(void) {
    CHECK(lume_capture_esp_hid_validate_path("/dev/ttyACM0", false));
    CHECK(lume_capture_esp_hid_validate_path("/dev/ttyUSB1", false));
    CHECK(lume_capture_esp_hid_validate_path("/dev/serial/by-id/usb-Espressif_ESP32S3-if00", false));
    CHECK(lume_capture_esp_hid_validate_path("/dev/cu.usbmodem14101", false));
    CHECK(lume_capture_esp_hid_validate_path("/dev/cu.usbserial-0001", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/pts/4", false));
    CHECK(lume_capture_esp_hid_validate_path("/dev/pts/4", true));
    CHECK(lume_capture_esp_hid_validate_path("/dev/ttys004", true));

    /* Path traversal, shell injection, non-serial nodes, and control bytes MUST be rejected. */
    CHECK(!lume_capture_esp_hid_validate_path(NULL, false));
    CHECK(!lume_capture_esp_hid_validate_path("", false));
    CHECK(!lume_capture_esp_hid_validate_path("dev/ttyACM0", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/ttyACM0/../../etc/passwd", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/serial/by-id/../ttyACM0", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/ttyACM0;id", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/ttyACM0|cat", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/ttyACM0$(whoami)", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/ttyACM0 withspace", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/sda", false));
    CHECK(!lume_capture_esp_hid_validate_path("/etc/passwd", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/serial/by-id/", false));
}

static void test_sysfs_byid_and_macos_discovery(void) {
    char root[] = "/tmp/lcap_esphid_XXXXXX";
    CHECK(mkdtemp(root) != NULL);

    char sys_tty[256], by_id[256], mac_dev[256];
    char p[512];
    (void)snprintf(sys_tty, sizeof(sys_tty), "%s/sys_tty", root);
    (void)snprintf(by_id, sizeof(by_id), "%s/by_id", root);
    (void)snprintf(mac_dev, sizeof(mac_dev), "%s/mac_dev", root);
    CHECK(mkdir(sys_tty, 0700) == 0);
    CHECK(mkdir(by_id, 0700) == 0);
    CHECK(mkdir(mac_dev, 0700) == 0);

    /* Mock Linux sysfs entry 1: exact LumeWorkspace ESP32-S3 TinyUSB (0x303a:0x4004) on ttyACM2 */
    (void)snprintf(p, sizeof(p), "%s/ttyACM2", sys_tty);
    CHECK(mkdir(p, 0700) == 0);
    (void)snprintf(p, sizeof(p), "%s/ttyACM2/device", sys_tty);
    CHECK(mkdir(p, 0700) == 0);
    (void)snprintf(p, sizeof(p), "%s/ttyACM2/device/idVendor", sys_tty);
    write_text_file(p, "303a\n");
    (void)snprintf(p, sizeof(p), "%s/ttyACM2/device/idProduct", sys_tty);
    write_text_file(p, "4004\n");
    (void)snprintf(p, sizeof(p), "%s/ttyACM2/device/manufacturer", sys_tty);
    write_text_file(p, "Espressif\n");
    (void)snprintf(p, sizeof(p), "%s/ttyACM2/device/product", sys_tty);
    write_text_file(p, "LumeWorkspace ESP-HID\n");

    /* Mock Linux sysfs entry 2: unrelated USB serial modem (0x1234:0x5678) -> MUST be skipped */
    (void)snprintf(p, sizeof(p), "%s/ttyACM9", sys_tty);
    CHECK(mkdir(p, 0700) == 0);
    (void)snprintf(p, sizeof(p), "%s/ttyACM9/device", sys_tty);
    CHECK(mkdir(p, 0700) == 0);
    (void)snprintf(p, sizeof(p), "%s/ttyACM9/device/idVendor", sys_tty);
    write_text_file(p, "1234\n");
    (void)snprintf(p, sizeof(p), "%s/ttyACM9/device/idProduct", sys_tty);
    write_text_file(p, "5678\n");
    (void)snprintf(p, sizeof(p), "%s/ttyACM9/device/product", sys_tty);
    write_text_file(p, "Generic Modem\n");

    /* Mock /dev/serial/by-id symlink pointing to ../../ttyUSB0 */
    (void)snprintf(p, sizeof(p), "%s/usb-TinyUSB_ESP32S3_HID-if00", by_id);
    CHECK(symlink("../../ttyUSB0", p) == 0);

    /* Mock macOS /dev/cu.usbmodem101 */
    (void)snprintf(p, sizeof(p), "%s/cu.usbmodem101", mac_dev);
    write_text_file(p, "");

    LumeEspHidHooks hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.linux_sysfs_tty_dir = sys_tty;
    hooks.linux_by_id_dir = by_id;
    hooks.macos_dev_dir = mac_dev;

    LumeEspHidDeviceInfo devs[8];
    size_t count = 0u;
    CHECK(lume_capture_esp_hid_discover(&hooks, devs, 8u, &count) == 0);
    CHECK(count == 3u);
    /* Highest score MUST be /dev/ttyACM2 (exact 0x303a:0x4004 + LumeWorkspace ESP-HID) */
    CHECK(strcmp(devs[0].dev_path, "/dev/ttyACM2") == 0);
    CHECK(devs[0].vid == 0x303Au && devs[0].pid == 0x4004u);
    CHECK(devs[0].match_score > devs[1].match_score);

    /* Cleanup temp tree */
    (void)snprintf(p, sizeof(p), "%s/ttyACM2/device/idVendor", sys_tty); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/ttyACM2/device/idProduct", sys_tty); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/ttyACM2/device/manufacturer", sys_tty); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/ttyACM2/device/product", sys_tty); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/ttyACM2/device", sys_tty); (void)rmdir(p);
    (void)snprintf(p, sizeof(p), "%s/ttyACM2", sys_tty); (void)rmdir(p);
    (void)snprintf(p, sizeof(p), "%s/ttyACM9/device/idVendor", sys_tty); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/ttyACM9/device/idProduct", sys_tty); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/ttyACM9/device/product", sys_tty); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/ttyACM9/device", sys_tty); (void)rmdir(p);
    (void)snprintf(p, sizeof(p), "%s/ttyACM9", sys_tty); (void)rmdir(p);
    (void)snprintf(p, sizeof(p), "%s/usb-TinyUSB_ESP32S3_HID-if00", by_id); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/cu.usbmodem101", mac_dev); (void)unlink(p);
    (void)rmdir(sys_tty);
    (void)rmdir(by_id);
    (void)rmdir(mac_dev);
    (void)rmdir(root);
}

typedef struct MockEspTransport {
    char opened_path[LUME_CAPTURE_ESP_HID_PATH_MAX];
    bool is_open;
    uint32_t close_count;
    uint8_t tx_frames[32][LUME_EHID_MAX_FRAME];
    size_t tx_lens[32];
    size_t tx_count;
} MockEspTransport;

static int mock_scan(void* ctx, LumeEspHidDeviceInfo* out_devs, size_t max_devs, size_t* out_count) {
    (void)ctx;
    if (max_devs < 2u) {
        return -ENOBUFS;
    }
    memset(out_devs, 0, sizeof(out_devs[0]) * 2u);
    /* Entry 0 has an unsafe path traversal -> MUST be filtered out by discover! */
    (void)snprintf(out_devs[0].dev_path, sizeof(out_devs[0].dev_path), "/dev/ttyACM0/../../bad");
    out_devs[0].match_score = 999u;
    /* Entry 1 is safe */
    (void)snprintf(out_devs[1].dev_path, sizeof(out_devs[1].dev_path), "/dev/ttyACM0");
    out_devs[1].vid = LUME_CAPTURE_ESP_VID_ESPRESSIF;
    out_devs[1].pid = LUME_CAPTURE_ESP_PID_LUME_HID;
    out_devs[1].match_score = 180u;
    out_devs[1].is_mock = true;
    *out_count = 2u;
    return 0;
}

static int mock_open(void* ctx, const char* path) {
    MockEspTransport* t = (MockEspTransport*)ctx;
    (void)snprintf(t->opened_path, sizeof(t->opened_path), "%s", path);
    t->is_open = true;
    return 0;
}

static int mock_write(void* ctx, const uint8_t* frame, size_t len) {
    MockEspTransport* t = (MockEspTransport*)ctx;
    if (!t->is_open || t->tx_count >= 32u || len > LUME_EHID_MAX_FRAME) {
        return -EIO;
    }
    memcpy(t->tx_frames[t->tx_count], frame, len);
    t->tx_lens[t->tx_count] = len;
    t->tx_count++;
    return 0;
}

static void mock_close(void* ctx) {
    MockEspTransport* t = (MockEspTransport*)ctx;
    t->is_open = false;
    t->close_count++;
}

static void check_last_frame(const MockEspTransport* t, uint8_t expected_cmd, size_t expected_payload_len,
                             const uint8_t** out_payload) {
    CHECK(t->tx_count > 0u);
    if (t->tx_count == 0u) {
        return;
    }
    size_t idx = t->tx_count - 1u;
    uint8_t cmd = 0u;
    const uint8_t* data = NULL;
    size_t dlen = 0u;
    int parsed = lume_ehid_frame_parse(t->tx_frames[idx], t->tx_lens[idx], &cmd, &data, &dlen);
    CHECK(parsed == (int)t->tx_lens[idx]);
    CHECK(cmd == expected_cmd);
    CHECK(dlen == expected_payload_len);
    if (out_payload) {
        *out_payload = data;
    }
}

static void test_bind_translate_and_anti_stuck_key_invariant(void) {
    MockEspTransport mock;
    memset(&mock, 0, sizeof(mock));

    LumeEspHidHooks hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.scan_fn = mock_scan;
    hooks.open_fn = mock_open;
    hooks.write_fn = mock_write;
    hooks.close_fn = mock_close;
    hooks.ctx = &mock;

    LumeCaptureEspHidBinder binder;
    lume_capture_esp_hid_init(&binder, &hooks);

    /* Auto-bind skips malicious entry 0 and binds /dev/ttyACM0 to tile 3; emits initial neutral RELEASE_ALL. */
    CHECK(lume_capture_esp_hid_auto_bind(&binder, 3u, NULL) == 0);
    CHECK(mock.is_open);
    CHECK(strcmp(mock.opened_path, "/dev/ttyACM0") == 0);
    CHECK(binder.bound && binder.bound_tile_id == 3u);
    check_last_frame(&mock, LUME_EHID_CMD_RELEASE_ALL, 0u, NULL);

    /* 1. Contract 3 input.event: key modifier (Left Ctrl = 0xE0) + 'A' (0x04) via NDJSON */
    const uint8_t* payload = NULL;
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder,
              "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":224,\"down\":true}") == 0);
    check_last_frame(&mock, LUME_EHID_CMD_KEYBOARD, 8u, &payload);
    CHECK(payload && payload[0] == 0x01u); /* Left Ctrl bit0 */

    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder,
              "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":4,\"down\":true}") == 0);
    check_last_frame(&mock, LUME_EHID_CMD_KEYBOARD, 8u, &payload);
    CHECK(payload && payload[0] == 0x01u && payload[2] == 0x04u);

    /* 2. Contract 3 input.event: pointer_abs, pointer_rel, mouse_btn, wheel */
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder,
              "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"pointer_abs\",\"nx\":0.5,\"ny\":0.25,\"code\":0,\"down\":false}") == 0);
    check_last_frame(&mock, LUME_EHID_CMD_HID_REPORT, 6u, &payload);
    CHECK(payload && payload[0] == LUME_EHID_REPORT_ABS);

    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder,
              "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"mouse_btn\",\"nx\":0,\"ny\":0,\"code\":0,\"down\":true}") == 0);
    check_last_frame(&mock, LUME_EHID_CMD_HID_REPORT, 6u, &payload);
    CHECK(payload && payload[0] == LUME_EHID_REPORT_ABS && payload[1] == 0x01u);

    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder,
              "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"pointer_rel\",\"nx\":10,\"ny\":-5,\"code\":0,\"down\":false}") == 0);
    check_last_frame(&mock, LUME_EHID_CMD_HID_REPORT, 5u, &payload);
    CHECK(payload && payload[0] == LUME_EHID_REPORT_REL && (int8_t)payload[2] == 10 && (int8_t)payload[3] == -5);

    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder,
              "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"wheel\",\"nx\":0,\"ny\":-3,\"code\":0,\"down\":false}") == 0);
    check_last_frame(&mock, LUME_EHID_CMD_HID_REPORT, 5u, &payload);
    CHECK(payload && payload[0] == LUME_EHID_REPORT_REL && (int8_t)payload[4] == -3);

    /* Input targeting another tile_id MUST be rejected with -ENOENT. */
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder,
              "{\"v\":1,\"type\":\"input.event\",\"tile_id\":9,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":5,\"down\":true}") == -ENOENT);

    /* Heartbeat frame check (0x25) */
    CHECK(lume_capture_esp_hid_send_heartbeat(&binder) == 0);
    check_last_frame(&mock, LUME_EHID_CMD_HEARTBEAT, 0u, NULL);

    /* Anti-Stuck-Key Trigger 1: input.release_all */
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder, "{\"v\":1,\"type\":\"input.release_all\",\"tile_id\":3,\"base_rev\":0}") == 0);
    check_last_frame(&mock, LUME_EHID_CMD_RELEASE_ALL, 0u, NULL);
    CHECK(binder.last_release_reason == LUME_ESPHID_RELEASE_INPUT_CMD);
    CHECK(binder.bridge.modifiers == 0u && binder.bridge.keys[0] == 0u && binder.bridge.mouse_buttons == 0u);

    /* Hold a key again, then trigger Anti-Stuck-Key Trigger 2: capture hotplug loss */
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder,
              "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":6,\"down\":true}") == 0);
    CHECK(lume_capture_esp_hid_on_capture_signal_lost(&binder) == 0);
    check_last_frame(&mock, LUME_EHID_CMD_RELEASE_ALL, 0u, NULL);
    CHECK(binder.last_release_reason == LUME_ESPHID_RELEASE_HOTPLUG_LOSS);

    /* Hold a key again, then trigger Anti-Stuck-Key Trigger 3: source.evict */
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder,
              "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":7,\"down\":true}") == 0);
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder,
              "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":3,\"reason\":\"fifo_capacity\",\"replaced_by_tile_id\":8}") == 0);
    check_last_frame(&mock, LUME_EHID_CMD_RELEASE_ALL, 0u, NULL);
    CHECK(binder.last_release_reason == LUME_ESPHID_RELEASE_SOURCE_EVICT);
    CHECK(!binder.bound && binder.bound_tile_id == 0u);

    /* Anti-Stuck-Key Trigger 4: adapter close / teardown */
    lume_capture_esp_hid_close(&binder);
    check_last_frame(&mock, LUME_EHID_CMD_RELEASE_ALL, 0u, NULL);
    CHECK(binder.last_release_reason == LUME_ESPHID_RELEASE_TEARDOWN);
    CHECK(binder.release_all_sent == 4u);
    CHECK(!mock.is_open && mock.close_count == 1u);
}

static void test_audit_regressions_strict_paths_and_json(void) {
    /* P1 #6: Strict numeric/single-segment serial path validation */
    CHECK(!lume_capture_esp_hid_validate_path("/dev/ttyACM", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/ttyACMfoo", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/ttyACM12345", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/ttyACM0/sub", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/ttyUSB", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/ttyUSBx", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/pts/abc", true));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/pts/0/sub", true));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/serial/by-id/a/b", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/cu.usbmodem", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/cu.usbmodem1/sub", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/cu.usbserial", false));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/ttys", true));
    CHECK(!lume_capture_esp_hid_validate_path("/dev/ttys0/sub", true));

    /* P1 #3 & #8: Strict depth-1 Contract 3 JSON parsing & false-positive evict immunity */
    MockEspTransport mock;
    memset(&mock, 0, sizeof(mock));
    LumeEspHidHooks hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.scan_fn = mock_scan;
    hooks.open_fn = mock_open;
    hooks.write_fn = mock_write;
    hooks.close_fn = mock_close;
    hooks.ctx = &mock;

    LumeCaptureEspHidBinder binder;
    lume_capture_esp_hid_init(&binder, &hooks);
    CHECK(lume_capture_esp_hid_auto_bind(&binder, 3u, NULL) == 0);

    /* Missing required input.event fields MUST return -EBADMSG (never synthesize zeros) */
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"key\",\"ny\":0,\"code\":4,\"down\":true}") == -EBADMSG);
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"key\",\"nx\":0,\"code\":4,\"down\":true}") == -EBADMSG);
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"down\":true}") == -EBADMSG);
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":4}") == -EBADMSG);

    /* Malformed trailing delimiters / NaN / hex numbers MUST return -EBADMSG */
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3.5,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":4,\"down\":true}") == -EBADMSG);
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3abc,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":4,\"down\":true}") == -EBADMSG);
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":4,\"down\":trueXYZ}") == -EBADMSG);
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"pointer_abs\",\"nx\":NaN,\"ny\":0.5,\"code\":0,\"down\":false}") == -EBADMSG);
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"pointer_abs\",\"nx\":0x10,\"ny\":0.5,\"code\":0,\"down\":false}") == -EBADMSG);

    /* Depth-1 enforcement: nested object / quoted string cannot spoof top-level source.evict */
    const char* nested_evict =
        "{\"v\":1,\"meta\":{\"type\":\"source.evict\",\"tile_id\":3},\"type\":\"input.event\","
        "\"tile_id\":3,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":4,\"down\":true}";
    CHECK(!lume_capture_bus_is_evict_for_tile(nested_evict, 3u));
    CHECK(lume_capture_esp_hid_handle_bus_line(&binder, nested_evict) == 0);
    CHECK(binder.bound && binder.bound_tile_id == 3u);

    const char* quoted_evict =
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"text\","
        "\"text\":\"\\\"source.evict\\\"\",\"nx\":0,\"ny\":0,\"code\":0,\"down\":false}";
    CHECK(!lume_capture_bus_is_evict_for_tile(quoted_evict, 3u));

    const char* real_evict_3 =
        "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":3,\"reason\":\"fifo_capacity\",\"replaced_by_tile_id\":9}";
    CHECK(lume_capture_bus_is_evict_for_tile(real_evict_3, 3u));
    CHECK(!lume_capture_bus_is_evict_for_tile(real_evict_3, 4u));

    lume_capture_esp_hid_close(&binder);
}

typedef struct PtySimState {
    uint8_t last_key0;
    unsigned kbd_reports;
} PtySimState;

static bool pty_sim_send_usb(void* ctx, const LumeEhidUsbReport* report) {
    PtySimState* st = (PtySimState*)ctx;
    if (report->itf == LUME_EHID_ITF_KEYBOARD && report->len >= 3u) {
        st->last_key0 = report->data[2];
        st->kbd_reports++;
    }
    return true;
}

static void pump_pty_firmware(int master_fd, LumeEhidSession* fw, PtySimState* sim, uint32_t now_ms) {
    struct pollfd pfd = {master_fd, POLLIN, 0};
    for (int iter = 0; iter < 16; iter++) {
        if (poll(&pfd, 1, 20) <= 0 || (pfd.revents & POLLIN) == 0) {
            break;
        }
        uint8_t rx[128];
        ssize_t n = read(master_fd, rx, sizeof(rx));
        if (n <= 0) {
            break;
        }
        for (ssize_t i = 0; i < n; i++) {
            LumeEhidReply rep;
            if (lume_ehid_session_byte(fw, now_ms, rx[i], true, pty_sim_send_usb, sim, &rep)) {
                uint8_t out[LUME_EHID_MAX_FRAME];
                size_t olen = lume_ehid_frame_build(rep.cmd, rep.data, rep.len, out, sizeof(out));
                if (olen > 0u) {
                    ssize_t wn = write(master_fd, out, olen);
                    CHECK(wn == (ssize_t)olen);
                }
            }
        }
    }
}

static void test_pty_nak_not_ready_recovery_after_usb_reenum(void) {
    int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    CHECK(master >= 0);
    if (master < 0) {
        return;
    }
    CHECK(grantpt(master) == 0);
    CHECK(unlockpt(master) == 0);
    const char* slave_name = ptsname(master);
    CHECK(slave_name != NULL);
    if (!slave_name) {
        close(master);
        return;
    }

    LumeEspHidHooks hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.allow_pty_paths = true;

    LumeCaptureEspHidBinder binder;
    lume_capture_esp_hid_init(&binder, &hooks);
    CHECK(lume_capture_esp_hid_auto_bind(&binder, 5u, slave_name) == 0);

    LumeEhidSession fw;
    memset(&fw, 0, sizeof(fw));
    PtySimState sim;
    memset(&sim, 0, sizeof(sim));

    /* Drain initial RELEASE_ALL from auto_bind. */
    pump_pty_firmware(master, &fw, &sim, 100u);

    /* Normal key press reaches target host before USB re-enumeration. */
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder,
              "{\"v\":1,\"type\":\"input.event\",\"tile_id\":5,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":4,\"down\":true}") == 0);
    pump_pty_firmware(master, &fw, &sim, 120u);
    CHECK(sim.last_key0 == 4u);

    /* Controlled PC reboots -> USB re-enumerates -> firmware requires RELEASE_ALL before accepting input. */
    lume_ehid_session_disconnect(&fw);
    CHECK(fw.needs_release);

    /* Next input triggers NAK 5 (LUME_EHID_NAK_NOT_READY) over the PTY from firmware. */
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder,
              "{\"v\":1,\"type\":\"input.event\",\"tile_id\":5,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":5,\"down\":true}") == 0);
    pump_pty_firmware(master, &fw, &sim, 140u);
    CHECK(fw.needs_release);
    CHECK(sim.last_key0 != 5u);

    /* Binder reads NAK 5 from serial_fd, emits RELEASE_ALL to unlock, then sends fresh key 'C' (6). */
    struct timespec ts = {0, 15 * 1000 * 1000};
    (void)nanosleep(&ts, NULL);
    CHECK(lume_capture_esp_hid_handle_bus_line(
              &binder,
              "{\"v\":1,\"type\":\"input.event\",\"tile_id\":5,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":6,\"down\":true}") == 0);
    pump_pty_firmware(master, &fw, &sim, 160u);

    CHECK(binder.nak_not_ready_recoveries == 1u);
    CHECK(binder.last_release_reason == LUME_ESPHID_RELEASE_NAK_RECOVERY);
    CHECK(!fw.needs_release);
    CHECK(sim.last_key0 == 6u);

    lume_capture_esp_hid_close(&binder);
    close(master);
}

typedef struct NakRetryMock {
    uint8_t rx_buf[64];
    size_t rx_len;
    size_t rx_off;
    int read_error;
    int fail_next_writes;
    uint8_t sent_cmds[16];
    size_t sent_count;
} NakRetryMock;

static int nak_retry_open(void* ctx, const char* dev_path) {
    (void)ctx;
    (void)dev_path;
    return 0;
}

static void nak_retry_close(void* ctx) {
    (void)ctx;
}

static ssize_t nak_retry_read(void* ctx, uint8_t* out, size_t cap) {
    NakRetryMock* m = (NakRetryMock*)ctx;
    if (m->read_error != 0) {
        int err = m->read_error;
        m->read_error = 0;
        return err;
    }
    if (m->rx_off >= m->rx_len) {
        return 0;
    }
    size_t avail = m->rx_len - m->rx_off;
    if (avail > cap) avail = cap;
    memcpy(out, m->rx_buf + m->rx_off, avail);
    m->rx_off += avail;
    return (ssize_t)avail;
}

static int nak_retry_write(void* ctx, const uint8_t* frame, size_t len) {
    NakRetryMock* m = (NakRetryMock*)ctx;
    if (m->fail_next_writes > 0) {
        m->fail_next_writes--;
        return -EAGAIN;
    }
    if (len >= 5u && m->sent_count < sizeof(m->sent_cmds)) {
        m->sent_cmds[m->sent_count++] = frame[3]; /* 0x57 0xAB | addr | cmd */
    }
    return 0;
}

static void test_nak_unlock_persists_across_write_failure_and_surfaces_read_errors(void) {
    NakRetryMock mock;
    memset(&mock, 0, sizeof(mock));

    LumeEspHidHooks hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.open_fn = nak_retry_open;
    hooks.close_fn = nak_retry_close;
    hooks.read_fn = nak_retry_read;
    hooks.write_fn = nak_retry_write;
    hooks.ctx = &mock;

    LumeCaptureEspHidBinder binder;
    lume_capture_esp_hid_init(&binder, &hooks);
    CHECK(lume_capture_esp_hid_auto_bind(&binder, 7u, "/dev/ttyACM0") == 0);
    CHECK(!binder.pending_nak_unlock);
    mock.sent_count = 0u; /* Ignore initial bind RELEASE_ALL */

    /* Queue one NAK_NOT_READY (reason 5) frame, and fail the next two RELEASE_ALL writes. */
    uint8_t payload[2] = {LUME_EHID_CMD_KEYBOARD, LUME_EHID_NAK_NOT_READY};
    size_t flen = lume_ehid_frame_build(LUME_EHID_CMD_NAK, payload, sizeof(payload),
                                        mock.rx_buf, sizeof(mock.rx_buf));
    CHECK(flen > 0u);
    mock.rx_len = flen;
    mock.rx_off = 0u;
    mock.fail_next_writes = 2;

    /* 1. First poll consumes NAK 5 from UART, fails RELEASE_ALL write (-EAGAIN), and MUST keep pending_nak_unlock=true. */
    CHECK(lume_capture_esp_hid_poll_replies(&binder) == -EAGAIN);
    CHECK(mock.rx_off == mock.rx_len);
    CHECK(binder.pending_nak_unlock);
    CHECK(binder.nak_not_ready_recoveries == 0u);
    CHECK(mock.sent_count == 0u);

    /* 2. Next input attempt retries RELEASE_ALL first (still fails -EAGAIN) and MUST NOT forward the key event. */
    LumeBusInputEvent key_ev;
    memset(&key_ev, 0, sizeof(key_ev));
    key_ev.tile_id = 7u;
    key_ev.kind = LUME_INPUT_KEY;
    key_ev.code = 4u;
    key_ev.down = true;
    CHECK(lume_capture_esp_hid_send_input(&binder, &key_ev) == -EAGAIN);
    CHECK(binder.pending_nak_unlock);
    CHECK(binder.input_events_forwarded == 0u);
    CHECK(mock.sent_count == 0u);

    /* 3. Once writes succeed again, send_input emits RELEASE_ALL BEFORE the key report and clears pending_nak_unlock. */
    CHECK(lume_capture_esp_hid_send_input(&binder, &key_ev) == 0);
    CHECK(!binder.pending_nak_unlock);
    CHECK(binder.nak_not_ready_recoveries == 1u);
    CHECK(binder.last_release_reason == LUME_ESPHID_RELEASE_NAK_RECOVERY);
    CHECK(binder.input_events_forwarded == 1u);
    CHECK(mock.sent_count == 2u);
    CHECK(mock.sent_cmds[0] == LUME_EHID_CMD_RELEASE_ALL);
    CHECK(mock.sent_cmds[1] == LUME_EHID_CMD_KEYBOARD);

    /* 4. Real serial read error (-EIO) must be surfaced, distinct from 0 (no data). */
    CHECK(lume_capture_esp_hid_poll_replies(&binder) == 0);
    mock.read_error = -EIO;
    CHECK(lume_capture_esp_hid_poll_replies(&binder) == -EIO);

    lume_capture_esp_hid_close(&binder);
}

int main(void) {
    test_path_validation_security();
    test_sysfs_byid_and_macos_discovery();
    test_bind_translate_and_anti_stuck_key_invariant();
    test_audit_regressions_strict_paths_and_json();
    test_pty_nak_not_ready_recovery_after_usb_reenum();
    test_nak_unlock_persists_across_write_failure_and_surfaces_read_errors();

    if (g_failures != 0) {
        fprintf(stderr, "test_esp_hid_binder: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_esp_hid_binder: ALL PASSED\n");
    return 0;
}
