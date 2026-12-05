/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_adapter_sandbox.h"
#include "lume_remote_plugin.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static void print_usage(FILE *out) {
    fprintf(out,
            "Usage (Tier 2 experimental process-isolated remote plugin harness):\n"
            "  lume-remote-experimental --self-test [--manifests-dir DIR] [--sandbox off|best-effort|strict]\n"
            "  lume-remote-experimental --validate-manifest FILE [--sandbox off|best-effort|strict]\n"
            "  lume-remote-experimental --help\n");
}

static int apply_remote_sandbox(LumeSandboxMode mode, const char *ro_path) {
    if (mode == LUME_SANDBOX_MODE_OFF) {
        return 0;
    }
    LumeSandboxConfig scfg;
    lume_sandbox_default_config(&scfg);
    scfg.mode = mode;
    const char *ro_paths[1];
    if (ro_path && ro_path[0] != '\0') {
        ro_paths[0] = ro_path;
        scfg.ro_paths = ro_paths;
        scfg.ro_path_count = 1u;
    }
    LumeSandboxReport rep;
    int rc = lume_sandbox_apply(&scfg, &rep);
    if (rc != 0) {
        char json[1024];
        if (lume_sandbox_format_report_json(&rep, json, sizeof(json)) == 0) {
            fprintf(stderr, "lume-remote-experimental: sandbox failed (%d: %s): %s\n",
                    rc, strerror(-rc), json);
        } else {
            fprintf(stderr, "lume-remote-experimental: sandbox failed (%d: %s)\n",
                    rc, strerror(-rc));
        }
        return rc;
    }
    return 0;
}

static bool dir_has_manifests(const char *dir) {
    if (!dir || dir[0] == '\0') return false;
    char probe[512];
    int n = snprintf(probe, sizeof(probe), "%s/freerdp-manifest.json", dir);
    if (n <= 0 || (size_t)n >= sizeof(probe)) return false;
    struct stat st;
    return stat(probe, &st) == 0 && S_ISREG(st.st_mode);
}

