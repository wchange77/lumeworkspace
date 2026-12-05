/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_miracast_netmode.h"
#include "miracast_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ---- Interface / Phy Validation (matches hub/netmode/types.go) ---- */

bool lume_netmode_valid_iface_name(const char *name) {
    if (!name || name[0] == '\0') {
        return false;
    }
    size_t len = strlen(name);
    if (len < 1u || len > 15u) {
        return false;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || name[0] == '-' || name[0] == '.') {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        char c = name[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool lume_netmode_valid_phy_name(const char *phy) {
    if (!phy) {
        return false;
    }
    size_t len = strlen(phy);
    if (len < 4u || len > 16u || strncmp(phy, "phy", 3) != 0) {
        return false;
    }
    for (size_t i = 3u; i < len; i++) {
        if (phy[i] < '0' || phy[i] > '9') {
            return false;
        }
    }
    return true;
}

static const char *radio_phy_key(const LumeNetRadio *r) {
    return (r->phy[0] != '\0') ? r->phy : r->name;
}

size_t lume_netmode_count_distinct_radios(const LumeNetModeStatus *st) {
    if (!st) {
        return 0u;
    }
    const char *seen[LUME_NETMODE_MAX_RADIOS];
    size_t count = 0u;
    for (size_t i = 0u; i < st->radio_count && i < LUME_NETMODE_MAX_RADIOS; i++) {
        const char *key = radio_phy_key(&st->radios[i]);
        if (!key || key[0] == '\0') {
            continue;
        }
        bool dup = false;
        for (size_t j = 0u; j < count; j++) {
            if (strcmp(seen[j], key) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            seen[count++] = key;
        }
    }
    return count;
}

static LumeNetMode parse_mode_str(const char *s) {
    if (strcmp(s, "external_wifi") == 0) return LUME_NETMODE_EXTERNAL_WIFI;
    if (strcmp(s, "offline_ap") == 0)    return LUME_NETMODE_OFFLINE_AP;
    if (strcmp(s, "miracast") == 0)      return LUME_NETMODE_MIRACAST;
    if (strcmp(s, "wired_only") == 0)    return LUME_NETMODE_WIRED_ONLY;
    return LUME_NETMODE_UNKNOWN;
}

/* ---- Minimal Strict JSON Parser for hub/netmode Status Snapshot ---- */

typedef struct {
    const char *p;
    const char *end;
} JsonCur;

static void j_skip_ws(JsonCur *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n')) {
        c->p++;
    }
}

static int j_parse_string(JsonCur *c, char *out, size_t out_cap) {
    j_skip_ws(c);
    return lume_mc_json_parse_string(&c->p, c->end, out, out_cap);
}

static int j_parse_bool(JsonCur *c, bool *out) {
    j_skip_ws(c);
    if ((size_t)(c->end - c->p) >= 4u && memcmp(c->p, "true", 4) == 0) {
        c->p += 4u;
        *out = true;
        return 0;
    }
    if ((size_t)(c->end - c->p) >= 5u && memcmp(c->p, "false", 5) == 0) {
        c->p += 5u;
        *out = false;
        return 0;
    }
    return -EBADMSG;
}

static int j_skip_value(JsonCur *c, int depth) {
    if (depth > 8) {
        return -EBADMSG;
    }
    j_skip_ws(c);
    if (c->p >= c->end) {
        return -EBADMSG;
    }
    char ch = *c->p;
    if (ch == '"') {
        return j_parse_string(c, NULL, 0u);
    }
    if (ch == '{') {
        c->p++;
        j_skip_ws(c);
        if (c->p < c->end && *c->p == '}') {
            c->p++;
            return 0;
        }
        for (;;) {
            int rc = j_parse_string(c, NULL, 0u);
            if (rc != 0) return rc;
            j_skip_ws(c);
            if (c->p >= c->end || *c->p != ':') return -EBADMSG;
            c->p++;
            rc = j_skip_value(c, depth + 1);
            if (rc != 0) return rc;
            j_skip_ws(c);
            if (c->p >= c->end) return -EBADMSG;
            if (*c->p == ',') {
                c->p++;
                continue;
            }
            if (*c->p == '}') {
                c->p++;
                return 0;
            }
            return -EBADMSG;
        }
    }
    if (ch == '[') {
        c->p++;
        j_skip_ws(c);
        if (c->p < c->end && *c->p == ']') {
            c->p++;
            return 0;
        }
        for (;;) {
            int rc = j_skip_value(c, depth + 1);
            if (rc != 0) return rc;
            j_skip_ws(c);
            if (c->p >= c->end) return -EBADMSG;
            if (*c->p == ',') {
                c->p++;
                continue;
            }
            if (*c->p == ']') {
                c->p++;
                return 0;
            }
            return -EBADMSG;
        }
    }
    if ((size_t)(c->end - c->p) >= 4u && memcmp(c->p, "true", 4) == 0) {
        c->p += 4u;
        return 0;
    }
    if ((size_t)(c->end - c->p) >= 5u && memcmp(c->p, "false", 5) == 0) {
        c->p += 5u;
        return 0;
    }
    if ((size_t)(c->end - c->p) >= 4u && memcmp(c->p, "null", 4) == 0) {
        c->p += 4u;
        return 0;
    }
    if (ch == '-' || (ch >= '0' && ch <= '9')) {
        c->p++;
        while (c->p < c->end &&
               ((*c->p >= '0' && *c->p <= '9') || *c->p == '.' ||
                *c->p == 'e' || *c->p == 'E' || *c->p == '+' || *c->p == '-')) {
            c->p++;
        }
        return 0;
    }
    return -EBADMSG;
}

static int parse_radio_obj(JsonCur *c, LumeNetRadio *r) {
    memset(r, 0, sizeof(*r));
    j_skip_ws(c);
    if (c->p >= c->end || *c->p != '{') return -EBADMSG;
    c->p++;
    j_skip_ws(c);
    if (c->p < c->end && *c->p == '}') {
        return -EBADMSG; /* empty radio object invalid */
    }
    for (;;) {
        char key[32];
        int rc = j_parse_string(c, key, sizeof(key));
        if (rc != 0) return rc;
        j_skip_ws(c);
        if (c->p >= c->end || *c->p != ':') return -EBADMSG;
        c->p++;

        if (strcmp(key, "name") == 0) {
            rc = j_parse_string(c, r->name, sizeof(r->name));
        } else if (strcmp(key, "phy") == 0) {
            rc = j_parse_string(c, r->phy, sizeof(r->phy));
        } else if (strcmp(key, "supports_5ghz") == 0) {
            rc = j_parse_bool(c, &r->supports_5ghz);
        } else if (strcmp(key, "supports_ap") == 0) {
            rc = j_parse_bool(c, &r->supports_ap);
        } else if (strcmp(key, "supports_p2p_go") == 0) {
            rc = j_parse_bool(c, &r->supports_p2p_go);
        } else if (strcmp(key, "supports_sta") == 0) {
            rc = j_parse_bool(c, &r->supports_sta);
        } else if (strcmp(key, "is_usb") == 0) {
            rc = j_parse_bool(c, &r->is_usb);
        } else {
            rc = j_skip_value(c, 1);
        }
        if (rc != 0) return rc;

        j_skip_ws(c);
        if (c->p >= c->end) return -EBADMSG;
        if (*c->p == ',') {
            c->p++;
            continue;
        }
        if (*c->p == '}') {
            c->p++;
            break;
        }
        return -EBADMSG;
    }
    if (!lume_netmode_valid_iface_name(r->name)) {
        return -EINVAL;
    }
    if (r->phy[0] != '\0' && !lume_netmode_valid_phy_name(r->phy)) {
        return -EINVAL;
    }
    return 0;
}

int lume_netmode_parse_status_json(const char *json,
                                   size_t json_len,
                                   LumeNetModeStatus *out) {
    if (!json || !out || json_len == 0u || json_len > 16384u) {
        return -EINVAL;
    }
    if (memchr(json, '\0', json_len) != NULL) {
        return -EBADMSG;
    }
    memset(out, 0, sizeof(*out));

    JsonCur cur = {json, json + json_len};
    j_skip_ws(&cur);
    if (cur.p >= cur.end || *cur.p != '{') {
        return -EBADMSG;
    }
    cur.p++;
    j_skip_ws(&cur);
    if (cur.p < cur.end && *cur.p == '}') {
        return -EBADMSG;
    }

    bool saw_active_modes = false;
    bool saw_concurrent = false;

    for (;;) {
        char key[32];
        int rc = j_parse_string(&cur, key, sizeof(key));
        if (rc != 0) return rc;
        j_skip_ws(&cur);
        if (cur.p >= cur.end || *cur.p != ':') return -EBADMSG;
        cur.p++;

        if (strcmp(key, "radios") == 0) {
            j_skip_ws(&cur);
            if ((size_t)(cur.end - cur.p) >= 4u && memcmp(cur.p, "null", 4) == 0) {
                cur.p += 4u;
            } else {
                if (cur.p >= cur.end || *cur.p != '[') return -EBADMSG;
                cur.p++;
                j_skip_ws(&cur);
                if (cur.p < cur.end && *cur.p == ']') {
                    cur.p++;
                } else {
                    for (;;) {
                        if (out->radio_count >= LUME_NETMODE_MAX_RADIOS) return -E2BIG;
                        rc = parse_radio_obj(&cur, &out->radios[out->radio_count]);
                        if (rc != 0) return rc;
                        out->radio_count++;
                        j_skip_ws(&cur);
                        if (cur.p >= cur.end) return -EBADMSG;
                        if (*cur.p == ',') {
                            cur.p++;
                            continue;
                        }
                        if (*cur.p == ']') {
                            cur.p++;
                            break;
                        }
                        return -EBADMSG;
                    }
                }
            }
        } else if (strcmp(key, "active_modes") == 0) {
            saw_active_modes = true;
            j_skip_ws(&cur);
            if (cur.p >= cur.end || *cur.p != '[') return -EBADMSG;
            cur.p++;
            j_skip_ws(&cur);
            if (cur.p < cur.end && *cur.p == ']') {
                cur.p++;
            } else {
                for (;;) {
                    if (out->active_mode_count >= LUME_NETMODE_MAX_MODES) return -E2BIG;
                    char mstr[32];
                    rc = j_parse_string(&cur, mstr, sizeof(mstr));
                    if (rc != 0) return rc;
                    LumeNetMode m = parse_mode_str(mstr);
                    if (m == LUME_NETMODE_UNKNOWN) return -EINVAL;
                    out->active_modes[out->active_mode_count++] = m;
                    j_skip_ws(&cur);
                    if (cur.p >= cur.end) return -EBADMSG;
                    if (*cur.p == ',') {
                        cur.p++;
                        continue;
                    }
                    if (*cur.p == ']') {
                        cur.p++;
                        break;
                    }
                    return -EBADMSG;
                }
            }
        } else if (strcmp(key, "assignments") == 0) {
            j_skip_ws(&cur);
            if ((size_t)(cur.end - cur.p) >= 4u && memcmp(cur.p, "null", 4) == 0) {
                cur.p += 4u;
            } else {
                if (cur.p >= cur.end || *cur.p != '{') return -EBADMSG;
                cur.p++;
                j_skip_ws(&cur);
                if (cur.p < cur.end && *cur.p == '}') {
                    cur.p++;
                } else {
                    for (;;) {
                        if (out->assignment_count >= LUME_NETMODE_MAX_MODES) return -E2BIG;
                        char mstr[32];
                        char iface[LUME_NETMODE_IFACE_MAX];
                        rc = j_parse_string(&cur, mstr, sizeof(mstr));
                        if (rc != 0) return rc;
                        LumeNetMode m = parse_mode_str(mstr);
                        if (m == LUME_NETMODE_UNKNOWN) return -EINVAL;
                        j_skip_ws(&cur);
                        if (cur.p >= cur.end || *cur.p != ':') return -EBADMSG;
                        cur.p++;
                        rc = j_parse_string(&cur, iface, sizeof(iface));
                        if (rc != 0) return rc;
                        if (!lume_netmode_valid_iface_name(iface)) return -EINVAL;
                        out->assignments[out->assignment_count].mode = m;
                        memcpy(out->assignments[out->assignment_count].iface, iface, sizeof(iface));
                        out->assignment_count++;
                        j_skip_ws(&cur);
                        if (cur.p >= cur.end) return -EBADMSG;
                        if (*cur.p == ',') {
                            cur.p++;
                            continue;
                        }
                        if (*cur.p == '}') {
                            cur.p++;
                            break;
                        }
                        return -EBADMSG;
                    }
                }
            }
        } else if (strcmp(key, "concurrent_supported") == 0) {
            saw_concurrent = true;
            rc = j_parse_bool(&cur, &out->concurrent_supported);
            if (rc != 0) return rc;
        } else {
            rc = j_skip_value(&cur, 1);
            if (rc != 0) return rc;
        }

        j_skip_ws(&cur);
        if (cur.p >= cur.end) return -EBADMSG;
        if (*cur.p == ',') {
            cur.p++;
            continue;
        }
        if (*cur.p == '}') {
            cur.p++;
            break;
        }
        return -EBADMSG;
    }

    j_skip_ws(&cur);
    if (cur.p != cur.end || !saw_active_modes || !saw_concurrent) {
        return -EBADMSG;
    }
    return 0;
}

/* ---- Radio Policy Evaluation ---- */

static bool status_has_mode(const LumeNetModeStatus *st, LumeNetMode mode) {
    for (size_t i = 0u; i < st->active_mode_count; i++) {
        if (st->active_modes[i] == mode) {
            return true;
        }
    }
    return false;
}

static const char *status_assignment_for(const LumeNetModeStatus *st, LumeNetMode mode) {
    for (size_t i = 0u; i < st->assignment_count; i++) {
        if (st->assignments[i].mode == mode) {
            return st->assignments[i].iface;
        }
    }
    return NULL;
}

static const LumeNetRadio *find_radio_by_name(const LumeNetModeStatus *st, const char *name) {
    if (!name) {
        return NULL;
    }
    for (size_t i = 0u; i < st->radio_count; i++) {
        if (strcmp(st->radios[i].name, name) == 0) {
            return &st->radios[i];
        }
    }
    return NULL;
}

static bool phy_held_by_other_wifi_role(const LumeNetModeStatus *st, const char *phy_key) {
    const LumeNetMode other_modes[2] = {LUME_NETMODE_OFFLINE_AP, LUME_NETMODE_EXTERNAL_WIFI};
    for (size_t m = 0u; m < 2u; m++) {
        const char *iface = status_assignment_for(st, other_modes[m]);
        if (!iface) {
            continue;
        }
        const LumeNetRadio *r = find_radio_by_name(st, iface);
        const char *held_key = r ? radio_phy_key(r) : iface;
        if (strcmp(held_key, phy_key) == 0) {
            return true;
        }
    }
    return false;
}

int lume_netmode_evaluate_transport(const LumeNetModeStatus *status,
                                    LumeMiracastTransportMode transport,
                                    LumeNetModeDecision *out) {
    if (!status || !out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));

    if (transport == LUME_MIRACAST_TRANSPORT_MS_MICE_LAN) {
        /* LAN [MS-MICE] works cleanly over external_wifi, offline_ap, or wired_only
         * without requiring or conflicting with a dedicated P2P Wi-Fi radio. */
        out->allowed = true;
        out->err_code = 0;
        snprintf(out->reason, sizeof(out->reason),
                 "ms_mice_lan_allowed: runs over existing LAN/SoftAP/Ethernet without Wi-Fi P2P radio conflict");
        return 0;
    }

    if (transport != LUME_MIRACAST_TRANSPORT_WFD_P2P) {
        out->allowed = false;
        out->err_code = -EINVAL;
        snprintf(out->reason, sizeof(out->reason), "invalid_transport_mode");
        return -EINVAL;
    }

    /* Check whether any attached radio supports Wi-Fi Direct P2P-GO. */
    bool any_p2p = false;
    for (size_t i = 0u; i < status->radio_count; i++) {
        if (status->radios[i].supports_p2p_go) {
            any_p2p = true;
            break;
        }
    }
    if (!any_p2p) {
        out->allowed = false;
        out->err_code = -ENODEV;
        snprintf(out->reason, sizeof(out->reason), "no_p2p_radio: no P2P-GO capable Wi-Fi radio attached");
        return -ENODEV;
    }

    size_t distinct_phys = lume_netmode_count_distinct_radios(status);
    bool real_concurrent = status->concurrent_supported && (distinct_phys >= 2u);
    bool has_wired = status_has_mode(status, LUME_NETMODE_WIRED_ONLY);
    bool has_ap = status_has_mode(status, LUME_NETMODE_OFFLINE_AP);
    bool has_ext = status_has_mode(status, LUME_NETMODE_EXTERNAL_WIFI);
    bool has_miracast = status_has_mode(status, LUME_NETMODE_MIRACAST);

    /* Unconditional hub/netmode policy consistency (single-radio AND dual-NIC):
     * Wi-Fi Direct P2P is strictly disallowed in wired_only mode or whenever hub/netmode
     * has not activated `miracast`. (LAN [MS-MICE] remains allowed in all modes.) */
    if (has_wired) {
        out->allowed = false;
        out->err_code = -EBUSY;
        snprintf(out->reason, sizeof(out->reason),
                 "netmode_wired_only: Wi-Fi Direct P2P disallowed in wired_only mode");
        return -EBUSY;
    }
    if (!real_concurrent) {
        /* Single-radio hard mutual exclusion guard. */
        if (has_ap) {
            out->allowed = false;
            out->err_code = -EBUSY;
            snprintf(out->reason, sizeof(out->reason),
                     "single_radio_conflict: offline_ap holds sole Wi-Fi radio");
            return -EBUSY;
        }
        if (has_ext) {
            out->allowed = false;
            out->err_code = -EBUSY;
            snprintf(out->reason, sizeof(out->reason),
                     "single_radio_conflict: external_wifi holds sole Wi-Fi radio");
            return -EBUSY;
        }
        if (!has_miracast) {
            out->allowed = false;
            out->err_code = -EBUSY;
            snprintf(out->reason, sizeof(out->reason),
                     "single_radio_conflict: hub/netmode is not in miracast mode");
            return -EBUSY;
        }
    } else if (!has_miracast) {
        out->allowed = false;
        out->err_code = -EBUSY;
        snprintf(out->reason, sizeof(out->reason),
                 "netmode_not_miracast: hub/netmode has not activated miracast mode");
        return -EBUSY;
    }

    /* Prefer explicitly assigned miracast interface if valid, P2P-GO capable, and not conflicting. */
    const char *assigned = status_assignment_for(status, LUME_NETMODE_MIRACAST);
    if (assigned) {
        const LumeNetRadio *r = find_radio_by_name(status, assigned);
        if (!r || !r->supports_p2p_go) {
            out->allowed = false;
            out->err_code = -ENODEV;
            snprintf(out->reason, sizeof(out->reason),
                     "assigned_radio_missing_p2p: %s lacks P2P-GO capability", assigned);
            return -ENODEV;
        }
        if (phy_held_by_other_wifi_role(status, radio_phy_key(r))) {
            out->allowed = false;
            out->err_code = -EBUSY;
            snprintf(out->reason, sizeof(out->reason),
                     "single_radio_conflict: %s shares physical radio with active Wi-Fi role", r->name);
            return -EBUSY;
        }
        out->allowed = true;
        out->err_code = 0;
        snprintf(out->selected_iface, sizeof(out->selected_iface), "%s", r->name);
        snprintf(out->reason, sizeof(out->reason),
                 real_concurrent ? "dual_nic_p2p_allowed" : "single_radio_miracast_exclusive_allowed");
        return 0;
    }

    /* Dual-NIC concurrent path: find a distinct unallocated P2P-GO capable radio. */
    for (size_t i = 0u; i < status->radio_count; i++) {
        const LumeNetRadio *r = &status->radios[i];
        if (!r->supports_p2p_go) {
            continue;
        }
        if (!phy_held_by_other_wifi_role(status, radio_phy_key(r))) {
            out->allowed = true;
            out->err_code = 0;
            snprintf(out->selected_iface, sizeof(out->selected_iface), "%s", r->name);
            snprintf(out->reason, sizeof(out->reason),
                     real_concurrent ? "dual_nic_p2p_allowed" : "single_radio_miracast_exclusive_allowed");
            return 0;
        }
    }

    out->allowed = false;
    out->err_code = -EBUSY;
    snprintf(out->reason, sizeof(out->reason),
             "single_radio_conflict: no free P2P-GO physical radio available");
    return -EBUSY;
}

/* ---- Separate-Process MiracleCast External Supervisor ---- */

static int default_external_exec(void *ctx, const char *const *argv) {
    (void)ctx;
    if (!argv || !argv[0]) {
        return -EINVAL;
    }
#if defined(__linux__)
    pid_t pid = fork();
    if (pid < 0) {
        return -errno;
    }
    if (pid == 0) {
        /* Detach child stdio cleanly to /dev/null and close inherited descriptors > 2. */
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        long max_fd = sysconf(_SC_OPEN_MAX);
        if (max_fd < 0 || max_fd > 1024) {
            max_fd = 1024;
        }
        for (int fd = 3; fd < (int)max_fd; fd++) {
            close(fd);
        }
        execv(argv[0], (char *const *)(uintptr_t)argv);
        _exit(127);
    }

    /* Bounded wait (5 s ceiling) so an external helper command never blocks indefinitely. */
    uint64_t deadline = lume_mc_mono_ms() + 5000u;
    int status = 0;
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
                return 0;
            }
            return -EIO;
        }
        if (w < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (lume_mc_mono_ms() >= deadline) {
            (void)kill(pid, SIGTERM);
            struct timespec grace = {0, 100 * 1000 * 1000L};
            nanosleep(&grace, NULL);
            if (waitpid(pid, &status, WNOHANG) == 0) {
                (void)kill(pid, SIGKILL);
                (void)waitpid(pid, &status, 0);
            }
            return -ETIMEDOUT;
        }
        struct timespec ts = {0, 10 * 1000 * 1000L};
        nanosleep(&ts, NULL);
    }
#else
    /* MiracleCast Wi-Fi Direct daemon is Linux-only (NUC / RK3588); LAN [MS-MICE] works everywhere. */
    return -ENOTSUP;
#endif
}

