/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Automatic discovery, safe validation, Contract 3 input.event translation,
 * and anti-stuck-key RELEASE_ALL binding for hw/esp-hid (ESP32-S3 TinyUSB
 * physical keyboard/mouse dongle).
 */

#ifndef LUME_CAPTURE_ESP_HID_H
#define LUME_CAPTURE_ESP_HID_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "lume_ehid_bridge.h"
#include "lume_ehid_frame.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_CAPTURE_ESP_HID_PATH_MAX    256u
#define LUME_CAPTURE_ESP_HID_STR_MAX     96u
#define LUME_CAPTURE_ESP_HID_MAX_DEVS    16u
#define LUME_CAPTURE_ESP_VID_ESPRESSIF   0x303Au
#define LUME_CAPTURE_ESP_PID_LUME_HID    0x4004u

typedef enum LumeEspHidReleaseReason {
    LUME_ESPHID_RELEASE_NONE          = 0,
    LUME_ESPHID_RELEASE_INPUT_CMD     = 1, /* Contract 3 input.release_all */
    LUME_ESPHID_RELEASE_SOURCE_EVICT  = 2, /* Contract 3 source.evict */
    LUME_ESPHID_RELEASE_HOTPLUG_LOSS  = 3, /* Capture cable/signal loss */
    LUME_ESPHID_RELEASE_TEARDOWN      = 4, /* Adapter unbind / teardown */
    LUME_ESPHID_RELEASE_NAK_RECOVERY  = 5  /* Dongle NAK_NOT_READY unlock after USB re-enum */
} LumeEspHidReleaseReason;

typedef struct LumeEspHidDeviceInfo {
    char dev_path[LUME_CAPTURE_ESP_HID_PATH_MAX];
    char manufacturer[LUME_CAPTURE_ESP_HID_STR_MAX];
    char product[LUME_CAPTURE_ESP_HID_STR_MAX];
    uint16_t vid;
    uint16_t pid;
    uint32_t match_score; /* Higher score = stronger ESP32-S3 TinyUSB match */
    bool is_mock;
} LumeEspHidDeviceInfo;

/* Optional injectable scanner & transport hooks for deterministic CI tests. */
typedef int (*LumeEspHidScanFn)(void* ctx,
                                LumeEspHidDeviceInfo* out_devs,
                                size_t max_devs,
                                size_t* out_count);
typedef int (*LumeEspHidOpenFn)(void* ctx, const char* dev_path);
typedef int (*LumeEspHidWriteFn)(void* ctx, const uint8_t* frame, size_t len);
typedef ssize_t (*LumeEspHidReadFn)(void* ctx, uint8_t* out, size_t cap);
typedef void (*LumeEspHidCloseFn)(void* ctx);

typedef struct LumeEspHidHooks {
    /* Optional filesystem root overrides for testing Linux sysfs / by-id / macOS /dev scans */
    const char* linux_sysfs_tty_dir;  /* default: "/sys/class/tty" */
    const char* linux_by_id_dir;      /* default: "/dev/serial/by-id" */
    const char* macos_dev_dir;        /* default: "/dev" */
    bool allow_pty_paths;             /* allow /dev/pts/N or /dev/ttysN for lume-ehid-sim */

    /* Optional full callback overrides (when non-NULL, bypass real serial/OS scan) */
    LumeEspHidScanFn scan_fn;
    LumeEspHidOpenFn open_fn;
    LumeEspHidWriteFn write_fn;
    LumeEspHidReadFn read_fn;
    LumeEspHidCloseFn close_fn;
    void* ctx;
} LumeEspHidHooks;

