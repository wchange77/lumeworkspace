/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Offline zero-router wired auto-discovery and honest platform guidance tests:
 *  1. iPhone USB ipheth mock sysfs + mock AF_UNIX usbmuxd ListDevices plist probe
 *  2. RFC 3927 IPv4LL address range/exclusion, MAC determinism, ARP probe/announce,
 *     conflict backoff (>=10 -> 60 s), BOUND defense, and wired Ethernet carrier probe
 *  3. Clean-room RFC 6762 / RFC 6763 mDNS wire round-trip & malformed-packet rejection
 *  4. Runtime mDNS backend probe (Avahi LGPL vs OS Bonjour vs clean-room multicast)
 *  5. Honest platform guidance matrix (rk3588, nuc, rk3566_android_nonroot, provisioned)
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

#include "capture_internal.h"
#include "lume_offline_net.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(expr)                                                           \
    do {                                                                      \
        if (!(expr)) {                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);   \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

static void write_file(const char* path, const char* text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    if (fd >= 0) {
        size_t len = strlen(text);
        ssize_t n = write(fd, text, len);
        CHECK(n == (ssize_t)len);
        close(fd);
    }
}

static int mock_iphone_addr_probe(void* ctx,
                                  const char* ifname,
                                  char* out_ipv4,
                                  size_t ipv4_cap,
                                  char* out_ipv6,
                                  size_t ipv6_cap) {
    (void)ctx;
    if (strcmp(ifname, "eth_ios0") == 0) {
        (void)snprintf(out_ipv4, ipv4_cap, "169.254.22.10");
        (void)snprintf(out_ipv6, ipv6_cap, "fe80::1234");
    }
    return 0;
}

typedef struct MockUsbmuxServer {
    int listen_fd;
    bool handled_request;
} MockUsbmuxServer;

static void put_le32_test(uint8_t p[4], uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void* mock_usbmuxd_thread(void* arg) {
    MockUsbmuxServer* srv = (MockUsbmuxServer*)arg;
    int cfd = accept(srv->listen_fd, NULL, NULL);
    if (cfd < 0) {
        return NULL;
    }
#ifdef SO_NOSIGPIPE
    {
        int no_sigpipe = 1;
        (void)setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, (socklen_t)sizeof(no_sigpipe));
    }
#endif
#ifdef MSG_NOSIGNAL
    const int send_flags = MSG_NOSIGNAL;
#else
    const int send_flags = 0;
#endif
    uint8_t req[512];
    ssize_t got = recv(cfd, req, sizeof(req), 0);
    if (got > 16) {
        srv->handled_request = true;
        static const char k_resp[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<plist version=\"1.0\"><dict><key>DeviceList</key><array>"
            "<dict><key>DeviceID</key><integer>1</integer></dict>"
            "<dict><key>DeviceID</key><integer>2</integer></dict>"
            "</array></dict></plist>";
        size_t blen = sizeof(k_resp) - 1u;
        uint8_t hdr[16];
        put_le32_test(hdr + 0, (uint32_t)(16u + blen));
        put_le32_test(hdr + 4, 1u);
        put_le32_test(hdr + 8, 8u);
        put_le32_test(hdr + 12, 1u);
        (void)send(cfd, hdr, sizeof(hdr), send_flags);
        (void)send(cfd, k_resp, blen, send_flags);
    }
    close(cfd);
    return NULL;
}

static void test_iphone_ipheth_and_usbmuxd_probe(void) {
    char root[] = "/tmp/lcap_iphone_XXXXXX";
    CHECK(mkdtemp(root) != NULL);

    char sys_net[256], sock_path[96], p[512];
    (void)snprintf(sys_net, sizeof(sys_net), "%s/net", root);
    (void)snprintf(sock_path, sizeof(sock_path), "%s/usbmuxd", root);
    CHECK(mkdir(sys_net, 0700) == 0);

    /* Mock ipheth interface */
    (void)snprintf(p, sizeof(p), "%s/eth_ios0", sys_net); CHECK(mkdir(p, 0700) == 0);
    (void)snprintf(p, sizeof(p), "%s/eth_ios0/device", sys_net); CHECK(mkdir(p, 0700) == 0);
    (void)snprintf(p, sizeof(p), "%s/eth_ios0/device/driver", sys_net);
    CHECK(symlink("/sys/bus/usb/drivers/ipheth", p) == 0);
    (void)snprintf(p, sizeof(p), "%s/eth_ios0/carrier", sys_net); write_file(p, "1\n");
    (void)snprintf(p, sizeof(p), "%s/eth_ios0/address", sys_net); write_file(p, "02:aa:bb:cc:dd:ee\n");

    /* Mock regular Ethernet interface (must NOT be classified as ipheth) */
    (void)snprintf(p, sizeof(p), "%s/eth0", sys_net); CHECK(mkdir(p, 0700) == 0);
    (void)snprintf(p, sizeof(p), "%s/eth0/device", sys_net); CHECK(mkdir(p, 0700) == 0);
    (void)snprintf(p, sizeof(p), "%s/eth0/device/driver", sys_net);
    CHECK(symlink("/sys/bus/pci/drivers/r8169", p) == 0);
    (void)snprintf(p, sizeof(p), "%s/eth0/carrier", sys_net); write_file(p, "1\n");
    (void)snprintf(p, sizeof(p), "%s/eth0/type", sys_net); write_file(p, "1\n");
    (void)snprintf(p, sizeof(p), "%s/eth0/address", sys_net); write_file(p, "02:11:22:33:44:55\n");
    (void)snprintf(p, sizeof(p), "%s/eth0/speed", sys_net); write_file(p, "1000\n");

    /* Start mock AF_UNIX usbmuxd responder */
    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(lfd >= 0);
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    (void)snprintf(un.sun_path, sizeof(un.sun_path), "%s", sock_path);
    CHECK(bind(lfd, (struct sockaddr*)&un, (socklen_t)sizeof(un)) == 0);
    CHECK(listen(lfd, 2) == 0);

    MockUsbmuxServer srv = {.listen_fd = lfd, .handled_request = false};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, mock_usbmuxd_thread, &srv) == 0);

    LumeIphoneProbeConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.sysfs_net_dir = sys_net;
    cfg.usbmuxd_socket_path = sock_path;
    cfg.probe_usbmuxd_plist = true;
    cfg.socket_timeout_ms = 500u;
    cfg.addr_fn = mock_iphone_addr_probe;

    LumeIphoneUsbStatus st;
    CHECK(lume_offline_probe_iphone_usb(&cfg, &st) == 0);
    pthread_join(th, NULL);
    close(lfd);

    CHECK(srv.handled_request);
    CHECK(st.ready);
    CHECK(st.iface_count == 1u);
    CHECK(strcmp(st.ifaces[0].ifname, "eth_ios0") == 0);
    CHECK(st.ifaces[0].carrier_up && st.ifaces[0].ipv4_ready && st.ifaces[0].ipv6_ready && st.ifaces[0].link_ready);
    CHECK(st.usbmuxd_socket_present && st.usbmuxd_reachable && st.usbmuxd_device_count == 2u);

    char json[1024];
    CHECK(lume_offline_format_iphone_usb_json(&st, json, sizeof(json), NULL) == 0);
    CHECK(strstr(json, "\"ready\":true") != NULL);
    CHECK(strstr(json, "\"usbmuxd_device_count\":2") != NULL);
    CHECK(strstr(json, "\"ifname\":\"eth_ios0\"") != NULL);

    /* Also verify wired Ethernet probe on the same mock sysfs skips ipheth & picks eth0! */
    LumeWiredEthIface wired[4];
    size_t wcount = 0u;
    CHECK(lume_offline_probe_wired_eth(sys_net, wired, 4u, &wcount) == 0);
    CHECK(wcount == 1u);
    CHECK(strcmp(wired[0].ifname, "eth0") == 0);
    CHECK(wired[0].carrier_up && wired[0].mac_valid && wired[0].speed_mbps == 1000);

    /* Verify absent paths return clean ready=false without error */
    cfg.sysfs_net_dir = "/tmp/lcap_nonexistent_sysfs_dir";
    cfg.usbmuxd_socket_path = "/tmp/lcap_nonexistent_usbmuxd.sock";
    CHECK(lume_offline_probe_iphone_usb(&cfg, &st) == 0);
    CHECK(!st.ready && st.iface_count == 0u && !st.usbmuxd_socket_present);

    /* Cleanup temp directory */
    (void)unlink(sock_path);
    (void)snprintf(p, sizeof(p), "%s/eth_ios0/device/driver", sys_net); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/eth_ios0/device", sys_net); (void)rmdir(p);
    (void)snprintf(p, sizeof(p), "%s/eth_ios0/carrier", sys_net); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/eth_ios0/address", sys_net); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/eth_ios0", sys_net); (void)rmdir(p);
    (void)snprintf(p, sizeof(p), "%s/eth0/device/driver", sys_net); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/eth0/device", sys_net); (void)rmdir(p);
    (void)snprintf(p, sizeof(p), "%s/eth0/carrier", sys_net); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/eth0/type", sys_net); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/eth0/address", sys_net); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/eth0/speed", sys_net); (void)unlink(p);
    (void)snprintf(p, sizeof(p), "%s/eth0", sys_net); (void)rmdir(p);
    (void)rmdir(sys_net);
    (void)rmdir(root);
}

