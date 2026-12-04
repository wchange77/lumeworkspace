/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Offline PC Ethernet Direct-Connect:
 *  1. RFC 3927 IPv4LL (169.254.1.0 .. 169.254.254.255) state machine with
 *     deterministic MAC-seeded selection, ARP probe/announce, and conflict backoff.
 *  2. Wired Ethernet carrier detector.
 *  3. Clean-room RFC 6762 / RFC 6763 mDNS / DNS-SD wire codec & runtime backend probe
 *     (prefers Avahi LGPL on Linux, OS Bonjour on macOS, or clean-room RFC 6762
 *     multicast compatible with Rust mdns-sd; ZERO APSL-2.0 static linking).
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

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <net/if_dl.h>
#endif

/* ============================================================================
 * Part 1: RFC 3927 IPv4LL State Machine
 * ============================================================================ */

bool lume_ipv4ll_is_valid_host_ip(uint32_t ip_host_order) {
    if ((ip_host_order >> 16) != 0xA9FEu) {
        return false;
    }
    uint32_t octet3 = (ip_host_order >> 8) & 0xFFu;
    return octet3 >= 1u && octet3 <= 254u;
}

int lume_ipv4ll_format_ip(uint32_t ip_host_order, char* out, size_t out_cap) {
    if (!out || out_cap < 16u) {
        return -EINVAL;
    }
    int n = snprintf(out, out_cap, "%u.%u.%u.%u",
                     (unsigned)((ip_host_order >> 24) & 0xFFu),
                     (unsigned)((ip_host_order >> 16) & 0xFFu),
                     (unsigned)((ip_host_order >> 8) & 0xFFu),
                     (unsigned)(ip_host_order & 0xFFu));
    return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOBUFS;
}

static uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static uint64_t seed_from_mac(const uint8_t mac[6]) {
    /* Deterministic FNV-1a 64-bit hash over the 6-byte hardware MAC address. */
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0u; i < 6u; ++i) {
        h ^= (uint64_t)mac[i];
        h *= 1099511628211ULL;
    }
    return h != 0ULL ? h : 0x5A17D15C01234567ULL;
}

static uint32_t pick_next_ipv4ll(LumeIpv4llMachine* sm, uint32_t avoid_ip) {
    for (unsigned attempt = 0u; attempt < 16u; ++attempt) {
        uint64_t r = splitmix64_next(&sm->prng_state);
        uint32_t idx = (uint32_t)(r % (uint64_t)LUME_IPV4LL_USABLE_ADDR_COUNT);
        uint32_t octet3 = 1u + (idx / 256u); /* strictly 1..254 */
        uint32_t octet4 = idx % 256u;        /* 0..255 */
        uint32_t ip = 0xA9FE0000u | (octet3 << 8) | octet4;
        if (ip != avoid_ip && lume_ipv4ll_is_valid_host_ip(ip)) {
            return ip;
        }
    }
    /* Guaranteed deterministic fallback inside 169.254.1.0 .. 169.254.254.255. */
    uint32_t fallback = (avoid_ip == LUME_IPV4LL_FIRST_HOST_IP)
                            ? (LUME_IPV4LL_FIRST_HOST_IP + 1u)
                            : LUME_IPV4LL_FIRST_HOST_IP;
    return fallback;
}

static uint64_t next_probe_wait_ms(LumeIpv4llMachine* sm) {
    return splitmix64_next(&sm->prng_state) % (uint64_t)(LUME_IPV4LL_PROBE_WAIT_MS + 1u);
}

static uint64_t next_probe_interval_ms(LumeIpv4llMachine* sm) {
    uint64_t span = (uint64_t)(LUME_IPV4LL_PROBE_MAX_MS - LUME_IPV4LL_PROBE_MIN_MS + 1u);
    return (uint64_t)LUME_IPV4LL_PROBE_MIN_MS + (splitmix64_next(&sm->prng_state) % span);
}

int lume_ipv4ll_init(LumeIpv4llMachine* sm, const uint8_t mac[6], uint64_t now_ms) {
    if (!sm || !mac) {
        return -EINVAL;
    }
    memset(sm, 0, sizeof(*sm));
    memcpy(sm->mac, mac, 6u);
    sm->prng_state = seed_from_mac(mac);
    sm->phase = LUME_IPV4LL_INIT;
    sm->candidate_ip = pick_next_ipv4ll(sm, 0u);
    sm->next_event_ms = now_ms;
    return 0;
}

