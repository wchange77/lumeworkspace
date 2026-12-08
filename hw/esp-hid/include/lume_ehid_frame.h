/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * LumeWorkspace ESP-HID binary framing protocol (wire-compatible with
 * ESP32-S3 physical HID dongle firmware).
 *
 * Frame layout:
 *   0x57 0xAB | addr (0x00) | cmd | len (0..255) | payload[len] | sum8
 */

#ifndef LUME_EHID_FRAME_H
#define LUME_EHID_FRAME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_EHID_PROTO_NAME "lume-esp-hid-v1"

/* Host -> Dongle commands */
#define LUME_EHID_CMD_KEYBOARD    0x02u /* 8 bytes: [mod, 0, k0..k5] */
#define LUME_EHID_CMD_ABS4K       0x04u /* 7 bytes: [0x02, btn, x_lo, x_hi, y_lo, y_hi, wheel] */
#define LUME_EHID_CMD_REL         0x05u /* 5 bytes: [0x01, btn, dx, dy, wheel] */
#define LUME_EHID_CMD_HID_REPORT  0x10u /* 1+N bytes: [report_id, payload...] */
#define LUME_EHID_CMD_RELEASE_ALL 0x11u /* 0 bytes */
#define LUME_EHID_CMD_STATUS_REQ  0x21u /* 0 bytes */
#define LUME_EHID_CMD_ECHO_REQ    0x23u /* 0..64 bytes */

/* Dongle -> Host responses */
#define LUME_EHID_CMD_HELLO       0x20u
#define LUME_EHID_CMD_STATUS      0x22u
#define LUME_EHID_CMD_ECHO_REPLY  0x24u
#define LUME_EHID_CMD_NAK         0x26u /* 2 bytes: [cmd, reason] */

/* Bidirectional */
#define LUME_EHID_CMD_HEARTBEAT   0x25u

/* NAK reason codes */
#define LUME_EHID_NAK_OK            0u
#define LUME_EHID_NAK_UNKNOWN_CMD   1u
#define LUME_EHID_NAK_BAD_LENGTH    2u
#define LUME_EHID_NAK_BAD_REPORT_ID 3u
#define LUME_EHID_NAK_BAD_VALUE     4u
#define LUME_EHID_NAK_NOT_READY     5u /* Release required or HID endpoint unavailable */

#define LUME_EHID_FRAME_OVERHEAD 6u
#define LUME_EHID_MAX_PAYLOAD    255u
#define LUME_EHID_MAX_ECHO       64u
#define LUME_EHID_MAX_FRAME      (LUME_EHID_FRAME_OVERHEAD + LUME_EHID_MAX_PAYLOAD)

/*
 * Builds one binary frame into out[0..cap-1].
 * Returns total frame byte length (>0), or 0 if len > 255, cap is insufficient,
 * or out == NULL (or data == NULL when len > 0).
 */
size_t lume_ehid_frame_build(uint8_t cmd,
                             const uint8_t* data,
                             size_t len,
                             uint8_t* out,
                             size_t cap);

/*
 * Parses one frame starting at buf[0..n-1].
 * Returns:
 *   > 0: total consumed bytes of the complete valid frame
 *     0: incomplete frame (need more bytes)
 *    -1: malformed header, non-zero address, or checksum mismatch
 */
int lume_ehid_frame_parse(const uint8_t* buf,
                          size_t n,
                          uint8_t* out_cmd,
                          const uint8_t** out_data,
                          size_t* out_len);

typedef struct LumeEhidStream {
    size_t used;
    uint8_t bytes[LUME_EHID_MAX_FRAME];
} LumeEhidStream;

/*
 * Feed one serial byte into a zero-initialized decoder. Returns >0 for a
 * valid frame, 0 while incomplete, and -1 for discarded malformed input.
 * A bad candidate consumes its declared length; payload bytes never become
 * a second frame. The decoded payload is valid until the next byte is fed.
 * Set used to zero at a transport boundary or receive timeout.
 */
int lume_ehid_stream_byte(LumeEhidStream* stream,
                          uint8_t byte,
                          uint8_t* out_cmd,
                          const uint8_t** out_data,
                          size_t* out_len);

#ifdef __cplusplus
}
#endif

#endif /* LUME_EHID_FRAME_H */
