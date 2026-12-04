/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Clean-room C11 implementation of Microsoft's public [MS-MICE]
 * (Miracast over Infrastructure Connection Establishment Protocol) framing,
 * TLV parser/builder, SHA-256 PIN challenge-response, and mDNS `_display._tcp`
 * descriptor generator (for system Avahi / Android NsdManager / Bonjour —
 * NEVER links Apple APSL-2.0 mDNSResponder or dns_sd).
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
#define LUME_MICE_SECURITY_TOKEN_MAX  1024u
#define LUME_MICE_PIN_HASH_BYTES      32u /* SHA-256 */
#define LUME_MICE_PIN_NONCE_BYTES     16u

/* Public [MS-MICE] Section 2.2.1 Command IDs. */
typedef enum LumeMiceCommand {
    LUME_MICE_CMD_SOURCE_READY       = 0x01u,
    LUME_MICE_CMD_STOP_PROJECTION    = 0x02u,
    LUME_MICE_CMD_SECURITY_HANDSHAKE = 0x03u,
    LUME_MICE_CMD_SESSION_REQUEST    = 0x04u,
    LUME_MICE_CMD_PIN_CHALLENGE      = 0x05u,
    LUME_MICE_CMD_PIN_RESPONSE       = 0x06u
} LumeMiceCommand;

/* Public [MS-MICE] Section 2.2.3 TLV Types. */
typedef enum LumeMiceTlvTag {
    LUME_MICE_TLV_FRIENDLY_NAME  = 0x00u, /* UTF-16LE string */
    LUME_MICE_TLV_RTSP_PORT      = 0x01u, /* uint16 BE */
    LUME_MICE_TLV_SOURCE_ID      = 0x02u, /* 1..64 bytes (typically 16-byte GUID) */
    LUME_MICE_TLV_SECURITY_TOKEN = 0x03u, /* 1..1024 bytes */
    LUME_MICE_TLV_PIN_HASH       = 0x05u  /* 32-byte SHA-256 PIN challenge/response digest */
} LumeMiceTlvTag;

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

    bool has_pin_hash;
    uint8_t pin_hash[LUME_MICE_PIN_HASH_BYTES];

    size_t raw_tlv_count;
    LumeMiceTlv raw_tlvs[LUME_MICE_MAX_TLVS];
} LumeMiceMessage;

/* Peeks the 4-byte [MS-MICE] header to validate version/command/size before reading the full TCP frame.
 * Returns 0 and sets *out_total_size on valid header, -EAGAIN if buf_len < 4, or -EBADMSG/-EMSGSIZE. */
int lume_mice_peek_header(const uint8_t *buf, size_t buf_len, uint16_t *out_total_size);

/* Strictly parses one complete [MS-MICE] frame (requires buf_len == declared header size).
 * Rejects integer overflow, truncation, trailing bytes, unknown commands, duplicate known TLVs,
 * invalid UTF-16LE / control characters, zero RTSP ports, and invalid PIN hash lengths. */
int lume_mice_parse_message(const uint8_t *buf, size_t buf_len, LumeMiceMessage *out);

/* Encodes a validated LumeMiceMessage into out[0..out_cap).
 * Encodes friendly_name_utf8 cleanly to UTF-16LE on the wire per [MS-MICE] Section 2.2.3.1.
 * Returns 0 on success and writes total frame length to *out_len, or -errno. */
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

/* Computes SHA-256("lume-mice-pin-v1:" || nonce || ":" || pin) for PIN challenge-response. */
int lume_mice_compute_pin_hash(const uint8_t nonce[LUME_MICE_PIN_NONCE_BYTES],
                               const char *pin,
                               uint8_t out_hash[LUME_MICE_PIN_HASH_BYTES]);

/* Constant-time verification of a 32-byte PIN challenge response digest. */
bool lume_mice_verify_pin_hash(const uint8_t nonce[LUME_MICE_PIN_NONCE_BYTES],
                               const char *expected_pin,
                               const uint8_t candidate_hash[LUME_MICE_PIN_HASH_BYTES]);

/* Formats a binary source_id (up to 64 bytes) as lowercase hex peer_id ("mice-<hex>"). */
int lume_mice_format_peer_id(const uint8_t *source_id,
                             size_t source_id_len,
                             char *out,
                             size_t out_cap);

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

/* Renders an Avahi `.service` XML descriptor for Linux boxes (strict XML escaping). */
int lume_mice_mdns_render_avahi_xml(const LumeMiceMdnsDescriptor *desc,
                                    char *out,
                                    size_t out_cap,
                                    size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* LUME_MIRACAST_MICE_H */
