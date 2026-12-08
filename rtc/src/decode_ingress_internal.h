/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_DECODE_INGRESS_INTERNAL_H
#define LUME_DECODE_INGRESS_INTERNAL_H

#include "lume_decode_ingress.h"

#define LUME_INGRESS_IDR_MIN_US 40000u

/* Return now_us to dispatch, or a later time to retry the reservation. */
typedef uint64_t (*LumeIdrReserveFn)(void* ctx, uint64_t now_us);

/* Optional pixels/sec budget filter invoked for visible peripheral AUs.
 * Returns true to decode, false to drop a non-reference AU under budget pressure. */
typedef bool (*LumeAuBudgetFn)(void* ctx, uint32_t tile_id, uint32_t codec, const uint8_t* au,
                               size_t len, uint64_t now_us);

int lume_decode_ingress_create_paced(const LumeDecodeIngressConfig* cfg, LumeFramePool* pool,
                                     LumeIdrReserveFn reserve_idr, void* reserve_ctx, LumeDecodeIngress** out);

void lume_decode_ingress_set_budget_filter(LumeDecodeIngress* in, LumeAuBudgetFn filter, void* filter_ctx);

int lume_decode_ingress_change_visibility(LumeDecodeIngress* in, LumeTileVisibility v);

int lume_decode_ingress_set_codec(LumeDecodeIngress* in, uint32_t codec);

/* Signals quit without waiting on in-flight input or joining output_main,
 * allowing transport teardown to wake any bounded -EAGAIN retry immediately. */
void lume_decode_ingress_request_stop(LumeDecodeIngress* in);

#endif