static void test_rfc3927_ipv4ll_state_machine(void) {
    /* Strict RFC 3927 §2.1 boundary checks */
    CHECK(!lume_ipv4ll_is_valid_host_ip(0xA9FE0000u)); /* 169.254.0.0 excluded */
    CHECK(!lume_ipv4ll_is_valid_host_ip(0xA9FE00FFu)); /* 169.254.0.255 excluded */
    CHECK(lume_ipv4ll_is_valid_host_ip(0xA9FE0100u));  /* 169.254.1.0 valid */
    CHECK(lume_ipv4ll_is_valid_host_ip(0xA9FEFEFFu));  /* 169.254.254.255 valid */
    CHECK(!lume_ipv4ll_is_valid_host_ip(0xA9FEFF00u)); /* 169.254.255.0 excluded */
    CHECK(!lume_ipv4ll_is_valid_host_ip(0xA9FEFFFFu)); /* 169.254.255.255 excluded */
    CHECK(!lume_ipv4ll_is_valid_host_ip(0x7F000001u)); /* 127.0.0.1 excluded */

    const uint8_t mac_a[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    const uint8_t mac_b[6] = {0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE};

    /* Deterministic MAC seeding */
    LumeIpv4llMachine sm1, sm2, sm3;
    CHECK(lume_ipv4ll_init(&sm1, mac_a, 1000u) == 0);
    CHECK(lume_ipv4ll_init(&sm2, mac_a, 1000u) == 0);
    CHECK(lume_ipv4ll_init(&sm3, mac_b, 1000u) == 0);
    CHECK(sm1.candidate_ip == sm2.candidate_ip);
    CHECK(lume_ipv4ll_is_valid_host_ip(sm1.candidate_ip));
    CHECK(lume_ipv4ll_is_valid_host_ip(sm3.candidate_ip));

    char ip_str[32];
    CHECK(lume_ipv4ll_format_ip(sm1.candidate_ip, ip_str, sizeof(ip_str)) == 0);
    CHECK(strncmp(ip_str, "169.254.", 8u) == 0);

    /* Full RFC 3927 probing -> announcing -> bound transition */
    CHECK(lume_ipv4ll_on_carrier(&sm1, true, 1000u) == LUME_IPV4LL_ACT_NONE);
    CHECK(sm1.phase == LUME_IPV4LL_PROBING);

    uint32_t probes = 0u, announces = 0u;
    bool bound = false;
    uint64_t t = 1000u;
    for (unsigned step = 0u; step < 30u && !bound; ++step) {
        t = sm1.next_event_ms;
        LumeIpv4llAction act = lume_ipv4ll_tick(&sm1, t);
        if (act == LUME_IPV4LL_ACT_ARP_PROBE) {
            probes++;
        } else if (act == LUME_IPV4LL_ACT_ARP_ANNOUNCE) {
            announces++;
        } else if (act == LUME_IPV4LL_ACT_BOUND) {
            bound = true;
        }
    }
    CHECK(probes == LUME_IPV4LL_PROBE_NUM);
    CHECK(announces == LUME_IPV4LL_ANNOUNCE_NUM);
    CHECK(bound && sm1.phase == LUME_IPV4LL_BOUND);

    /* BOUND conflict #1 -> defends with gratuitous ARP and stays BOUND */
    uint32_t bound_ip = sm1.candidate_ip;
    CHECK(lume_ipv4ll_on_conflict(&sm1, bound_ip, t + 100u) == LUME_IPV4LL_ACT_ARP_ANNOUNCE);
    CHECK(sm1.phase == LUME_IPV4LL_BOUND && sm1.candidate_ip == bound_ip);

    /* BOUND conflict #2 within 10s DEFEND_INTERVAL -> abandons IP & re-probes fresh valid IP */
    CHECK(lume_ipv4ll_on_conflict(&sm1, bound_ip, t + 2000u) == LUME_IPV4LL_ACT_RELEASED);
    CHECK(sm1.phase == LUME_IPV4LL_PROBING);
    CHECK(sm1.candidate_ip != bound_ip);
    CHECK(lume_ipv4ll_is_valid_host_ip(sm1.candidate_ip));

    /* Conflict rate-limiting after MAX_CONFLICTS (10) -> 60 s RATE_LIMIT_INTERVAL */
    uint64_t tc = t + 3000u;
    for (unsigned c = 0u; c < 15u; ++c) {
        uint32_t cur = sm1.candidate_ip;
        CHECK(lume_ipv4ll_on_conflict(&sm1, cur, tc) == LUME_IPV4LL_ACT_NONE);
        CHECK(sm1.candidate_ip != cur);
        CHECK(lume_ipv4ll_is_valid_host_ip(sm1.candidate_ip));
        if (sm1.conflict_count >= LUME_IPV4LL_MAX_CONFLICTS) {
            CHECK(sm1.rate_limited);
            CHECK(sm1.next_event_ms == tc + LUME_IPV4LL_RATE_LIMIT_MS);
        }
        tc += 10u;
    }

    /* Carrier loss resets cleanly */
    CHECK(lume_ipv4ll_on_carrier(&sm1, false, tc + 100u) == LUME_IPV4LL_ACT_NONE);
    CHECK(sm1.phase == LUME_IPV4LL_INIT);
}

static void test_rfc6762_mdns_roundtrip_and_malformed_rejection(void) {
    /* 1. PTR query round-trip (_lumeworkspace._tcp.local. and _lumehub._tcp.local.) */
    uint8_t qbuf[512];
    size_t qlen = 0u;
    CHECK(lume_mdns_build_ptr_query(LUME_MDNS_SERVICE_WORKSPACE, true, qbuf, sizeof(qbuf), &qlen) == 0);
    LumeMdnsParsedPacket parsed;
    CHECK(lume_mdns_parse_packet(qbuf, qlen, &parsed) == 0);
    CHECK(!parsed.is_response && parsed.question_count == 1u);
    CHECK(strcmp(parsed.questions[0].qname, LUME_MDNS_SERVICE_WORKSPACE) == 0);
    CHECK(parsed.questions[0].qtype == LUME_DNS_TYPE_PTR);
    CHECK(parsed.questions[0].qclass == LUME_DNS_CLASS_IN);
    CHECK(parsed.questions[0].unicast_response);

    /* 2. Full DNS-SD response round-trip (PTR + SRV + TXT + A) */
    LumeMdnsServiceRecord rec;
    memset(&rec, 0, sizeof(rec));
    (void)snprintf(rec.service_type, sizeof(rec.service_type), "%s", LUME_MDNS_SERVICE_HUB);
    (void)snprintf(rec.instance_name, sizeof(rec.instance_name), "lumebox._lumehub._tcp.local.");
    (void)snprintf(rec.target_host, sizeof(rec.target_host), "lumebox.local.");
    rec.priority = 0u;
    rec.weight = 0u;
    rec.port = 7443u;
    rec.ttl_sec = 120u;
    rec.has_ipv4 = true;
    rec.ipv4_host_order = 0xA9FE2A07u; /* 169.254.42.7 */
    rec.txt_count = 2u;
    (void)snprintf(rec.txt[0], sizeof(rec.txt[0]), "ver=1");
    (void)snprintf(rec.txt[1], sizeof(rec.txt[1]), "mode=wired_ipv4ll");

    uint8_t rbuf[1024];
    size_t rlen = 0u;
    CHECK(lume_mdns_build_service_response(&rec, rbuf, sizeof(rbuf), &rlen) == 0);
    CHECK(lume_mdns_parse_packet(rbuf, rlen, &parsed) == 0);
    CHECK(parsed.is_response && parsed.authoritative && parsed.has_service && parsed.total_rrs == 4u);
    CHECK(strcmp(parsed.service.service_type, LUME_MDNS_SERVICE_HUB) == 0);
    CHECK(strcmp(parsed.service.instance_name, "lumebox._lumehub._tcp.local.") == 0);
    CHECK(strcmp(parsed.service.target_host, "lumebox.local.") == 0);
    CHECK(parsed.service.port == 7443u);
    CHECK(parsed.service.has_ipv4 && parsed.service.ipv4_host_order == 0xA9FE2A07u);
    CHECK(parsed.service.txt_count == 2u);
    CHECK(strcmp(parsed.service.txt[0], "ver=1") == 0);
    CHECK(strcmp(parsed.service.txt[1], "mode=wired_ipv4ll") == 0);

    /* 3. Malformed packets MUST be rejected with -EBADMSG */
    /* 3a. Truncated header */
    CHECK(lume_mdns_parse_packet(rbuf, 11u, &parsed) == -EBADMSG);
    /* 3b. Truncated payload */
    CHECK(lume_mdns_parse_packet(rbuf, rlen - 3u, &parsed) == -EBADMSG);
    /* 3c. Direct self-loop compression pointer at offset 12 (0xC0 0x0C) */
    uint8_t loop_self[18] = {0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0xC0, 0x0C, 0, 12, 0, 1};
    CHECK(lume_mdns_parse_packet(loop_self, sizeof(loop_self), &parsed) == -EBADMSG);
    /* 3d. Mutual 2-hop pointer loop (offset 12 -> 16, offset 16 -> 12) */
    uint8_t loop_two[22] = {
        0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0,
        1, 'a', 0xC0, 0x10,
        1, 'b', 0xC0, 0x0C,
        0, 12
    };
    CHECK(lume_mdns_parse_packet(loop_two, sizeof(loop_two), &parsed) == -EBADMSG);
    /* 3e. Reserved label prefix bits (0x40) */
    uint8_t bad_label[18] = {0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0x41, 'a', 0, 0, 12, 0};
    CHECK(lume_mdns_parse_packet(bad_label, sizeof(bad_label), &parsed) == -EBADMSG);
    /* 3f. Bad A record rdlength != 4 */
    uint8_t bad_a[28] = {
        0, 0, 0x84, 0x00, 0, 0, 0, 1, 0, 0, 0, 0,
        1, 'h', 0,
        0, 1, 0, 1, 0, 0, 0, 60, 0, 3, /* rdlength = 3! */
        169, 254, 1
    };
    CHECK(lume_mdns_parse_packet(bad_a, sizeof(bad_a), &parsed) == -EBADMSG);
    /* 3g. TXT entry length overflowing rdlength */
    uint8_t bad_txt[28] = {
        0, 0, 0x84, 0x00, 0, 0, 0, 1, 0, 0, 0, 0,
        1, 't', 0,
        0, 16, 0, 1, 0, 0, 0, 60, 0, 3,
        10, 'a', 'b' /* declares 10 bytes inside 3-byte rdlength! */
    };
    CHECK(lume_mdns_parse_packet(bad_txt, sizeof(bad_txt), &parsed) == -EBADMSG);

    /* 4. Runtime backend probe (mock Avahi socket selects Avahi LGPL; missing falls back cleanly) */
    char tmp_avahi[] = "/tmp/lcap_avahi_XXXXXX";
    int afd = mkstemp(tmp_avahi);
    CHECK(afd >= 0);
    if (afd >= 0) {
        close(afd);
    }
    LumeMdnsBackendStatus bst;
    lume_mdns_probe_backend(tmp_avahi, &bst);
    CHECK(bst.avahi_socket_present && bst.preferred == LUME_MDNS_BACKEND_AVAHI_LGPL);
    (void)unlink(tmp_avahi);

    lume_mdns_probe_backend("/tmp/lcap_no_such_avahi_socket", &bst);
    CHECK(!bst.avahi_socket_present && bst.cleanroom_multicast_ready);
#if defined(__APPLE__)
    CHECK(bst.preferred == LUME_MDNS_BACKEND_OS_BONJOUR);
#else
    CHECK(bst.preferred == LUME_MDNS_BACKEND_MULTICAST_CLEANROOM);
#endif
}

static void test_honest_platform_guidance_matrix(void) {
    LumeOfflinePlatform plat;
    CHECK(lume_offline_platform_parse("invalid_box", &plat) == -EINVAL);

    /* RK3588 Linux Flagship */
    CHECK(lume_offline_platform_parse("rk3588", &plat) == 0);
    const LumePlatformGuidance* g3588 = lume_offline_get_guidance(plat);
    CHECK(g3588 != NULL);
    CHECK(g3588->fixed_ssid_softap && !g3588->usb_consent_prompt_required);
    CHECK(g3588->native_hdmirx_dmabuf && g3588->v4l2_uvc_dmabuf && g3588->native_hidraw_imu);
    CHECK(g3588->iphone_ipheth_supported && g3588->ipv4ll_ethernet_supported && g3588->esp_hid_supported);

    /* NUC Linux Flagship */
    CHECK(lume_offline_platform_parse("nuc", &plat) == 0);
    const LumePlatformGuidance* gnuc = lume_offline_get_guidance(plat);
    CHECK(gnuc != NULL && gnuc->fixed_ssid_softap && !gnuc->native_hdmirx_dmabuf && gnuc->v4l2_uvc_dmabuf);

    /* RK3566 Android Non-Root (honest sandbox disclosure) */
    CHECK(lume_offline_platform_parse("rk3566_android_nonroot", &plat) == 0);
    const LumePlatformGuidance* gnr = lume_offline_get_guidance(plat);
    CHECK(gnr != NULL);
    CHECK(!gnr->fixed_ssid_softap);
    CHECK(gnr->usb_consent_prompt_required);
    CHECK(!gnr->native_hdmirx_dmabuf && !gnr->v4l2_uvc_dmabuf && !gnr->iphone_ipheth_supported);

    char json[4096], text[4096];
    CHECK(lume_offline_format_guidance_json(gnr, json, sizeof(json), NULL) == 0);
    CHECK(strstr(json, "LocalOnlyHotspot") != NULL);
    CHECK(strstr(json, "UsbManager.requestPermission") != NULL);
    CHECK(strstr(json, "\"fixed_ssid_softap\":false") != NULL);
    CHECK(strstr(json, "\"usb_consent_prompt_required\":true") != NULL);
    CHECK(strstr(json, "\"iphone_ipheth_supported\":false") != NULL);

    CHECK(lume_offline_format_guidance_text(gnr, text, sizeof(text), NULL) == 0);
    CHECK(strstr(text, "LocalOnlyHotspot") != NULL);

    /* RK3566 Android Provisioned (dev/root notes) */
    CHECK(lume_offline_platform_parse("rk3566_android_provisioned", &plat) == 0);
    const LumePlatformGuidance* gprov = lume_offline_get_guidance(plat);
    CHECK(gprov != NULL && !gprov->usb_consent_prompt_required);
    CHECK(lume_offline_format_guidance_json(gprov, json, sizeof(json), NULL) == 0);
    CHECK(strstr(json, "ADB") != NULL);
}

typedef struct BadUsbmuxSrv {
    int listen_fd;
    int mode; /* 0 = immediate close (SIGPIPE check), 1 = bad version/tag, 2 = non-plist body */
} BadUsbmuxSrv;

static void* bad_usbmux_thread(void* arg) {
    BadUsbmuxSrv* s = (BadUsbmuxSrv*)arg;
    int cfd = accept(s->listen_fd, NULL, NULL);
    if (cfd < 0) {
        return NULL;
    }
#ifdef SO_NOSIGPIPE
    {
        int no_sigpipe = 1;
        (void)setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, (socklen_t)sizeof(no_sigpipe));
    }
#endif
#ifdef MSG_NOSIGNAL
    const int send_flags = MSG_NOSIGNAL;
#else
    const int send_flags = 0;
#endif
    if (s->mode == 0) {
        /* Immediate close to exercise broken-pipe handling without SIGPIPE crash. */
        close(cfd);
        return NULL;
    }
    uint8_t req[512];
    (void)recv(cfd, req, sizeof(req), 0);
    static const char k_fake[] = "<key>DeviceID</key><integer>9</integer>";
    size_t blen = sizeof(k_fake) - 1u;
    uint8_t hdr[16];
    put_le32_test(hdr + 0, (uint32_t)(16u + blen));
    put_le32_test(hdr + 4, (s->mode == 1) ? 99u : 1u); /* bad version in mode 1 */
    put_le32_test(hdr + 8, 8u);
    put_le32_test(hdr + 12, (s->mode == 1) ? 7u : 1u); /* bad tag in mode 1 */
    (void)send(cfd, hdr, sizeof(hdr), send_flags);
    (void)send(cfd, k_fake, blen, send_flags);
    close(cfd);
    return NULL;
}

