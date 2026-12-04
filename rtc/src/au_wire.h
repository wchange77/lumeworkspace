/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_AU_WIRE_H
#define LUME_AU_WIRE_H
#include <sys/socket.h>

#include "lume_au_receiver.h"

#define KEY_REQUEST_BYTES (LUME_AU_HEADER_BYTES + 8u)
#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0 /* macOS: SO_NOSIGPIPE on the socket instead */
#endif

void lume_au_key_request_encode(const LumeAuKeyRequest* request, uint8_t out[KEY_REQUEST_BYTES]);

typedef int (*LumeAuCodecFn)(void* ctx, uint32_t codec);
void lume_au_receiver_set_codec_cb(LumeAuReceiver* rx, LumeAuCodecFn cb, void* ctx);

#endif
