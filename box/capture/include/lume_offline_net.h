/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Offline zero-router wired auto-discovery and honest platform guidance:
 *   1. iPhone USB ipheth + usbmuxd non-destructive auto-detector
 *   2. PC Ethernet direct-connect RFC 3927 IPv4LL (169.254.1.0 - 169.254.254.255)
 *   3. Clean-room RFC 6762 / RFC 6763 mDNS / DNS-SD wire codec & runtime backend probe
 *      (Avahi LGPL / OS Bonjour / mdns-sd-compatible multicast; ZERO APSL-2.0 linking)
 *   4. Honest platform offline hotspot & USB consent guidance matrix
 */

#ifndef LUME_OFFLINE_NET_H
#define LUME_OFFLINE_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. iPhone USB (ipheth + usbmuxd) Auto-Detector
 * ============================================================================ */

#define LUME_OFFLINE_MAX_IFACES     8u
#define LUME_OFFLINE_IFNAME_MAX     16u
#define LUME_OFFLINE_ADDR_STR_MAX   64u
#define LUME_OFFLINE_MAC_STR_MAX    24u

typedef struct LumeIphoneIphethIface {
    char ifname[LUME_OFFLINE_IFNAME_MAX];
    char mac[LUME_OFFLINE_MAC_STR_MAX];
    char ipv4[LUME_OFFLINE_ADDR_STR_MAX];
    char ipv6[LUME_OFFLINE_ADDR_STR_MAX];
    bool carrier_up;
    bool ipv4_ready;
    bool ipv6_ready;
    bool link_ready;
} LumeIphoneIphethIface;

typedef struct LumeIphoneUsbStatus {
    LumeIphoneIphethIface ifaces[LUME_OFFLINE_MAX_IFACES];
    size_t iface_count;
    bool usbmuxd_socket_present;
    bool usbmuxd_reachable;
    uint32_t usbmuxd_device_count;
    bool ready;
} LumeIphoneUsbStatus;

/* Optional hook to supply interface IPv4/IPv6 addresses in mock/CI environments. */
typedef int (*LumeOfflineAddrProbeFn)(void* ctx,
                                      const char* ifname,
                                      char* out_ipv4,
                                      size_t ipv4_cap,
                                      char* out_ipv6,
                                      size_t ipv6_cap);

typedef struct LumeIphoneProbeConfig {
    const char* sysfs_net_dir;       /* default: "/sys/class/net" */
    const char* usbmuxd_socket_path; /* default: "/var/run/usbmuxd" */
    bool probe_usbmuxd_plist;        /* if true, sends read-only ListDevices plist query */
    uint32_t socket_timeout_ms;      /* default: 200 ms */
    LumeOfflineAddrProbeFn addr_fn;  /* NULL -> OS getifaddrs() */
    void* addr_ctx;
} LumeIphoneProbeConfig;

/* Non-destructively probes ipheth interfaces and usbmuxd readiness. */
int lume_offline_probe_iphone_usb(const LumeIphoneProbeConfig* cfg, LumeIphoneUsbStatus* out);

/* Formats LumeIphoneUsbStatus as a single JSON object. */
int lume_offline_format_iphone_usb_json(const LumeIphoneUsbStatus* st,
                                        char* out,
                                        size_t out_cap,
                                        size_t* out_len);

/* ============================================================================
 * 2. PC Ethernet Direct-Connect RFC 3927 IPv4LL (169.254.0.0/16)
 * ============================================================================ */

/* RFC 3927 §9 timing & conflict parameters */
#define LUME_IPV4LL_PROBE_WAIT_MS          1000u
#define LUME_IPV4LL_PROBE_NUM              3u
#define LUME_IPV4LL_PROBE_MIN_MS           1000u
#define LUME_IPV4LL_PROBE_MAX_MS           2000u
#define LUME_IPV4LL_ANNOUNCE_WAIT_MS       2000u
#define LUME_IPV4LL_ANNOUNCE_NUM           2u
#define LUME_IPV4LL_ANNOUNCE_INTERVAL_MS   2000u
#define LUME_IPV4LL_MAX_CONFLICTS          10u
#define LUME_IPV4LL_RATE_LIMIT_MS          60000u
#define LUME_IPV4LL_DEFEND_INTERVAL_MS     10000u

/* RFC 3927 §2.1 usable link-local range: 169.254.1.0 .. 169.254.254.255 */
#define LUME_IPV4LL_FIRST_HOST_IP          0xA9FE0100u /* 169.254.1.0 */
#define LUME_IPV4LL_LAST_HOST_IP           0xA9FEFEFFu /* 169.254.254.255 */
#define LUME_IPV4LL_USABLE_ADDR_COUNT      65024u      /* 254 * 256 */

typedef enum LumeIpv4llPhase {
    LUME_IPV4LL_INIT       = 0,
    LUME_IPV4LL_PROBING    = 1,
    LUME_IPV4LL_ANNOUNCING = 2,
    LUME_IPV4LL_BOUND      = 3
} LumeIpv4llPhase;

