/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Direct TCP ADB wire client, USB/wireless phone discovery, installed app list
 * parser, port-forwarding helpers, and allowlist-validated scrcpy-server v3.x
 * launch command builder.
 *
 * Portable C11 + POSIX sockets, zero external dependencies.
 */

#ifndef LUME_SCRCPY_ADB_H
#define LUME_SCRCPY_ADB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_SCRCPY_ADB_DEFAULT_HOST "127.0.0.1"
#define LUME_SCRCPY_ADB_DEFAULT_PORT 5037u
#define LUME_SCRCPY_ADB_DEFAULT_TIMEOUT_MS 5000u

#define LUME_SCRCPY_SERVER_DEFAULT_VERSION "3.3.4"
#define LUME_SCRCPY_SERVER_DEVICE_PATH "/data/local/tmp/scrcpy-server"

#define LUME_SCRCPY_SERIAL_MAX 128u
#define LUME_SCRCPY_META_FIELD_MAX 64u
#define LUME_SCRCPY_PACKAGE_MAX 128u
#define LUME_SCRCPY_APP_LABEL_MAX 128u
#define LUME_SCRCPY_DISPLAY_SPEC_MAX 32u
#define LUME_SCRCPY_CMD_MAX 1024u
#define LUME_SCRCPY_ADB_MAX_RESPONSE (256u * 1024u)

typedef enum LumeScrcpyTransport {
    LUME_SCRCPY_TRANSPORT_UNKNOWN = 0,
    LUME_SCRCPY_TRANSPORT_USB = 1,
    LUME_SCRCPY_TRANSPORT_WIRELESS = 2
} LumeScrcpyTransport;

typedef enum LumeScrcpyDeviceState {
    LUME_SCRCPY_STATE_UNKNOWN = 0,
    LUME_SCRCPY_STATE_DEVICE = 1,
    LUME_SCRCPY_STATE_OFFLINE = 2,
    LUME_SCRCPY_STATE_UNAUTHORIZED = 3,
    LUME_SCRCPY_STATE_RECOVERY = 4
} LumeScrcpyDeviceState;

typedef enum LumeScrcpyVideoCodecArg {
    LUME_SCRCPY_VCODEC_H264 = 1,
    LUME_SCRCPY_VCODEC_H265 = 2
} LumeScrcpyVideoCodecArg;

typedef struct LumeScrcpyAdbEndpoint {
    const char *host;    /* NULL -> LUME_SCRCPY_ADB_DEFAULT_HOST ("127.0.0.1") */
    uint16_t port;       /* 0 -> LUME_SCRCPY_ADB_DEFAULT_PORT (5037) */
    uint32_t timeout_ms; /* 0 -> LUME_SCRCPY_ADB_DEFAULT_TIMEOUT_MS (5000) */
} LumeScrcpyAdbEndpoint;

typedef struct LumeScrcpyDevice {
    char serial[LUME_SCRCPY_SERIAL_MAX];
    LumeScrcpyDeviceState state;
    LumeScrcpyTransport transport;
    char product[LUME_SCRCPY_META_FIELD_MAX];
    char model[LUME_SCRCPY_META_FIELD_MAX];
    char device[LUME_SCRCPY_META_FIELD_MAX];
    char transport_id[LUME_SCRCPY_META_FIELD_MAX];
} LumeScrcpyDevice;

typedef struct LumeScrcpyAppEntry {
    char package_name[LUME_SCRCPY_PACKAGE_MAX];
    char display_label[LUME_SCRCPY_APP_LABEL_MAX];
    bool is_system;
} LumeScrcpyAppEntry;

typedef struct LumeScrcpyLaunchConfig {
    const char *serial;         /* Required; validated with lume_scrcpy_validate_serial */
    const char *server_version; /* NULL -> LUME_SCRCPY_SERVER_DEFAULT_VERSION */
    uint32_t scid;              /* 31-bit non-negative scrcpy session id (<= 0x7FFFFFFF) */
    bool audio;                 /* true -> audio=true, false -> audio=false */
    LumeScrcpyVideoCodecArg video_codec;
    const char *new_display;    /* Required; matches ^([0-9]{2,4}x[0-9]{2,4})?(/[0-9]{2,3})?$ */
    const char *start_app;      /* Required; matches ^[A-Za-z0-9_]+(\.[A-Za-z0-9_]+)+$ */
} LumeScrcpyLaunchConfig;

/* ---- Strict allowlist validators (zero shell/protocol metacharacters) ---- */

bool lume_scrcpy_validate_serial(const char *serial);
bool lume_scrcpy_validate_host(const char *host);
bool lume_scrcpy_validate_port(uint16_t port);
bool lume_scrcpy_validate_package_name(const char *pkg);
bool lume_scrcpy_validate_new_display(const char *spec);
bool lume_scrcpy_validate_scid(uint32_t scid);
bool lume_scrcpy_validate_server_version(const char *version);

