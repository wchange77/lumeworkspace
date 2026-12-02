/* SPDX-License-Identifier: GPL-3.0-only */
/* Fixed-bucket latency histogram: 10 us resolution up to 100 ms. */

#ifndef LUME_HIST_H
#define LUME_HIST_H

#include <stdint.h>

#define LUME_HIST_STEP_US 10u
#define LUME_HIST_N 10000u /* samples above 100 ms land in the last bucket */

typedef struct LumeHist {
    uint32_t bucket[LUME_HIST_N];
    uint64_t count;
    uint64_t sum_us;
    uint64_t max_us;
} LumeHist;

static inline void lume_hist_add(LumeHist* h, uint64_t us) {
    uint64_t i = us / LUME_HIST_STEP_US;
    if (i >= LUME_HIST_N) {
        i = LUME_HIST_N - 1u;
    }
    h->bucket[i]++;
    h->count++;
    h->sum_us += us;
    if (us > h->max_us) {
        h->max_us = us;
    }
}

/* Upper edge of the bucket holding percentile p (0..100), capped at the max
 * sample; 0 when empty. */
static inline uint64_t lume_hist_pct(const LumeHist* h, double p) {
    if (h->count == 0) {
        return 0;
    }
    uint64_t rank = (uint64_t)(p / 100.0 * (double)h->count + 0.5);
    if (rank < 1) {
        rank = 1;
    }
    if (rank > h->count) {
        rank = h->count;
    }
    uint64_t acc = 0;
    for (uint32_t i = 0; i < LUME_HIST_N; ++i) {
        acc += h->bucket[i];
        if (acc >= rank) {
            uint64_t edge = (uint64_t)(i + 1u) * LUME_HIST_STEP_US;
            return edge < h->max_us ? edge : h->max_us;
        }
    }
    return h->max_us;
}

#endif /* LUME_HIST_H */