LumeIpv4llAction lume_ipv4ll_on_carrier(LumeIpv4llMachine* sm, bool carrier_up, uint64_t now_ms) {
    if (!sm) {
        return LUME_IPV4LL_ACT_NONE;
    }
    if (!carrier_up) {
        bool was_bound = (sm->phase == LUME_IPV4LL_BOUND);
        sm->carrier_up = false;
        sm->phase = LUME_IPV4LL_INIT;
        sm->probes_sent = 0u;
        sm->announces_sent = 0u;
        sm->has_defended = false;
        sm->rate_limited = false;
        return was_bound ? LUME_IPV4LL_ACT_RELEASED : LUME_IPV4LL_ACT_NONE;
    }

    if (sm->carrier_up && sm->phase != LUME_IPV4LL_INIT) {
        return LUME_IPV4LL_ACT_NONE;
    }
    sm->carrier_up = true;
    sm->phase = LUME_IPV4LL_PROBING;
    sm->probes_sent = 0u;
    sm->announces_sent = 0u;
    sm->has_defended = false;
    sm->next_event_ms = now_ms + next_probe_wait_ms(sm);
    return LUME_IPV4LL_ACT_NONE;
}

LumeIpv4llAction lume_ipv4ll_tick(LumeIpv4llMachine* sm, uint64_t now_ms) {
    if (!sm || !sm->carrier_up) {
        return LUME_IPV4LL_ACT_NONE;
    }

    if (sm->phase == LUME_IPV4LL_PROBING) {
        if (now_ms < sm->next_event_ms) {
            return LUME_IPV4LL_ACT_NONE;
        }
        if (sm->probes_sent < LUME_IPV4LL_PROBE_NUM) {
            sm->probes_sent++;
            if (sm->probes_sent < LUME_IPV4LL_PROBE_NUM) {
                sm->next_event_ms = now_ms + next_probe_interval_ms(sm);
            } else {
                sm->next_event_ms = now_ms + LUME_IPV4LL_ANNOUNCE_WAIT_MS;
            }
            return LUME_IPV4LL_ACT_ARP_PROBE;
        }
        /* All 3 probes + ANNOUNCE_WAIT elapsed cleanly -> begin ANNOUNCING. */
        sm->phase = LUME_IPV4LL_ANNOUNCING;
        sm->announces_sent = 1u;
        sm->next_event_ms = now_ms + LUME_IPV4LL_ANNOUNCE_INTERVAL_MS;
        return LUME_IPV4LL_ACT_ARP_ANNOUNCE;
    }

    if (sm->phase == LUME_IPV4LL_ANNOUNCING) {
        if (now_ms < sm->next_event_ms) {
            return LUME_IPV4LL_ACT_NONE;
        }
        if (sm->announces_sent < LUME_IPV4LL_ANNOUNCE_NUM) {
            sm->announces_sent++;
            sm->next_event_ms = now_ms + LUME_IPV4LL_ANNOUNCE_INTERVAL_MS;
            return LUME_IPV4LL_ACT_ARP_ANNOUNCE;
        }
        sm->phase = LUME_IPV4LL_BOUND;
        sm->conflict_count = 0u;
        sm->rate_limited = false;
        sm->has_defended = false;
        return LUME_IPV4LL_ACT_BOUND;
    }

    return LUME_IPV4LL_ACT_NONE;
}

LumeIpv4llAction lume_ipv4ll_on_conflict(LumeIpv4llMachine* sm,
                                         uint32_t conflicting_ip,
                                         uint64_t now_ms) {
    if (!sm || !sm->carrier_up || conflicting_ip != sm->candidate_ip) {
        return LUME_IPV4LL_ACT_NONE;
    }

    if (sm->phase == LUME_IPV4LL_BOUND) {
        /* RFC 3927 §2.5: defend once per DEFEND_INTERVAL (10 s); 2nd conflict abandons IP. */
        if (!sm->has_defended ||
            (now_ms >= sm->last_defend_ms && (now_ms - sm->last_defend_ms) >= LUME_IPV4LL_DEFEND_INTERVAL_MS)) {
            sm->has_defended = true;
            sm->last_defend_ms = now_ms;
            return LUME_IPV4LL_ACT_ARP_ANNOUNCE;
        }
        sm->conflict_count++;
        sm->candidate_ip = pick_next_ipv4ll(sm, sm->candidate_ip);
        sm->phase = LUME_IPV4LL_PROBING;
        sm->probes_sent = 0u;
        sm->announces_sent = 0u;
        sm->has_defended = false;
        if (sm->conflict_count >= LUME_IPV4LL_MAX_CONFLICTS) {
            sm->rate_limited = true;
            sm->next_event_ms = now_ms + LUME_IPV4LL_RATE_LIMIT_MS;
        } else {
            sm->rate_limited = false;
            sm->next_event_ms = now_ms + next_probe_wait_ms(sm);
        }
        return LUME_IPV4LL_ACT_RELEASED;
    }

    if (sm->phase == LUME_IPV4LL_PROBING || sm->phase == LUME_IPV4LL_ANNOUNCING) {
        sm->conflict_count++;
        sm->candidate_ip = pick_next_ipv4ll(sm, sm->candidate_ip);
        sm->phase = LUME_IPV4LL_PROBING;
        sm->probes_sent = 0u;
        sm->announces_sent = 0u;
        if (sm->conflict_count >= LUME_IPV4LL_MAX_CONFLICTS) {
            sm->rate_limited = true;
            sm->next_event_ms = now_ms + LUME_IPV4LL_RATE_LIMIT_MS;
        } else {
            sm->rate_limited = false;
            sm->next_event_ms = now_ms + next_probe_wait_ms(sm);
        }
    }
    return LUME_IPV4LL_ACT_NONE;
}