/* Classifies a validated device serial as WIRELESS (<host>:<port> or mDNS TLS) vs USB. */
LumeScrcpyTransport lume_scrcpy_classify_serial_transport(const char *serial);

/* ---- Pure wire/text encoders and parsers ---- */

/* Encodes an ADB length-prefixed request frame ("%04x<cmd>"). Returns 0 or -errno. */
int lume_scrcpy_adb_encode_cmd(const char *cmd, char *out, size_t out_cap, size_t *out_len);

/* Parses the payload returned by ADB "host:devices-l". Returns 0 or -EINVAL. */
int lume_scrcpy_adb_parse_devices_l(const char *text,
                                    LumeScrcpyDevice *out,
                                    size_t max_out,
                                    size_t *out_count);

/* Parses app entries from upstream scrcpy-server "list_apps=true" output or
 * "pm list packages -3" fallback output, sanitizing labels to valid UTF-8
 * without control characters. Returns 0 or -EINVAL. */
int lume_scrcpy_parse_app_list(const char *text,
                               LumeScrcpyAppEntry *out,
                               size_t max_out,
                               size_t *out_count);

/* Builds the exact allowlist-validated upstream scrcpy-server v3.x shell
 * invocation for single-app virtual display (--new-display + --start-app).
 * Returns 0, -EINVAL, or -ENOBUFS. */
int lume_scrcpy_build_server_cmd(const LumeScrcpyLaunchConfig *cfg,
                                 char *out,
                                 size_t out_cap,
                                 size_t *out_len);

/* Builds the "list_apps=true" invocation for scrcpy-server v3.x. */
int lume_scrcpy_build_list_apps_cmd(const char *server_version,
                                    char *out,
                                    size_t out_cap,
                                    size_t *out_len);

/* ---- Live TCP ADB server operations ---- */

/* Queries "host:devices-l" over TCP and populates discovered USB/wireless devices. */
int lume_scrcpy_adb_list_devices(const LumeScrcpyAdbEndpoint *ep,
                                 LumeScrcpyDevice *out,
                                 size_t max_out,
                                 size_t *out_count,
                                 char *err_out,
                                 size_t err_cap);

/* Executes "host:connect:<host>:<port>". */
int lume_scrcpy_adb_connect(const LumeScrcpyAdbEndpoint *ep,
                            const char *host,
                            uint16_t port,
                            char *msg_out,
                            size_t msg_cap);

/* Executes "host:disconnect:<host>:<port>". */
int lume_scrcpy_adb_disconnect(const LumeScrcpyAdbEndpoint *ep,
                               const char *host,
                               uint16_t port,
                               char *msg_out,
                               size_t msg_cap);

/* Executes "host-serial:<serial>:forward:tcp:<local_port>;localabstract:scrcpy_<8hex>". */
int lume_scrcpy_adb_forward_scrcpy(const LumeScrcpyAdbEndpoint *ep,
                                   const char *serial,
                                   uint16_t local_port,
                                   uint32_t scid,
                                   char *err_out,
                                   size_t err_cap);

/* Executes "host-serial:<serial>:killforward:tcp:<local_port>". */
int lume_scrcpy_adb_killforward(const LumeScrcpyAdbEndpoint *ep,
                                const char *serial,
                                uint16_t local_port,
                                char *err_out,
                                size_t err_cap);

/* Opens a transport+shell stream on the ADB server and reads stdout until EOF
 * (bounded by resp_cap - 1). */
int lume_scrcpy_adb_shell(const LumeScrcpyAdbEndpoint *ep,
                          const char *serial,
                          const char *shell_cmd,
                          char *resp_out,
                          size_t resp_cap,
                          size_t *resp_len_out,
                          char *err_out,
                          size_t err_cap);

/* Opens a persistent ADB shell session (host:transport:<serial> + shell:<cmd>)
 * and returns the connected TCP fd in *out_fd (for running scrcpy-server). */
int lume_scrcpy_adb_shell_open(const LumeScrcpyAdbEndpoint *ep,
                               const char *serial,
                               const char *shell_cmd,
                               int *out_fd,
                               char *err_out,
                               size_t err_cap);

/* Fetches installed apps via scrcpy-server list_apps=true with automatic
 * fallback to "pm list packages -3". */
int lume_scrcpy_adb_list_apps(const LumeScrcpyAdbEndpoint *ep,
                              const char *serial,
                              const char *server_version,
                              LumeScrcpyAppEntry *out,
                              size_t max_out,
                              size_t *out_count,
                              char *err_out,
                              size_t err_cap);

/* String helpers for CLI / diagnostics. */
const char *lume_scrcpy_transport_str(LumeScrcpyTransport transport);
const char *lume_scrcpy_device_state_str(LumeScrcpyDeviceState state);

#ifdef __cplusplus
}
#endif

#endif /* LUME_SCRCPY_ADB_H */
