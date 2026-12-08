/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * lume-moonlight --pair / --forget.
 *
 *   --pair --host ADDR --state-dir DIR [--http-port N] [--https-port N] [--pin NNNN]
 *          [--name LABEL] [--pin-wait-ms N] [--timeout-ms N]
 *   --forget HOST_ID --state-dir DIR
 *
 * Output is one JSON object per line on stdout. For --pair:
 *   {"event":"pair.pin","pin":"NNNN"}                 before the first request: the user types it on the host
 *   {"event":"pair.done","host_id":..,"hostname":..,"server_fp":..}   exit 0
 *   {"event":"pair.failed","error":"<lume_ml_gs_strerror>"}            exit 3 (wrong_pin_or_unpaired,
 *                                                                      cert_mismatch, bad_response) else 1
 * For --forget: {"event":"forget.done","host_id":..} exit 0, {"event":"forget.not_found",..} exit 1.
 * Usage errors print to stderr and exit 2. SIGINT / SIGTERM cancel a pairing that is waiting.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "cli.h"
#include "gs_internal.h"
#include "ml_internal.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DEFAULT_DEVICE_NAME "LumeBox"

static volatile int g_cancel;

static void on_signal(int sig) {
    (void)sig;
    g_cancel = 1;
}

static int usage_error(const char *msg, const char *arg) {
    if (arg) fprintf(stderr, "lume-moonlight: %s: %s\n", msg, arg);
    else fprintf(stderr, "lume-moonlight: %s\n", msg);
    return 2;
}

/* Whole-string decimal in [lo, hi]. */
static bool parse_range(const char *s, unsigned long lo, unsigned long hi, uint32_t *out) {
    if (!s || s[0] < '0' || s[0] > '9') return false;
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < lo || v > hi) return false;
    *out = (uint32_t)v;
    return true;
}

static void json_str(const char *key, const char *value) {
    char esc[512];
    (void)lume_ml_json_escape(esc, sizeof(esc), value, strlen(value));
    printf("\"%s\":\"%s\"", key, esc);
}

/* Four decimal digits, uniform: rejection sampling on 16 random bits (60000 is a multiple of 10000). */
static int random_pin(char out[LUME_ML_PIN_LEN + 1u]) {
    for (int attempt = 0; attempt < 64; attempt++) {
        uint8_t b[2];
        if (lume_ml_random_bytes(b, sizeof(b)) != 0) return -EIO;
        unsigned v = ((unsigned)b[0] << 8) | b[1];
        if (v >= 60000u) continue;
        snprintf(out, LUME_ML_PIN_LEN + 1u, "%04u", v % 10000u);
        return 0;
    }
    return -EIO;
}

static int fail_event(int rc) {
    printf("{\"event\":\"pair.failed\",\"error\":\"%s\"}\n", lume_ml_gs_strerror(rc));
    fflush(stdout);
    return (rc == -EACCES || rc == -EPERM || rc == -EBADMSG) ? 3 : 1;
}

