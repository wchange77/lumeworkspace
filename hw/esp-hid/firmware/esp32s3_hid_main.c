/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * ESP32-S3 TinyUSB Composite HID + CDC-ACM firmware for LumeWorkspace
 * physical HID dongles.
 *
 * Links directly against the host-verified C11 protocol core (`lume_ehid_frame.c`
 * and `lume_ehid_hid.c`) so wire framing, checksum validation, report layouts,
 * and RELEASE_ALL watchdog safety are identical between host tests, PTY
 * simulation, and target firmware.
 *
 * USB Interfaces (single USB-C port, driverless HID on Windows/Linux/macOS):
 *   ITF 0:     USB HID Boot Keyboard (no report ID, 8-byte input report)
 *   ITF 1:     USB HID Composite Pointer + Consumer:
 *                Report ID 2 (LUME_EHID_REPORT_REL):      4 bytes [btn, dx, dy, wheel]
 *                Report ID 3 (LUME_EHID_REPORT_ABS):      5 bytes [btn, x_lo, x_hi, y_lo, y_hi] (0..32767)
 *                Report ID 4 (LUME_EHID_REPORT_CONSUMER): 2 bytes [usage_lo, usage_hi] (0..0x03FF)
 *   ITF 2 + 3: USB CDC-ACM0 (binary 0x57 0xAB lume-esp-hid-v1 control channel)
 *              when CONFIG_LUME_USE_USB_CDC=y (or hardware UART fallback if disabled).
 *
 * USB VID/PID are configured via Kconfig (`CONFIG_LUME_USB_VID` /
 * `CONFIG_LUME_USB_PID`), defaulting to Espressif open-source dev IDs.
 */

#ifdef ESP_PLATFORM

#include "lume_ehid_frame.h"
#include "lume_ehid_hid.h"

#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "class/hid/hid_device.h"

#if CONFIG_LUME_USE_USB_CDC
#if !CONFIG_TINYUSB_CDC_ENABLED
#error "CONFIG_LUME_USE_USB_CDC requires CONFIG_TINYUSB_CDC_ENABLED=y"
#endif
#include "tinyusb_cdc_acm.h"
#if CONFIG_LUME_BOOTLOADER_1200BPS_TOUCH
#include "esp_rom_sys.h"
#include "esp_system.h"
#if CONFIG_IDF_TARGET_ESP32S3
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/rtc_cntl_struct.h"
#endif
#endif
#else
#include "driver/uart.h"
#endif

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef CONFIG_LUME_USB_VID
#define CONFIG_LUME_USB_VID 0x303Au /* Espressif open-source dev default */
#endif
#ifndef CONFIG_LUME_USB_PID
#define CONFIG_LUME_USB_PID 0x4004u
#endif
#ifndef CONFIG_LUME_UART_NUM
#define CONFIG_LUME_UART_NUM 1
#endif
#ifndef CONFIG_LUME_UART_TX_GPIO
#define CONFIG_LUME_UART_TX_GPIO -1
#endif
#ifndef CONFIG_LUME_UART_RX_GPIO
#define CONFIG_LUME_UART_RX_GPIO -1
#endif

/* Ensure ESP-IDF TinyUSB stack is configured with both HID interfaces. */
#if (CFG_TUD_HID < 2)
#error "LumeWorkspace ESP-HID firmware requires CONFIG_TINYUSB_HID_COUNT >= 2"
#endif

#if TUD_OPT_HIGH_SPEED
#error "High-speed USB descriptor not defined"
#endif

#if !CONFIG_LUME_USE_USB_CDC
#if ((CONFIG_LUME_UART_NUM == 0) && defined(CONFIG_ESP_CONSOLE_UART_DEFAULT)) || \
    (defined(CONFIG_ESP_CONSOLE_UART) && defined(CONFIG_ESP_CONSOLE_UART_NUM) && \
     (CONFIG_LUME_UART_NUM == CONFIG_ESP_CONSOLE_UART_NUM))
#error "CONFIG_LUME_UART_NUM conflicts with the active ESP-IDF UART console; choose a different UART or set CONFIG_ESP_CONSOLE_NONE=y"
#endif
#endif

/************* USB Interface, Endpoint, and String Indices *************/

