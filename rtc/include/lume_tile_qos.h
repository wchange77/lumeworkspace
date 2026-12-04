/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Per-tile receive QoS controller (ADR-001 A3), portable C11.
 *
 * Consumes the Contract 3 `tile.qos` visibility (focus | peripheral | hidden)
 * and the decode events of one tile, and says what to do:
 *
 *   - hidden: no decode work (every AU is refused), pause the FrameIngress
 *     pool, never ask for key frames;
 *   - hidden -> focus | peripheral: resume the pool, request an IDR at once,
 *     then refuse non-IRAP AUs until a clean IRAP arrives;
 *   - seq gap or decoder error while visible: same gate + IDR request;
 *   - frames decoded from AUs before the gate reopened are never shown, so no
 *     corrupt ("green") frame and no black frame reaches the renderer;
 *   - IDR retries use the fast interval for the first three attempts, then
 *     the slow interval. Paced tiles also enforce a minimum dispatch interval.
 *
 * Dwell/hysteresis between tiers is applied upstream by `scene` (ADR-002), so
 * directives are taken as they come. focus <-> peripheral needs no gate: the
 * sender changes resolution with an IDR of its own.
 *
 * Pure state machine: no threads, no I/O, no allocation, caller-supplied
 * monotonic clock. Not thread-safe; the owner serializes calls. Used by the
 * Linux decode worker and by the in-process decode ingress (Android).
 */

#ifndef LUME_TILE_QOS_H
#define LUME_TILE_QOS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_QOS_IDR_RETRY_MS 60u
#define LUME_QOS_IDR_PACED_RETRY_MS 45u
#define LUME_QOS_IDR_FAST_ATTEMPTS 3u
#define LUME_QOS_IDR_SLOW_RETRY_MS 1000u
#define LUME_QOS_RESUME_BUDGET_US 150000u /* hidden -> first frame (ADR-001 A3) */

/* Contract 3 tile.qos "visibility". */
typedef enum LumeTileVisibility {
    LUME_TILE_HIDDEN = 0,
    LUME_TILE_PERIPHERAL = 1,
    LUME_TILE_FOCUS = 2
} LumeTileVisibility;

typedef enum LumeQosIdrReason {
    LUME_QOS_IDR_START = 1,       /* decoder (re)started */
    LUME_QOS_IDR_RESUME = 2,      /* hidden -> visible */
    LUME_QOS_IDR_GAP = 3,         /* an AU was lost */
    LUME_QOS_IDR_DECODE_ERROR = 4 /* the decoder rejected an AU or a frame */
} LumeQosIdrReason;

typedef enum LumeQosAuVerdict {
    LUME_QOS_AU_DECODE = 0,        /* hand it to the decoder */
    LUME_QOS_AU_HIDDEN = 1,        /* tile hidden: no decode work */
    LUME_QOS_AU_GATED = 2,         /* waiting for an IRAP after loss/resume/error */
    LUME_QOS_AU_STALE = 3,         /* repeated or backwards seq */
    LUME_QOS_AU_BUDGET_DROPPED = 4 /* peripheral non-ref AU dropped by pixel/s budget */
} LumeQosAuVerdict;

/* What the caller must do after a call; all-zero means nothing. */
typedef struct LumeQosActions {
    uint32_t idr_reason;  /* LumeQosIdrReason; != 0: send a key-frame request now */
    uint32_t idr_attempt; /* 1-based attempt within this outage */
    bool pause_pool;      /* entering hidden: lume_frame_pool_pause() */
    bool resume_pool;     /* leaving hidden: lume_frame_pool_resume() */
} LumeQosActions;