typedef enum LumeIpv4llAction {
    LUME_IPV4LL_ACT_NONE         = 0,
    LUME_IPV4LL_ACT_ARP_PROBE    = 1,
    LUME_IPV4LL_ACT_ARP_ANNOUNCE = 2,
    LUME_IPV4LL_ACT_BOUND        = 3,
    LUME_IPV4LL_ACT_RELEASED     = 4
} LumeIpv4llAction;

typedef struct LumeIpv4llMachine {
    uint8_t mac[6];
    uint64_t prng_state;
    LumeIpv4llPhase phase;
    uint32_t candidate_ip;       /* Host byte order */
    uint32_t probes_sent;
    uint32_t announces_sent;
    uint32_t conflict_count;
    uint64_t next_event_ms;
    uint64_t last_defend_ms;
    bool carrier_up;
    bool has_defended;
    bool rate_limited;
} LumeIpv4llMachine;

typedef struct LumeWiredEthIface {
    char ifname[LUME_OFFLINE_IFNAME_MAX];
    char mac_str[LUME_OFFLINE_MAC_STR_MAX];
    uint8_t mac[6];
    bool mac_valid;
    bool carrier_up;
    int32_t speed_mbps;
} LumeWiredEthIface;

/* Validates strictly 169.254.1.0 <= ip <= 169.254.254.255 (excludes .0.0/24 and .255.0/24). */
bool lume_ipv4ll_is_valid_host_ip(uint32_t ip_host_order);

/* Formats a host-byte-order IPv4 address as dotted-decimal ASCII ("169.254.x.y"). */
int lume_ipv4ll_format_ip(uint32_t ip_host_order, char* out, size_t out_cap);

/* Initializes RFC 3927 IPv4LL state machine deterministically seeded from the 6-byte MAC. */
int lume_ipv4ll_init(LumeIpv4llMachine* sm, const uint8_t mac[6], uint64_t now_ms);

/* Notifies carrier state change (link up starts probing; link down releases address). */
LumeIpv4llAction lume_ipv4ll_on_carrier(LumeIpv4llMachine* sm, bool carrier_up, uint64_t now_ms);

/* Advances timers at now_ms and returns the next protocol action to perform. */
LumeIpv4llAction lume_ipv4ll_tick(LumeIpv4llMachine* sm, uint64_t now_ms);

/* Handles an incoming ARP conflict for conflicting_ip (host byte order).
 * In PROBING/ANNOUNCING: picks a fresh IP (entering 60 s backoff after >= 10 conflicts).
 * In BOUND: defends once with gratuitous ARP; a second conflict within 10 s re-probes. */
LumeIpv4llAction lume_ipv4ll_on_conflict(LumeIpv4llMachine* sm,
                                         uint32_t conflicting_ip,
                                         uint64_t now_ms);

/* Detects wired Ethernet interfaces and carrier status (injectable sysfs_net_dir for tests). */
int lume_offline_probe_wired_eth(const char* sysfs_net_dir,
                                 LumeWiredEthIface* out_ifaces,
                                 size_t max_ifaces,
                                 size_t* out_count);

/* ============================================================================
 * 3. Clean-Room RFC 6762 / RFC 6763 mDNS / DNS-SD Wire Codec & Backend Probe
 * ============================================================================ */

#define LUME_MDNS_MULTICAST_IPV4     "224.0.0.251"
#define LUME_MDNS_PORT               5353u
#define LUME_MDNS_SERVICE_WORKSPACE  "_lumeworkspace._tcp.local."
#define LUME_MDNS_SERVICE_HUB        "_lumehub._tcp.local."
#define LUME_MDNS_NAME_MAX           256u
#define LUME_MDNS_MAX_TXT            8u
#define LUME_MDNS_TXT_ENTRY_MAX      128u
#define LUME_MDNS_MAX_QUESTIONS      8u
#define LUME_MDNS_MAX_RECORDS        16u

#define LUME_DNS_TYPE_A              1u
#define LUME_DNS_TYPE_PTR            12u
#define LUME_DNS_TYPE_TXT            16u
#define LUME_DNS_TYPE_SRV            33u
#define LUME_DNS_CLASS_IN            1u
#define LUME_DNS_CLASS_FLUSH         0x8000u

typedef enum LumeMdnsBackendKind {
    LUME_MDNS_BACKEND_MULTICAST_CLEANROOM = 1, /* Clean-room RFC 6762 UDP multicast (mdns-sd compatible) */
    LUME_MDNS_BACKEND_AVAHI_LGPL          = 2, /* Linux runtime Avahi daemon (LGPL-2.1+) */
    LUME_MDNS_BACKEND_OS_BONJOUR          = 3  /* macOS OS-provided system Bonjour (never statically linked) */
} LumeMdnsBackendKind;