static void test_audit_regressions_usbmux_json_and_mdns(void) {
    /* 1. P1 #7 & P2 #10: usbmuxd immediate disconnect (no SIGPIPE) + bad header / non-plist rejection */
    for (int mode = 0; mode < 3; ++mode) {
        char root[] = "/tmp/lcap_badmux_XXXXXX";
        CHECK(mkdtemp(root) != NULL);
        char sock_path[96];
        (void)snprintf(sock_path, sizeof(sock_path), "%s/mux", root);
        int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(lfd >= 0);
        struct sockaddr_un un;
        memset(&un, 0, sizeof(un));
        un.sun_family = AF_UNIX;
        (void)snprintf(un.sun_path, sizeof(un.sun_path), "%s", sock_path);
        CHECK(bind(lfd, (struct sockaddr*)&un, (socklen_t)sizeof(un)) == 0);
        CHECK(listen(lfd, 2) == 0);

        BadUsbmuxSrv srv = {.listen_fd = lfd, .mode = mode};
        pthread_t th;
        CHECK(pthread_create(&th, NULL, bad_usbmux_thread, &srv) == 0);

        LumeIphoneProbeConfig cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.sysfs_net_dir = "/tmp/lcap_no_sysfs";
        cfg.usbmuxd_socket_path = sock_path;
        cfg.probe_usbmuxd_plist = true;
        cfg.socket_timeout_ms = 300u;

        LumeIphoneUsbStatus st;
        CHECK(lume_offline_probe_iphone_usb(&cfg, &st) == 0);
        pthread_join(th, NULL);
        close(lfd);
        (void)unlink(sock_path);
        (void)rmdir(root);

        CHECK(st.usbmuxd_socket_present && st.usbmuxd_reachable);
        CHECK(st.usbmuxd_device_count == 0u && !st.ready);
    }

    /* 2. P2 #11: JSON escaping in iphone_usb formatter */
    LumeIphoneUsbStatus esc_st;
    memset(&esc_st, 0, sizeof(esc_st));
    esc_st.iface_count = 1u;
    (void)snprintf(esc_st.ifaces[0].ifname, sizeof(esc_st.ifaces[0].ifname), "eth0");
    (void)snprintf(esc_st.ifaces[0].mac, sizeof(esc_st.ifaces[0].mac), "02:aa\"\\bb");
    (void)snprintf(esc_st.ifaces[0].ipv4, sizeof(esc_st.ifaces[0].ipv4), "169.254.1.2");
    char jbuf[512];
    CHECK(lume_offline_format_iphone_usb_json(&esc_st, jbuf, sizeof(jbuf), NULL) == 0);
    CHECK(strstr(jbuf, "02:aa\\\"\\\\bb") != NULL);

    /* 3. P2 #9: mDNS header pointer (<12), monotonic min_ptr_bound loop, UTF-8 labels, RR correlation */
    LumeMdnsParsedPacket parsed;

    /* 3a. Pointer into 12-byte header (ptr = 4) MUST fail */
    uint8_t ptr_hdr[18] = {0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0xC0, 0x04, 0, 12, 0, 1};
    CHECK(lume_mdns_parse_packet(ptr_hdr, sizeof(ptr_hdr), &parsed) == -EBADMSG);

    /* 3b. Subtle monotonic pointer loop:
     * offset 12: [1,'a', 1,'b', 0xC0, 0x0E] (ptr at 16 -> 14, i.e. back into same label chain!)
     * offset 18: [0xC0, 0x0C] (jumps 18 -> 12, sets min_ptr_bound = 12; then at 16 sees ptr=14 >= 12 -> REJECT!) */
    uint8_t mono_loop[24] = {
        0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0,
        1, 'a', 1, 'b', 0xC0, 0x0E,
        0xC0, 0x0C, 0, 12, 0, 1
    };
    CHECK(lume_mdns_parse_packet(mono_loop, sizeof(mono_loop), &parsed) == -EBADMSG);

    /* 3c. Valid RFC 6763 UTF-8 instance label round-trip (U+00E9 = 0xC3 0xA9) */
    LumeMdnsServiceRecord urec;
    memset(&urec, 0, sizeof(urec));
    (void)snprintf(urec.service_type, sizeof(urec.service_type), "%s", LUME_MDNS_SERVICE_HUB);
    (void)snprintf(urec.instance_name, sizeof(urec.instance_name), "Caf\xC3\xA9 Box._lumehub._tcp.local.");
    (void)snprintf(urec.target_host, sizeof(urec.target_host), "cafebox.local.");
    urec.port = 7443u;
    urec.has_ipv4 = true;
    urec.ipv4_host_order = 0xA9FE0506u;
    uint8_t ubuf[512];
    size_t ulen = 0u;
    CHECK(lume_mdns_build_service_response(&urec, ubuf, sizeof(ubuf), &ulen) == 0);
    CHECK(lume_mdns_parse_packet(ubuf, ulen, &parsed) == 0);
    CHECK(strcmp(parsed.service.instance_name, "Caf\xC3\xA9 Box._lumehub._tcp.local.") == 0);

    /* 3d. Invalid UTF-8 byte (0xFF) in label rejected */
    uint8_t bad_utf8[20] = {0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 2, 'a', 0xFF, 0, 0, 12, 0, 1};
    CHECK(lume_mdns_parse_packet(bad_utf8, sizeof(bad_utf8), &parsed) == -EBADMSG);

    /* 3e. RR owner correlation: decoy SRV/TXT/A for another service/host MUST be ignored */
    uint8_t corr_pkt[512];
    size_t cpos = 12u;
    memset(corr_pkt, 0, sizeof(corr_pkt));
    lume_cap_put_be16(corr_pkt + 2u, 0x8400u);
    lume_cap_put_be16(corr_pkt + 6u, 7u); /* 1 PTR + 2 SRV + 2 TXT + 2 A */

    /* Helper inline manual wire build for correlation verification */
    /* RR1: PTR _lumehub._tcp.local -> box1._lumehub._tcp.local */
    static const uint8_t k_rrs_prefix[] = {
        /* owner: _lumehub._tcp.local. */
        8,'_','l','u','m','e','h','u','b', 4,'_','t','c','p', 5,'l','o','c','a','l', 0,
        0,12, 0,1, 0,0,0,120, 0,26,
        4,'b','o','x','1', 8,'_','l','u','m','e','h','u','b', 4,'_','t','c','p', 5,'l','o','c','a','l', 0,
        /* RR2 (DECOY SRV): other._lumehub._tcp.local -> other.local:9999 */
        5,'o','t','h','e','r', 8,'_','l','u','m','e','h','u','b', 4,'_','t','c','p', 5,'l','o','c','a','l', 0,
        0,33, 0x80,1, 0,0,0,120, 0,19,
        0,0, 0,0, 0x27,0x0F, 5,'o','t','h','e','r', 5,'l','o','c','a','l', 0,
        /* RR3 (DECOY TXT): other._lumehub._tcp.local -> "bad=1" */
        5,'o','t','h','e','r', 8,'_','l','u','m','e','h','u','b', 4,'_','t','c','p', 5,'l','o','c','a','l', 0,
        0,16, 0x80,1, 0,0,0,120, 0,6, 5,'b','a','d','=','1',
        /* RR4 (DECOY A): other.local -> 169.254.99.99 */
        5,'o','t','h','e','r', 5,'l','o','c','a','l', 0,
        0,1, 0x80,1, 0,0,0,120, 0,4, 169,254,99,99,
        /* RR5 (REAL SRV): box1._lumehub._tcp.local -> box1.local:7443 */
        4,'b','o','x','1', 8,'_','l','u','m','e','h','u','b', 4,'_','t','c','p', 5,'l','o','c','a','l', 0,
        0,33, 0x80,1, 0,0,0,120, 0,18,
        0,0, 0,0, 0x1D,0x13, 4,'b','o','x','1', 5,'l','o','c','a','l', 0,
        /* RR6 (REAL TXT): box1._lumehub._tcp.local -> "ok=1" */
        4,'b','o','x','1', 8,'_','l','u','m','e','h','u','b', 4,'_','t','c','p', 5,'l','o','c','a','l', 0,
        0,16, 0x80,1, 0,0,0,120, 0,5, 4,'o','k','=','1',
        /* RR7 (REAL A): box1.local -> 169.254.42.7 */
        4,'b','o','x','1', 5,'l','o','c','a','l', 0,
        0,1, 0x80,1, 0,0,0,120, 0,4, 169,254,42,7
    };
    memcpy(corr_pkt + cpos, k_rrs_prefix, sizeof(k_rrs_prefix));
    cpos += sizeof(k_rrs_prefix);

    CHECK(lume_mdns_parse_packet(corr_pkt, cpos, &parsed) == 0);
    CHECK(parsed.has_service);
    CHECK(strcmp(parsed.service.instance_name, "box1._lumehub._tcp.local.") == 0);
    CHECK(strcmp(parsed.service.target_host, "box1.local.") == 0);
    CHECK(parsed.service.port == 7443u);
    CHECK(parsed.service.txt_count == 1u && strcmp(parsed.service.txt[0], "ok=1") == 0);
    CHECK(parsed.service.has_ipv4 && parsed.service.ipv4_host_order == 0xA9FE2A07u);
}

int main(void) {
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif
    test_iphone_ipheth_and_usbmuxd_probe();
    test_rfc3927_ipv4ll_state_machine();
    test_rfc6762_mdns_roundtrip_and_malformed_rejection();
    test_honest_platform_guidance_matrix();
    test_audit_regressions_usbmux_json_and_mdns();

    if (g_failures != 0) {
        fprintf(stderr, "test_offline_net: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_offline_net: ALL PASSED\n");
    return 0;
}
