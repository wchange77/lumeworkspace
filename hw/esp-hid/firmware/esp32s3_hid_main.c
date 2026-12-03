/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Sanitized ESP32-S3 TinyUSB + UART0 bringup skeleton for LumeWorkspace
 * physical HID dongles.
 *
 * Links directly against the host-verified C11 protocol core (`lume_ehid_frame.c`
 * and `lume_ehid_hid.c`) so wire framing, checksum validation, and RELEASE_ALL
 * safety are identical between host tests, PTY simulation, and target firmware.
 *
 * USB VID/PID MUST be provided via Kconfig (`CONFIG_LUME_USB_VID` /
 * `CONFIG_LUME_USB_PID`); no proprietary hardware IDs are hardcoded here.
 */

#ifdef ESP_PLATFORM

#include "lume_ehid_frame.h"
#include "lume_ehid_hid.h"

#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tinyusb.h"

#include <string.h>

#ifndef CONFIG_LUME_USB_VID
#define CONFIG_LUME_USB_VID 0x303Au /* Espressif open-source dev default */
#endif
#ifndef CONFIG_LUME_USB_PID
#define CONFIG_LUME_USB_PID 0x4004u
#endif

static LumeEhidState g_hid_state;

static void uart_send_frame(uint8_t cmd, const uint8_t* data, size_t len) {
    uint8_t out[LUME_EHID_MAX_FRAME];
    size_t n = lume_ehid_frame_build(cmd, data, len, out, sizeof out);
    if (n > 0u) {
        uart_write_bytes(UART_NUM_0, (const char*)out, n);
    }
}

static void emit_usb_report(const LumeEhidUsbReport* r) {
    if (!tud_mounted()) {
        return;
    }
    if (r->itf == LUME_EHID_ITF_KEYBOARD) {
        tud_hid_n_report(0, 0, r->data, r->len);
    } else if (r->itf == LUME_EHID_ITF_MOUSE) {
        tud_hid_n_report(1, r->id, r->data, r->len);
    }
}

void app_main(void) {
    lume_ehid_hid_init(&g_hid_state);

    const uart_config_t ucfg = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
    };
    uart_driver_install(UART_NUM_0, 2048, 0, 0, NULL, 0);
    uart_param_config(UART_NUM_0, &ucfg);

    const char* hello = LUME_EHID_PROTO_NAME;
    uart_send_frame(LUME_EHID_CMD_HELLO, (const uint8_t*)hello, strlen(hello));

    uint8_t rx[512];
    size_t rx_len = 0u;
    for (;;) {
        int n = uart_read_bytes(UART_NUM_0, rx + rx_len, sizeof rx - rx_len, pdMS_TO_TICKS(20));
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
                LumeEhidUsbReport reports[LUME_EHID_MAX_REPORTS_PER_FRAME];
                uint8_t nak = LUME_EHID_NAK_OK;
                bool handled = false;
                int count = lume_ehid_hid_map(&g_hid_state, cmd, payload, plen, reports, &nak, &handled);
                if (nak != LUME_EHID_NAK_OK) {
                    uint8_t err[2] = {cmd, nak};
                    uart_send_frame(LUME_EHID_CMD_NAK, err, sizeof err);
                } else if (handled) {
                    for (int i = 0; i < count; ++i) {
                        emit_usb_report(&reports[i]);
                    }
                } else if (cmd == LUME_EHID_CMD_STATUS_REQ) {
                    uint8_t st[4] = {tud_mounted() ? 1u : 0u, g_hid_state.rel_buttons, g_hid_state.abs_buttons, 0u};
                    uart_send_frame(LUME_EHID_CMD_STATUS, st, sizeof st);
                } else if (cmd == LUME_EHID_CMD_ECHO_REQ && plen <= 64u) {
                    uart_send_frame(LUME_EHID_CMD_ECHO_REPLY, payload, plen);
                } else if (cmd == LUME_EHID_CMD_HEARTBEAT) {
                    uart_send_frame(LUME_EHID_CMD_HEARTBEAT, payload, plen);
                }
                off += (size_t)consumed;
            } else if (consumed == 0) {
                break;
            } else {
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
}

#endif /* ESP_PLATFORM */
