/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * AirPlay D2 Same-Host Local Media Transport sender.
 *
 * Implements the exact wire protocol in rtc/include/lume_local_media_transport.h:
 *   - Linux/Android: AF_UNIX SOCK_SEQPACKET + sealed memfd_create() via SCM_RIGHTS
 *                    + SO_PEERCRED same-UID authentication.
 *   - macOS/BSD:     AF_UNIX SOCK_STREAM (64-byte LumeLocalMediaMsg framing) +
 *                    unlinked shm_open() via SCM_RIGHTS + getpeereid() same-UID check.
 *   - Per-slot 16-byte atomic seqlock header (odd=writing, even=committed) so
 *     bounded latest-GOP readers never observe torn frames.
 *   - Decoupled capture_ts_us (CLOCK_MONOTONIC) and media_pts_us (true media PTS).
 */

#ifndef LUME_AIRPLAY_LOCAL_TRANSPORT_H
#define LUME_AIRPLAY_LOCAL_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_AIRPLAY_LMT_MAGIC            0x4C4D5431u /* "LMT1" */
#define LUME_AIRPLAY_LMT_VERSION          1u
#define LUME_AIRPLAY_LMT_DEFAULT_SLOTS    8u
#define LUME_AIRPLAY_LMT_MIN_SLOTS        2u
#define LUME_AIRPLAY_LMT_MAX_SLOTS        16u
#define LUME_AIRPLAY_LMT_DEFAULT_SLOT_SZ  (1024u * 1024u) /* matches LUME_LAU1_MAX_PAYLOAD */
#define LUME_AIRPLAY_LMT_LIMIT_MAX_AU     (2u * 1024u * 1024u)
#define LUME_AIRPLAY_LMT_MAX_TOTAL_SHM    (16u * 1024u * 1024u)
#define LUME_AIRPLAY_LMT_SLOT_HDR_BYTES   16u
#define LUME_AIRPLAY_LMT_FLAG_KEY         (1u << 0)

#define LUME_AIRPLAY_LMT_CODEC_H264       1u /* matches LUME_CODEC_H264 */
#define LUME_AIRPLAY_LMT_CODEC_H265       2u /* matches LUME_CODEC_H265 */

typedef enum {
    LUME_AIRPLAY_LMT_MSG_HELLO       = 1,
    LUME_AIRPLAY_LMT_MSG_AUTH_RESULT = 2,
    LUME_AIRPLAY_LMT_MSG_AU          = 3,
    LUME_AIRPLAY_LMT_MSG_KEY_REQUEST = 4
} lume_airplay_lmt_msg_type_t;

typedef struct {
    uint64_t gen;
    uint32_t au_len;
    uint32_t reserved;
} lume_airplay_lmt_slot_hdr_t;

#ifdef __cplusplus
static_assert(sizeof(lume_airplay_lmt_slot_hdr_t) == LUME_AIRPLAY_LMT_SLOT_HDR_BYTES,
              "lume_airplay_lmt_slot_hdr_t layout");
#else
_Static_assert(sizeof(lume_airplay_lmt_slot_hdr_t) == LUME_AIRPLAY_LMT_SLOT_HDR_BYTES,
               "lume_airplay_lmt_slot_hdr_t layout");
#endif

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint32_t tile_id;
    uint32_t codec;
    uint32_t flags;
    uint32_t au_len;
    uint64_t seq;
    uint64_t capture_ts_us;
    uint64_t media_pts_us;
    uint64_t shm_offset;
    uint64_t expected_gen;
} lume_airplay_lmt_msg_t;

#ifdef __cplusplus
static_assert(sizeof(lume_airplay_lmt_msg_t) == 64u, "lume_airplay_lmt_msg_t layout");
#else
_Static_assert(sizeof(lume_airplay_lmt_msg_t) == 64u, "lume_airplay_lmt_msg_t layout");
#endif

typedef struct {
    int fd;
    int shm_fd;
    uint8_t *shm_map;
    size_t shm_size;
    char socket_path[512];
    uint32_t tile_id;
    uint32_t codec;
    uint32_t ring_slots;
    uint32_t slot_bytes;
    size_t slot_stride;
    uint32_t next_slot;
    uint64_t slot_gen[LUME_AIRPLAY_LMT_MAX_SLOTS];
} lume_airplay_lmt_sender_t;

/* Parses stdin command "MEDIA_SOCK <path>" (or "MEDIA_SOCK" / "-" to clear). */
bool lume_airplay_parse_media_sock_cmd(const char *line, char *out_path, size_t out_cap);

void lume_airplay_lmt_init(lume_airplay_lmt_sender_t *tx);

bool lume_airplay_lmt_is_connected(const lume_airplay_lmt_sender_t *tx);

/*
 * Connects to a LumeLocalMediaReceiver at socket_path, verifies peer UID and
 * AUTH_RESULT, allocates and registers a sealed memfd / unlinked shm ring via
 * HELLO + SCM_RIGHTS. Returns 0 on success or negative -errno on failure.
 */
int lume_airplay_lmt_connect(
    lume_airplay_lmt_sender_t *tx,
    const char *socket_path,
    uint32_t tile_id,
    uint32_t codec,
    uint32_t ring_slots,
    uint32_t slot_bytes
);

/*
 * Writes one Annex-B AU into the next bounded shm slot with atomic seqlock
 * transitions and sends LUME_AIRPLAY_LMT_MSG_AU with decoupled capture_ts_us
 * and media_pts_us. Returns 0 on success or negative -errno on failure.
 */
int lume_airplay_lmt_send_au(
    lume_airplay_lmt_sender_t *tx,
    uint64_t seq,
    uint64_t capture_ts_us,
    uint64_t media_pts_us,
    uint32_t codec,
    bool irap,
    const uint8_t *au,
    size_t len
);

/*
 * Non-blocking poll for a receiver KEY_REQUEST or peer disconnect.
 * Returns:
 *    1  -> KEY_REQUEST received (reason/attempt written if non-NULL)
 *    0  -> connection healthy, no incoming message
 *   <0  -> peer closed or error (-EPIPE, -EBADMSG, etc.)
 */
int lume_airplay_lmt_poll_incoming(
    lume_airplay_lmt_sender_t *tx,
    uint32_t *out_reason,
    uint32_t *out_attempt
);

void lume_airplay_lmt_close(lume_airplay_lmt_sender_t *tx);

#ifdef __cplusplus
}
#endif

#endif /* LUME_AIRPLAY_LOCAL_TRANSPORT_H */
