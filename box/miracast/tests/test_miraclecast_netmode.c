/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_miracast_netmode.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(expr)                                                           \
    do {                                                                      \
        if (!(expr)) {                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);   \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

typedef struct {
    int call_count;
    char cmds[16][128];
} MockExecLog;

static int mock_exec(void *ctx, const char *const *argv) {
    MockExecLog *log = (MockExecLog *)ctx;
    if (log->call_count < 16) {
        char *dst = log->cmds[log->call_count];
        size_t pos = 0u;
        dst[0] = '\0';
        for (int i = 0; argv[i] != NULL; i++) {
            int n = snprintf(dst + pos, 128u - pos, "%s%s", (i > 0) ? " " : "", argv[i]);
            if (n > 0 && (size_t)n < 128u - pos) {
                pos += (size_t)n;
            }
        }
    }
    log->call_count++;
    return 0;
}

static void test_single_radio_conflict_and_ms_mice_coexistence(void) {
    /* Single-radio box where offline_ap holds wlan0 (phy0). */
    const char *ap_json =
        "{"
        "  \"radios\": ["
        "    {\"name\":\"wlan0\",\"phy\":\"phy0\",\"supports_5ghz\":true,\"supports_ap\":true,"
        "     \"supports_p2p_go\":true,\"supports_sta\":true,\"is_usb\":false}"
        "  ],"
        "  \"active_modes\": [\"offline_ap\"],"
        "  \"assignments\": {\"offline_ap\": \"wlan0\"},"
        "  \"concurrent_supported\": false"
        "}";

    LumeNetModeStatus st;
    CHECK(lume_netmode_parse_status_json(ap_json, strlen(ap_json), &st) == 0);
    CHECK(st.radio_count == 1u);
    CHECK(lume_netmode_count_distinct_radios(&st) == 1u);
    CHECK(!st.concurrent_supported);

    /* LAN [MS-MICE] MUST coexist with offline_ap without conflict! */
    LumeNetModeDecision dec;
    CHECK(lume_netmode_evaluate_transport(&st, LUME_MIRACAST_TRANSPORT_MS_MICE_LAN, &dec) == 0);
    CHECK(dec.allowed && dec.err_code == 0);

    /* Wi-Fi Direct P2P MiracleCast MUST be refused (-EBUSY) with 0 spawned processes! */
    MockExecLog log;
    memset(&log, 0, sizeof(log));
    LumeMiracleCastBridge br;
    lume_miraclecast_bridge_init(&br, mock_exec, &log);

    CHECK(lume_miraclecast_bridge_start(&br, &st, 7236u, &dec) == -EBUSY);
    CHECK(!dec.allowed && dec.err_code == -EBUSY);
    CHECK(strstr(dec.reason, "offline_ap") != NULL);
    CHECK(!br.running && br.conflict_refusals == 1u);
    CHECK(log.call_count == 0);

    /* Single-radio box where external_wifi holds wlan0 (phy0). */
    const char *ext_json =
        "{"
        "  \"radios\": ["
        "    {\"name\":\"wlan0\",\"phy\":\"phy0\",\"supports_5ghz\":true,\"supports_ap\":true,"
        "     \"supports_p2p_go\":true,\"supports_sta\":true,\"is_usb\":false}"
        "  ],"
        "  \"active_modes\": [\"external_wifi\"],"
        "  \"assignments\": {\"external_wifi\": \"wlan0\"},"
        "  \"concurrent_supported\": false"
        "}";
    CHECK(lume_netmode_parse_status_json(ext_json, strlen(ext_json), &st) == 0);
    CHECK(lume_netmode_evaluate_transport(&st, LUME_MIRACAST_TRANSPORT_MS_MICE_LAN, &dec) == 0);
    CHECK(dec.allowed);
    CHECK(lume_miraclecast_bridge_start(&br, &st, 7236u, &dec) == -EBUSY);
    CHECK(!dec.allowed && strstr(dec.reason, "external_wifi") != NULL);
    CHECK(log.call_count == 0);

    /* Wired-only box (no Wi-Fi radios): LAN [MS-MICE] works, P2P refused with -ENODEV. */
    const char *wired_json =
        "{"
        "  \"radios\": [],"
        "  \"active_modes\": [\"wired_only\"],"
        "  \"assignments\": {},"
        "  \"concurrent_supported\": false"
        "}";
    CHECK(lume_netmode_parse_status_json(wired_json, strlen(wired_json), &st) == 0);
    CHECK(lume_netmode_evaluate_transport(&st, LUME_MIRACAST_TRANSPORT_MS_MICE_LAN, &dec) == 0);
    CHECK(dec.allowed);
    CHECK(lume_miraclecast_bridge_start(&br, &st, 7236u, &dec) == -ENODEV);
    CHECK(!dec.allowed && dec.err_code == -ENODEV);
    CHECK(log.call_count == 0);
}

static void test_spoofed_concurrent_same_phy_rejected(void) {
    /* Two virtual interfaces sharing the SAME physical phy0 (wlan0 + p2p-dev-wlan0). */
    const char *spoof_json =
        "{"
        "  \"radios\": ["
        "    {\"name\":\"wlan0\",\"phy\":\"phy0\",\"supports_5ghz\":true,\"supports_ap\":true,"
        "     \"supports_p2p_go\":true,\"supports_sta\":true,\"is_usb\":false},"
        "    {\"name\":\"p2p-dev-wlan0\",\"phy\":\"phy0\",\"supports_5ghz\":true,\"supports_ap\":false,"
        "     \"supports_p2p_go\":true,\"supports_sta\":false,\"is_usb\":false}"
        "  ],"
        "  \"active_modes\": [\"offline_ap\", \"miracast\"],"
        "  \"assignments\": {\"offline_ap\": \"wlan0\", \"miracast\": \"p2p-dev-wlan0\"},"
        "  \"concurrent_supported\": true"
        "}";
    LumeNetModeStatus st;
    CHECK(lume_netmode_parse_status_json(spoof_json, strlen(spoof_json), &st) == 0);
    CHECK(lume_netmode_count_distinct_radios(&st) == 1u);

    LumeNetModeDecision dec;
    CHECK(lume_netmode_evaluate_transport(&st, LUME_MIRACAST_TRANSPORT_WFD_P2P, &dec) == -EBUSY);
    CHECK(!dec.allowed);
}

static void test_single_radio_exclusive_start_and_immediate_yield(void) {
    const char *miracast_only_json =
        "{"
        "  \"radios\": ["
        "    {\"name\":\"wlan0\",\"phy\":\"phy0\",\"supports_5ghz\":true,\"supports_ap\":true,"
        "     \"supports_p2p_go\":true,\"supports_sta\":true,\"is_usb\":false}"
        "  ],"
        "  \"active_modes\": [\"miracast\"],"
        "  \"assignments\": {\"miracast\": \"wlan0\"},"
        "  \"concurrent_supported\": false"
        "}";
    LumeNetModeStatus st;
    CHECK(lume_netmode_parse_status_json(miracast_only_json, strlen(miracast_only_json), &st) == 0);

    MockExecLog log;
    memset(&log, 0, sizeof(log));
    LumeMiracleCastBridge br;
    lume_miraclecast_bridge_init(&br, mock_exec, &log);

    LumeNetModeDecision dec;
    CHECK(lume_miraclecast_bridge_start(&br, &st, 7236u, &dec) == 0);
    CHECK(dec.allowed && strcmp(dec.selected_iface, "wlan0") == 0);
    CHECK(br.running && strcmp(br.active_iface, "wlan0") == 0);
    CHECK(log.call_count == 2);
    CHECK(strstr(log.cmds[0], "miracle-wifid") != NULL && strstr(log.cmds[0], "wlan0") != NULL);
    CHECK(strstr(log.cmds[1], "miracle-sinkctl") != NULL && strstr(log.cmds[1], "7236") != NULL);

    /* User switches hub/netmode away from miracast to offline_ap -> MUST yield immediately! */
    const char *switch_ap_json =
        "{"
        "  \"radios\": ["
        "    {\"name\":\"wlan0\",\"phy\":\"phy0\",\"supports_5ghz\":true,\"supports_ap\":true,"
        "     \"supports_p2p_go\":true,\"supports_sta\":true,\"is_usb\":false}"
        "  ],"
        "  \"active_modes\": [\"offline_ap\"],"
        "  \"assignments\": {\"offline_ap\": \"wlan0\"},"
        "  \"concurrent_supported\": false"
        "}";
    LumeNetModeStatus new_st;
    CHECK(lume_netmode_parse_status_json(switch_ap_json, strlen(switch_ap_json), &new_st) == 0);

    bool yielded = false;
    CHECK(lume_miraclecast_bridge_on_netmode_update(&br, &new_st, &yielded) == 0);
    CHECK(yielded);
    CHECK(!br.running && br.yielded && br.yield_stops == 1u);
    CHECK(log.call_count == 4);
    CHECK(strstr(log.cmds[2], "miracle-sinkctl stop wlan0") != NULL);
    CHECK(strstr(log.cmds[3], "miracle-wifid --stop --interface wlan0") != NULL);
}

static void test_dual_nic_concurrency_and_usb_unplug_yield(void) {
    /* Dual-NIC Linux box: wlan0 (phy0) runs offline_ap, USB wlan1 (phy1) runs miracast P2P! */
    const char *dual_json =
        "{"
        "  \"radios\": ["
        "    {\"name\":\"wlan0\",\"phy\":\"phy0\",\"supports_5ghz\":true,\"supports_ap\":true,"
        "     \"supports_p2p_go\":true,\"supports_sta\":true,\"is_usb\":false},"
        "    {\"name\":\"wlan1\",\"phy\":\"phy1\",\"supports_5ghz\":true,\"supports_ap\":true,"
        "     \"supports_p2p_go\":true,\"supports_sta\":true,\"is_usb\":true}"
        "  ],"
        "  \"active_modes\": [\"offline_ap\", \"miracast\"],"
        "  \"assignments\": {\"offline_ap\": \"wlan0\", \"miracast\": \"wlan1\"},"
        "  \"concurrent_supported\": true"
        "}";
    LumeNetModeStatus st;
    CHECK(lume_netmode_parse_status_json(dual_json, strlen(dual_json), &st) == 0);
    CHECK(lume_netmode_count_distinct_radios(&st) == 2u);

    MockExecLog log;
    memset(&log, 0, sizeof(log));
    LumeMiracleCastBridge br;
    lume_miraclecast_bridge_init(&br, mock_exec, &log);

    LumeNetModeDecision dec;
    CHECK(lume_miraclecast_bridge_start(&br, &st, 7236u, &dec) == 0);
    CHECK(dec.allowed && strcmp(dec.selected_iface, "wlan1") == 0);
    CHECK(br.running && strcmp(br.active_iface, "wlan1") == 0);

    /* No yield while dual-NIC snapshot remains intact. */
    bool yielded = true;
    CHECK(lume_miraclecast_bridge_on_netmode_update(&br, &st, &yielded) == 0);
    CHECK(!yielded && br.running);

    /* Unplug USB wlan1 -> hub/netmode degrades back to single-radio offline_ap -> immediate yield! */
    const char *unplug_json =
        "{"
        "  \"radios\": ["
        "    {\"name\":\"wlan0\",\"phy\":\"phy0\",\"supports_5ghz\":true,\"supports_ap\":true,"
        "     \"supports_p2p_go\":true,\"supports_sta\":true,\"is_usb\":false}"
        "  ],"
        "  \"active_modes\": [\"offline_ap\"],"
        "  \"assignments\": {\"offline_ap\": \"wlan0\"},"
        "  \"concurrent_supported\": false"
        "}";
    LumeNetModeStatus after;
    CHECK(lume_netmode_parse_status_json(unplug_json, strlen(unplug_json), &after) == 0);
    CHECK(lume_miraclecast_bridge_on_netmode_update(&br, &after, &yielded) == 0);
    CHECK(yielded && !br.running && br.yield_stops == 1u);

    /* P1 Regression: Dual-NIC box in wired_only OR offline_ap (without miracast active) MUST
     * refuse WFD_P2P with -EBUSY (consistent with on_netmode_update), while LAN MS-MICE stays allowed! */
    const char *dual_wired =
        "{"
        "  \"radios\": ["
        "    {\"name\":\"wlan0\",\"phy\":\"phy0\",\"supports_p2p_go\":true},"
        "    {\"name\":\"wlan1\",\"phy\":\"phy1\",\"supports_p2p_go\":true,\"is_usb\":true}"
        "  ],"
        "  \"active_modes\": [\"wired_only\"],"
        "  \"assignments\": {},"
        "  \"concurrent_supported\": true"
        "}";
    CHECK(lume_netmode_parse_status_json(dual_wired, strlen(dual_wired), &st) == 0);
    CHECK(lume_netmode_evaluate_transport(&st, LUME_MIRACAST_TRANSPORT_WFD_P2P, &dec) == -EBUSY);
    CHECK(!dec.allowed);
    CHECK(lume_netmode_evaluate_transport(&st, LUME_MIRACAST_TRANSPORT_MS_MICE_LAN, &dec) == 0);
    CHECK(dec.allowed);

    const char *dual_ap_only =
        "{"
        "  \"radios\": ["
        "    {\"name\":\"wlan0\",\"phy\":\"phy0\",\"supports_5ghz\":true,\"supports_ap\":true,\"supports_p2p_go\":true},"
        "    {\"name\":\"wlan1\",\"phy\":\"phy1\",\"supports_p2p_go\":true,\"is_usb\":true}"
        "  ],"
        "  \"active_modes\": [\"offline_ap\"],"
        "  \"assignments\": {\"offline_ap\": \"wlan0\"},"
        "  \"concurrent_supported\": true"
        "}";
    CHECK(lume_netmode_parse_status_json(dual_ap_only, strlen(dual_ap_only), &st) == 0);
    CHECK(lume_netmode_evaluate_transport(&st, LUME_MIRACAST_TRANSPORT_WFD_P2P, &dec) == -EBUSY);
    CHECK(!dec.allowed);

    /* P2 Regression: switching P2P interface stops previous iface BEFORE starting new iface,
     * and \uXXXX JSON Unicode escapes (Go encoding/json) decode cleanly. */
    const char *switch_from =
        "{"
        "  \"radios\": ["
        "    {\"name\":\"\\u0077lan0\",\"phy\":\"phy0\",\"supports_p2p_go\":true},"
        "    {\"name\":\"wlan1\",\"phy\":\"phy1\",\"supports_p2p_go\":true,\"is_usb\":true}"
        "  ],"
        "  \"active_modes\": [\"miracast\"],"
        "  \"assignments\": {\"miracast\": \"wlan0\"},"
        "  \"concurrent_supported\": true"
        "}";
    const char *switch_to =
        "{"
        "  \"radios\": ["
        "    {\"name\":\"wlan0\",\"phy\":\"phy0\",\"supports_p2p_go\":true},"
        "    {\"name\":\"wlan1\",\"phy\":\"phy1\",\"supports_p2p_go\":true,\"is_usb\":true}"
        "  ],"
        "  \"active_modes\": [\"miracast\"],"
        "  \"assignments\": {\"miracast\": \"wlan1\"},"
        "  \"concurrent_supported\": true"
        "}";
    MockExecLog sw_log;
    memset(&sw_log, 0, sizeof(sw_log));
    LumeMiracleCastBridge sw_br;
    lume_miraclecast_bridge_init(&sw_br, mock_exec, &sw_log);

    CHECK(lume_netmode_parse_status_json(switch_from, strlen(switch_from), &st) == 0);
    CHECK(strcmp(st.radios[0].name, "wlan0") == 0);
    CHECK(lume_miraclecast_bridge_start(&sw_br, &st, 7236u, &dec) == 0);
    CHECK(sw_log.call_count == 2 && strcmp(sw_br.active_iface, "wlan0") == 0);

    CHECK(lume_netmode_parse_status_json(switch_to, strlen(switch_to), &st) == 0);
    CHECK(lume_miraclecast_bridge_start(&sw_br, &st, 7236u, &dec) == 0);
    CHECK(sw_log.call_count == 6 && strcmp(sw_br.active_iface, "wlan1") == 0);
    CHECK(strstr(sw_log.cmds[2], "miracle-sinkctl stop wlan0") != NULL);
    CHECK(strstr(sw_log.cmds[3], "miracle-wifid --stop --interface wlan0") != NULL);
    CHECK(strstr(sw_log.cmds[4], "miracle-wifid --interface wlan1") != NULL);
}

static void test_unsafe_iface_and_phy_rejected(void) {
    CHECK(!lume_netmode_valid_iface_name("-evil"));
    CHECK(!lume_netmode_valid_iface_name("../wlan0"));
    CHECK(!lume_netmode_valid_iface_name("wlan0;id"));
    CHECK(!lume_netmode_valid_phy_name("-phy0"));
    CHECK(!lume_netmode_valid_phy_name("phy"));
    CHECK(lume_netmode_valid_iface_name("wlan1"));
    CHECK(lume_netmode_valid_phy_name("phy1"));

    const char *bad_json =
        "{\"radios\":[{\"name\":\"-evil\",\"phy\":\"phy0\",\"supports_p2p_go\":true}],"
        "\"active_modes\":[\"miracast\"],\"assignments\":{\"miracast\":\"-evil\"},"
        "\"concurrent_supported\":false}";
    LumeNetModeStatus st;
    CHECK(lume_netmode_parse_status_json(bad_json, strlen(bad_json), &st) == -EINVAL);
}

int main(void) {
    test_single_radio_conflict_and_ms_mice_coexistence();
    test_spoofed_concurrent_same_phy_rejected();
    test_single_radio_exclusive_start_and_immediate_yield();
    test_dual_nic_concurrency_and_usb_unplug_yield();
    test_unsafe_iface_and_phy_rejected();

    if (g_failures != 0) {
        fprintf(stderr, "test_miraclecast_netmode: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_miraclecast_netmode: PASS\n");
    return 0;
}