enum {
    ITF_NUM_HID_KBD = 0,
    ITF_NUM_HID_MOUSE,
#if CONFIG_LUME_USE_USB_CDC
    ITF_NUM_CDC_0,
    ITF_NUM_CDC_0_DATA,
#endif
    ITF_NUM_TOTAL
};

enum {
    STRID_LANGID = 0,
    STRID_MANUFACTURER,
    STRID_PRODUCT,
    STRID_SERIAL,
    STRID_HID_KBD,
    STRID_HID_MOUSE,
#if CONFIG_LUME_USE_USB_CDC
    STRID_CDC,
#endif
    STRID_COUNT
};

/*
 * ESP32-S3 USB-OTG DWC2 supports 5 IN endpoints total (EP0..EP4 IN).
 * Allocation uses EP0 (control) + EP1..EP4 IN = 5 IN endpoints exact fit.
 */
#define EPNUM_HID_KBD_IN    0x81u
#define EPNUM_HID_MOUSE_IN  0x82u
#if CONFIG_LUME_USE_USB_CDC
#define EPNUM_CDC_0_NOTIF   0x83u
#define EPNUM_CDC_0_OUT     0x04u
#define EPNUM_CDC_0_IN      0x84u
#endif

#define HID_POLL_INTERVAL_MS 2u
#define HID_EP_MAX_PACKET    16u
#define CDC_NOTIF_EP_SIZE    8u
#define CDC_DATA_EP_SIZE     64u

#define LIVE_HID_WAIT_MAX_MS 10u

#if CONFIG_LUME_USE_USB_CDC
#define TUSB_DESC_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_HID_DESC_LEN + TUD_HID_DESC_LEN + TUD_CDC_DESC_LEN)
#else
#define TUSB_DESC_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_HID_DESC_LEN + TUD_HID_DESC_LEN)
#endif

/************* HID Report Descriptors (100% matched to lume_ehid_hid.c) *************/

/* Interface 0: Standard Boot Keyboard, no Report ID, 8-byte input report [mod, 0, k0..k5]. */
static const uint8_t s_hid_kbd_report_desc[] = {
    TUD_HID_REPORT_DESC_KEYBOARD()
};

/*
 * Interface 1: Composite Relative Mouse + 15-bit Absolute Pointer + Consumer Control.
 * Report IDs and byte lengths match `hw/esp-hid/include/lume_ehid_hid.h` and
 * `hw/esp-hid/src/lume_ehid_hid.c` byte-for-byte:
 *   - Report ID 2 (LUME_EHID_REPORT_REL):      4 bytes [buttons(3b+5pad), dx, dy, wheel]
 *   - Report ID 3 (LUME_EHID_REPORT_ABS):      5 bytes [buttons(3b+5pad), x_lo, x_hi, y_lo, y_hi] (0..32767)
 *   - Report ID 4 (LUME_EHID_REPORT_CONSUMER): 2 bytes [usage_lo, usage_hi] (0..0x03FF)
 */
