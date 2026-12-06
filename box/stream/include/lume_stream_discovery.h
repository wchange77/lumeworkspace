/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Stateless HUD Favorites parser (exact match with box/crates/hud/src/favorites.rs),
 * Avahi/DNS-SD LAN stream discovery (zero mDNSResponder/dns_sd), and merged
 * stateless stream catalog projection.
 */
#ifndef LUME_STREAM_DISCOVERY_H
#define LUME_STREAM_DISCOVERY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lume_stream_dlna.h"
#include "lume_stream_mediamtx.h"
#include "lume_stream_url.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_HUD_MAX_FAVORITES        32u
#define LUME_HUD_FAV_ID_MAX           32u
#define LUME_HUD_FAV_TITLE_MAX        64u  /* Unicode code points, matching favorites.rs */
#define LUME_HUD_FAV_TITLE_BYTES      256u /* Up to 64 4-byte UTF-8 code points */
#define LUME_DISCOVERY_MAX_ITEMS      64u

typedef struct LumeHudFavorite {
    char id[LUME_HUD_FAV_ID_MAX + 1u];
    char title[LUME_HUD_FAV_TITLE_BYTES + 1u];
    char url[LUME_STREAM_FAV_URL_MAX + 1u];
} LumeHudFavorite;

typedef enum LumeDiscoveredOrigin {
    LUME_ORIGIN_MEDIAMTX = 1,
    LUME_ORIGIN_AVAHI    = 2,
    LUME_ORIGIN_DLNA     = 3
} LumeDiscoveredOrigin;

typedef struct LumeDiscoveredStream {
    LumeDiscoveredOrigin origin;
    char id[65];
    char title[LUME_HUD_FAV_TITLE_BYTES + 1u];
    char url[LUME_STREAM_URL_MAX + 1u];
    char protocol[16];
    bool ready;
    bool is_favorite;
    char favorite_id[LUME_HUD_FAV_ID_MAX + 1u];
} LumeDiscoveredStream;

typedef struct LumeStreamCatalog {
    LumeHudFavorite favorites[LUME_HUD_MAX_FAVORITES];
    size_t favorite_count;
    LumeDiscoveredStream discovered[LUME_DISCOVERY_MAX_ITEMS];
    size_t discovered_count;
} LumeStreamCatalog;

const char *lume_discovered_origin_str(LumeDiscoveredOrigin origin);

/*
 * Stateless parser matching box/crates/hud/src/favorites.rs:
 *   [{"id":"fav-1","title":"...","url":"rtsp://..."}]
 * Enforces MAX_FAVORITES = 32, scheme whitelist (rtsp/rtmp/srt/http/https),
 * URL/ID deduplication, and title derivation.
 */
int lume_hud_parse_favorites_json(const char *json,
                                  size_t json_len,
                                  LumeHudFavorite *out_items,
                                  size_t max_items,
                                  size_t *out_count);

/*
 * Parses `avahi-browse -r -p -t` semicolon-delimited resolved records (`=...`)
 * for `_rtsp._tcp` / `_rtmp._tcp` / `_srt._udp` / `_http._tcp` without linking mDNSResponder.
 */
int lume_discovery_parse_avahi_parsable(const char *output,
                                        size_t output_len,
                                        LumeDiscoveredStream *out_items,
                                        size_t max_items,
                                        size_t *out_count);

/* Optionally runs `avahi-browse -r -p -t <service_type>` via posix_spawn (no shell). */
int lume_discovery_probe_avahi(const char *service_type,
                               uint32_t timeout_ms,
                               LumeDiscoveredStream *out_items,
                               size_t max_items,
                               size_t *out_count);

/*
 * Builds a stateless projection merging HUD favorites + MediaMTX active paths +
 * Avahi/DNS-SD discovered streams + active DLNA item. Zero persistent shadow state.
 */
int lume_discovery_build_catalog(const LumeHudFavorite *favorites,
                                 size_t favorite_count,
                                 const LumeMediaMtxPath *mtx_paths,
                                 size_t mtx_count,
                                 const LumeDiscoveredStream *avahi_items,
                                 size_t avahi_count,
                                 const LumeDlnaDmr *dlna_opt,
                                 LumeStreamCatalog *out);

/* Renders stateless catalog JSON projection: {"v":1,"type":"stream.catalog",...}. */
int lume_discovery_format_catalog_json(const LumeStreamCatalog *catalog,
                                       char *out,
                                       size_t out_cap,
                                       size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* LUME_STREAM_DISCOVERY_H */
