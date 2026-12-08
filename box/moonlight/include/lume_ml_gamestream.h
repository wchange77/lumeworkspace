/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * GameStream (NVHTTP) client for Sunshine and Apollo hosts: pairing, /serverinfo, /applist,
 * /launch and /resume. This is the protocol the official Moonlight clients speak; the behaviour
 * follows moonlight-qt (NvPairingManager, NvHTTP), the client Sunshine and Apollo are tested with.
 *
 * Trust model (fail-closed):
 *   - Pairing runs over plain HTTP (port 47989). The 4-digit PIN, entered by the user on the
 *     host, keys AES-128-ECB challenges; both sides prove possession of their certificate's
 *     RSA key by signing a random secret. Any mismatch aborts and asks the host to unpair.
 *   - Every later request goes over HTTPS (port 47984) with the client certificate, and the
 *     host's certificate must hash (SHA-256 over DER) to the fingerprint pinned at pairing time.
 *     A mismatch fails the TLS handshake before any request is sent.
 *   - Only hosts whose appversion major is >= 7 (every Sunshine and Apollo release) are
 *     accepted; the legacy SHA-1 pairing of old GeForce Experience hosts is refused.
 *
 * Errors are negative errno values:
 *   -EINVAL        bad argument            -ETIMEDOUT   no answer in time
 *   -ECONNREFUSED  host not reachable      -ECANCELED   *cancel_flag became non-zero
 *   -EACCES        wrong PIN, or the host does not accept this client (not paired / unpaired)
 *   -EPERM         host certificate does not match the pinned fingerprint (TLS refused)
 *   -EBADMSG       malformed or forged answer (bad signature, bad XML, oversized body)
 *   -EBUSY         host is pairing with someone else, or runs another app
 *   -EPROTO        host refused the request (status_code != 200) or unsupported host version
 *   -ENOENT        requested app not found     -EIO   local I/O or crypto failure
 */
#ifndef LUME_ML_GAMESTREAM_H
#define LUME_ML_GAMESTREAM_H

#include "lume_ml_crypto.h"
#include "lume_ml_pairing.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_ML_GS_DEFAULT_HTTP_PORT 47989u
#define LUME_ML_GS_DEFAULT_HTTPS_PORT 47984u
#define LUME_ML_GS_DEFAULT_TIMEOUT_MS 10000u
#define LUME_ML_GS_DEFAULT_PIN_WAIT_MS 120000u
#define LUME_ML_GS_MAX_CERT_DER 4096u
#define LUME_ML_GS_RTSP_URL_MAX 256u
#define LUME_ML_GS_VERSION_MAX 32u
#define LUME_ML_GS_HOSTNAME_MAX 128u
#define LUME_ML_GS_IP_MAX 64u
#define LUME_ML_GS_APP_TITLE_MAX 128u
#define LUME_ML_GS_QUERY_EXTRA_MAX 256u
/* SURROUNDAUDIOINFO_FROM_AUDIO_CONFIGURATION(AUDIO_CONFIGURATION_STEREO) in Limelight.h. */
#define LUME_ML_GS_SURROUND_INFO_STEREO 196610u

/* Client identity: RSA-2048 key and self-signed X.509 certificate, kept in
 * <state_dir>/client.key and <state_dir>/client.crt (PEM, files 0600, directory 0700,
 * symlinks refused). Opaque. */
typedef struct LumeMlGsIdentity LumeMlGsIdentity;

/* Loads the identity, or creates and stores a new one when neither file exists. A half-present
 * or unreadable identity is an error (-EIO), never silently replaced. */
int lume_ml_gs_identity_load_or_create(const char *state_dir, LumeMlGsIdentity **out);
void lume_ml_gs_identity_free(LumeMlGsIdentity *id);
/* SHA-256 over the client certificate's DER, lowercase hex. */
int lume_ml_gs_identity_cert_fp(const LumeMlGsIdentity *id, char out_hex[LUME_ML_SHA256_HEX_LEN + 1u]);

typedef struct LumeMlGsHost {
    char address[128];   /* IPv4 / IPv6 literal or host name (used for Host header and TLS SNI) */
    uint16_t http_port;  /* 0 = 47989 */
    uint16_t https_port; /* 0 = 47984 */
    uint32_t timeout_ms; /* per-request connect + I/O timeout; 0 = 10000 */
    char connect_ip[LUME_ML_GS_IP_MAX]; /* optional pre-resolved numeric IP literal; dialed with AI_NUMERICHOST (no DNS) */
} LumeMlGsHost;

