/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Upstream Genymobile/scrcpy v3.x stream demuxer and direct LAU1 TCP
 * encapsulation bridge compatible with rtc/include/lume_au_receiver.h and
 * box/airplay/lau1_frame.h.
 */

#ifndef LUME_SCRCPY_PROTOCOL_H
#define LUME_SCRCPY_PROTOCOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Upstream scrcpy-server v3.x wire constants ---- */

#define LUME_SCRCPY_DEVICE_NAME_SIZE 64u
#define LUME_SCRCPY_VIDEO_META_SIZE 12u
#define LUME_SCRCPY_AUDIO_META_SIZE 4u
#define LUME_SCRCPY_PACKET_HEADER_SIZE 12u

/* Matches LUME_AU_DEFAULT_MAX_AU in rtc/include/lume_au_receiver.h (1 MiB). */
#define LUME_SCRCPY_MAX_PACKET_SIZE (1024u * 1024u)
/* Bounded parameter-set cache (SPS/PPS/VPS) prepended to IRAP/KEY_FRAME AUs. */
#define LUME_SCRCPY_MAX_CONFIG_SIZE (64u * 1024u)

#define LUME_SCRCPY_MAX_VIDEO_DIM 16384u

/* Video codec IDs (big-endian 4-byte ASCII / FourCC from scrcpy-server v3.x). */
#define LUME_SCRCPY_CODEC_H264 0x68323634u /* "h264" */
#define LUME_SCRCPY_CODEC_H265 0x68323635u /* "h265" */
#define LUME_SCRCPY_CODEC_AV1  0x00617631u /* "\0av1" */

/* Audio codec IDs (big-endian 4-byte IDs from scrcpy-server v3.x). */
#define LUME_SCRCPY_AUDIO_DISABLED 0x00000000u
#define LUME_SCRCPY_AUDIO_ERROR    0x00000001u
#define LUME_SCRCPY_AUDIO_OPUS     0x6f707573u /* "opus" */
#define LUME_SCRCPY_AUDIO_AAC      0x00616163u /* "\0aac" */
#define LUME_SCRCPY_AUDIO_FLAC     0x666c6163u /* "flac" */
#define LUME_SCRCPY_AUDIO_RAW      0x00726177u /* "\0raw" */

/* Frame packet header pts_and_flags bit layout (big-endian u64). */
#define LUME_SCRCPY_PACKET_FLAG_CONFIG    (UINT64_C(1) << 63)
#define LUME_SCRCPY_PACKET_FLAG_KEY_FRAME (UINT64_C(1) << 62)
#define LUME_SCRCPY_PACKET_PTS_MASK       (LUME_SCRCPY_PACKET_FLAG_KEY_FRAME - UINT64_C(1))

/* ---- LAU1 wire constants (must match rtc/include/lume_au_receiver.h) ---- */

#define LUME_SCRCPY_LAU1_MAGIC 0x4C415531u /* "LAU1" */
#define LUME_SCRCPY_LAU1_VERSION 1u
#define LUME_SCRCPY_LAU1_HEADER_SIZE 44u
#define LUME_SCRCPY_LAU1_KEY_REQUEST_SIZE 52u /* 44-byte header + 8-byte payload */

#define LUME_SCRCPY_LAU1_TYPE_AU 1u
#define LUME_SCRCPY_LAU1_TYPE_KEY_REQUEST 2u

#define LUME_SCRCPY_LAU1_CODEC_H264 1u
#define LUME_SCRCPY_LAU1_CODEC_H265 2u
#define LUME_SCRCPY_LAU1_FLAG_IRAP 0x01u

typedef struct LumeScrcpyVideoMeta {
    uint32_t codec_id;
    uint32_t width;
    uint32_t height;
} LumeScrcpyVideoMeta;

typedef struct LumeScrcpyAudioMeta {
    uint32_t codec_id;
} LumeScrcpyAudioMeta;

typedef struct LumeScrcpyPacketHeader {
    uint64_t pts_us;
    uint32_t packet_size;
    bool is_config;
    bool is_key_frame;
} LumeScrcpyPacketHeader;

typedef struct LumeScrcpyLau1KeyRequest {
    uint32_t tile_id;
    uint32_t stream_id;
    uint64_t last_seq;
    uint32_t reason;
    uint32_t attempt;
} LumeScrcpyLau1KeyRequest;

typedef struct LumeScrcpyLau1Bridge {
    uint32_t tile_id;
    uint32_t stream_id;
    uint8_t lau1_codec; /* LUME_SCRCPY_LAU1_CODEC_H264 or _H265 */
    uint64_t next_seq;  /* Monotonic AU sequence starting at 1 */
    uint8_t config_buf[LUME_SCRCPY_MAX_CONFIG_SIZE];
    size_t config_len;
    uint64_t config_packets;
    uint64_t frames_sent;
    uint64_t keyframes_sent;
    uint64_t key_requests_rx;
    uint64_t dropped_oversize;
    uint8_t key_req_rx[LUME_SCRCPY_LAU1_KEY_REQUEST_SIZE];
    size_t key_req_rx_used;
} LumeScrcpyLau1Bridge;