void lume_miraclecast_bridge_init(LumeMiracleCastBridge *b,
                                  LumeMiracleCastExecFn exec_fn,
                                  void *exec_ctx) {
    if (!b) {
        return;
    }
    memset(b, 0, sizeof(*b));
    b->wifid_path = "/usr/bin/miracle-wifid";
    b->sinkctl_path = "/usr/bin/miracle-sinkctl";
    b->exec_fn = exec_fn;
    b->exec_ctx = exec_ctx;
}

int lume_miraclecast_bridge_start(LumeMiracleCastBridge *b,
                                  const LumeNetModeStatus *status,
                                  uint16_t rtsp_port,
                                  LumeNetModeDecision *out_decision) {
    if (!b || !status || rtsp_port == 0u) {
        return -EINVAL;
    }
    LumeNetModeDecision dec;
    int rc = lume_netmode_evaluate_transport(status, LUME_MIRACAST_TRANSPORT_WFD_P2P, &dec);
    if (out_decision) {
        *out_decision = dec;
    }
    if (rc != 0 || !dec.allowed) {
        if (rc == -EBUSY) {
            b->conflict_refusals++;
        }
        snprintf(b->last_reason, sizeof(b->last_reason), "%s", dec.reason);
        return (rc != 0) ? rc : -EBUSY;
    }
    if (!lume_netmode_valid_iface_name(dec.selected_iface)) {
        return -EINVAL;
    }
    if (b->running) {
        if (strcmp(b->active_iface, dec.selected_iface) == 0) {
            return 0;
        }
        /* Always tear down previous interface daemon cleanly before starting on a new interface. */
        int stop_rc = lume_miraclecast_bridge_stop(b, "switching_p2p_interface");
        if (stop_rc != 0) {
            return stop_rc;
        }
    }

    LumeMiracleCastExecFn runner = b->exec_fn ? b->exec_fn : default_external_exec;
    char port_arg[16];
    snprintf(port_arg, sizeof(port_arg), "%u", (unsigned)rtsp_port);

    const char *wifid_argv[] = {
        b->wifid_path, "--interface", dec.selected_iface, "--daemon", NULL
    };
    rc = runner(b->exec_ctx, wifid_argv);
    if (rc != 0) {
        snprintf(b->last_reason, sizeof(b->last_reason), "miracle_wifid_start_failed");
        return rc;
    }

    const char *sinkctl_argv[] = {
        b->sinkctl_path, "run", dec.selected_iface, "--port", port_arg, NULL
    };
    rc = runner(b->exec_ctx, sinkctl_argv);
    if (rc != 0) {
        const char *rollback_argv[] = {
            b->wifid_path, "--stop", "--interface", dec.selected_iface, NULL
        };
        (void)runner(b->exec_ctx, rollback_argv);
        snprintf(b->last_reason, sizeof(b->last_reason), "miracle_sinkctl_start_failed");
        return rc;
    }

    b->running = true;
    b->yielded = false;
    snprintf(b->active_iface, sizeof(b->active_iface), "%s", dec.selected_iface);
    snprintf(b->last_reason, sizeof(b->last_reason), "%s", dec.reason);
    b->start_count++;
    return 0;
}