typedef struct LumeMlGsServerInfo {
    char unique_id[LUME_ML_HOST_ID_MAX + 1u];      /* <uniqueid>, used as host_id */
    char hostname[LUME_ML_GS_HOSTNAME_MAX + 1u];   /* <hostname>, XML entities decoded */
    char app_version[LUME_ML_GS_VERSION_MAX];      /* <appversion>, e.g. "7.1.431.-1" */
    char gfe_version[LUME_ML_GS_VERSION_MAX];      /* <GfeVersion>, may be empty */
    uint32_t codec_mode_support;                   /* <ServerCodecModeSupport>, SCM_* bits */
    uint32_t current_game;                         /* <currentgame>, 0 = none */
    uint16_t https_port;                           /* <HttpsPort>, 0 if absent */
    bool paired;                                   /* <PairStatus> == 1 */
    bool busy;                                     /* <state> ends in "_BUSY" */
    /* Certificate the host presented on this HTTPS connection (empty for plain HTTP). */
    uint8_t server_cert_der[LUME_ML_GS_MAX_CERT_DER];
    size_t server_cert_der_len;
    /* Numeric peer IP address actually connected to for this /serverinfo request (empty if unknown). */
    char resolved_ip[LUME_ML_GS_IP_MAX];
} LumeMlGsServerInfo;

typedef struct LumeMlGsPairResult {
    char host_id[LUME_ML_HOST_ID_MAX + 1u];
    char hostname[LUME_ML_GS_HOSTNAME_MAX + 1u];
    char server_cert_fp[LUME_ML_SHA256_HEX_LEN + 1u];
} LumeMlGsPairResult;

/* Pairs this client with the host. pin: 4 decimal digits that the user types into the host's
 * web UI (Sunshine / Apollo "PIN" page). device_name: shown in the host's client list.
 * The first request waits up to pin_wait_ms (0 = 120000) for the user to enter the PIN;
 * cancel_flag (may be NULL) is polled at least every 250 ms. On success the host's identity
 * (<uniqueid> and <hostname>) is read over the cert-pinned HTTPS connection, and the trust store
 * gets (host_id = <uniqueid>, label = hostname, client_cert_fp, server_cert_fp) and is saved. */
int lume_ml_gs_pair(const LumeMlGsHost *host,
                    const LumeMlGsIdentity *id,
                    const char *pin,
                    const char *device_name,
                    uint32_t pin_wait_ms,
                    const volatile int *cancel_flag,
                    LumeMlTrustStore *store,
                    LumeMlGsPairResult *out);

/* HTTPS /serverinfo with the client certificate, host certificate pinned to expected_server_fp. */
int lume_ml_gs_serverinfo(const LumeMlGsHost *host,
                          const LumeMlGsIdentity *id,
                          const char *expected_server_fp,
                          LumeMlGsServerInfo *out);

/* HTTPS /applist: id of the app whose <AppTitle> equals title exactly (NULL = "Desktop"). */
int lume_ml_gs_find_app(const LumeMlGsHost *host,
                        const LumeMlGsIdentity *id,
                        const char *expected_server_fp,
                        const char *title,
                        uint32_t *app_id_out);

typedef struct LumeMlGsLaunchRequest {
    uint32_t app_id;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint8_t ri_key[16];   /* remote-input AES key; must equal the stream's remoteInputAesKey */
    uint32_t ri_key_id;   /* big-endian in the first 4 bytes of the stream's remoteInputAesIv,
                           * the other 12 bytes zero (the host rebuilds the IV this way) */
    bool resume;          /* /resume instead of /launch (the app is already running) */
    uint32_t surround_audio_info; /* 0 = LUME_ML_GS_SURROUND_INFO_STEREO */
    const char *extra_query; /* LiGetLaunchUrlQueryParameters() of the linked moonlight-common-c,
                              * appended verbatim (must start with '&' or be empty / NULL) */
    const volatile int *cancel_flag; /* may be NULL; polled at least every 250 ms */
} LumeMlGsLaunchRequest;

typedef struct LumeMlGsLaunchResult {
    char rtsp_session_url[LUME_ML_GS_RTSP_URL_MAX]; /* <sessionUrl0>, may be empty on old hosts */
} LumeMlGsLaunchResult;

/* HTTPS /launch (or /resume), host certificate pinned. The request's ri_key is a secret: it is
 * sent only over the pinned TLS connection and never logged. */
int lume_ml_gs_launch(const LumeMlGsHost *host,
                      const LumeMlGsIdentity *id,
                      const char *expected_server_fp,
                      const LumeMlGsLaunchRequest *req,
                      LumeMlGsLaunchResult *out);

/* Short stable name for an error returned above ("wrong_pin", "cert_mismatch", "timeout", ...),
 * for JSON events and logs. */
const char *lume_ml_gs_strerror(int err);

#ifdef __cplusplus
}
#endif

#endif /* LUME_ML_GAMESTREAM_H */
