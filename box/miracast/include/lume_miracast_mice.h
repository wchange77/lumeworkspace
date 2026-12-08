/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Clean-room C11 implementation of Microsoft's public [MS-MICE]
 * (Miracast over Infrastructure Connection Establishment Protocol) framing,
 * Section 2.2.7 TLV parser/builder, SHA-256 PIN challenge-response,
 * framed connection handler, and mDNS `_display._tcp` descriptor generator
 * (for system Avahi / Android NsdManager / Bonjour — NEVER links Apple
 * APSL-2.0 mDNSResponder or dns_sd).
 */

#ifndef LUME_MIRACAST_MICE_H
#define LUME_MIRACAST_MICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_MICE_DEFAULT_PORT        7250u
#define LUME_MICE_VERSION_1           1u
#define LUME_MICE_HEADER_SIZE         4u
#define LUME_MICE_TLV_HEADER_SIZE     3u
#define LUME_MICE_MAX_MSG_SIZE        4096u
#define LUME_MICE_MAX_TLVS            16u
#define LUME_MICE_FRIENDLY_NAME_MAX   128u
#define LUME_MICE_SOURCE_ID_MAX       64u
#define LUME_MICE_SECURITY_TOKEN_MAX  (LUME_MICE_MAX_MSG_SIZE - 26u)
#define LUME_MICE_PIN_HASH_BYTES      32u /* SHA-256 digest */
#define LUME_MICE_PIN_NONCE_BYTES     16u /* Challenge nonce */

/* Public [MS-MICE] Section 2.2.1 Command IDs. */
typedef enum LumeMiceCommand {
    LUME_MICE_CMD_SOURCE_READY       = 0x01u,
    LUME_MICE_CMD_STOP_PROJECTION    = 0x02u,
    LUME_MICE_CMD_SECURITY_HANDSHAKE = 0x03u,
    LUME_MICE_CMD_SESSION_REQUEST    = 0x04u,
    LUME_MICE_CMD_PIN_CHALLENGE      = 0x05u,
    LUME_MICE_CMD_PIN_RESPONSE       = 0x06u
} LumeMiceCommand;

/*
 * Public [MS-MICE] Section 2.2.7 TLV Types (0x01 is reserved/unused per spec):
 *   0x00: Friendly Name (UTF-16LE string)
 *   0x02: RTSP Port (uint16 BE)
 *   0x03: Source ID (1..64 bytes, typically 16-byte GUID)
 *   0x04: Security Token (DTLS payload within the bounded MICE frame)
 *   0x05: Security Options (bitfield in byte 0, optional reserved bytes)
 *   0x06: PIN Challenge / Response payload (16-byte nonce or 32-byte SHA-256 hash)
 *   0x07: PIN Response Reason (1-byte status code)
 */
typedef enum LumeMiceTlvTag {
    LUME_MICE_TLV_FRIENDLY_NAME       = 0x00u,
    LUME_MICE_TLV_RESERVED_01         = 0x01u,
    LUME_MICE_TLV_RTSP_PORT           = 0x02u,
    LUME_MICE_TLV_SOURCE_ID           = 0x03u,
    LUME_MICE_TLV_SECURITY_TOKEN      = 0x04u,
    LUME_MICE_TLV_SECURITY_OPTIONS    = 0x05u,
    LUME_MICE_TLV_PIN_CHALLENGE       = 0x06u,
    LUME_MICE_TLV_PIN_RESPONSE_REASON = 0x07u
} LumeMiceTlvTag;

/* Security Options bitfield flags (TLV 0x05). */
#define LUME_MICE_SEC_OPT_SINK_SUPPORTS_DTLS (1u << 0)
#define LUME_MICE_SEC_OPT_PIN_REQUIRED       (1u << 1)

/* PIN Response Reason codes (TLV 0x07). */
#define LUME_MICE_PIN_REASON_OK              0x00u
#define LUME_MICE_PIN_REASON_REJECTED        0x01u
#define LUME_MICE_PIN_REASON_TIMEOUT         0x02u

typedef struct LumeMiceTlv {
    uint8_t tag;
    uint16_t length;
    const uint8_t *value; /* Borrowed view into input packet buffer */
} LumeMiceTlv;

typedef struct LumeMiceMessage {
    uint16_t total_size;
    uint8_t version;
    uint8_t command;

    bool has_friendly_name;
    char friendly_name_utf8[LUME_MICE_FRIENDLY_NAME_MAX + 1u];

    bool has_rtsp_port;
    uint16_t rtsp_port;

    bool has_source_id;
    uint8_t source_id[LUME_MICE_SOURCE_ID_MAX];
    size_t source_id_len;

    bool has_security_token;
    uint8_t security_token[LUME_MICE_SECURITY_TOKEN_MAX];
    size_t security_token_len;

    bool has_security_options;
    uint8_t security_options;

    bool has_pin_challenge;
    uint8_t pin_challenge[LUME_MICE_PIN_HASH_BYTES];
    size_t pin_challenge_len; /* LUME_MICE_PIN_NONCE_BYTES (16) or LUME_MICE_PIN_HASH_BYTES (32) */

    bool has_pin_response_reason;
    uint8_t pin_response_reason;

    size_t raw_tlv_count;
    LumeMiceTlv raw_tlvs[LUME_MICE_MAX_TLVS];
} LumeMiceMessage;

typedef struct LumeMiceSessionResult {
    bool pin_verified; /* True ONLY when real PIN_CHALLENGE -> PIN_RESPONSE SHA-256 verified! */
    char friendly_name_utf8[LUME_MICE_FRIENDLY_NAME_MAX + 1u];
    char peer_id[129]; /* Guaranteed <= 128 chars + NUL */
    uint16_t rtsp_port;
    bool has_source_id;
    uint8_t source_id[LUME_MICE_SOURCE_ID_MAX];
    size_t source_id_len;
} LumeMiceSessionResult;

