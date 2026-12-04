/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * lume-offline-net: Offline zero-router wired auto-discovery & honest platform
 * guidance CLI (iPhone ipheth/usbmuxd, PC Ethernet IPv4LL, RFC 6762 mDNS,
 * RK3588/NUC/RK3566 platform capability disclosure).
 */

#include "capture_internal.h"
#include "lume_offline_net.h"

#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static void print_usage(FILE* out) {
    fprintf(out,
            "Usage:\n"
            "  lume-offline-net --guide <rk3588|nuc|rk3566_android_nonroot|rk3566_android_provisioned|all> [--json]\n"
            "  lume-offline-net --probe-iphone [--json] [--sysfs-net DIR] [--usbmuxd PATH]\n"
            "  lume-offline-net --probe-ipv4ll [--json] [--sysfs-net DIR]\n"
            "  lume-offline-net --mdns-probe [--json]\n"
            "  lume-offline-net --help\n");
}

static int cmd_guide(const char* platform_arg, bool as_json) {
    static const LumeOfflinePlatform k_all[4] = {
        LUME_PLATFORM_RK3588,
        LUME_PLATFORM_NUC,
        LUME_PLATFORM_RK3566_ANDROID_NONROOT,
        LUME_PLATFORM_RK3566_ANDROID_PROVISIONED,
    };

    char buf[4096];
    if (strcmp(platform_arg, "all") == 0) {
        if (as_json) {
            printf("{\"platforms\":[");
            for (size_t i = 0u; i < 4u; ++i) {
                const LumePlatformGuidance* g = lume_offline_get_guidance(k_all[i]);
                if (lume_offline_format_guidance_json(g, buf, sizeof(buf), NULL) != 0) {
                    return 1;
                }
                printf("%s%s", i ? "," : "", buf);
            }
            printf("]}\n");
        } else {
            for (size_t i = 0u; i < 4u; ++i) {
                const LumePlatformGuidance* g = lume_offline_get_guidance(k_all[i]);
                if (lume_offline_format_guidance_text(g, buf, sizeof(buf), NULL) != 0) {
                    return 1;
                }
                printf("%s%s", i ? "\n" : "", buf);
            }
        }
        return 0;
    }

    LumeOfflinePlatform plat;
    if (lume_offline_platform_parse(platform_arg, &plat) != 0) {
        fprintf(stderr, "lume-offline-net: unknown platform '%s'\n", platform_arg);
        return 2;
    }
    const LumePlatformGuidance* g = lume_offline_get_guidance(plat);
    if (!g) {
        return 1;
    }
    int rc = as_json
                 ? lume_offline_format_guidance_json(g, buf, sizeof(buf), NULL)
                 : lume_offline_format_guidance_text(g, buf, sizeof(buf), NULL);
    if (rc != 0) {
        return 1;
    }
    printf("%s%s", buf, as_json ? "\n" : "");
    return 0;
}

static int cmd_probe_iphone(const char* sysfs_net, const char* usbmuxd_path, bool as_json) {
    LumeIphoneProbeConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.sysfs_net_dir = sysfs_net;
    cfg.usbmuxd_socket_path = usbmuxd_path;
    cfg.probe_usbmuxd_plist = true;
    cfg.socket_timeout_ms = 200u;

    LumeIphoneUsbStatus st;
    if (lume_offline_probe_iphone_usb(&cfg, &st) != 0) {
        return 1;
    }
    if (as_json) {
        char buf[2048];
        if (lume_offline_format_iphone_usb_json(&st, buf, sizeof(buf), NULL) != 0) {
            return 1;
        }
        printf("%s\n", buf);
    } else {
        printf("iPhone USB Ready: %s\n", st.ready ? "yes" : "no");
        printf("  usbmuxd: present=%s reachable=%s devices=%u\n",
               st.usbmuxd_socket_present ? "yes" : "no",
               st.usbmuxd_reachable ? "yes" : "no",
               (unsigned)st.usbmuxd_device_count);
        for (size_t i = 0u; i < st.iface_count; ++i) {
            printf("  ipheth %s: carrier=%s ipv4=%s ipv6=%s ready=%s\n",
                   st.ifaces[i].ifname,
                   st.ifaces[i].carrier_up ? "up" : "down",
                   st.ifaces[i].ipv4[0] ? st.ifaces[i].ipv4 : "-",
                   st.ifaces[i].ipv6[0] ? st.ifaces[i].ipv6 : "-",
                   st.ifaces[i].link_ready ? "yes" : "no");
        }
    }
    return 0;
}

