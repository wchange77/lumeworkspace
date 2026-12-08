/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_LINUX_SESSION_H
#define LUME_LINUX_SESSION_H

#include "lume_au_receiver.h"
#include "lume_frame_ingress.h"
#include "lume_tile_qos.h"

typedef struct LinuxMedia LinuxMedia;
typedef struct LinuxDecoder LinuxDecoder;

typedef int (*LinuxDecoderPushFn)(LinuxDecoder *decoder, const uint8_t *au, size_t len, uint64_t capture_us);
typedef int (*LinuxDecoderNextFn)(LinuxDecoder *decoder, LumeFrameDescriptor *out);

LinuxDecoder *linux_decoder_open(int target, const char *node, uint32_t codec);
void linux_decoder_close(LinuxDecoder *decoder);
void linux_decoder_reset(LinuxDecoder *decoder);
int linux_decoder_push(LinuxDecoder *decoder, const uint8_t *au, size_t len, uint64_t capture_us);
int linux_decoder_next(LinuxDecoder *decoder, LumeFrameDescriptor *out);
int linux_decoder_feed(LinuxDecoder *decoder, LinuxDecoderPushFn push, LinuxDecoderNextFn next,
                       uint32_t tile, LumeFramePool *pool, LumeTileQos *qos,
                       const uint8_t *au, size_t len, uint64_t capture_us, uint64_t now_us);

uint64_t linux_box_clock_ns(void);

#endif
