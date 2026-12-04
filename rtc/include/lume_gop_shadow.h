/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Bounded 1-GOP shadow buffer for zero-install streams that ignore IDR_REQUEST.
 *
 * Retains the latest complete GOP starting from its most recent IRAP/IDR
 * (including cached SPS/PPS/VPS parameter sets when emitted separately),
 * strictly bounded to LUME_GOP_SHADOW_MAX_BYTES (4 MiB). When hidden, hardware
 * decode stops while incoming AUs keep the shadow GOP fresh; on hidden ->
 * visible, the ingress replays the shadow GOP in non-output fast-forward mode
 * and publishes only the up-to-date frame.
 */

#ifndef LUME_GOP_SHADOW_H
#define LUME_GOP_SHADOW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_GOP_SHADOW_MAX_BYTES (4u * 1024u * 1024u)
#define LUME_GOP_SHADOW_MAX_FRAMES 300u
#define LUME_GOP_SHADOW_MAX_PARAM_BYTES 4096u

typedef struct LumeGopShadow LumeGopShadow;

typedef struct LumeGopShadowFrame {
    uint64_t seq;
    uint64_t capture_ts_us;
    uint64_t media_pts_us;
    size_t offset;
    size_t len;
    bool is_key;
} LumeGopShadowFrame;

typedef struct LumeGopShadowSnapshot {
    uint8_t* data;
    LumeGopShadowFrame* frames;
    uint32_t count;
    uint64_t target_seq;
} LumeGopShadowSnapshot;

typedef struct LumeGopShadowStats {
    uint32_t frame_count;
    size_t bytes_used;
    size_t max_bytes;
    uint64_t gops_started;
    uint64_t gops_overwritten;
    uint64_t gops_overflow_dropped;
    uint64_t frames_recorded;
    uint64_t frames_dropped_overflow;
    uint64_t frames_dropped_no_idr;
    uint64_t frames_dropped_gap;
    uint64_t catchups_triggered;
    uint64_t catchup_frames_replayed;
} LumeGopShadowStats;

/* max_bytes == 0 uses LUME_GOP_SHADOW_MAX_BYTES (4 MiB); > 4 MiB returns -EINVAL. */
int lume_gop_shadow_create(size_t max_bytes, LumeGopShadow** out);
void lume_gop_shadow_destroy(LumeGopShadow* s);

/* Clears buffered GOP frames (keeps cached parameter sets and cumulative stats). */
void lume_gop_shadow_clear(LumeGopShadow* s);

/* Records one Annex-B AU. New IRAP/IDR overwrites any prior GOP; exceeding
 * max_bytes safely discards the current GOP and returns -ENOSPC without OOM. */
int lume_gop_shadow_push(LumeGopShadow* s, uint32_t codec, uint64_t seq,
                         uint64_t capture_ts_us, uint64_t media_pts_us,
                         const uint8_t* au, size_t len);

/* True when a complete GOP starting with an IRAP/IDR is ready for replay. */
bool lume_gop_shadow_has_gop(const LumeGopShadow* s);

/* Copies the current shadow GOP into an independent snapshot for replay.
 * Returns 0 on success, -ENOENT if no valid GOP is buffered, or -ENOMEM. */
int lume_gop_shadow_snapshot(LumeGopShadow* s, LumeGopShadowSnapshot* out);
void lume_gop_shadow_snapshot_free(LumeGopShadowSnapshot* snap);

void lume_gop_shadow_get_stats(const LumeGopShadow* s, LumeGopShadowStats* out);

#ifdef __cplusplus
}
#endif

#endif /* LUME_GOP_SHADOW_H */
