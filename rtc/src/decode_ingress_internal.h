/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_DECODE_INGRESS_INTERNAL_H
#define LUME_DECODE_INGRESS_INTERNAL_H

#include "lume_decode_ingress.h"

#define LUME_INGRESS_IDR_MIN_US 40000u

/* Return now_us to dispatch, or a later time to retry the reservation. */
typedef uint64_t (*LumeIdrReserveFn)(void* ctx, uint64_t now_us);

int lume_decode_ingress_create_paced(const LumeDecodeIngressConfig* cfg, LumeFramePool* pool,
                                     LumeIdrReserveFn reserve_idr, void* reserve_ctx, LumeDecodeIngress** out);

int lume_decode_ingress_change_visibility(LumeDecodeIngress* in, LumeTileVisibility v);

int lume_decode_ingress_set_codec(LumeDecodeIngress* in, uint32_t codec);

#endif