/* ============================================================================
 * Part 2: Wired Ethernet Carrier Detector
 * ============================================================================ */

static bool read_small_file(const char* path, char* out, size_t cap) {
    if (!path || !out || cap < 2u) {
        return false;
    }
    out[0] = '\0';
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    ssize_t n = read(fd, out, cap - 1u);
    close(fd);
    if (n <= 0) {
        out[0] = '\0';
        return false;
    }
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
    return n > 0;
}

static bool parse_mac_str(const char* s, uint8_t out[6]) {
    if (!s || !out) {
        return false;
    }
    unsigned b[6];
    if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x",
               &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
        return false;
    }
    for (size_t i = 0u; i < 6u; ++i) {
        out[i] = (uint8_t)b[i];
    }
    return true;
}

int lume_offline_probe_wired_eth(const char* sysfs_net_dir,
                                 LumeWiredEthIface* out_ifaces,
                                 size_t max_ifaces,
                                 size_t* out_count) {
    if (!out_count) {
        return -EINVAL;
    }
    *out_count = 0u;
    if (max_ifaces > 0u && !out_ifaces) {
        return -EINVAL;
    }

    const char* dir_path = sysfs_net_dir;
#if defined(__linux__)
    if (!dir_path) {
        dir_path = "/sys/class/net";
    }
#endif

    if (dir_path) {
        DIR* dir = opendir(dir_path);
        if (!dir) {
            return 0;
        }
        size_t found = 0u;
        struct dirent* ent;
        while ((ent = readdir(dir)) != NULL && found < max_ifaces) {
            if (!lume_capture_valid_ifname(ent->d_name) || strcmp(ent->d_name, "lo") == 0) {
                continue;
            }
            char pbuf[512];
            struct stat st;
            int pn;
            /* Skip wireless interfaces. */
            pn = snprintf(pbuf, sizeof(pbuf), "%s/%s/wireless", dir_path, ent->d_name);
            if (pn <= 0 || (size_t)pn >= sizeof(pbuf) || stat(pbuf, &st) == 0) {
                continue;
            }
            /* Skip USB iPhone ipheth interfaces (handled separately by iphone_usb.c). */
            pn = snprintf(pbuf, sizeof(pbuf), "%s/%s/device/driver", dir_path, ent->d_name);
            if (pn > 0 && (size_t)pn < sizeof(pbuf)) {
                char link_target[256];
                ssize_t rlen = readlink(pbuf, link_target, sizeof(link_target) - 1u);
                if (rlen > 0) {
                    link_target[rlen] = '\0';
                    const char* base = strrchr(link_target, '/');
                    base = base ? (base + 1) : link_target;
                    if (strcmp(base, "ipheth") == 0) {
                        continue;
                    }
                }
            }
            /* Require Ethernet ARPHRD_ETHER (type == 1). */
            char val[64];
            pn = snprintf(pbuf, sizeof(pbuf), "%s/%s/type", dir_path, ent->d_name);
            if (pn <= 0 || (size_t)pn >= sizeof(pbuf) ||
                !read_small_file(pbuf, val, sizeof(val)) || strcmp(val, "1") != 0) {
                continue;
            }

            LumeWiredEthIface* item = &out_ifaces[found];
            memset(item, 0, sizeof(*item));
            int in = snprintf(item->ifname, sizeof(item->ifname), "%s", ent->d_name);
            if (in <= 0 || (size_t)in >= sizeof(item->ifname)) {
                continue;
            }
            item->speed_mbps = -1;

            pn = snprintf(pbuf, sizeof(pbuf), "%s/%s/carrier", dir_path, ent->d_name);
            if (pn > 0 && (size_t)pn < sizeof(pbuf) && read_small_file(pbuf, val, sizeof(val))) {
                item->carrier_up = (strcmp(val, "1") == 0);
            }
            pn = snprintf(pbuf, sizeof(pbuf), "%s/%s/address", dir_path, ent->d_name);
            if (pn > 0 && (size_t)pn < sizeof(pbuf) && read_small_file(pbuf, item->mac_str, sizeof(item->mac_str))) {
                item->mac_valid = parse_mac_str(item->mac_str, item->mac);
            }
            pn = snprintf(pbuf, sizeof(pbuf), "%s/%s/speed", dir_path, ent->d_name);
            if (pn > 0 && (size_t)pn < sizeof(pbuf) && read_small_file(pbuf, val, sizeof(val))) {
                item->speed_mbps = (int32_t)strtol(val, NULL, 10);
            }
            found++;
        }
        closedir(dir);
        *out_count = found;
        return 0;
    }

#if defined(__APPLE__)
    struct ifaddrs* ifa = NULL;
    if (getifaddrs(&ifa) != 0 || !ifa) {
        return 0;
    }
    size_t found = 0u;
    for (struct ifaddrs* cur = ifa; cur != NULL && found < max_ifaces; cur = cur->ifa_next) {
        if (!cur->ifa_name || !cur->ifa_addr || cur->ifa_addr->sa_family != AF_LINK) {
            continue;
        }
        if ((cur->ifa_flags & IFF_LOOPBACK) != 0u || strncmp(cur->ifa_name, "en", 2u) != 0) {
            continue;
        }
        LumeWiredEthIface* item = &out_ifaces[found];
        memset(item, 0, sizeof(*item));
        (void)snprintf(item->ifname, sizeof(item->ifname), "%s", cur->ifa_name);
        item->carrier_up = ((cur->ifa_flags & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING));
        item->speed_mbps = -1;
        const struct sockaddr_dl* sdl = (const struct sockaddr_dl*)cur->ifa_addr;
        if (sdl->sdl_alen == 6u) {
            const uint8_t* ll = (const uint8_t*)LLADDR(sdl);
            memcpy(item->mac, ll, 6u);
            item->mac_valid = true;
            (void)snprintf(item->mac_str, sizeof(item->mac_str),
                           "%02x:%02x:%02x:%02x:%02x:%02x",
                           ll[0], ll[1], ll[2], ll[3], ll[4], ll[5]);
        }
        found++;
    }
    freeifaddrs(ifa);
    *out_count = found;
#endif
    return 0;
}

