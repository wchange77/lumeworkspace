/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_tile_qos.h"

#include <string.h>

static const LumeQosActions k_none = {0, 0, false, false};

static void request_idr(LumeTileQos* q, uint64_t now_us, LumeQosActions* act) {
    if (q->idr_attempt != UINT32_MAX) {
        q->idr_attempt++;
    }
    uint32_t fast_ms = q->idr_min_interval_us != 0 ? LUME_QOS_IDR_PACED_RETRY_MS : LUME_QOS_IDR_RETRY_MS;
    uint32_t wait_ms = q->idr_attempt < LUME_QOS_IDR_FAST_ATTEMPTS ? fast_ms : LUME_QOS_IDR_SLOW_RETRY_MS;
    q->idr_deadline_us = now_us + (uint64_t)wait_ms * 1000u;
    q->idr_earliest_us = now_us + q->idr_min_interval_us;
    if (q->idr_deadline_us < q->idr_earliest_us) {
        q->idr_deadline_us = q->idr_earliest_us;
    }
    q->st.idr_requests++;
    act->idr_reason = q->idr_reason;
    act->idr_attempt = q->idr_attempt;
}

/* Starts an IDR outage unless one is already being retried. Never while
 * hidden: a hidden tile sends nothing upstream. */
static void close_gate(LumeTileQos* q, uint32_t reason, uint64_t now_us, LumeQosActions* act) {
    if (q->vis == LUME_TILE_HIDDEN) {
        return;
    }
    q->gate = true;
    if (q->idr_reason == 0) {
        q->idr_reason = reason;
        q->idr_deadline_us = now_us > q->idr_earliest_us ? now_us : q->idr_earliest_us;
        if (q->idr_min_interval_us == 0) {
            request_idr(q, now_us, act);
        }
    }
}

static void enter_hidden(LumeTileQos* q, LumeQosActions* act) {
    if (q->resume_pending) {
        q->st.resumes_abandoned++;
        q->resume_pending = false;
    }
    q->vis = LUME_TILE_HIDDEN;
    q->gate = true;
    q->idr_reason = 0;
    q->idr_attempt = 0;
    q->min_out_seq = UINT64_MAX; /* nothing decoded before the pause may surface later */
    act->pause_pool = true;
}

LumeQosActions lume_tile_qos_init_paced(LumeTileQos* q, LumeTileVisibility initial, uint64_t now_us,
                                       uint32_t min_interval_us) {
    LumeQosActions act = k_none;
    memset(q, 0, sizeof *q);
    q->vis = LUME_TILE_PERIPHERAL;
    q->gate = true;
    q->idr_min_interval_us = min_interval_us;
    q->min_out_seq = UINT64_MAX;
    if (initial == LUME_TILE_HIDDEN) {
        enter_hidden(q, &act);
    } else {
        q->vis = initial;
        close_gate(q, LUME_QOS_IDR_START, now_us, &act); /* a fresh decoder needs an IDR */
    }
    return act;
}

LumeQosActions lume_tile_qos_init(LumeTileQos* q, LumeTileVisibility initial, uint64_t now_us) {
    return lume_tile_qos_init_paced(q, initial, now_us, 0);
}

LumeQosActions lume_tile_qos_set_visibility(LumeTileQos* q, LumeTileVisibility v, uint64_t now_us) {
    LumeQosActions act = k_none;
    if (v != LUME_TILE_HIDDEN && v != LUME_TILE_PERIPHERAL && v != LUME_TILE_FOCUS) {
        return act;
    }
    if (v == q->vis) {
        return act;
    }
    if (v == LUME_TILE_HIDDEN) {
        enter_hidden(q, &act);
    } else if (q->vis == LUME_TILE_HIDDEN) {
        q->vis = v;
        q->idr_attempt = 0;
        q->resume_pending = true;
        q->resume_t0_us = now_us;
        act.resume_pool = true;
        close_gate(q, LUME_QOS_IDR_RESUME, now_us, &act);
    } else {
        q->vis = v; /* focus <-> peripheral: the stream continues */
    }
    return act;
}