static const uint8_t s_hid_mouse_report_desc[] = {
    /* Report ID 2: Relative Mouse (4-byte payload) */
    HID_USAGE_PAGE ( HID_USAGE_PAGE_DESKTOP      )                   ,
    HID_USAGE      ( HID_USAGE_DESKTOP_MOUSE     )                   ,
    HID_COLLECTION ( HID_COLLECTION_APPLICATION  )                   ,
        HID_REPORT_ID ( LUME_EHID_REPORT_REL     )
        HID_USAGE      ( HID_USAGE_DESKTOP_POINTER )                 ,
        HID_COLLECTION ( HID_COLLECTION_PHYSICAL   )                 ,
            /* 3 buttons (Left, Right, Middle) + 5 constant padding bits = 1 byte */
            HID_USAGE_PAGE   ( HID_USAGE_PAGE_BUTTON               ) ,
            HID_USAGE_MIN    ( 1                                   ) ,
            HID_USAGE_MAX    ( 3                                   ) ,
            HID_LOGICAL_MIN  ( 0                                   ) ,
            HID_LOGICAL_MAX  ( 1                                   ) ,
            HID_REPORT_COUNT ( 3                                   ) ,
            HID_REPORT_SIZE  ( 1                                   ) ,
            HID_INPUT        ( HID_DATA | HID_VARIABLE | HID_ABSOLUTE ) ,
            HID_REPORT_COUNT ( 1                                   ) ,
            HID_REPORT_SIZE  ( 5                                   ) ,
            HID_INPUT        ( HID_CONSTANT                        ) ,
            /* X, Y, Wheel signed 8-bit relative (-127..127) = 3 bytes */
            HID_USAGE_PAGE   ( HID_USAGE_PAGE_DESKTOP              ) ,
            HID_USAGE        ( HID_USAGE_DESKTOP_X                 ) ,
            HID_USAGE        ( HID_USAGE_DESKTOP_Y                 ) ,
            HID_USAGE        ( HID_USAGE_DESKTOP_WHEEL             ) ,
            HID_LOGICAL_MIN  ( 0x81                                ) ,
            HID_LOGICAL_MAX  ( 0x7F                                ) ,
            HID_REPORT_COUNT ( 3                                   ) ,
            HID_REPORT_SIZE  ( 8                                   ) ,
            HID_INPUT        ( HID_DATA | HID_VARIABLE | HID_RELATIVE ) ,
        HID_COLLECTION_END                                           ,
    HID_COLLECTION_END                                               ,

    /* Report ID 3: 15-bit Absolute Pointer 0..32767 (5-byte payload) */
    HID_USAGE_PAGE ( HID_USAGE_PAGE_DESKTOP      )                   ,
    HID_USAGE      ( HID_USAGE_DESKTOP_MOUSE     )                   ,
    HID_COLLECTION ( HID_COLLECTION_APPLICATION  )                   ,
        HID_REPORT_ID ( LUME_EHID_REPORT_ABS     )
        HID_USAGE      ( HID_USAGE_DESKTOP_POINTER )                 ,
        HID_COLLECTION ( HID_COLLECTION_PHYSICAL   )                 ,
            /* 3 buttons (Left, Right, Middle) + 5 constant padding bits = 1 byte */
            HID_USAGE_PAGE   ( HID_USAGE_PAGE_BUTTON               ) ,
            HID_USAGE_MIN    ( 1                                   ) ,
            HID_USAGE_MAX    ( 3                                   ) ,
            HID_LOGICAL_MIN  ( 0                                   ) ,
            HID_LOGICAL_MAX  ( 1                                   ) ,
            HID_REPORT_COUNT ( 3                                   ) ,
            HID_REPORT_SIZE  ( 1                                   ) ,
            HID_INPUT        ( HID_DATA | HID_VARIABLE | HID_ABSOLUTE ) ,
            HID_REPORT_COUNT ( 1                                   ) ,
            HID_REPORT_SIZE  ( 5                                   ) ,
            HID_INPUT        ( HID_CONSTANT                        ) ,
            /* X, Y unsigned 16-bit absolute (0..32767) = 4 bytes */
            HID_USAGE_PAGE     ( HID_USAGE_PAGE_DESKTOP            ) ,
            HID_USAGE          ( HID_USAGE_DESKTOP_X               ) ,
            HID_USAGE          ( HID_USAGE_DESKTOP_Y               ) ,
            HID_LOGICAL_MIN    ( 0                                 ) ,
            HID_LOGICAL_MAX_N  ( LUME_EHID_ABS_RANGE, 2            ) ,
            HID_PHYSICAL_MIN   ( 0                                 ) ,
            HID_PHYSICAL_MAX_N ( LUME_EHID_ABS_RANGE, 2            ) ,
            HID_REPORT_COUNT   ( 2                                 ) ,
            HID_REPORT_SIZE    ( 16                                ) ,
            HID_INPUT          ( HID_DATA | HID_VARIABLE | HID_ABSOLUTE ) ,
            /* Reset global physical extents before subsequent collections. */
            HID_PHYSICAL_MIN   ( 0                                 ) ,
            HID_PHYSICAL_MAX   ( 0                                 ) ,
        HID_COLLECTION_END                                           ,
    HID_COLLECTION_END                                               ,

    /* Report ID 4: Consumer Control (2-byte payload, usage 0..0x03FF) */
    TUD_HID_REPORT_DESC_CONSUMER(HID_REPORT_ID(LUME_EHID_REPORT_CONSUMER))
};

/************* USB Device, Configuration, and String Descriptors *************/

static const tusb_desc_device_t s_device_desc = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
#if CONFIG_LUME_USE_USB_CDC
    /* Required by USB 2.0 when the configuration contains an IAD (CDC-ACM). */
    .bDeviceClass       = TUSB_CLASS_MISC,
    .bDeviceSubClass    = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol    = MISC_PROTOCOL_IAD,