/* ============================================================================
 * Part 3: Clean-Room RFC 6762 / RFC 6763 mDNS / DNS-SD Wire Codec
 * ============================================================================ */

/* Validates a single RFC 3629 non-control UTF-8 character for RFC 6763 labels. */
static bool valid_utf8_label_char(const uint8_t* p, size_t rem, size_t* out_step) {
    if (!p || rem == 0u || !out_step) {
        return false;
    }
    uint8_t b0 = p[0];
    if (b0 < 0x80u) {
        if (b0 < 0x20u || b0 == 0x7Fu) {
            return false;
        }
        *out_step = 1u;
        return true;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        if (rem < 2u || (p[1] & 0xC0u) != 0x80u) {
            return false;
        }
        /* Reject C1 control range U+0080..U+009F (0xC2 0x80..0x9F). */
        if (b0 == 0xC2u && p[1] <= 0x9Fu) {
            return false;
        }
        *out_step = 2u;
        return true;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu) {
        if (rem < 3u || (p[1] & 0xC0u) != 0x80u || (p[2] & 0xC0u) != 0x80u) {
            return false;
        }
        if (b0 == 0xE0u && p[1] < 0xA0u) {
            return false; /* overlong */
        }
        if (b0 == 0xEDu && p[1] >= 0xA0u) {
            return false; /* UTF-16 surrogate */
        }
        *out_step = 3u;
        return true;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u) {
        if (rem < 4u || (p[1] & 0xC0u) != 0x80u || (p[2] & 0xC0u) != 0x80u || (p[3] & 0xC0u) != 0x80u) {
            return false;
        }
        if (b0 == 0xF0u && p[1] < 0x90u) {
            return false; /* overlong */
        }
        if (b0 == 0xF4u && p[1] > 0x8Fu) {
            return false; /* > U+10FFFF */
        }
        *out_step = 4u;
        return true;
    }
    return false;
}

static bool valid_utf8_label(const uint8_t* label, size_t len) {
    size_t i = 0u;
    while (i < len) {
        size_t step = 0u;
        if (!valid_utf8_label_char(label + i, len - i, &step)) {
            return false;
        }
        i += step;
    }
    return true;
}

static int encode_dns_name(const char* name, uint8_t* out, size_t cap, size_t* out_len) {
    if (!name || name[0] == '\0' || !out || !out_len) {
        return -EINVAL;
    }
    size_t slen = strlen(name);
    if (slen > 0u && name[slen - 1u] == '.') {
        slen--;
    }
    if (slen == 0u || slen > 253u) {
        return -EINVAL;
    }

    size_t pos = 0u;
    size_t i = 0u;
    while (i < slen) {
        size_t label_start = i;
        while (i < slen && name[i] != '.') {
            i++;
        }
        size_t llen = i - label_start;
        if (llen == 0u || llen > 63u ||
            !valid_utf8_label((const uint8_t*)(name + label_start), llen)) {
            return -EINVAL;
        }
        if (pos + 1u + llen + 1u > cap || pos + 1u + llen + 1u > 255u) {
            return -ENOBUFS;
        }
        out[pos++] = (uint8_t)llen;
        memcpy(out + pos, name + label_start, llen);
        pos += llen;
        if (i < slen && name[i] == '.') {
            i++;
            if (i == slen) {
                /* Trailing double-dot ".." is invalid. */
                return -EINVAL;
            }
        }
    }
    if (pos + 1u > cap) {
        return -ENOBUFS;
    }
    out[pos++] = 0u;
    *out_len = pos;
    return 0;
}