typedef struct LumeMdnsBackendStatus {
    LumeMdnsBackendKind preferred;
    bool avahi_socket_present;
    bool os_bonjour_available;
    bool cleanroom_multicast_ready;
    const char* name;
    const char* license_note;
} LumeMdnsBackendStatus;

typedef struct LumeMdnsServiceRecord {
    char service_type[LUME_MDNS_NAME_MAX]; /* e.g. "_lumeworkspace._tcp.local." */
    char instance_name[LUME_MDNS_NAME_MAX]; /* e.g. "lumebox-1._lumeworkspace._tcp.local." */
    char target_host[LUME_MDNS_NAME_MAX];  /* e.g. "lumebox-1.local." */
    uint16_t priority;
    uint16_t weight;
    uint16_t port;
    uint32_t ttl_sec;
    uint32_t ipv4_host_order;              /* 0 if absent */
    bool has_ipv4;
    size_t txt_count;
    char txt[LUME_MDNS_MAX_TXT][LUME_MDNS_TXT_ENTRY_MAX];
} LumeMdnsServiceRecord;

typedef struct LumeMdnsQuestion {
    char qname[LUME_MDNS_NAME_MAX];
    uint16_t qtype;
    uint16_t qclass;
    bool unicast_response;
} LumeMdnsQuestion;

typedef struct LumeMdnsParsedPacket {
    uint16_t id;
    uint16_t flags;
    bool is_response;
    bool authoritative;
    size_t question_count;
    LumeMdnsQuestion questions[LUME_MDNS_MAX_QUESTIONS];
    bool has_service;
    LumeMdnsServiceRecord service;
    size_t total_rrs;
} LumeMdnsParsedPacket;

/* Encodes an RFC 6762 PTR query for service_type (e.g. LUME_MDNS_SERVICE_WORKSPACE). */
int lume_mdns_build_ptr_query(const char* service_type,
                              bool unicast_response,
                              uint8_t* out,
                              size_t out_cap,
                              size_t* out_len);

/* Encodes an RFC 6762/6763 DNS-SD response carrying PTR + SRV + TXT (+ optional A). */
int lume_mdns_build_service_response(const LumeMdnsServiceRecord* rec,
                                     uint8_t* out,
                                     size_t out_cap,
                                     size_t* out_len);

/* Strictly decodes and validates an RFC 6762/6763 mDNS packet, rejecting truncated
 * frames, compression pointer loops, illegal label encodings, and malformed RDATA. */
int lume_mdns_parse_packet(const uint8_t* pkt, size_t len, LumeMdnsParsedPacket* out);

/* Probes runtime mDNS backend availability (injectable avahi_socket_path for tests). */
void lume_mdns_probe_backend(const char* avahi_socket_path, LumeMdnsBackendStatus* out);

/* ============================================================================
 * 4. Honest Platform Offline Hotspot & USB Guidance
 * ============================================================================ */

typedef enum LumeOfflinePlatform {
    LUME_PLATFORM_RK3588                    = 1,
    LUME_PLATFORM_NUC                       = 2,
    LUME_PLATFORM_RK3566_ANDROID_NONROOT    = 3,
    LUME_PLATFORM_RK3566_ANDROID_PROVISIONED = 4
} LumeOfflinePlatform;

typedef struct LumePlatformGuidance {
    LumeOfflinePlatform platform;
    const char* id;
    const char* display_name;
    const char* os_family;
    const char* softap_mode;
    const char* softap_summary;
    const char* usb_policy_summary;
    const char* capture_summary;
    const char* wired_discovery_summary;
    const char* limitations_summary;
    bool fixed_ssid_softap;
    bool usb_consent_prompt_required;
    bool native_hdmirx_dmabuf;
    bool v4l2_uvc_dmabuf;
    bool native_hidraw_imu;
    bool iphone_ipheth_supported;
    bool ipv4ll_ethernet_supported;
    bool esp_hid_supported;
} LumePlatformGuidance;

/* Parses CLI platform string ("rk3588"|"nuc"|"rk3566_android_nonroot"|"rk3566_android_provisioned"). */
int lume_offline_platform_parse(const char* name, LumeOfflinePlatform* out);

/* Returns static read-only honest platform capability & constraint guidance. */
const LumePlatformGuidance* lume_offline_get_guidance(LumeOfflinePlatform platform);

/* Formats guidance as structured JSON. */
int lume_offline_format_guidance_json(const LumePlatformGuidance* g,
                                      char* out,
                                      size_t out_cap,
                                      size_t* out_len);

/* Formats guidance as human-readable operator instructions. */
int lume_offline_format_guidance_text(const LumePlatformGuidance* g,
                                      char* out,
                                      size_t out_cap,
                                      size_t* out_len);

#ifdef __cplusplus
}
#endif

#endif /* LUME_OFFLINE_NET_H */
