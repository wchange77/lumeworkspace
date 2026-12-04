/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_remote_plugin.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

static int test_three_manifests_and_specs(void) {
    LumeRemoteManifest m_rdp, m_vnc, m_df;
    CHECK(lume_remote_manifest_load_file(LUME_REMOTE_MANIFEST_DIR "/freerdp-manifest.json", &m_rdp) == 0);
    CHECK(lume_remote_manifest_load_file(LUME_REMOTE_MANIFEST_DIR "/vnc-manifest.json", &m_vnc) == 0);
    CHECK(lume_remote_manifest_load_file(LUME_REMOTE_MANIFEST_DIR "/deskflow-manifest.json", &m_df) == 0);

    CHECK(lume_remote_verify_manifest_for_kind(LUME_REMOTE_KIND_RDP, &m_rdp) == 0);
    CHECK(lume_remote_verify_manifest_for_kind(LUME_REMOTE_KIND_VNC, &m_vnc) == 0);
    CHECK(lume_remote_verify_manifest_for_kind(LUME_REMOTE_KIND_DESKFLOW, &m_df) == 0);

    /* Cross-kind manifest mismatch rejected */
    CHECK(lume_remote_verify_manifest_for_kind(LUME_REMOTE_KIND_RDP, &m_vnc) == -EINVAL);

    /* Verify Deskflow GPL-2.0-only legal isolation policy */
    const LumeRemotePluginSpec *df = lume_remote_get_spec(LUME_REMOTE_KIND_DESKFLOW);
    CHECK(df != NULL);
    CHECK(strcmp(df->license_spdx, "GPL-2.0-only") == 0);
    CHECK(df->gpl3_link_forbidden);
    CHECK(df->separate_process_only);
    CHECK(df->static_link_forbidden);

    /* Verify FreeRDP NLA/TLS fail-closed and safe argv generation */
    static const char *k_pin =
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    LumeRemoteLaunchRequest req = {0};
    req.kind = LUME_REMOTE_KIND_RDP;
    req.host = "127.0.0.1";
    req.port = 3389u;
    req.username = "workstation";
    req.tls_cert_sha256_hex = k_pin;
    req.nla_tls_verified = false;
    LumeRemoteLaunchPlan plan;
    CHECK(lume_remote_build_launch_plan(&req, &plan) == -EACCES);
    CHECK(plan.granted_auth_strength == LUME_REMOTE_AUTH_NONE);

    /* Shell injection host rejected */
    req.nla_tls_verified = true;
    req.host = "127.0.0.1;rm -rf /";
    CHECK(lume_remote_build_launch_plan(&req, &plan) == -EINVAL);

    /* Valid FreeRDP Wayland launch plan */
    req.host = "127.0.0.1";
    req.prefer_wayland = true;
    CHECK(lume_remote_build_launch_plan(&req, &plan) == 0);
    CHECK(plan.granted_auth_strength == LUME_REMOTE_AUTH_CRYPTOGRAPHIC);
    CHECK(strcmp(plan.argv[0], "wlfreerdp") == 0);
    /* Ensure /cert:ignore is NEVER emitted */
    for (size_t i = 0u; i < plan.argc; i++) {
        CHECK(strstr(plan.argv[i], "ignore") == NULL);
    }

    /* tile.upsert supports rdp and vnc, rejects non-video deskflow */
    char upsert[512];
    CHECK(lume_remote_format_tile_upsert(LUME_REMOTE_KIND_RDP, 10u, "Win11-RDP", 1920u, 1080u,
                                         true, true, upsert, sizeof(upsert)) == 0);
    CHECK(strstr(upsert, "\"kind\":\"rdp\"") != NULL);
    CHECK(lume_remote_format_tile_upsert(LUME_REMOTE_KIND_VNC, 11u, "Linux-VNC", 1280u, 720u,
                                         true, false, upsert, sizeof(upsert)) == 0);
    CHECK(strstr(upsert, "\"kind\":\"vnc\"") != NULL);
    CHECK(lume_remote_format_tile_upsert(LUME_REMOTE_KIND_DESKFLOW, 12u, "Deskflow", 1920u, 1080u,
                                         true, false, upsert, sizeof(upsert)) == -EINVAL);

    /* VNC token auth rejects allow_remember */
    LumeRemoteLaunchRequest vnc_req = {0};
    vnc_req.kind = LUME_REMOTE_KIND_VNC;
    vnc_req.host = "127.0.0.1";
    vnc_req.port = 5900u;
    vnc_req.token_verified = true;
    CHECK(lume_remote_build_launch_plan(&vnc_req, &plan) == 0);
    CHECK(plan.granted_auth_strength == LUME_REMOTE_AUTH_TOKEN);
    CHECK(lume_remote_check_consent_action(plan.granted_auth_strength, "allow_remember") == -EPERM);
    CHECK(lume_remote_check_consent_action(plan.granted_auth_strength, "allow") == 0);

    /* Deskflow external process launch requires TLS pin */
    LumeRemoteLaunchRequest df_req = {0};
    df_req.kind = LUME_REMOTE_KIND_DESKFLOW;
    df_req.host = "127.0.0.1";
    df_req.port = 24800u;
    CHECK(lume_remote_build_launch_plan(&df_req, &plan) == -EACCES);
    df_req.tls_cert_sha256_hex = k_pin;
    CHECK(lume_remote_build_launch_plan(&df_req, &plan) == 0);
    CHECK(strcmp(plan.argv[0], "deskflow-core") == 0);
    CHECK(plan.granted_auth_strength == LUME_REMOTE_AUTH_CRYPTOGRAPHIC);
    return 0;
}

static int test_zero_forbidden_links_guard(void) {
    /* Real box/remote/CMakeLists.txt must pass zero-forbidden-link audit */
    FILE *fp = fopen(LUME_REMOTE_CMAKELISTS_PATH, "rb");
    CHECK(fp != NULL);
    char buf[16384];
    size_t n = fread(buf, 1u, sizeof(buf) - 1u, fp);
    fclose(fp);
    buf[n] = '\0';
    CHECK(lume_remote_check_build_text_no_forbidden_links(buf, n) == 0);

    /* Negative controls: linking forbidden libs MUST be caught */
    const char *bad1 = "target_link_libraries(app PRIVATE freerdp)\n";
    const char *bad2 = "target_link_libraries(app PRIVATE libvncserver)\n";
    const char *bad3 = "target_link_libraries(app PRIVATE deskflow)\n";
    const char *bad4 = "find_package(moonlight-common-c REQUIRED)\n";
    CHECK(lume_remote_check_build_text_no_forbidden_links(bad1, strlen(bad1)) == -EPERM);
    CHECK(lume_remote_check_build_text_no_forbidden_links(bad2, strlen(bad2)) == -EPERM);
    CHECK(lume_remote_check_build_text_no_forbidden_links(bad3, strlen(bad3)) == -EPERM);
    CHECK(lume_remote_check_build_text_no_forbidden_links(bad4, strlen(bad4)) == -EPERM);
    return 0;
}

int main(void) {
    if (test_three_manifests_and_specs() != 0) return 1;
    if (test_zero_forbidden_links_guard() != 0) return 1;
    printf("test_remote_manifests_and_isolation: PASS\n");
    return 0;
}