/* Strict RFC 1035 / RFC 6762 / RFC 6763 DNS name decoder with true monotonic
 * compression-pointer validation (ptr >= 12, ptr < cur, ptr < min_ptr_bound,
 * min_ptr_bound = ptr) and non-control UTF-8 label validation. */
static int decode_dns_name(const uint8_t* pkt,
                           size_t pkt_len,
                           size_t start_off,
                           char* out,
                           size_t out_cap,
                           size_t* out_next_off) {
    if (!pkt || !out || out_cap < 2u || !out_next_off || start_off >= pkt_len) {
        return -EBADMSG;
    }

    size_t cur = start_off;
    size_t min_ptr_bound = pkt_len;
    size_t out_pos = 0u;
    bool jumped = false;
    size_t next_after = 0u;
    unsigned hops = 0u;

    for (;;) {
        if (cur >= pkt_len) {
            return -EBADMSG;
        }
        uint8_t b = pkt[cur];
        if (b == 0u) {
            if (!jumped) {
                next_after = cur + 1u;
            }
            break;
        }
        uint8_t tag = (uint8_t)(b & 0xC0u);
        if (tag == 0xC0u) {
            if (cur + 1u >= pkt_len) {
                return -EBADMSG;
            }
            uint16_t ptr = (uint16_t)(((uint16_t)(b & 0x3Fu) << 8) | pkt[cur + 1u]);
            /* RFC 1035 §4.1.4: compression pointers MUST target a prior name after the
             * 12-byte header and strictly decrease below the lowest prior pointer target. */
            if (ptr < 12u || ptr >= pkt_len || ptr >= cur || ptr >= min_ptr_bound || hops >= 16u) {
                return -EBADMSG;
            }
            if (!jumped) {
                next_after = cur + 2u;
                jumped = true;
            }
            min_ptr_bound = (size_t)ptr;
            cur = (size_t)ptr;
            hops++;
            continue;
        }
        if (tag != 0x00u) {
            /* Reserved 0x40 / 0x80 label prefix bits are illegal on the wire. */
            return -EBADMSG;
        }

        size_t llen = (size_t)b;
        if (llen > 63u || cur + 1u + llen > pkt_len) {
            return -EBADMSG;
        }
        if (out_pos + llen + 2u > out_cap || out_pos + llen + 1u > 255u) {
            return -EBADMSG;
        }
        if (!valid_utf8_label(pkt + cur + 1u, llen)) {
            return -EBADMSG;
        }
        memcpy(out + out_pos, pkt + cur + 1u, llen);
        out_pos += llen;
        out[out_pos++] = '.';
        cur += 1u + llen;
    }

    if (out_pos == 0u) {
        return -EBADMSG;
    }
    out[out_pos] = '\0';
    *out_next_off = next_after;
    return 0;
}

int lume_mdns_build_ptr_query(const char* service_type,
                              bool unicast_response,
                              uint8_t* out,
                              size_t out_cap,
                              size_t* out_len) {
    if (!service_type || !out || !out_len || out_cap < 20u) {
        return -EINVAL;
    }
    memset(out, 0, 12u);
    lume_cap_put_be16(out + 4, 1u); /* QDCOUNT = 1 */

    size_t qname_len = 0u;
    int rc = encode_dns_name(service_type, out + 12u, out_cap - 12u, &qname_len);
    if (rc != 0) {
        return rc;
    }
    size_t pos = 12u + qname_len;
    if (pos + 4u > out_cap) {
        return -ENOBUFS;
    }
    lume_cap_put_be16(out + pos, LUME_DNS_TYPE_PTR);
    uint16_t qclass = LUME_DNS_CLASS_IN | (unicast_response ? LUME_DNS_CLASS_FLUSH : 0u);
    lume_cap_put_be16(out + pos + 2u, qclass);
    *out_len = pos + 4u;
    return 0;
}

static int append_rr_header(uint8_t* out,
                            size_t cap,
                            size_t* pos,
                            const char* owner,
                            uint16_t rtype,
                            uint16_t rclass,
                            uint32_t ttl,
                            uint16_t rdlength) {
    size_t nlen = 0u;
    int rc = encode_dns_name(owner, out + *pos, cap - *pos, &nlen);
    if (rc != 0) {
        return rc;
    }
    if (*pos + nlen + 10u + rdlength > cap) {
        return -ENOBUFS;
    }
    *pos += nlen;
    lume_cap_put_be16(out + *pos + 0u, rtype);
    lume_cap_put_be16(out + *pos + 2u, rclass);
    lume_cap_put_be32(out + *pos + 4u, ttl);
    lume_cap_put_be16(out + *pos + 8u, rdlength);
    *pos += 10u;
    return 0;
}