/* ---- scrcpy-server v3.x pure parsing / encoding ---- */

int lume_scrcpy_parse_device_meta(const uint8_t buf[LUME_SCRCPY_DEVICE_NAME_SIZE],
                                  char out_name[LUME_SCRCPY_DEVICE_NAME_SIZE + 1u]);

int lume_scrcpy_parse_video_meta(const uint8_t buf[LUME_SCRCPY_VIDEO_META_SIZE],
                                 LumeScrcpyVideoMeta *out);

int lume_scrcpy_parse_audio_meta(const uint8_t buf[LUME_SCRCPY_AUDIO_META_SIZE],
                                 LumeScrcpyAudioMeta *out);

int lume_scrcpy_parse_packet_header(const uint8_t buf[LUME_SCRCPY_PACKET_HEADER_SIZE],
                                    LumeScrcpyPacketHeader *out);

int lume_scrcpy_encode_packet_header(const LumeScrcpyPacketHeader *hdr,
                                     uint8_t out[LUME_SCRCPY_PACKET_HEADER_SIZE]);

/* Maps scrcpy codec_id to LAU1 codec byte (1=H264, 2=H265), or 0 if unsupported by LAU1. */
uint8_t lume_scrcpy_codec_to_lau1(uint32_t scrcpy_codec_id);

/* ---- Socket stream readers (blocking with EINTR retry) ---- */

int lume_scrcpy_read_exact(int fd, uint8_t *buf, size_t len);
int lume_scrcpy_write_exact(int fd, const uint8_t *buf, size_t len);

/* Forward-tunnel handshake helpers. */
int lume_scrcpy_read_dummy_byte(int fd);
int lume_scrcpy_read_device_meta(int fd, char out_name[LUME_SCRCPY_DEVICE_NAME_SIZE + 1u]);
int lume_scrcpy_read_video_meta(int fd, LumeScrcpyVideoMeta *out);
int lume_scrcpy_read_audio_meta(int fd, LumeScrcpyAudioMeta *out);

/* Reads one bounded scrcpy packet header + payload into payload_buf[0..payload_cap). */
int lume_scrcpy_read_packet(int fd,
                            LumeScrcpyPacketHeader *hdr_out,
                            uint8_t *payload_buf,
                            size_t payload_cap);

/* ---- Direct LAU1 bridge into rtc/ ---- */

int lume_scrcpy_lau1_bridge_init(LumeScrcpyLau1Bridge *bridge,
                                 uint32_t tile_id,
                                 uint32_t stream_id,
                                 uint32_t scrcpy_codec_id);

/* Builds a 44-byte big-endian LAU1 TCP AU header. Returns 0 or -EINVAL. */
int lume_scrcpy_lau1_build_header(uint8_t out[LUME_SCRCPY_LAU1_HEADER_SIZE],
                                  uint32_t tile_id,
                                  uint32_t stream_id,
                                  uint64_t seq,
                                  uint64_t capture_ts_us,
                                  uint8_t lau1_codec,
                                  uint8_t flags,
                                  uint32_t au_len);

/* Feeds one scrcpy video packet into the bridge and serializes a complete LAU1
 * TCP frame (44-byte header + [cached CONFIG on KEY_FRAME/IRAP] + payload) into
 * out_buf.
 *
 * Returns:
 *   1 -> LAU1 frame written to out_buf (*out_len_ptr bytes)
 *   0 -> CONFIG packet cached (no AU emitted yet; *out_len_ptr = 0)
 *  <0 -> -EINVAL, -EMSGSIZE, -ENOBUFS
 */
int lume_scrcpy_lau1_bridge_frame(LumeScrcpyLau1Bridge *bridge,
                                  const LumeScrcpyPacketHeader *pkt,
                                  const uint8_t *payload,
                                  uint8_t *out_buf,
                                  size_t out_cap,
                                  size_t *out_len_ptr);

/* Feeds one scrcpy video packet directly onto a connected LAU1 TCP socket without
 * heap allocation. Returns 1 if an AU was sent, 0 if CONFIG was cached, or -errno. */
int lume_scrcpy_lau1_bridge_send_tcp(LumeScrcpyLau1Bridge *bridge,
                                     int lau1_fd,
                                     const LumeScrcpyPacketHeader *pkt,
                                     const uint8_t *payload);

/* Parses a 52-byte LAU1 LUME_AU_PKT_KEY_REQUEST packet from rtc/. Returns 0 or -EBADMSG. */
int lume_scrcpy_lau1_parse_key_request(const uint8_t *buf,
                                       size_t len,
                                       LumeScrcpyLau1KeyRequest *out);

/* Non-blocking check/read of a 52-byte LAU1 key-frame request on the same TCP socket.
 * Returns 1 if a key request was read, 0 if no data is pending, or -errno on error/EOF. */
int lume_scrcpy_lau1_try_read_key_request(LumeScrcpyLau1Bridge *bridge,
                                          int lau1_fd,
                                          LumeScrcpyLau1KeyRequest *out);

#ifdef __cplusplus
}
#endif

#endif /* LUME_SCRCPY_PROTOCOL_H */