typedef struct LumeTileQosStats {
    uint64_t aus_decoded;  /* handed to the decoder */
    uint64_t aus_hidden;   /* refused while hidden (no decode work) */
    uint64_t aus_gated;    /* refused while waiting for an IRAP */
    uint64_t aus_stale;    /* repeated or backwards seq */
    uint64_t frames_shown; /* passed to the pool */
    uint64_t frames_dropped; /* decoded but stale (pre-gate) or hidden */
    uint64_t idr_requests;
    uint64_t decode_errors;
    uint32_t resumes;             /* hidden -> visible transitions that showed a frame */
    uint32_t resumes_abandoned;   /* hidden again before the first frame */
    uint32_t resumes_over_budget; /* first frame later than LUME_QOS_RESUME_BUDGET_US */
    uint64_t resume_last_us;
    uint64_t resume_max_us;
    uint64_t resume_sum_us;
    uint64_t aus_budget_dropped; /* peripheral non-ref AUs dropped to satisfy pixel/s budget */
} LumeTileQosStats;

/* Fields are private; the struct is public so owners can embed it. */
typedef struct LumeTileQos {
    LumeTileVisibility vis;
    bool gate;            /* refuse AUs until the next IRAP */
    bool have_expect;
    uint64_t expect_seq;  /* next seq in a gap-free stream */
    uint64_t min_out_seq; /* frames from earlier AUs are stale */
    uint32_t idr_reason;
    uint32_t idr_attempt; /* 0 until the first request in this outage */
    uint64_t idr_deadline_us;
    uint32_t idr_min_interval_us;
    uint64_t idr_earliest_us;
    bool resume_pending;
    uint64_t resume_t0_us;
    LumeTileQosStats st;
} LumeTileQos;

/* Starts the tile. Visible: gate closed, IDR request (START). Hidden: pause. */
LumeQosActions lume_tile_qos_init(LumeTileQos* q, LumeTileVisibility initial, uint64_t now_us);

/* With a nonzero interval, all feedback goes through poll(), including the
 * first request. A closed gate is armed only while an IRAP is needed. */
LumeQosActions lume_tile_qos_init_paced(LumeTileQos* q, LumeTileVisibility initial, uint64_t now_us,
                                        uint32_t min_interval_us);

/* Applies a Contract 3 visibility directive. */
LumeQosActions lume_tile_qos_set_visibility(LumeTileQos* q, LumeTileVisibility v, uint64_t now_us);

/* An access unit arrived; is_irap from lume_annexb_is_key(). */
LumeQosAuVerdict lume_tile_qos_on_au(LumeTileQos* q, uint64_t seq, bool is_irap, uint64_t now_us,
                                     LumeQosActions* act);

/* The decoder rejected an AU or reported a corrupt frame. */
LumeQosActions lume_tile_qos_on_decode_error(LumeTileQos* q, uint64_t now_us);

/* A decoded frame (seq of its AU) is ready: may it be shown? No side effects.
 * Hold the same lock from this check until the frame is handed over (pool
 * submit / send), so a visibility change cannot slip in between. */
bool lume_tile_qos_frame_wanted(const LumeTileQos* q, uint64_t seq);

/* Every decoded frame ends here once: shown = the renderer side accepted it
 * (pool submit OK / frame sent). The first frame shown after a resume records
 * the resume latency; a frame that was dropped or refused does not. */
void lume_tile_qos_frame_done(LumeTileQos* q, bool shown, uint64_t now_us);

/* IDR retry timer: call at or after lume_tile_qos_deadline_us(). */
LumeQosActions lume_tile_qos_poll(LumeTileQos* q, uint64_t now_us);

/* Records an intentionally dropped peripheral non-reference AU so expect_seq
 * advances without opening a false gap gate. */
void lume_tile_qos_note_nonref_dropped(LumeTileQos* q, uint64_t seq);

/* Opens the gate for shadow-GOP fast catch-up: intermediate frames with
 * seq < target_seq are suppressed from output while target_seq and later
 * frames are delivered to the pool. */
void lume_tile_qos_begin_shadow_catchup(LumeTileQos* q, uint64_t target_seq);

/* Next time lume_tile_qos_poll() has work, or UINT64_MAX. */
uint64_t lume_tile_qos_deadline_us(const LumeTileQos* q);

/* "focus" | "peripheral" | "hidden" -> enum; false for anything else. */
bool lume_tile_visibility_parse(const char* s, LumeTileVisibility* out);

#ifdef __cplusplus
}
#endif

#endif /* LUME_TILE_QOS_H */