int lume_mdns_build_service_response(const LumeMdnsServiceRecord* rec,
                                     uint8_t* out,
                                     size_t out_cap,
                                     size_t* out_len) {
    if (!rec || !out || !out_len || out_cap < 32u || rec->port == 0u ||
        rec->txt_count > LUME_MDNS_MAX_TXT) {
        return -EINVAL;
    }

    uint32_t ttl = rec->ttl_sec ? rec->ttl_sec : 120u;
    uint16_t ancount = rec->has_ipv4 ? 4u : 3u;

    memset(out, 0, 12u);
    lume_cap_put_be16(out + 2u, 0x8400u); /* QR=1, AA=1 (RFC 6762 authoritative response) */
    lume_cap_put_be16(out + 6u, ancount);

    size_t pos = 12u;

    /* 1. PTR: service_type -> instance_name */
    uint8_t ptr_rdata[256];
    size_t ptr_len = 0u;
    int rc = encode_dns_name(rec->instance_name, ptr_rdata, sizeof(ptr_rdata), &ptr_len);
    if (rc != 0) {
        return rc;
    }
    rc = append_rr_header(out, out_cap, &pos, rec->service_type,
                          LUME_DNS_TYPE_PTR, LUME_DNS_CLASS_IN, ttl, (uint16_t)ptr_len);
    if (rc != 0) {
        return rc;
    }
    memcpy(out + pos, ptr_rdata, ptr_len);
    pos += ptr_len;

    /* 2. SRV: instance_name -> priority, weight, port, target_host */
    uint8_t srv_target[256];
    size_t srv_tlen = 0u;
    rc = encode_dns_name(rec->target_host, srv_target, sizeof(srv_target), &srv_tlen);
    if (rc != 0) {
        return rc;
    }
    uint16_t srv_rdlen = (uint16_t)(6u + srv_tlen);
    rc = append_rr_header(out, out_cap, &pos, rec->instance_name,
                          LUME_DNS_TYPE_SRV, LUME_DNS_CLASS_IN | LUME_DNS_CLASS_FLUSH, ttl, srv_rdlen);
    if (rc != 0) {
        return rc;
    }
    lume_cap_put_be16(out + pos + 0u, rec->priority);
    lume_cap_put_be16(out + pos + 2u, rec->weight);
    lume_cap_put_be16(out + pos + 4u, rec->port);
    memcpy(out + pos + 6u, srv_target, srv_tlen);
    pos += srv_rdlen;

    /* 3. TXT: instance_name -> RFC 6763 length-prefixed key=value strings */
    uint8_t txt_rdata[1024];
    size_t txt_len = 0u;
    if (rec->txt_count == 0u) {
        /* RFC 6763 §6.1: empty TXT record MUST contain a single zero byte. */
        txt_rdata[txt_len++] = 0u;
    } else {
        for (size_t i = 0u; i < rec->txt_count; ++i) {
            size_t elen = strlen(rec->txt[i]);
            if (elen > 255u || txt_len + 1u + elen > sizeof(txt_rdata)) {
                return -EINVAL;
            }
            txt_rdata[txt_len++] = (uint8_t)elen;
            if (elen > 0u) {
                memcpy(txt_rdata + txt_len, rec->txt[i], elen);
                txt_len += elen;
            }
        }
    }
    rc = append_rr_header(out, out_cap, &pos, rec->instance_name,
                          LUME_DNS_TYPE_TXT, LUME_DNS_CLASS_IN | LUME_DNS_CLASS_FLUSH, ttl, (uint16_t)txt_len);
    if (rc != 0) {
        return rc;
    }
    memcpy(out + pos, txt_rdata, txt_len);
    pos += txt_len;

    /* 4. Optional A: target_host -> 4-byte IPv4 */
    if (rec->has_ipv4) {
        rc = append_rr_header(out, out_cap, &pos, rec->target_host,
                              LUME_DNS_TYPE_A, LUME_DNS_CLASS_IN | LUME_DNS_CLASS_FLUSH, ttl, 4u);
        if (rc != 0) {
            return rc;
        }
        lume_cap_put_be32(out + pos, rec->ipv4_host_order);
        pos += 4u;
    }

    *out_len = pos;
    return 0;
}

static bool dns_names_equal_ci(const char* a, const char* b) {
    if (!a || !b) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca < 0x80u) ca = (unsigned char)tolower(ca);
        if (cb < 0x80u) cb = (unsigned char)tolower(cb);
        if (ca != cb) {
            return false;
        }
    }
    return *a == '\0' && *b == '\0';
}

typedef struct ParsedSrvRec {
    char owner[LUME_MDNS_NAME_MAX];
    char target[LUME_MDNS_NAME_MAX];
    uint16_t priority;
    uint16_t weight;
    uint16_t port;
    uint32_t ttl;
} ParsedSrvRec;

typedef struct ParsedTxtRec {
    char owner[LUME_MDNS_NAME_MAX];
    size_t count;
    char entries[LUME_MDNS_MAX_TXT][LUME_MDNS_TXT_ENTRY_MAX];
} ParsedTxtRec;

typedef struct ParsedARec {
    char owner[LUME_MDNS_NAME_MAX];
    uint32_t ipv4_host_order;
} ParsedARec;