#else
    .bDeviceClass       = 0x00,
    .bDeviceSubClass    = 0x00,
    .bDeviceProtocol    = 0x00,
#endif
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = (uint16_t)CONFIG_LUME_USB_VID,
    .idProduct          = (uint16_t)CONFIG_LUME_USB_PID,
    .bcdDevice          = 0x0100,
    .iManufacturer      = STRID_MANUFACTURER,
    .iProduct           = STRID_PRODUCT,
    .iSerialNumber      = STRID_SERIAL,
    .bNumConfigurations = 0x01,
};

static const uint8_t s_config_desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, TUSB_DESC_TOTAL_LEN,
                          TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),

    /* ITF 0: Boot Keyboard HID (no report ID) */
    TUD_HID_DESCRIPTOR(ITF_NUM_HID_KBD, STRID_HID_KBD, HID_ITF_PROTOCOL_KEYBOARD,
                       sizeof(s_hid_kbd_report_desc), EPNUM_HID_KBD_IN,
                       HID_EP_MAX_PACKET, HID_POLL_INTERVAL_MS),

    /* ITF 1: Composite Mouse/Abs Pointer/Consumer HID (Report IDs 2, 3, 4) */
    TUD_HID_DESCRIPTOR(ITF_NUM_HID_MOUSE, STRID_HID_MOUSE, HID_ITF_PROTOCOL_NONE,
                       sizeof(s_hid_mouse_report_desc), EPNUM_HID_MOUSE_IN,
                       HID_EP_MAX_PACKET, HID_POLL_INTERVAL_MS),

#if CONFIG_LUME_USE_USB_CDC
    /* ITF 2 + 3: CDC-ACM0 serial control channel */
    TUD_CDC_DESCRIPTOR(ITF_NUM_CDC_0, STRID_CDC, EPNUM_CDC_0_NOTIF,
                       CDC_NOTIF_EP_SIZE, EPNUM_CDC_0_OUT, EPNUM_CDC_0_IN,
                       CDC_DATA_EP_SIZE),
#endif
};

_Static_assert(sizeof(s_config_desc) == TUSB_DESC_TOTAL_LEN, "config desc length mismatch");

static char s_serial_str[13] = "000000000001";

static const char* s_string_desc[STRID_COUNT] = {
    [STRID_LANGID]       = "\x09\x04", /* English (0x0409), NUL-terminated */
    [STRID_MANUFACTURER] = "LumeWorkspace",
    [STRID_PRODUCT]      = "LumeWorkspace ESP-HID",
    [STRID_SERIAL]       = s_serial_str,
    [STRID_HID_KBD]      = "LumeWorkspace HID Keyboard",
    [STRID_HID_MOUSE]    = "LumeWorkspace HID Pointer",
#if CONFIG_LUME_USE_USB_CDC
    [STRID_CDC]          = "LumeWorkspace HID Control",
#endif
};