typedef struct LumeCaptureEspHidBinder {
    LumeEspHidHooks hooks;
    LumeEhidBridge bridge;
    LumeEhidStream rx_stream;
    uint32_t bound_tile_id;
    char bound_path[LUME_CAPTURE_ESP_HID_PATH_MAX];
    int serial_fd;
    bool open;
    bool bound;
    bool in_nak_recovery;
    bool pending_nak_unlock;
    uint64_t frames_sent;
    uint64_t input_events_forwarded;
    uint64_t release_all_sent;
    uint64_t heartbeats_sent;
    uint64_t nak_not_ready_recoveries;
    LumeEspHidReleaseReason last_release_reason;
} LumeCaptureEspHidBinder;

/* Validates a candidate serial device path strictly (absolute, no "..", no shell
 * metacharacters or control bytes, approved serial prefix). */
bool lume_capture_esp_hid_validate_path(const char* path, bool allow_pty_paths);

/* Discovers candidate ESP32-S3 TinyUSB CDC+HID serial devices, sorted by descending
 * match_score. Uses OS paths by default or hooks when provided. */
int lume_capture_esp_hid_discover(const LumeEspHidHooks* hooks,
                                  LumeEspHidDeviceInfo* out_devs,
                                  size_t max_devs,
                                  size_t* out_count);

/* Initializes binder state (does not open any serial device yet). */
void lume_capture_esp_hid_init(LumeCaptureEspHidBinder* binder, const LumeEspHidHooks* hooks);

/* Auto-discovers the best matching ESP32-S3 TinyUSB device (or uses explicit_path if
 * non-NULL), opens it, binds it to tile_id, and sends an initial RELEASE_ALL to ensure
 * a clean neutral state on attach. Returns 0, -ENOENT if no device found, or -errno. */
int lume_capture_esp_hid_auto_bind(LumeCaptureEspHidBinder* binder,
                                   uint32_t tile_id,
                                   const char* explicit_path);

/* Translates one Contract 3 input.event (pointer_abs, pointer_rel, mouse_btn, wheel, key)
 * for the bound tile into an hw/esp-hid wire frame and transmits it. */
int lume_capture_esp_hid_send_input(LumeCaptureEspHidBinder* binder,
                                    const LumeBusInputEvent* ev);

/* Emits LUME_EHID_CMD_RELEASE_ALL and clears tracked held keys/modifiers/buttons. */
int lume_capture_esp_hid_release_all(LumeCaptureEspHidBinder* binder,
                                     LumeEspHidReleaseReason reason);

/* Emits LUME_EHID_CMD_HEARTBEAT (0x25, 0-byte payload). */
int lume_capture_esp_hid_send_heartbeat(LumeCaptureEspHidBinder* binder);

/* Drains pending dongle UART replies non-blockingly. If NAK_NOT_READY (reason 5) is
 * received (e.g. after controlled-PC USB re-enumeration), emits RELEASE_ALL to unlock
 * firmware input and returns 1. Returns 0 when idle or <0 on error. */
int lume_capture_esp_hid_poll_replies(LumeCaptureEspHidBinder* binder);

/* Parses and routes one Contract 3 NDJSON line ("input.event", "input.release_all",
 * or "source.evict"). On source.evict matching bound_tile_id, guarantees RELEASE_ALL
 * and unbinds the tile. */
int lume_capture_esp_hid_handle_bus_line(LumeCaptureEspHidBinder* binder, const char* ndjson_line);

/* Returns true iff ndjson_line is a strictly valid Contract 3 v1 "source.evict"
 * object targeting target_tile_id (checks top-level JSON fields only). */
bool lume_capture_bus_is_evict_for_tile(const char* ndjson_line, uint32_t target_tile_id);

/* Capture hotplug signal-loss hook: guarantees RELEASE_ALL while keeping tile handle safe. */
int lume_capture_esp_hid_on_capture_signal_lost(LumeCaptureEspHidBinder* binder);

/* Unbinds the tile and closes the serial transport, ALWAYS emitting RELEASE_ALL first. */
void lume_capture_esp_hid_close(LumeCaptureEspHidBinder* binder);

#ifdef __cplusplus
}
#endif

#endif /* LUME_CAPTURE_ESP_HID_H */