/* Peeks the 4-byte [MS-MICE] header to validate version/command/size before reading the full frame.
 * Returns 0 and sets *out_total_size on valid header, -EAGAIN if buf_len < 4, or -EBADMSG/-EMSGSIZE. */
int lume_mice_peek_header(const uint8_t *buf, size_t buf_len, uint16_t *out_total_size);

/* Strictly parses one complete [MS-MICE] frame (requires buf_len == declared header size).
 * Rejects integer overflow, truncation, trailing bytes, unknown commands, reserved TLV 0x01,
 * duplicate known TLVs, invalid UTF-16LE / control chars, zero RTSP ports, and invalid lengths. */
int lume_mice_parse_message(const uint8_t *buf, size_t buf_len, LumeMiceMessage *out);

/* Encodes a validated LumeMiceMessage into out[0..out_cap).
 * Encodes friendly_name_utf8 cleanly to UTF-16LE on the wire per [MS-MICE] Section 2.2.7.1. */
int lume_mice_build_message(const LumeMiceMessage *msg,
                            uint8_t *out,
                            size_t out_cap,
                            size_t *out_len);

/* Convenience helper: builds a STOP_PROJECTION message (command 0x02) with optional source_id. */
int lume_mice_build_stop_projection(const uint8_t *source_id,
                                    size_t source_id_len,
                                    uint8_t *out,
                                    size_t out_cap,
                                    size_t *out_len);

/* Legacy harness PIN helper. The --serve wire path uses [MS-MICE] DTLS and §3.1.5.6.1. */
/* Computes SHA-256("lume-mice-pin-v1:" || nonce || ":" || pin) with volatile context wipe. */
int lume_mice_compute_pin_hash(const uint8_t nonce[LUME_MICE_PIN_NONCE_BYTES],
                               const char *pin,
                               uint8_t out_hash[LUME_MICE_PIN_HASH_BYTES]);

/* Constant-time verification of a 32-byte PIN challenge response digest (volatile wipe). */
bool lume_mice_verify_pin_hash(const uint8_t nonce[LUME_MICE_PIN_NONCE_BYTES],
                               const char *expected_pin,
                               const uint8_t candidate_hash[LUME_MICE_PIN_HASH_BYTES]);

/* Formats a binary source_id (1..64 bytes) as a <= 128-char lowercase hex peer_id:
 *   - source_id_len <= 61: "mice-<hex>"
 *   - 62..64 bytes:        "mice-<sha256-hex>" (always fits 128-byte Contract 3 peer_id ceiling) */
int lume_mice_format_peer_id(const uint8_t *source_id,
                             size_t source_id_len,
                             char *out,
                             size_t out_cap);

/* Framed non-blocking-poll [MS-MICE] I/O with strict timeout & header-size bounds. */
int lume_mice_read_frame_fd(int fd,
                            uint8_t *buf,
                            size_t buf_cap,
                            size_t *out_len,
                            int timeout_ms);
int lume_mice_write_frame_fd(int fd,
                             const uint8_t *buf,
                             size_t len,
                             int timeout_ms);

/*
 * Executes one bounded-timeout [MS-MICE] Sink handshake on `client_fd`:
 *   - If `expected_pin != NULL && expected_pin[0] != '\0'`:
 *       Requires real PIN_CHALLENGE (fresh CSPRNG nonce) -> PIN_RESPONSE verified via
 *       lume_mice_verify_pin_hash() BEFORE accepting SOURCE_READY. Any unauthenticated
 *       SOURCE_READY or invalid PIN hash is rejected with -EACCES (sends STOP_PROJECTION
 *       with PIN_RESPONSE_REASON_REJECTED) — NEVER forges pin_verified or downgrades!
 *   - If `expected_pin == NULL || expected_pin[0] == '\0'`:
 *       Accepts open SOURCE_READY with out->pin_verified = false (honest auth_strength="none").
 */
int lume_mice_server_handle_conn(int client_fd,
                                 const char *expected_pin,
                                 int frame_timeout_ms,
                                 LumeMiceSessionResult *out);

/* ---- Clean-Room mDNS `_display._tcp` Service Descriptor Helper ---- */

typedef struct LumeMiceMdnsDescriptor {
    char instance_name[64];  /* Human-visible receiver name, e.g. "LumeWorkspace-Box" */
    char container_id[48];   /* RFC 4122 UUID string, e.g. "{00000000-0000-4000-8000-000000000001}" */
    uint16_t mice_port;      /* Default 7250 */
    uint16_t rtsp_port;      /* Default 7236 */
    bool pin_required;       /* Advertises auth=1 (PIN) vs auth=0 (open) */
} LumeMiceMdnsDescriptor;

/* Builds RFC 6763 length-prefixed DNS-SD TXT wire bytes for `_display._tcp`
 * (suitable for Avahi / Android NsdManager / Bonjour without linking mDNSResponder). */
int lume_mice_mdns_build_txt_wire(const LumeMiceMdnsDescriptor *desc,
                                  uint8_t *out,
                                  size_t out_cap,
                                  size_t *out_len);

/* Renders an Avahi `.service` XML descriptor for Linux boxes (strict XML escaping,
 * replace-wildcards="no"). */
int lume_mice_mdns_render_avahi_xml(const LumeMiceMdnsDescriptor *desc,
                                    char *out,
                                    size_t out_cap,
                                    size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* LUME_MIRACAST_MICE_H */