static void init_serial_string(void) {
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_BASE) == ESP_OK) {
        (void)snprintf(s_serial_str, sizeof(s_serial_str),
                       "%02X%02X%02X%02X%02X%02X",
                       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
}

/************* Timing & HID Readiness Synchronization *************/

static TickType_t ms_to_ticks_min1(uint32_t ms) {
    if (ms == 0u) {
        return 0;
    }
    TickType_t ticks = pdMS_TO_TICKS(ms);
    return (ticks == 0) ? 1 : ticks;
}

static uint32_t monotonic_ms(void) {
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static StaticSemaphore_t s_hid_ready_sem_buf[2];
static SemaphoreHandle_t s_hid_ready_sem[2] = {NULL, NULL};
static atomic_uchar s_kbd_leds = 0u;

/************* TinyUSB HID Class Callbacks *************/

uint8_t const* tud_hid_descriptor_report_cb(uint8_t instance) {
    if (instance == LUME_EHID_ITF_KEYBOARD) {
        return s_hid_kbd_report_desc;
    }
    if (instance == LUME_EHID_ITF_MOUSE) {
        return s_hid_mouse_report_desc;
    }
    return NULL;
}

uint16_t tud_hid_get_report_cb(uint8_t instance,
                               uint8_t report_id,
                               hid_report_type_t report_type,
                               uint8_t* buffer,
                               uint16_t reqlen) {
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)reqlen;
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance,
                           uint8_t report_id,
                           hid_report_type_t report_type,
                           uint8_t const* buffer,
                           uint16_t bufsize) {
    (void)report_id;
    if (instance == LUME_EHID_ITF_KEYBOARD &&
        report_type == HID_REPORT_TYPE_OUTPUT &&
        buffer != NULL && bufsize >= 1u) {
        atomic_store(&s_kbd_leds, buffer[0]);
    }
}

void tud_hid_report_complete_cb(uint8_t instance, uint8_t const* report, uint16_t len) {
    (void)report;
    (void)len;
    if (instance < 2u && s_hid_ready_sem[instance] != NULL) {
        (void)xSemaphoreGive(s_hid_ready_sem[instance]);
    }
}

void tud_hid_report_failed_cb(uint8_t instance,
                              hid_report_type_t report_type,
                              uint8_t const* report,
                              uint16_t xferred_bytes) {
    (void)report_type;
    (void)report;
    (void)xferred_bytes;
    if (instance < 2u && s_hid_ready_sem[instance] != NULL) {
        (void)xSemaphoreGive(s_hid_ready_sem[instance]);
    }
}

/************* Runtime State & HID Emission *************/

static LumeEhidSession g_session;
static uint32_t s_reports_emitted = 0u;

static bool emit_usb_report_common(const LumeEhidUsbReport* r, bool allow_wait) {
    if (!tud_mounted()) {
        return false;
    }
    if (allow_wait && tud_suspended()) {
        (void)tud_remote_wakeup();
    }
    uint8_t itf = (r->itf == LUME_EHID_ITF_KEYBOARD) ? 0u : 1u;
    if (!tud_hid_n_ready(itf)) {
        if (!allow_wait) {
            return false;
        }
        uint32_t start_ms = monotonic_ms();
        /* Clear any stale completion token, re-check readiness, then wait bounded. */
        if (s_hid_ready_sem[itf] != NULL) {
            (void)xSemaphoreTake(s_hid_ready_sem[itf], 0);
        }
        while (tud_mounted() && !tud_hid_n_ready(itf)) {
            uint32_t elapsed = (uint32_t)(monotonic_ms() - start_ms);
            if (elapsed >= LIVE_HID_WAIT_MAX_MS) {
                return false;
            }
            uint32_t rem = LIVE_HID_WAIT_MAX_MS - elapsed;
            if (s_hid_ready_sem[itf] != NULL) {
                (void)xSemaphoreTake(s_hid_ready_sem[itf], ms_to_ticks_min1(rem));
            } else {
                vTaskDelay(ms_to_ticks_min1(1u));
            }
        }
        if (!tud_mounted() || !tud_hid_n_ready(itf)) {
            return false;
        }
    }
    bool ok = (itf == 0u)
        ? tud_hid_n_report(0u, 0u, r->data, r->len)
        : tud_hid_n_report(1u, r->id, r->data, r->len);
    if (ok) {
        s_reports_emitted++;
    }
    return ok;
}

/* Bounded wait for live host input frames so back-to-back reports are never silently dropped. */
static bool emit_usb_report_live(void* ctx, const LumeEhidUsbReport* r) {
    (void)ctx;
    return emit_usb_report_common(r, true);
}

/* Non-blocking for watchdog polling (lume_ehid_hid.c retries pending neutral reports). */
static bool emit_usb_report_nonblocking(void* ctx, const LumeEhidUsbReport* r) {
    (void)ctx;
    return emit_usb_report_common(r, false);
}

/************* Transport & USB Device Events *************/

#if CONFIG_LUME_USE_USB_CDC

#define EVT_CDC_RX       (1u << 0)
#define EVT_CDC_HELLO    (1u << 1)
#define EVT_DTR_DROPPED  (1u << 2)
#define EVT_REBOOT_BOOT  (1u << 3)
#define EVT_USB_DETACHED (1u << 4)
#define EVT_ALL          (EVT_CDC_RX | EVT_CDC_HELLO | EVT_DTR_DROPPED | EVT_REBOOT_BOOT | EVT_USB_DETACHED)

static TaskHandle_t s_main_task = NULL;
static atomic_uint_least32_t s_cdc_baud = 115200u;
static atomic_bool s_cdc_dtr = false;

static void notify_main_bits(uint32_t bits) {
    TaskHandle_t task = s_main_task;
    if (task != NULL) {
        (void)xTaskNotify(task, bits, eSetBits);
    }
}

static void cdc_rx_cb(int itf, cdcacm_event_t* event) {
    (void)itf;
    (void)event;
    notify_main_bits(EVT_CDC_RX);
}

static void cdc_line_coding_cb(int itf, cdcacm_event_t* event) {
    (void)itf;
    if (event != NULL && event->line_coding_changed_data.p_line_coding != NULL) {
        atomic_store(&s_cdc_baud, event->line_coding_changed_data.p_line_coding->bit_rate);
    }
}

static void cdc_line_state_cb(int itf, cdcacm_event_t* event) {
    (void)itf;
    if (event == NULL) {
        return;
    }
    bool dtr = event->line_state_changed_data.dtr;
    bool prev_dtr = atomic_exchange(&s_cdc_dtr, dtr);
    uint32_t baud = atomic_load(&s_cdc_baud);

#if CONFIG_LUME_BOOTLOADER_1200BPS_TOUCH
    if (!dtr && prev_dtr && baud == 1200u) {
        /* Standard 1200-bps DTR falling edge: reboot into USB ROM bootloader. */
        notify_main_bits(EVT_REBOOT_BOOT);
        return;
    }
#endif

    if (dtr && !prev_dtr) {
        if (baud != 1200u) {
            notify_main_bits(EVT_CDC_HELLO);
        }
    } else if (!dtr && prev_dtr) {
        notify_main_bits(EVT_DTR_DROPPED);
    }
}

#if CONFIG_LUME_BOOTLOADER_1200BPS_TOUCH
static void reboot_to_usb_bootloader(void) {
    /* Emit neutral HID state before detaching USB so no key/button stays held. */
    uint8_t nak = LUME_EHID_NAK_OK;
    (void)lume_ehid_session_frame(&g_session, monotonic_ms(),
                                  LUME_EHID_CMD_RELEASE_ALL, NULL, 0u,
                                  emit_usb_report_live, NULL, &nak);
    for (int i = 0; i < 10 && tud_mounted() && g_session.next_report < g_session.report_count; ++i) {
        vTaskDelay(ms_to_ticks_min1(5u));
        (void)lume_ehid_session_poll(&g_session, monotonic_ms(), emit_usb_report_nonblocking, NULL);
    }
    vTaskDelay(ms_to_ticks_min1(20u));

    (void)tinyusb_cdcacm_deinit(TINYUSB_CDC_ACM_0);
    (void)tinyusb_driver_uninstall();
    vTaskDelay(ms_to_ticks_min1(20u));

#if CONFIG_IDF_TARGET_ESP32S3
    /* Return internal USB FSLS PHY mux to hardware default (USB Serial/JTAG 303a:1001)
     * and request ROM download boot across the digital system reset. */
    RTCCNTL.usb_conf.sw_usb_phy_sel = 0;
    RTCCNTL.usb_conf.sw_hw_usb_phy_sel = 0;
    REG_SET_BIT(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_rom_software_reset_system();
#else
    esp_restart();
#endif
}
#endif /* CONFIG_LUME_BOOTLOADER_1200BPS_TOUCH */

static void transport_init(void) {
    const tinyusb_config_cdcacm_t acm_cfg = {
        .cdc_port = TINYUSB_CDC_ACM_0,
        .callback_rx = cdc_rx_cb,
        .callback_rx_wanted_char = NULL,
        .callback_line_state_changed = cdc_line_state_cb,
        .callback_line_coding_changed = cdc_line_coding_cb,
    };
    ESP_ERROR_CHECK(tinyusb_cdcacm_init(&acm_cfg));
}

static void transport_send_frame(uint8_t cmd, const uint8_t* data, size_t len) {
    if (!tud_mounted()) {
        return;
    }
    uint8_t out[LUME_EHID_MAX_FRAME];
    size_t n = lume_ehid_frame_build(cmd, data, len, out, sizeof(out));
    if (n == 0u || n > CFG_TUD_CDC_TX_BUFSIZE) {
        return;
    }
    /* Atomic whole-frame TX: require full frame space before queueing so a slow host never sees torn frames. */
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (!tud_mounted()) {
            return;
        }
        if (tud_cdc_n_write_available(TINYUSB_CDC_ACM_0) >= n) {
            break;
        }
        (void)tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, ms_to_ticks_min1(4u));
        if (tud_cdc_n_write_available(TINYUSB_CDC_ACM_0) >= n) {
            break;
        }
        vTaskDelay(ms_to_ticks_min1(2u));
    }
    if (!tud_mounted() || tud_cdc_n_write_available(TINYUSB_CDC_ACM_0) < n) {
        return;
    }
    (void)tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0, out, n);
    (void)tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, ms_to_ticks_min1(10u));
}

