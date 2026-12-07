/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * LumeWorkspace ESP-HID command frame to USB/BLE HID report mapper.
 *
 * Interface 0: Boot Keyboard (no report ID, 8-byte input report).
 * Interface 1: Composite mouse/consumer:
 *   Report 2 = relative mouse (4 bytes)
 *   Report 3 = 15-bit absolute pointer (5 bytes, 0..32767)
 *   Report 4 = consumer usage (2 bytes, 0..0x3FF)
 */

#ifndef LUME_EHID_HID_H
#define LUME_EHID_HID_H

#include "lume_ehid_frame.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_EHID_ITF_KEYBOARD 0u
#define LUME_EHID_ITF_MOUSE    1u

#define LUME_EHID_REPORT_KEYBOARD 1u
#define LUME_EHID_REPORT_REL      2u
#define LUME_EHID_REPORT_ABS      3u
#define LUME_EHID_REPORT_CONSUMER 4u

#define LUME_EHID_BUTTON_MASK          0x07u
#define LUME_EHID_REL_MAX              127
#define LUME_EHID_ABS_RANGE            32767u
#define LUME_EHID_CONSUMER_MAX         0x3FFu
#define LUME_EHID_MAX_REPORTS_PER_FRAME 4u

typedef struct LumeEhidUsbReport {
    uint8_t itf;
    uint8_t id;
    uint8_t len;
    uint8_t data[8];
} LumeEhidUsbReport;

typedef struct LumeEhidState {
    uint8_t rel_buttons;
    uint8_t abs_buttons;
    uint16_t abs_x;
    uint16_t abs_y;
    bool abs_valid;
} LumeEhidState;

void lume_ehid_hid_init(LumeEhidState* st);

/* Non-modifier usage accepted in one of the six pressed-key slots. */
bool lume_ehid_key_usage_valid(uint32_t usage);

/*
 * Maps one command payload to 0..LUME_EHID_MAX_REPORTS_PER_FRAME USB reports.
 * Sets *out_handled = false for link-layer commands (status/echo/heartbeat).
 * Sets *out_nak != 0 on protocol validation rejection.
 */
int lume_ehid_hid_map(LumeEhidState* st,
                      uint8_t cmd,
                      const uint8_t* data,
                      size_t len,
                      LumeEhidUsbReport out[LUME_EHID_MAX_REPORTS_PER_FRAME],
                      uint8_t* out_nak,
                      bool* out_handled);

/* Generates reports releasing all keys, mouse buttons, and consumer controls. */
int lume_ehid_hid_release_all(LumeEhidState* st,
                              LumeEhidUsbReport out[LUME_EHID_MAX_REPORTS_PER_FRAME]);

#define LUME_EHID_HOST_TIMEOUT_MS 1000u

typedef bool (*LumeEhidSendReport)(void* ctx, const LumeEhidUsbReport* report);

typedef struct LumeEhidSession {
    LumeEhidState hid;
    LumeEhidStream rx;
    uint32_t last_ms;
    uint32_t last_rx_ms;
    bool active;
    bool needs_release;
    uint8_t reports_emitted;
    LumeEhidUsbReport pending[LUME_EHID_MAX_REPORTS_PER_FRAME];
    int next_report;
    int report_count;
} LumeEhidSession;

typedef struct LumeEhidReply {
    uint8_t cmd;
    size_t len;
    uint8_t data[LUME_EHID_MAX_ECHO];
} LumeEhidReply;

/* Drop partial RX and queue neutral reports. Fresh input requires RELEASE_ALL. */
void lume_ehid_session_disconnect(LumeEhidSession* st);

/* Start zeroed. Poll even with no serial data; use a wrapping monotonic ms clock.
 * The callback returns true only if the USB endpoint accepted the report.
 * Returns true once when a host session expires. */
bool lume_ehid_session_poll(LumeEhidSession* st, uint32_t now_ms, LumeEhidSendReport send, void* ctx);

/* Process a validated wire frame. Returns false for link-layer commands. */
bool lume_ehid_session_frame(LumeEhidSession* st, uint32_t now_ms, uint8_t cmd,
                             const uint8_t* data, size_t len, LumeEhidSendReport send,
                             void* ctx, uint8_t* nak);

/*
 * Feed a byte from the serial transport. Returns true when reply contains
 * a complete response. Incomplete or corrupt wire frames emit no response.
 */
bool lume_ehid_session_byte(LumeEhidSession* st, uint32_t now_ms, uint8_t byte,
                            bool usb_ready, LumeEhidSendReport send, void* ctx,
                            LumeEhidReply* reply);

#ifdef __cplusplus
}
#endif

#endif /* LUME_EHID_HID_H */