int lume_miraclecast_bridge_stop(LumeMiracleCastBridge *b, const char *reason) {
    if (!b) {
        return -EINVAL;
    }
    if (!b->running) {
        return 0;
    }
    LumeMiracleCastExecFn runner = b->exec_fn ? b->exec_fn : default_external_exec;
    const char *sink_stop_argv[] = {
        b->sinkctl_path, "stop", b->active_iface, NULL
    };
    const char *wifid_stop_argv[] = {
        b->wifid_path, "--stop", "--interface", b->active_iface, NULL
    };
    int rc1 = runner(b->exec_ctx, sink_stop_argv);
    int rc2 = runner(b->exec_ctx, wifid_stop_argv);

    b->running = false;
    b->active_iface[0] = '\0';
    b->stop_count++;
    if (reason) {
        snprintf(b->last_reason, sizeof(b->last_reason), "%s", reason);
    }
    return (rc1 != 0) ? rc1 : rc2;
}

int lume_miraclecast_bridge_on_netmode_update(LumeMiracleCastBridge *b,
                                              const LumeNetModeStatus *new_status,
                                              bool *out_yielded) {
    if (!b || !new_status) {
        return -EINVAL;
    }
    if (out_yielded) {
        *out_yielded = false;
    }
    if (!b->running) {
        return 0;
    }

    LumeNetModeDecision dec;
    int rc = lume_netmode_evaluate_transport(new_status, LUME_MIRACAST_TRANSPORT_WFD_P2P, &dec);
    bool keep = (rc == 0 && dec.allowed &&
                 status_has_mode(new_status, LUME_NETMODE_MIRACAST) &&
                 strcmp(dec.selected_iface, b->active_iface) == 0);
    if (keep) {
        return 0;
    }

    int stop_rc = lume_miraclecast_bridge_stop(b, "yielded_on_netmode_switch");
    b->yielded = true;
    b->yield_stops++;
    if (out_yielded) {
        *out_yielded = true;
    }
    return stop_rc;
}