int lume_ml_cli_pair(int argc, char **argv) {
    LumeMlGsHost host;
    memset(&host, 0, sizeof(host));
    const char *state_dir = NULL, *name = DEFAULT_DEVICE_NAME, *pin_arg = NULL;
    uint32_t pin_wait_ms = 0u, v = 0u;
    bool have_host = false;

    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        bool has_val = (i + 1 < argc);
        if (strcmp(a, "--host") == 0 && has_val) {
            if (snprintf(host.address, sizeof(host.address), "%s", argv[++i]) >= (int)sizeof(host.address)) {
                return usage_error("--host is too long", NULL);
            }
            have_host = true;
        } else if (strcmp(a, "--state-dir") == 0 && has_val) {
            state_dir = argv[++i];
        } else if (strcmp(a, "--http-port") == 0 && has_val) {
            if (!parse_range(argv[++i], 1u, 65535u, &v)) return usage_error("bad --http-port", argv[i]);
            host.http_port = (uint16_t)v;
        } else if (strcmp(a, "--https-port") == 0 && has_val) {
            if (!parse_range(argv[++i], 1u, 65535u, &v)) return usage_error("bad --https-port", argv[i]);
            host.https_port = (uint16_t)v;
        } else if (strcmp(a, "--pin") == 0 && has_val) {
            pin_arg = argv[++i];
            if (!lume_ml_valid_pin(pin_arg)) return usage_error("--pin must be 4 digits", NULL);
        } else if (strcmp(a, "--name") == 0 && has_val) {
            name = argv[++i];
        } else if (strcmp(a, "--pin-wait-ms") == 0 && has_val) {
            if (!parse_range(argv[++i], 1u, 3600000u, &pin_wait_ms)) return usage_error("bad --pin-wait-ms", argv[i]);
        } else if (strcmp(a, "--timeout-ms") == 0 && has_val) {
            if (!parse_range(argv[++i], 100u, 600000u, &host.timeout_ms)) return usage_error("bad --timeout-ms", argv[i]);
        } else {
            return usage_error("unknown or incomplete option", a);
        }
    }
    if (!have_host || !state_dir) return usage_error("--pair needs --host and --state-dir", NULL);
    if (gs_host_resolve(&host, NULL, NULL, NULL) != 0) return usage_error("--host is not a usable address", host.address);
    size_t name_len = strlen(name);
    if (name_len == 0u || name_len > 64u) return usage_error("--name must be 1 to 64 bytes", NULL);
    for (size_t i = 0u; i < name_len; i++) {
        if ((unsigned char)name[i] < 0x20u || name[i] == 0x7F) return usage_error("--name has control characters", NULL);
    }

    char pin[LUME_ML_PIN_LEN + 1u];
    if (pin_arg) {
        memcpy(pin, pin_arg, sizeof(pin));
    } else if (random_pin(pin) != 0) {
        return fail_event(-EIO);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* Validate the state directory and existing trust store up front before printing the PIN;
     * lume_ml_gs_pair -> lume_ml_trust_store_upsert re-reads under the cross-process directory
     * lock before committing so concurrent --forget / --pair updates are never clobbered. */
    LumeMlTrustStore store;
    LumeMlGsIdentity *id = NULL;
    int rc = lume_ml_trust_store_init(&store, state_dir);
    if (rc == 0) rc = lume_ml_trust_store_load(&store);
    if (rc == 0) rc = lume_ml_gs_identity_load_or_create(state_dir, &id);
    if (rc != 0) {
        fprintf(stderr, "lume-moonlight: state dir %s: %s\n", state_dir, strerror(-rc));
        return fail_event(-EIO); /* the reason is on stderr; "cert_mismatch" would mislead */
    }

    /* The user types this PIN on the host (Sunshine / Apollo web UI, "PIN" page). */
    printf("{\"event\":\"pair.pin\",\"pin\":\"%s\"}\n", pin);
    fflush(stdout);

    LumeMlGsPairResult res;
    rc = lume_ml_gs_pair(&host, id, pin, name, pin_wait_ms, &g_cancel, &store, &res);
    lume_ml_secure_zero(pin, sizeof(pin));
    lume_ml_gs_identity_free(id);
    if (rc != 0) return fail_event(rc);

    printf("{\"event\":\"pair.done\",");
    json_str("host_id", res.host_id);
    printf(",");
    json_str("hostname", res.hostname);
    printf(",");
    json_str("server_fp", res.server_cert_fp);
    printf("}\n");
    fflush(stdout);
    return 0;
}

int lume_ml_cli_forget(int argc, char **argv) {
    const char *host_id = NULL, *state_dir = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
            state_dir = argv[++i];
        } else if (argv[i][0] != '-' && !host_id) {
            host_id = argv[i];
        } else {
            return usage_error("unknown or incomplete option", argv[i]);
        }
    }
    if (!host_id || !state_dir) return usage_error("--forget needs HOST_ID and --state-dir DIR", NULL);
    if (!lume_ml_valid_host_id(host_id)) return usage_error("not a valid host id", host_id);

    /* Forgetting must not create the state directory. lume_ml_trust_store_revoke acquires the
     * cross-process directory lock, re-reads trusted_hosts.tsv, removes only host_id, and commits
     * atomically. */
    int dir_fd = lume_ml_open_state_dir(state_dir, false);
    if (dir_fd >= 0) close(dir_fd);
    LumeMlTrustStore store;
    int rc = (dir_fd == -ENOENT) ? -ENOENT : (dir_fd < 0 ? dir_fd : lume_ml_trust_store_init(&store, state_dir));
    if (rc == 0) rc = lume_ml_trust_store_revoke(&store, host_id);
    if (rc == 0 || rc == -ENOENT) {
        printf("{\"event\":\"%s\",", rc == 0 ? "forget.done" : "forget.not_found");
        json_str("host_id", host_id);
        printf("}\n");
        fflush(stdout);
        return rc == 0 ? 0 : 1;
    }
    fprintf(stderr, "lume-moonlight: cannot update the trust store in %s: %s\n", state_dir, strerror(-rc));
    printf("{\"event\":\"forget.failed\",\"error\":\"%s\"}\n", lume_ml_gs_strerror(rc));
    fflush(stdout);
    return 1;
}
