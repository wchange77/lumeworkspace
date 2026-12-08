/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_HUB_BUS_H
#define LUME_ML_HUB_BUS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Client side of the Hub's TileControlBus (Contract 3, NDJSON over an AF_UNIX stream socket,
 * Ed25519 device authentication). The adapter holds two authenticated connections: a control
 * connection (source.request, adapter.heartbeat; strictly request/ack) and, once connected, an
 * attach connection (source.attach, then the hub pushes tile.qos, source.ping, input.event,
 * source.reset / input.release_all and source.evict, each of which the adapter must ack). */

#define LUME_ML_HUB_DEVICE_ID "moonlight"
#define LUME_ML_HUB_KEY_BYTES 32u
#define LUME_ML_HUB_LINE_MAX 65536u /* same bound as the hub's MaxLineBytes */

/* ---- Device key: a file holding exactly the 32-byte Ed25519 seed ---- */

typedef struct LumeMlHubKey LumeMlHubKey;
/* -ENOENT missing, -ELOOP symlink (never followed), -EINVAL not a regular file of exactly 32 bytes,
 * -ENOMEM. The seed is wiped from memory once the key object is built. */
int lume_ml_hub_key_load(const char *path, LumeMlHubKey **out);
void lume_ml_hub_key_free(LumeMlHubKey *key);

/* ---- Bounded line reader (also used for the control fd) ---- */

typedef struct LumeMlLineBuf LumeMlLineBuf;
LumeMlLineBuf *lume_ml_linebuf_new(void);
void lume_ml_linebuf_free(LumeMlLineBuf *lb);
/* Returns the next complete line (without "\n" / "\r\n") in out, its length >= 0 (0 = blank line),
 * after doing at most one read(2) on fd (call it after poll says readable, or on a non-blocking fd;
 * fd < 0 only pops lines that are already buffered):
 *   -EAGAIN      no complete line yet
 *   -ECONNRESET  end of stream (a trailing partial line is discarded)
 *   -EMSGSIZE    a line longer than LUME_ML_HUB_LINE_MAX (or longer than out_cap-1): that line is
 *                skipped, reading may continue; hub connections close on it
 *   -errno       read failure */
int lume_ml_linebuf_next(LumeMlLineBuf *lb, int fd, char *out, size_t out_cap);

/* ---- Connections ---- */

typedef struct LumeMlHubConn LumeMlHubConn;

/* Dials sock_path and authenticates as LUME_ML_HUB_DEVICE_ID (auth.challenge, sign
 * "lume-bus-v1\n<device_id>\n<nonce>", auth.verify). timeout_ms bounds each round trip.
 * -ECONNREFUSED / -ENOENT / ... the hub is not there; -EACCES the hub rejected the key;
 * -EPROTO / -EBADMSG the hub did not speak the protocol; -ETIMEDOUT. */
int lume_ml_hub_connect(const char *sock_path, const LumeMlHubKey *key, int timeout_ms,
                        LumeMlHubConn **out);
void lume_ml_hub_close(LumeMlHubConn *c);
int lume_ml_hub_fd(const LumeMlHubConn *c);

/* Appends "\n" and writes the whole line. -ETIMEDOUT, -EPIPE, ... */
int lume_ml_hub_send(LumeMlHubConn *c, const char *json, int timeout_ms);
/* One line (see lume_ml_linebuf_next), waiting up to timeout_ms (0 = only what is already
 * readable; -ETIMEDOUT if no complete line). */
int lume_ml_hub_recv_line(LumeMlHubConn *c, char *out, size_t out_cap, int timeout_ms);
/* send + wait for the matching ack: 0 when {"type":"ack","ok":true}; -EACCES when the hub refused
 * (error_code copied into err_code_out, may be NULL); -EBADMSG for anything else; or an I/O error. */
int lume_ml_hub_request_ack(LumeMlHubConn *c, const char *json, int timeout_ms,
                            char *err_code_out, size_t err_code_cap);
/* Answers a hub command: {"v":1,"type":"ack","ok":true} or ok:false with an error_code. */
int lume_ml_hub_send_ack(LumeMlHubConn *c, bool ok, const char *error_code, int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* LUME_ML_HUB_BUS_H */