#else /* !CONFIG_LUME_USE_USB_CDC: Hardware UART fallback */

static void transport_init(void) {
    const uart_port_t port = (uart_port_t)CONFIG_LUME_UART_NUM;
    const uart_config_t ucfg = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(port, 2048, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(port, &ucfg));
    if (CONFIG_LUME_UART_TX_GPIO >= 0 || CONFIG_LUME_UART_RX_GPIO >= 0) {
        int tx_pin = (CONFIG_LUME_UART_TX_GPIO >= 0) ? CONFIG_LUME_UART_TX_GPIO : UART_PIN_NO_CHANGE;
        int rx_pin = (CONFIG_LUME_UART_RX_GPIO >= 0) ? CONFIG_LUME_UART_RX_GPIO : UART_PIN_NO_CHANGE;
        ESP_ERROR_CHECK(uart_set_pin(port, tx_pin, rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    }
}

static int transport_read_uart(uint8_t* buf, size_t cap, uint32_t timeout_ms) {
    if (cap == 0u) {
        return 0;
    }
    return uart_read_bytes((uart_port_t)CONFIG_LUME_UART_NUM, buf, cap, ms_to_ticks_min1(timeout_ms));
}

static void transport_send_frame(uint8_t cmd, const uint8_t* data, size_t len) {
    uint8_t out[LUME_EHID_MAX_FRAME];
    size_t n = lume_ehid_frame_build(cmd, data, len, out, sizeof(out));
    if (n > 0u) {
        (void)uart_write_bytes((uart_port_t)CONFIG_LUME_UART_NUM, (const char*)out, n);
    }
}

#endif /* CONFIG_LUME_USE_USB_CDC */

/* Invoked by esp_tinyusb from tud_mount_cb() / tud_umount_cb(). */
static void tusb_event_cb(tinyusb_event_t* event, void* arg) {
    (void)arg;
    if (event != NULL && event->id == TINYUSB_EVENT_DETACHED) {
#if CONFIG_LUME_USE_USB_CDC
        /* Reset cached baud rate on USB unmount so a future reconnect starts clean. */
        atomic_store(&s_cdc_baud, 115200u);
        atomic_store(&s_cdc_dtr, false);
        notify_main_bits(EVT_USB_DETACHED);
#endif
        for (uint8_t i = 0; i < 2u; ++i) {
            if (s_hid_ready_sem[i] != NULL) {
                (void)xSemaphoreGive(s_hid_ready_sem[i]);
            }
        }
    }
}

/************* Application Entrypoint *************/

void app_main(void) {
    for (uint8_t i = 0; i < 2u; ++i) {
        s_hid_ready_sem[i] = xSemaphoreCreateBinaryStatic(&s_hid_ready_sem_buf[i]);
    }
#if CONFIG_LUME_USE_USB_CDC
    atomic_store(&s_cdc_baud, 115200u);
    atomic_store(&s_cdc_dtr, false);
    s_main_task = xTaskGetCurrentTaskHandle();
#endif
    init_serial_string();

    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG(tusb_event_cb);
    tusb_cfg.descriptor.device = &s_device_desc;
    tusb_cfg.descriptor.string = s_string_desc;
    tusb_cfg.descriptor.string_count = STRID_COUNT;
    tusb_cfg.descriptor.full_speed_config = s_config_desc;
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));

    transport_init();

#if !CONFIG_LUME_USE_USB_CDC
    const char* hello = LUME_EHID_PROTO_NAME;
    transport_send_frame(LUME_EHID_CMD_HELLO, (const uint8_t*)hello, strlen(hello));
#endif

    uint8_t rx[512];
    size_t rx_len = 0u;

    for (;;) {
        /* Poll every 20 ms normally, or 4 ms while mounted and draining queued RELEASE_ALL reports. */
        uint32_t wait_ms = (tud_mounted() && g_session.next_report < g_session.report_count) ? 4u : 20u;
        int n = 0;

#if CONFIG_LUME_USE_USB_CDC
        uint32_t ev = 0u;
        (void)xTaskNotifyWait(0u, EVT_ALL, &ev, 0u);
        if (ev == 0u && tud_cdc_n_available(TINYUSB_CDC_ACM_0) == 0u) {
            (void)xTaskNotifyWait(0u, EVT_ALL, &ev, ms_to_ticks_min1(wait_ms));
        }

        /* Handle control events BEFORE reading/processing buffered CDC RX bytes. */
#if CONFIG_LUME_BOOTLOADER_1200BPS_TOUCH
        if ((ev & EVT_REBOOT_BOOT) != 0u) {
            reboot_to_usb_bootloader();
        }
#endif
        if ((ev & (EVT_DTR_DROPPED | EVT_USB_DETACHED)) != 0u) {
            tud_cdc_n_read_flush(TINYUSB_CDC_ACM_0);
            rx_len = 0u;
            if (g_session.active) {
                uint8_t nak = LUME_EHID_NAK_OK;
                (void)lume_ehid_session_frame(&g_session, monotonic_ms(),
                                              LUME_EHID_CMD_RELEASE_ALL, NULL, 0u,
                                              emit_usb_report_nonblocking, NULL, &nak);
            }
        }
        if ((ev & EVT_CDC_HELLO) != 0u) {
            const char* hello = LUME_EHID_PROTO_NAME;
            transport_send_frame(LUME_EHID_CMD_HELLO, (const uint8_t*)hello, strlen(hello));
        }

        if (rx_len >= sizeof(rx)) {
            rx_len = 0u;
        }
        size_t got = 0u;
        if (tinyusb_cdcacm_read(TINYUSB_CDC_ACM_0, rx + rx_len, sizeof(rx) - rx_len, &got) == ESP_OK) {
            n = (int)got;
        }
#else
        if (rx_len >= sizeof(rx)) {
            rx_len = 0u;
        }
        n = transport_read_uart(rx + rx_len, sizeof(rx) - rx_len, wait_ms);
#endif

        if (lume_ehid_session_poll(&g_session, monotonic_ms(), emit_usb_report_nonblocking, NULL)) {
            /* An incomplete frame from the expired session must not span reconnect. */
            if (n > 0 && rx_len > 0u) {
                memmove(rx, rx + rx_len, (size_t)n);
            }
            rx_len = 0u;
        }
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
                uint8_t nak = LUME_EHID_NAK_OK;
                bool handled = lume_ehid_session_frame(&g_session, monotonic_ms(), cmd, payload, plen,
                                                       emit_usb_report_live, NULL, &nak);
                if (nak != LUME_EHID_NAK_OK) {
                    uint8_t err[2] = {cmd, nak};
                    transport_send_frame(LUME_EHID_CMD_NAK, err, sizeof(err));
                } else if (!handled) {
                    if (cmd == LUME_EHID_CMD_STATUS_REQ) {
                        if (plen != 0u) {
                            uint8_t err[2] = {cmd, LUME_EHID_NAK_BAD_LENGTH};
                            transport_send_frame(LUME_EHID_CMD_NAK, err, sizeof(err));
                        } else {
                            uint8_t st[4] = {
                                tud_mounted() ? 1u : 0u,
                                g_session.hid.rel_buttons,
                                g_session.hid.abs_buttons,
                                (uint8_t)(s_reports_emitted & 0xFFu),
                            };
                            transport_send_frame(LUME_EHID_CMD_STATUS, st, sizeof(st));
                        }
                    } else if (cmd == LUME_EHID_CMD_ECHO_REQ) {
                        if (plen <= 64u) {
                            transport_send_frame(LUME_EHID_CMD_ECHO_REPLY, payload, plen);
                        } else {
                            uint8_t err[2] = {cmd, LUME_EHID_NAK_BAD_LENGTH};
                            transport_send_frame(LUME_EHID_CMD_NAK, err, sizeof(err));
                        }
                    } else if (cmd == LUME_EHID_CMD_HEARTBEAT) {
                        transport_send_frame(LUME_EHID_CMD_HEARTBEAT, payload, plen);
                    }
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
