/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Single-file MediaMTX (MIT) YAML config generator, posix_spawn subprocess
 * supervisor, and /v3/paths/list HTTP JSON parser.
 */
#ifndef LUME_STREAM_MEDIAMTX_H
#define LUME_STREAM_MEDIAMTX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_MEDIAMTX_MAX_STATIC_PATHS 16u
#define LUME_MEDIAMTX_MAX_PATHS        64u
#define LUME_MEDIAMTX_PATH_NAME_MAX    128u
#define LUME_MEDIAMTX_DEFAULT_API_PORT    9997u
#define LUME_MEDIAMTX_DEFAULT_RTSP_PORT   8554u
#define LUME_MEDIAMTX_DEFAULT_RTMP_PORT   1935u
#define LUME_MEDIAMTX_DEFAULT_SRT_PORT    8890u
#define LUME_MEDIAMTX_DEFAULT_WEBRTC_PORT 8889u
#define LUME_MEDIAMTX_DEFAULT_HLS_PORT    8888u

typedef struct LumeMediaMtxStaticPath {
    char name[LUME_MEDIAMTX_PATH_NAME_MAX + 1u];
    char source_url[513]; /* "publisher" or strictly validated stream URL */
} LumeMediaMtxStaticPath;

typedef struct LumeMediaMtxConfig {
    char bind_host[64]; /* e.g. "0.0.0.0" or "127.0.0.1" */
    char api_host[64];  /* local control API bind host, default "127.0.0.1" */
    uint16_t api_port;
    uint16_t rtsp_port;
    uint16_t rtmp_port;
    uint16_t srt_port;
    uint16_t webrtc_port;
    uint16_t hls_port;
    uint16_t mpegts_udp_port; /* optional UDP MPEG-TS ingress port (0 = disabled) */
    bool enable_rtsp;
    bool enable_rtmp;
    bool enable_srt;
    bool enable_webrtc; /* WHIP / WHEP */
    bool enable_hls;
    bool enable_mpegts;
    size_t static_path_count;
    LumeMediaMtxStaticPath static_paths[LUME_MEDIAMTX_MAX_STATIC_PATHS];
} LumeMediaMtxConfig;

typedef struct LumeMediaMtxPath {
    char name[LUME_MEDIAMTX_PATH_NAME_MAX + 1u];
    char source_type[48];
    char tracks_summary[128];
    char pull_url[512];
    bool ready;
    uint64_t bytes_received;
    uint32_t reader_count;
} LumeMediaMtxPath;

typedef struct LumeMediaMtxProc {
    pid_t pid;
    bool running;
    int last_exit_status;
} LumeMediaMtxProc;

void lume_mediamtx_config_init_default(LumeMediaMtxConfig *cfg);

/* Validates config (ports, bind hosts, path names, no port collisions or YAML injection). */
int lume_mediamtx_config_validate(const LumeMediaMtxConfig *cfg);

/* Generates MediaMTX v1.x YAML into `out`. Returns 0 or -EINVAL / -ENOBUFS. */
int lume_mediamtx_generate_yaml(const LumeMediaMtxConfig *cfg,
                                char *out,
                                size_t out_cap,
                                size_t *out_len);

/* Spawns MediaMTX strictly via posix_spawn (never shell). */
int lume_mediamtx_start(LumeMediaMtxProc *proc,
                        const char *binary_path,
                        const char *config_path);

bool lume_mediamtx_is_running(LumeMediaMtxProc *proc);

/* Sends SIGTERM, polls waitpid up to grace_ms, escalates to SIGKILL + waitpid. */
int lume_mediamtx_stop(LumeMediaMtxProc *proc, uint32_t grace_ms);

/* Parses MediaMTX GET /v3/paths/list JSON payload and constructs local RTSP pull URLs. */
int lume_mediamtx_parse_paths_json(const char *json,
                                   size_t json_len,
                                   const char *rtsp_host,
                                   uint16_t rtsp_port,
                                   LumeMediaMtxPath *out_items,
                                   size_t max_items,
                                   size_t *out_count);

/* Performs HTTP GET /v3/paths/list over TCP and parses the JSON body. */
int lume_mediamtx_query_paths(const char *api_host,
                              uint16_t api_port,
                              const char *rtsp_host,
                              uint16_t rtsp_port,
                              uint32_t timeout_ms,
                              LumeMediaMtxPath *out_items,
                              size_t max_items,
                              size_t *out_count);

#ifdef __cplusplus
}
#endif

#endif /* LUME_STREAM_MEDIAMTX_H */