int lume_mdns_parse_packet(const uint8_t* pkt, size_t len, LumeMdnsParsedPacket* out) {
    if (!pkt || !out || len < 12u) {
        return -EBADMSG;
    }
    memset(out, 0, sizeof(*out));

    out->id = lume_cap_get_be16(pkt + 0u);
    out->flags = lume_cap_get_be16(pkt + 2u);
    out->is_response = (out->flags & 0x8000u) != 0u;
    out->authoritative = (out->flags & 0x0400u) != 0u;

    uint16_t qdcount = lume_cap_get_be16(pkt + 4u);
    uint16_t ancount = lume_cap_get_be16(pkt + 6u);
    uint16_t nscount = lume_cap_get_be16(pkt + 8u);
    uint16_t arcount = lume_cap_get_be16(pkt + 10u);
    uint32_t total_rr = (uint32_t)ancount + (uint32_t)nscount + (uint32_t)arcount;
    if (qdcount > 64u || total_rr > 128u) {
        return -EBADMSG;
    }

    size_t pos = 12u;
    for (uint16_t q = 0u; q < qdcount; ++q) {
        char qname[LUME_MDNS_NAME_MAX];
        size_t next_off = 0u;
        int rc = decode_dns_name(pkt, len, pos, qname, sizeof(qname), &next_off);
        if (rc != 0 || next_off + 4u > len) {
            return -EBADMSG;
        }
        uint16_t qtype = lume_cap_get_be16(pkt + next_off);
        uint16_t qclass_raw = lume_cap_get_be16(pkt + next_off + 2u);
        pos = next_off + 4u;

        if (out->question_count < LUME_MDNS_MAX_QUESTIONS) {
            LumeMdnsQuestion* qq = &out->questions[out->question_count++];
            (void)snprintf(qq->qname, sizeof(qq->qname), "%s", qname);
            qq->qtype = qtype;
            qq->qclass = (uint16_t)(qclass_raw & 0x7FFFu);
            qq->unicast_response = (qclass_raw & 0x8000u) != 0u;
        }
    }

    bool saw_ptr = false;
    ParsedSrvRec srvs[LUME_MDNS_MAX_RECORDS];
    size_t srv_count = 0u;
    ParsedTxtRec txts[LUME_MDNS_MAX_RECORDS];
    size_t txt_count = 0u;
    ParsedARec arecs[LUME_MDNS_MAX_RECORDS];
    size_t a_count = 0u;

    for (uint32_t r = 0u; r < total_rr; ++r) {
        char owner[LUME_MDNS_NAME_MAX];
        size_t next_off = 0u;
        int rc = decode_dns_name(pkt, len, pos, owner, sizeof(owner), &next_off);
        if (rc != 0 || next_off + 10u > len) {
            return -EBADMSG;
        }
        uint16_t rtype = lume_cap_get_be16(pkt + next_off + 0u);
        uint32_t ttl = lume_cap_get_be32(pkt + next_off + 4u);
        uint16_t rdlen = lume_cap_get_be16(pkt + next_off + 8u);
        size_t rdata_off = next_off + 10u;
        if (rdata_off + rdlen > len) {
            return -EBADMSG;
        }

        if (rtype == LUME_DNS_TYPE_PTR) {
            char inst[LUME_MDNS_NAME_MAX];
            size_t end_off = 0u;
            rc = decode_dns_name(pkt, rdata_off + rdlen, rdata_off, inst, sizeof(inst), &end_off);
            if (rc != 0 || end_off != rdata_off + rdlen) {
                return -EBADMSG;
            }
            if (!saw_ptr) {
                (void)snprintf(out->service.service_type, sizeof(out->service.service_type), "%s", owner);
                (void)snprintf(out->service.instance_name, sizeof(out->service.instance_name), "%s", inst);
                out->service.ttl_sec = ttl;
                saw_ptr = true;
            }
        } else if (rtype == LUME_DNS_TYPE_SRV) {
            if (rdlen < 7u) {
                return -EBADMSG;
            }
            uint16_t prio = lume_cap_get_be16(pkt + rdata_off + 0u);
            uint16_t weight = lume_cap_get_be16(pkt + rdata_off + 2u);
            uint16_t port = lume_cap_get_be16(pkt + rdata_off + 4u);
            char target[LUME_MDNS_NAME_MAX];
            size_t end_off = 0u;
            rc = decode_dns_name(pkt, rdata_off + rdlen, rdata_off + 6u, target, sizeof(target), &end_off);
            if (rc != 0 || end_off != rdata_off + rdlen) {
                return -EBADMSG;
            }
            if (srv_count < LUME_MDNS_MAX_RECORDS) {
                ParsedSrvRec* sr = &srvs[srv_count++];
                (void)snprintf(sr->owner, sizeof(sr->owner), "%s", owner);
                (void)snprintf(sr->target, sizeof(sr->target), "%s", target);
                sr->priority = prio;
                sr->weight = weight;
                sr->port = port;
                sr->ttl = ttl;
            }
        } else if (rtype == LUME_DNS_TYPE_TXT) {
            ParsedTxtRec tmp_txt;
            memset(&tmp_txt, 0, sizeof(tmp_txt));
            (void)snprintf(tmp_txt.owner, sizeof(tmp_txt.owner), "%s", owner);
            size_t tpos = rdata_off;
            size_t tend = rdata_off + rdlen;
            while (tpos < tend) {
                uint8_t slen = pkt[tpos++];
                if (tpos + slen > tend) {
                    return -EBADMSG;
                }
                if (slen > 0u && tmp_txt.count < LUME_MDNS_MAX_TXT) {
                    size_t copy = slen < (LUME_MDNS_TXT_ENTRY_MAX - 1u) ? slen : (LUME_MDNS_TXT_ENTRY_MAX - 1u);
                    memcpy(tmp_txt.entries[tmp_txt.count], pkt + tpos, copy);
                    tmp_txt.entries[tmp_txt.count][copy] = '\0';
                    tmp_txt.count++;
                }
                tpos += slen;
            }
            if (txt_count < LUME_MDNS_MAX_RECORDS) {
                txts[txt_count++] = tmp_txt;
            }
        } else if (rtype == LUME_DNS_TYPE_A) {
            if (rdlen != 4u) {
                return -EBADMSG;
            }
            if (a_count < LUME_MDNS_MAX_RECORDS) {
                ParsedARec* ar = &arecs[a_count++];
                (void)snprintf(ar->owner, sizeof(ar->owner), "%s", owner);
                ar->ipv4_host_order = lume_cap_get_be32(pkt + rdata_off);
            }
        }

        pos = rdata_off + rdlen;
        out->total_rrs++;
    }

    /* Correlate SRV & TXT strictly by PTR instance_name (or first SRV if no PTR),
     * and correlate A strictly by SRV target_host. */
    bool matched_srv = false;
    for (size_t i = 0u; i < srv_count; ++i) {
        if (!saw_ptr || dns_names_equal_ci(srvs[i].owner, out->service.instance_name)) {
            if (!saw_ptr) {
                (void)snprintf(out->service.instance_name, sizeof(out->service.instance_name),
                               "%s", srvs[i].owner);
            }
            out->service.priority = srvs[i].priority;
            out->service.weight = srvs[i].weight;
            out->service.port = srvs[i].port;
            out->service.ttl_sec = srvs[i].ttl;
            (void)snprintf(out->service.target_host, sizeof(out->service.target_host),
                           "%s", srvs[i].target);
            matched_srv = true;
            break;
        }
    }

    if (out->service.instance_name[0] != '\0') {
        for (size_t i = 0u; i < txt_count; ++i) {
            if (dns_names_equal_ci(txts[i].owner, out->service.instance_name)) {
                out->service.txt_count = txts[i].count;
                for (size_t j = 0u; j < txts[i].count; ++j) {
                    (void)snprintf(out->service.txt[j], sizeof(out->service.txt[j]),
                                   "%s", txts[i].entries[j]);
                }
                break;
            }
        }
    }

    if (matched_srv && out->service.target_host[0] != '\0') {
        for (size_t i = 0u; i < a_count; ++i) {
            if (dns_names_equal_ci(arecs[i].owner, out->service.target_host)) {
                out->service.ipv4_host_order = arecs[i].ipv4_host_order;
                out->service.has_ipv4 = true;
                break;
            }
        }
    }

    out->has_service = saw_ptr || matched_srv;
    return 0;
}