static int run_self_test(const char *manifests_dir_override, LumeSandboxMode sandbox_mode) {
    const char *mdir = manifests_dir_override;
    if (!mdir) {
        if (dir_has_manifests("manifests")) {
            mdir = "manifests";
        } else if (dir_has_manifests("box/remote/manifests")) {
            mdir = "box/remote/manifests";
        } else {
            fprintf(stderr, "self-test: manifests directory not found (pass --manifests-dir DIR)\n");
            return 1;
        }
    }

    if (apply_remote_sandbox(sandbox_mode, mdir) != 0) {
        return 1;
    }

    static const char *const k_names[3] = {
        "freerdp-manifest.json",
        "vnc-manifest.json",
        "deskflow-manifest.json"
    };
    static const LumeRemoteBackendKind k_kinds[3] = {
        LUME_REMOTE_KIND_RDP,
        LUME_REMOTE_KIND_VNC,
        LUME_REMOTE_KIND_DESKFLOW
    };

    LumeRemoteManifest manifests[3];
    for (size_t i = 0u; i < 3u; i++) {
        char path[512];
        int n = snprintf(path, sizeof(path), "%s/%s", mdir, k_names[i]);
        if (n <= 0 || (size_t)n >= sizeof(path) ||
            lume_remote_manifest_load_file(path, &manifests[i]) != 0 ||
            lume_remote_verify_manifest_for_kind(k_kinds[i], &manifests[i]) != 0) {
            fprintf(stderr, "self-test: manifest validation failed for %s\n", path);
            return 1;
        }
    }

    /* Verify Deskflow GPL-2.0-only legal isolation flag */
    const LumeRemotePluginSpec *df = lume_remote_get_spec(LUME_REMOTE_KIND_DESKFLOW);
    if (!df || !df->gpl3_link_forbidden || !df->separate_process_only || !df->static_link_forbidden) {
        fprintf(stderr, "self-test: Deskflow GPL-2.0-only isolation invariant broken\n");
        return 1;
    }

    /* Verify FreeRDP fail-closed on unverified NLA/TLS, and success with pinned cert */
    static const char *k_pin =
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    LumeRemoteLaunchRequest rdp_bad = {0};
    rdp_bad.kind = LUME_REMOTE_KIND_RDP;
    rdp_bad.host = "127.0.0.1";
    rdp_bad.port = 3389u;
    rdp_bad.tls_cert_sha256_hex = k_pin;
    rdp_bad.nla_tls_verified = false;
    LumeRemoteLaunchPlan plan;
    if (lume_remote_build_launch_plan(&rdp_bad, &plan) != -EACCES) {
        fprintf(stderr, "self-test: FreeRDP accepted unverified NLA/TLS\n");
        return 1;
    }

    LumeRemoteLaunchRequest rdp_ok = rdp_bad;
    rdp_ok.nla_tls_verified = true;
    LumeRemoteSession sess;
    if (lume_remote_session_init(&sess, LUME_REMOTE_KIND_RDP, 31u, &manifests[0], 1000ULL, NULL, NULL) != 0 ||
        lume_remote_session_start(&sess, &rdp_ok, &plan, 1000ULL) != 0 ||
        plan.granted_auth_strength != LUME_REMOTE_AUTH_CRYPTOGRAPHIC) {
        fprintf(stderr, "self-test: FreeRDP verified session start failed\n");
        return 1;
    }

    /* Verify input.release_all strictly before source.evict & dual-fence reclamation */
    if (lume_remote_session_key_event(&sess, 0x41u, true) != 0 ||
        lume_remote_session_mouse_btn(&sess, 0u, true) != 0 ||
        lume_remote_session_handle_evict(&sess, 1u, 1050ULL) != 0 ||
        sess.active_auth_strength != LUME_REMOTE_AUTH_NONE) {
        fprintf(stderr, "self-test: evict flow failed\n");
        return 1;
    }
    if (lume_remote_session_try_reclaim(&sess) != -EBUSY) {
        fprintf(stderr, "self-test: premature reclaim before RENDER_FRAMES_RELEASED\n");
        return 1;
    }
    (void)lume_remote_session_mark_render_released(&sess);
    if (lume_remote_session_try_reclaim(&sess) != 0 || !sess.reclaimed) {
        fprintf(stderr, "self-test: dual-fence reclamation failed\n");
        return 1;
    }

    /* Verify VNC token auth never allows allow_remember */
    if (lume_remote_check_consent_action(LUME_REMOTE_AUTH_TOKEN, "allow_remember") != -EPERM) {
        fprintf(stderr, "self-test: VNC token auth allowed remember\n");
        return 1;
    }

    printf("{\"ok\":true,\"tier\":2,\"plugins\":[\"rdp\",\"vnc\",\"deskflow\"],"
           "\"isolation\":\"separate_process\",\"gpl2_deskflow_link_forbidden\":true,"
           "\"dual_fence\":true}\n");
    return 0;
}

int main(int argc, char **argv) {
    if (argc <= 1) {
        print_usage(stderr);
        return 2;
    }
    bool do_self_test = false;
    const char *manifests_dir = NULL;
    const char *validate_file = NULL;
    LumeSandboxMode sandbox_mode = LUME_SANDBOX_MODE_OFF;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(stdout);
            return 0;
        }
        if (strcmp(argv[i], "--self-test") == 0) {
            do_self_test = true;
            continue;
        }
        if (strcmp(argv[i], "--manifests-dir") == 0 && i + 1 < argc) {
            manifests_dir = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--validate-manifest") == 0 && i + 1 < argc) {
            validate_file = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--sandbox") == 0 && i + 1 < argc) {
            if (lume_sandbox_parse_mode(argv[++i], &sandbox_mode) != 0) {
                fprintf(stderr, "lume-remote-experimental: invalid --sandbox mode: %s\n", argv[i]);
                return 2;
            }
            continue;
        }
        fprintf(stderr, "lume-remote-experimental: unknown argument: %s\n", argv[i]);
        print_usage(stderr);
        return 2;
    }

    if (validate_file) {
        if (apply_remote_sandbox(sandbox_mode, validate_file) != 0) {
            return 1;
        }
        LumeRemoteManifest m;
        if (lume_remote_manifest_load_file(validate_file, &m) != 0) {
            fprintf(stderr, "lume-remote-experimental: invalid manifest\n");
            return 1;
        }
        printf("{\"ok\":true,\"adapter\":\"%s\",\"isolation\":\"%s\",\"auth_strength\":\"%s\"}\n",
               m.adapter, m.isolation, m.auth_strength);
        return 0;
    }
    if (do_self_test) {
        return run_self_test(manifests_dir, sandbox_mode);
    }
    print_usage(stderr);
    return 2;
}