LumeQosAuVerdict lume_tile_qos_on_au(LumeTileQos* q, uint64_t seq, bool is_irap, uint64_t now_us,
                                     LumeQosActions* act) {
    *act = k_none;
    if (q->have_expect && seq < q->expect_seq) {
        /* seq is strictly increasing per tile; a repeat or a step back would
         * alias a frame still in flight and could pull min_out_seq back. */
        q->st.aus_stale++;
        return LUME_QOS_AU_STALE;
    }
    bool gap = q->have_expect && seq != q->expect_seq;
    q->expect_seq = seq + 1;
    q->have_expect = true;

    if (q->vis == LUME_TILE_HIDDEN) {
        q->st.aus_hidden++;
        return LUME_QOS_AU_HIDDEN;
    }
    if (gap && !is_irap) {
        close_gate(q, LUME_QOS_IDR_GAP, now_us, act); /* an IRAP right after the loss needs no request */
    }
    if (q->gate) {
        if (!is_irap) {
            q->st.aus_gated++;
            return LUME_QOS_AU_GATED;
        }
        q->gate = false;
        q->idr_reason = 0;
        q->idr_attempt = 0;
        q->min_out_seq = seq;
    }
    q->st.aus_decoded++;
    return LUME_QOS_AU_DECODE;
}

LumeQosActions lume_tile_qos_on_decode_error(LumeTileQos* q, uint64_t now_us) {
    LumeQosActions act = k_none;
    q->st.decode_errors++;
    close_gate(q, LUME_QOS_IDR_DECODE_ERROR, now_us, &act);
    /* Frames still in the decoder from before the next IRAP are suspect too. */
    if (q->gate) {
        q->min_out_seq = UINT64_MAX;
    }
    return act;
}

bool lume_tile_qos_frame_wanted(const LumeTileQos* q, uint64_t seq) {
    return q->vis != LUME_TILE_HIDDEN && seq >= q->min_out_seq;
}

void lume_tile_qos_frame_done(LumeTileQos* q, bool shown, uint64_t now_us) {
    if (!shown) {
        q->st.frames_dropped++;
        return;
    }
    q->st.frames_shown++;
    if (q->resume_pending) {
        uint64_t lat = now_us > q->resume_t0_us ? now_us - q->resume_t0_us : 0;
        q->resume_pending = false;
        q->st.resumes++;
        q->st.resume_last_us = lat;
        q->st.resume_sum_us += lat;
        if (lat > q->st.resume_max_us) {
            q->st.resume_max_us = lat;
        }
        if (lat > LUME_QOS_RESUME_BUDGET_US) {
            q->st.resumes_over_budget++;
        }
    }
}

uint64_t lume_tile_qos_deadline_us(const LumeTileQos* q) {
    return q->idr_reason != 0 ? q->idr_deadline_us : UINT64_MAX;
}

LumeQosActions lume_tile_qos_poll(LumeTileQos* q, uint64_t now_us) {
    LumeQosActions act = k_none;
    if (q->idr_reason != 0 && now_us >= q->idr_deadline_us) {
        request_idr(q, now_us, &act);
    }
    return act;
}

void lume_tile_qos_note_nonref_dropped(LumeTileQos* q, uint64_t seq) {
    if (q == NULL) {
        return;
    }
    if (!q->have_expect || seq == q->expect_seq) {
        q->expect_seq = seq + 1;
        q->have_expect = true;
    }
    q->st.aus_budget_dropped++;
}

void lume_tile_qos_begin_shadow_catchup(LumeTileQos* q, uint64_t target_seq) {
    if (q == NULL || q->vis == LUME_TILE_HIDDEN) {
        return;
    }
    q->gate = false;
    q->idr_reason = 0;
    q->idr_attempt = 0;
    q->min_out_seq = target_seq;
    if (!q->have_expect || q->expect_seq < target_seq + 1u) {
        q->expect_seq = target_seq + 1u;
        q->have_expect = true;
    }
}

bool lume_tile_visibility_parse(const char* s, LumeTileVisibility* out) {
    static const struct {
        const char* name;
        LumeTileVisibility v;
    } k_names[] = {{"focus", LUME_TILE_FOCUS}, {"peripheral", LUME_TILE_PERIPHERAL}, {"hidden", LUME_TILE_HIDDEN}};
    for (size_t i = 0; s != NULL && i < sizeof k_names / sizeof k_names[0]; ++i) {
        if (strcmp(s, k_names[i].name) == 0) {
            *out = k_names[i].v;
            return true;
        }
    }
    return false;
}