void lume_mdns_probe_backend(const char* avahi_socket_path, LumeMdnsBackendStatus* out) {
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->cleanroom_multicast_ready = true;

    struct stat st;
    if (avahi_socket_path) {
        if (stat(avahi_socket_path, &st) == 0 && (S_ISSOCK(st.st_mode) || S_ISREG(st.st_mode))) {
            out->avahi_socket_present = true;
        }
    } else {
        if ((stat("/run/avahi-daemon/socket", &st) == 0 && S_ISSOCK(st.st_mode)) ||
            (stat("/var/run/avahi-daemon/socket", &st) == 0 && S_ISSOCK(st.st_mode))) {
            out->avahi_socket_present = true;
        }
    }

#if defined(__APPLE__)
    out->os_bonjour_available = true;
#endif

    if (out->avahi_socket_present) {
        out->preferred = LUME_MDNS_BACKEND_AVAHI_LGPL;
        out->name = "avahi_lgpl";
        out->license_note = "System Avahi daemon (LGPL-2.1-or-later); clean-room RFC 6762 fallback";
    } else if (out->os_bonjour_available) {
        out->preferred = LUME_MDNS_BACKEND_OS_BONJOUR;
        out->name = "macos_os_bonjour";
        out->license_note = "macOS system-provided Bonjour runtime (zero static linking) + clean-room RFC 6762 codec";
    } else {
        out->preferred = LUME_MDNS_BACKEND_MULTICAST_CLEANROOM;
        out->name = "cleanroom_rfc6762_multicast";
        out->license_note = "Clean-room RFC 6762/6763 UDP multicast 224.0.0.251:5353 (mdns-sd MIT/Apache-2.0 wire-compatible)";
    }
}