static int cmd_probe_ipv4ll(const char* sysfs_net, bool as_json) {
    LumeWiredEthIface ifaces[LUME_OFFLINE_MAX_IFACES];
    size_t count = 0u;
    if (lume_offline_probe_wired_eth(sysfs_net, ifaces, LUME_OFFLINE_MAX_IFACES, &count) != 0) {
        return 1;
    }
    if (as_json) {
        printf("{\"wired_interfaces\":[");
        for (size_t i = 0u; i < count; ++i) {
            char cand_ip[32] = "";
            if (ifaces[i].mac_valid) {
                LumeIpv4llMachine sm;
                (void)lume_ipv4ll_init(&sm, ifaces[i].mac, 0u);
                (void)lume_ipv4ll_format_ip(sm.candidate_ip, cand_ip, sizeof(cand_ip));
            }
            char e_if[LUME_OFFLINE_IFNAME_MAX * 2u];
            char e_mac[LUME_OFFLINE_MAC_STR_MAX * 2u];
            (void)lume_capture_json_escape(e_if, sizeof(e_if), ifaces[i].ifname, strlen(ifaces[i].ifname));
            (void)lume_capture_json_escape(e_mac, sizeof(e_mac), ifaces[i].mac_str, strlen(ifaces[i].mac_str));
            printf("%s{\"ifname\":\"%s\",\"mac\":\"%s\",\"carrier_up\":%s,"
                   "\"speed_mbps\":%d,\"ipv4ll_candidate\":\"%s\"}",
                   i ? "," : "",
                   e_if, e_mac,
                   ifaces[i].carrier_up ? "true" : "false",
                   (int)ifaces[i].speed_mbps, cand_ip);
        }
        printf("]}\n");
    } else {
        if (count == 0u) {
            printf("No wired Ethernet interfaces detected.\n");
        }
        for (size_t i = 0u; i < count; ++i) {
            char cand_ip[32] = "-";
            if (ifaces[i].mac_valid) {
                LumeIpv4llMachine sm;
                (void)lume_ipv4ll_init(&sm, ifaces[i].mac, 0u);
                (void)lume_ipv4ll_format_ip(sm.candidate_ip, cand_ip, sizeof(cand_ip));
            }
            printf("%s  mac=%s  carrier=%s  speed=%dMbps  ipv4ll_candidate=%s\n",
                   ifaces[i].ifname,
                   ifaces[i].mac_str[0] ? ifaces[i].mac_str : "-",
                   ifaces[i].carrier_up ? "up" : "down",
                   (int)ifaces[i].speed_mbps, cand_ip);
        }
    }
    return 0;
}

static int cmd_mdns_probe(bool as_json) {
    LumeMdnsBackendStatus st;
    lume_mdns_probe_backend(NULL, &st);
    if (as_json) {
        char esc_note[256];
        (void)lume_capture_json_escape(esc_note, sizeof(esc_note), st.license_note, strlen(st.license_note));
        printf("{\"preferred_backend\":\"%s\",\"avahi_socket_present\":%s,"
               "\"os_bonjour_available\":%s,\"cleanroom_multicast_ready\":%s,"
               "\"multicast_group\":\"%s\",\"port\":%u,\"services\":[\"%s\",\"%s\"],"
               "\"license_note\":\"%s\"}\n",
               st.name,
               st.avahi_socket_present ? "true" : "false",
               st.os_bonjour_available ? "true" : "false",
               st.cleanroom_multicast_ready ? "true" : "false",
               LUME_MDNS_MULTICAST_IPV4,
               LUME_MDNS_PORT,
               LUME_MDNS_SERVICE_WORKSPACE,
               LUME_MDNS_SERVICE_HUB,
               esc_note);
    } else {
        printf("Preferred mDNS backend: %s\n", st.name);
        printf("  Avahi socket: %s | OS Bonjour: %s | Clean-room RFC 6762 multicast: %s\n",
               st.avahi_socket_present ? "yes" : "no",
               st.os_bonjour_available ? "yes" : "no",
               st.cleanroom_multicast_ready ? "yes" : "no");
        printf("  Services: %s, %s (%s:%u)\n",
               LUME_MDNS_SERVICE_WORKSPACE, LUME_MDNS_SERVICE_HUB,
               LUME_MDNS_MULTICAST_IPV4, LUME_MDNS_PORT);
        printf("  Compliance: %s\n", st.license_note);
    }
    return 0;
}

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    const char* guide_plat = NULL;
    const char* sysfs_net = NULL;
    const char* usbmuxd_path = NULL;
    bool do_probe_iphone = false;
    bool do_probe_ipv4ll = false;
    bool do_mdns_probe = false;
    bool as_json = false;

    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage(stdout);
            return 0;
        } else if (strcmp(arg, "--json") == 0) {
            as_json = true;
        } else if (strcmp(arg, "--guide") == 0 && i + 1 < argc) {
            guide_plat = argv[++i];
        } else if (strcmp(arg, "--probe-iphone") == 0) {
            do_probe_iphone = true;
        } else if (strcmp(arg, "--probe-ipv4ll") == 0) {
            do_probe_ipv4ll = true;
        } else if (strcmp(arg, "--mdns-probe") == 0) {
            do_mdns_probe = true;
        } else if (strcmp(arg, "--sysfs-net") == 0 && i + 1 < argc) {
            sysfs_net = argv[++i];
        } else if (strcmp(arg, "--usbmuxd") == 0 && i + 1 < argc) {
            usbmuxd_path = argv[++i];
        } else {
            fprintf(stderr, "lume-offline-net: unknown argument %s\n", arg);
            print_usage(stderr);
            return 2;
        }
    }

    if (guide_plat) {
        return cmd_guide(guide_plat, as_json);
    }
    if (do_probe_iphone) {
        return cmd_probe_iphone(sysfs_net, usbmuxd_path, as_json);
    }
    if (do_probe_ipv4ll) {
        return cmd_probe_ipv4ll(sysfs_net, as_json);
    }
    if (do_mdns_probe) {
        return cmd_mdns_probe(as_json);
    }

    print_usage(stderr);
    return 2;
}
