/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Virtual-hardware IPv4LL (RFC 3927) + mDNS/DNS-SD (RFC 6762/6763) wire probe
 * linked directly against box/capture's lume_capture library.
 *
 * Modes:
 *   --ipv4ll-sim
 *       Exercises the real RFC 3927 IPv4LL state machine (probe -> announce ->
 *       bound -> conflict defense -> backoff).
 *   --mdns-exchange --bind-ip IP --peer-ip IP --port PORT [--multicast]
 *       Exchanges real RFC 6762 PTR query + authoritative PTR/SRV/TXT/A response
 *       over real UDP sockets (224.0.0.251:5353 multicast with IP_MULTICAST_LOOP=0
 *       across veth0<->veth1 inside a netns, or 127.0.0.1 loopback when netns is
 *       unavailable).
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

#include "lume_offline_net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int run_ipv4ll_sim(void) {
    static const uint8_t k_mac[6] = {0x02u, 0x4Cu, 0x55u, 0x4Du, 0x45u, 0x01u};
    LumeIpv4llMachine sm;
    if (lume_ipv4ll_init(&sm, k_mac, 0u) != 0) {
        fprintf(stderr, "ipv4ll_init failed\n");
        return 1;
    }
    if (!lume_ipv4ll_is_valid_host_ip(sm.candidate_ip)) {
        fprintf(stderr, "invalid initial ipv4ll ip\n");
        return 1;
    }

    uint64_t t = 10u;
    (void)lume_ipv4ll_on_carrier(&sm, true, t);
    unsigned probes = 0u;
    unsigned announces = 0u;
    bool bound = false;
    for (unsigned step = 0u; step < 32u && !bound; ++step) {
        t = sm.next_event_ms;
        LumeIpv4llAction act = lume_ipv4ll_tick(&sm, t);
        if (act == LUME_IPV4LL_ACT_ARP_PROBE) {
            probes++;
        } else if (act == LUME_IPV4LL_ACT_ARP_ANNOUNCE) {
            announces++;
        } else if (act == LUME_IPV4LL_ACT_BOUND) {
            bound = true;
        }
    }
    if (!bound || probes != LUME_IPV4LL_PROBE_NUM || announces != LUME_IPV4LL_ANNOUNCE_NUM) {
        fprintf(stderr, "unexpected ipv4ll sequence: bound=%d probes=%u announces=%u\n",
                bound ? 1 : 0, probes, announces);
        return 1;
    }

    uint32_t bound_ip = sm.candidate_ip;
    char bound_str[32];
    if (lume_ipv4ll_format_ip(bound_ip, bound_str, sizeof(bound_str)) != 0) {
        return 1;
    }

    /* First conflict while BOUND defends via gratuitous ARP announce; second within 10s releases & reselects. */
    LumeIpv4llAction c1 = lume_ipv4ll_on_conflict(&sm, bound_ip, t + 100u);
    LumeIpv4llAction c2 = lume_ipv4ll_on_conflict(&sm, bound_ip, t + 200u);
    if (c1 != LUME_IPV4LL_ACT_ARP_ANNOUNCE || c2 != LUME_IPV4LL_ACT_RELEASED ||
        sm.phase != LUME_IPV4LL_PROBING || sm.candidate_ip == bound_ip ||
        !lume_ipv4ll_is_valid_host_ip(sm.candidate_ip)) {
        fprintf(stderr, "conflict defense/reselect failed (c1=%d c2=%d phase=%d)\n",
                (int)c1, (int)c2, (int)sm.phase);
        return 1;
    }

    char reselected_str[32];
    if (lume_ipv4ll_format_ip(sm.candidate_ip, reselected_str, sizeof(reselected_str)) != 0) {
        return 1;
    }

    printf("{\"ipv4ll_sim\":\"PASS\",\"bound_ip\":\"%s\",\"reselected_ip\":\"%s\","
           "\"probes\":%u,\"announces\":%u}\n",
           bound_str, reselected_str, probes, announces);
    return 0;
}

static int parse_ipv4_host_order(const char* s, uint32_t* out_host) {
    struct in_addr addr;
    if (inet_pton(AF_INET, s, &addr) != 1) {
        return -EINVAL;
    }
    *out_host = ntohl(addr.s_addr);
    return 0;
}

static int open_mdns_socket(const char* iface_ip, uint16_t port, bool multicast) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -errno;
    }
    int yes = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, (socklen_t)sizeof(yes));
#ifdef SO_REUSEPORT
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &yes, (socklen_t)sizeof(yes));
#endif

    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(port);
    if (multicast) {
        bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else {
        if (inet_pton(AF_INET, iface_ip, &bind_addr.sin_addr) != 1) {
            close(fd);
            return -EINVAL;
        }
    }
    if (bind(fd, (struct sockaddr*)&bind_addr, (socklen_t)sizeof(bind_addr)) != 0) {
        int err = -errno;
        close(fd);
        return err;
    }

    if (multicast) {
        struct in_addr ifa;
        if (inet_pton(AF_INET, iface_ip, &ifa) != 1) {
            close(fd);
            return -EINVAL;
        }
        struct ip_mreq mreq;
        memset(&mreq, 0, sizeof(mreq));
        (void)inet_pton(AF_INET, LUME_MDNS_MULTICAST_IPV4, &mreq.imr_multiaddr);
        mreq.imr_interface = ifa;
        if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, (socklen_t)sizeof(mreq)) != 0) {
            int err = -errno;
            close(fd);
            return err;
        }
        if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ifa, (socklen_t)sizeof(ifa)) != 0) {
            int err = -errno;
            close(fd);
            return err;
        }
        unsigned char ttl = 255u;
        (void)setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, (socklen_t)sizeof(ttl));
        /* Disable multicast loopback so packets MUST traverse the real veth0<->veth1 pair. */
        unsigned char loop = 0u;
        (void)setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, (socklen_t)sizeof(loop));
    }

    return fd;
}

static int recv_packet_timeout(int fd, uint8_t* buf, size_t cap, int timeout_ms, size_t* out_len) {
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int prc = poll(&pfd, 1, timeout_ms);
    if (prc <= 0) {
        return prc == 0 ? -ETIMEDOUT : -errno;
    }
    ssize_t n = recvfrom(fd, buf, cap, 0, NULL, NULL);
    if (n < 0) {
        return -errno;
    }
    *out_len = (size_t)n;
    return 0;
}

static int run_mdns_exchange(const char* box_ip,
                             const char* peer_ip,
                             uint16_t port,
                             bool multicast) {
    uint32_t box_ip_host = 0u;
    if (parse_ipv4_host_order(box_ip, &box_ip_host) != 0) {
        fprintf(stderr, "invalid --bind-ip %s\n", box_ip);
        return 2;
    }

    int box_fd = open_mdns_socket(box_ip, multicast ? port : 0u, multicast);
    if (box_fd < 0) {
        fprintf(stderr, "open box socket failed: %s\n", strerror(-box_fd));
        return 1;
    }
    int peer_fd = open_mdns_socket(peer_ip, multicast ? port : 0u, multicast);
    if (peer_fd < 0) {
        fprintf(stderr, "open peer socket failed: %s\n", strerror(-peer_fd));
        close(box_fd);
        return 1;
    }

    struct sockaddr_in box_dst;
    struct sockaddr_in peer_dst;
    memset(&box_dst, 0, sizeof(box_dst));
    memset(&peer_dst, 0, sizeof(peer_dst));
    box_dst.sin_family = AF_INET;
    peer_dst.sin_family = AF_INET;

    if (multicast) {
        box_dst.sin_port = htons(port);
        peer_dst.sin_port = htons(port);
        (void)inet_pton(AF_INET, LUME_MDNS_MULTICAST_IPV4, &box_dst.sin_addr);
        (void)inet_pton(AF_INET, LUME_MDNS_MULTICAST_IPV4, &peer_dst.sin_addr);
    } else {
        socklen_t blen = (socklen_t)sizeof(box_dst);
        socklen_t plen = (socklen_t)sizeof(peer_dst);
        if (getsockname(box_fd, (struct sockaddr*)&box_dst, &blen) != 0 ||
            getsockname(peer_fd, (struct sockaddr*)&peer_dst, &plen) != 0) {
            close(peer_fd);
            close(box_fd);
            return 1;
        }
    }

    /* 1. Peer sends RFC 6762 PTR query for _lumeworkspace._tcp.local */
    uint8_t qpkt[512];
    size_t qlen = 0u;
    if (lume_mdns_build_ptr_query(LUME_MDNS_SERVICE_WORKSPACE, false, qpkt, sizeof(qpkt), &qlen) != 0) {
        close(peer_fd);
        close(box_fd);
        return 1;
    }
    if (sendto(peer_fd, qpkt, qlen, 0, (struct sockaddr*)&box_dst, (socklen_t)sizeof(box_dst)) !=
        (ssize_t)qlen) {
        fprintf(stderr, "sendto query failed: %s\n", strerror(errno));
        close(peer_fd);
        close(box_fd);
        return 1;
    }

    /* 2. Box receives and parses the PTR query */
    uint8_t rx_q[1500];
    size_t rx_qlen = 0u;
    int rrc = recv_packet_timeout(box_fd, rx_q, sizeof(rx_q), 2000, &rx_qlen);
    if (rrc != 0) {
        fprintf(stderr, "box recv query failed (%s)\n", strerror(-rrc));
        close(peer_fd);
        close(box_fd);
        return 1;
    }
    LumeMdnsParsedPacket parsed_q;
    if (lume_mdns_parse_packet(rx_q, rx_qlen, &parsed_q) != 0 || parsed_q.is_response ||
        parsed_q.question_count != 1u ||
        strcmp(parsed_q.questions[0].qname, LUME_MDNS_SERVICE_WORKSPACE) != 0) {
        fprintf(stderr, "box failed to decode mDNS PTR query\n");
        close(peer_fd);
        close(box_fd);
        return 1;
    }

    /* 3. Box sends authoritative PTR + SRV + TXT + A response carrying its IPv4LL address */
    LumeMdnsServiceRecord rec;
    memset(&rec, 0, sizeof(rec));
    (void)snprintf(rec.service_type, sizeof(rec.service_type), "%s", LUME_MDNS_SERVICE_WORKSPACE);
    (void)snprintf(rec.instance_name, sizeof(rec.instance_name),
                   "LumeBox-Virt._lumeworkspace._tcp.local.");
    (void)snprintf(rec.target_host, sizeof(rec.target_host), "lumebox.local.");
    rec.port = 7443u;
    rec.ttl_sec = 120u;
    rec.has_ipv4 = true;
    rec.ipv4_host_order = box_ip_host;
    rec.txt_count = 2u;
    (void)snprintf(rec.txt[0], sizeof(rec.txt[0]), "v=1");
    (void)snprintf(rec.txt[1], sizeof(rec.txt[1]), "mode=wired_ipv4ll");

    uint8_t rpkt[1024];
    size_t rlen = 0u;
    if (lume_mdns_build_service_response(&rec, rpkt, sizeof(rpkt), &rlen) != 0) {
        close(peer_fd);
        close(box_fd);
        return 1;
    }
    if (sendto(box_fd, rpkt, rlen, 0, (struct sockaddr*)&peer_dst, (socklen_t)sizeof(peer_dst)) !=
        (ssize_t)rlen) {
        fprintf(stderr, "sendto response failed: %s\n", strerror(errno));
        close(peer_fd);
        close(box_fd);
        return 1;
    }

    /* 4. Peer receives and verifies PTR + SRV + TXT + A correlation */
    uint8_t rx_r[1500];
    size_t rx_rlen = 0u;
    rrc = recv_packet_timeout(peer_fd, rx_r, sizeof(rx_r), 2000, &rx_rlen);
    close(peer_fd);
    close(box_fd);
    if (rrc != 0) {
        fprintf(stderr, "peer recv response failed (%s)\n", strerror(-rrc));
        return 1;
    }

    LumeMdnsParsedPacket parsed_r;
    if (lume_mdns_parse_packet(rx_r, rx_rlen, &parsed_r) != 0 || !parsed_r.is_response ||
        !parsed_r.authoritative || !parsed_r.has_service || !parsed_r.service.has_ipv4 ||
        parsed_r.service.port != 7443u || parsed_r.service.ipv4_host_order != box_ip_host ||
        strcmp(parsed_r.service.target_host, "lumebox.local.") != 0) {
        fprintf(stderr, "peer failed to verify mDNS response\n");
        return 1;
    }

    char resolved_ip[32];
    (void)lume_ipv4ll_format_ip(parsed_r.service.ipv4_host_order, resolved_ip, sizeof(resolved_ip));
    printf("{\"mdns_exchange\":\"PASS\",\"transport\":\"%s\",\"service\":\"%s\","
           "\"target\":\"%s\",\"port\":%u,\"resolved_ip\":\"%s\",\"txt_count\":%zu}\n",
           multicast ? "multicast_veth_224_0_0_251" : "udp_loopback",
           parsed_r.service.instance_name,
           parsed_r.service.target_host,
           (unsigned)parsed_r.service.port,
           resolved_ip,
           parsed_r.service.txt_count);
    return 0;
}

static int run_mdns_role_box(const char* box_ip, uint16_t port) {
    uint32_t box_ip_host = 0u;
    if (parse_ipv4_host_order(box_ip, &box_ip_host) != 0) {
        fprintf(stderr, "invalid --bind-ip %s\n", box_ip);
        return 2;
    }
    int fd = open_mdns_socket(box_ip, port, true);
    if (fd < 0) {
        fprintf(stderr, "open box multicast socket failed: %s\n", strerror(-fd));
        return 1;
    }

    struct sockaddr_in mcast_dst;
    memset(&mcast_dst, 0, sizeof(mcast_dst));
    mcast_dst.sin_family = AF_INET;
    mcast_dst.sin_port = htons(port);
    (void)inet_pton(AF_INET, LUME_MDNS_MULTICAST_IPV4, &mcast_dst.sin_addr);

    uint8_t rx_q[1500];
    size_t rx_qlen = 0u;
    int rrc = recv_packet_timeout(fd, rx_q, sizeof(rx_q), 5000, &rx_qlen);
    if (rrc != 0) {
        fprintf(stderr, "box role recv query failed (%s)\n", strerror(-rrc));
        close(fd);
        return 1;
    }
    LumeMdnsParsedPacket parsed_q;
    if (lume_mdns_parse_packet(rx_q, rx_qlen, &parsed_q) != 0 || parsed_q.is_response ||
        parsed_q.question_count != 1u ||
        strcmp(parsed_q.questions[0].qname, LUME_MDNS_SERVICE_WORKSPACE) != 0) {
        fprintf(stderr, "box role failed to decode mDNS PTR query\n");
        close(fd);
        return 1;
    }

    LumeMdnsServiceRecord rec;
    memset(&rec, 0, sizeof(rec));
    (void)snprintf(rec.service_type, sizeof(rec.service_type), "%s", LUME_MDNS_SERVICE_WORKSPACE);
    (void)snprintf(rec.instance_name, sizeof(rec.instance_name),
                   "LumeBox-Virt._lumeworkspace._tcp.local.");
    (void)snprintf(rec.target_host, sizeof(rec.target_host), "lumebox.local.");
    rec.port = 7443u;
    rec.ttl_sec = 120u;
    rec.has_ipv4 = true;
    rec.ipv4_host_order = box_ip_host;
    rec.txt_count = 2u;
    (void)snprintf(rec.txt[0], sizeof(rec.txt[0]), "v=1");
    (void)snprintf(rec.txt[1], sizeof(rec.txt[1]), "mode=wired_ipv4ll");

    uint8_t rpkt[1024];
    size_t rlen = 0u;
    if (lume_mdns_build_service_response(&rec, rpkt, sizeof(rpkt), &rlen) != 0) {
        close(fd);
        return 1;
    }
    ssize_t sent = sendto(fd, rpkt, rlen, 0, (struct sockaddr*)&mcast_dst, (socklen_t)sizeof(mcast_dst));
    close(fd);
    if (sent != (ssize_t)rlen) {
        fprintf(stderr, "box role sendto failed: %s\n", strerror(errno));
        return 1;
    }
    return 0;
}

static int run_mdns_role_peer(const char* peer_ip, const char* expect_box_ip, uint16_t port) {
    uint32_t expect_host = 0u;
    if (parse_ipv4_host_order(expect_box_ip, &expect_host) != 0) {
        fprintf(stderr, "invalid --expect-ip %s\n", expect_box_ip);
        return 2;
    }
    int fd = open_mdns_socket(peer_ip, port, true);
    if (fd < 0) {
        fprintf(stderr, "open peer multicast socket failed: %s\n", strerror(-fd));
        return 1;
    }

    struct sockaddr_in mcast_dst;
    memset(&mcast_dst, 0, sizeof(mcast_dst));
    mcast_dst.sin_family = AF_INET;
    mcast_dst.sin_port = htons(port);
    (void)inet_pton(AF_INET, LUME_MDNS_MULTICAST_IPV4, &mcast_dst.sin_addr);

    uint8_t qpkt[512];
    size_t qlen = 0u;
    if (lume_mdns_build_ptr_query(LUME_MDNS_SERVICE_WORKSPACE, false, qpkt, sizeof(qpkt), &qlen) != 0) {
        close(fd);
        return 1;
    }

    for (unsigned attempt = 0u; attempt < 5u; ++attempt) {
        if (sendto(fd, qpkt, qlen, 0, (struct sockaddr*)&mcast_dst, (socklen_t)sizeof(mcast_dst)) !=
            (ssize_t)qlen) {
            fprintf(stderr, "peer role sendto failed: %s\n", strerror(errno));
            close(fd);
            return 1;
        }
        uint8_t rx_r[1500];
        size_t rx_rlen = 0u;
        int rrc = recv_packet_timeout(fd, rx_r, sizeof(rx_r), 800, &rx_rlen);
        if (rrc == -ETIMEDOUT) {
            continue;
        }
        if (rrc != 0) {
            fprintf(stderr, "peer role recv failed (%s)\n", strerror(-rrc));
            close(fd);
            return 1;
        }
        LumeMdnsParsedPacket parsed_r;
        if (lume_mdns_parse_packet(rx_r, rx_rlen, &parsed_r) == 0 && parsed_r.is_response &&
            parsed_r.authoritative && parsed_r.has_service && parsed_r.service.has_ipv4 &&
            parsed_r.service.port == 7443u && parsed_r.service.ipv4_host_order == expect_host &&
            strcmp(parsed_r.service.target_host, "lumebox.local.") == 0) {
            char resolved_ip[32];
            (void)lume_ipv4ll_format_ip(parsed_r.service.ipv4_host_order, resolved_ip, sizeof(resolved_ip));
            printf("{\"mdns_exchange\":\"PASS\",\"transport\":\"dual_netns_veth_224_0_0_251\","
                   "\"service\":\"%s\",\"target\":\"%s\",\"port\":%u,\"resolved_ip\":\"%s\","
                   "\"txt_count\":%zu}\n",
                   parsed_r.service.instance_name,
                   parsed_r.service.target_host,
                   (unsigned)parsed_r.service.port,
                   resolved_ip,
                   parsed_r.service.txt_count);
            close(fd);
            return 0;
        }
    }
    close(fd);
    fprintf(stderr, "peer role timed out waiting for authoritative mDNS response\n");
    return 1;
}

int main(int argc, char** argv) {
    bool do_ipv4ll = false;
    bool do_mdns = false;
    bool multicast = false;
    const char* role = NULL;
    const char* bind_ip = "127.0.0.1";
    const char* peer_ip = "127.0.0.1";
    const char* expect_ip = "169.254.42.1";
    uint16_t port = LUME_MDNS_PORT;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--ipv4ll-sim") == 0) {
            do_ipv4ll = true;
        } else if (strcmp(argv[i], "--mdns-exchange") == 0) {
            do_mdns = true;
        } else if (strcmp(argv[i], "--multicast") == 0) {
            multicast = true;
        } else if (strcmp(argv[i], "--role") == 0 && i + 1 < argc) {
            role = argv[++i];
        } else if (strcmp(argv[i], "--bind-ip") == 0 && i + 1 < argc) {
            bind_ip = argv[++i];
        } else if (strcmp(argv[i], "--peer-ip") == 0 && i + 1 < argc) {
            peer_ip = argv[++i];
        } else if (strcmp(argv[i], "--expect-ip") == 0 && i + 1 < argc) {
            expect_ip = argv[++i];
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            const char* arg = argv[++i];
            if (arg[0] == '\0' || arg[0] < '0' || arg[0] > '9') {
                fprintf(stderr, "invalid --port %s (expected 0..65535)\n", arg);
                return 2;
            }
            errno = 0;
            char* endptr = NULL;
            unsigned long p = strtoul(arg, &endptr, 10);
            if (errno != 0 || endptr == arg || *endptr != '\0' || p > 65535u) {
                fprintf(stderr, "invalid --port %s (expected 0..65535)\n", arg);
                return 2;
            }
            port = (uint16_t)p;
        } else {
            fprintf(stderr, "Usage: virt_mdns_probe --ipv4ll-sim | --mdns-exchange [...] | --role box|peer [...]\n");
            return 2;
        }
    }

    if (do_ipv4ll) {
        return run_ipv4ll_sim();
    }
    if (role) {
        if (port == 0u) {
            fprintf(stderr, "invalid --port 0 for --role %s (expected 1..65535)\n", role);
            return 2;
        }
        if (strcmp(role, "box") == 0) {
            return run_mdns_role_box(bind_ip, port);
        }
        if (strcmp(role, "peer") == 0) {
            return run_mdns_role_peer(peer_ip, expect_ip, port);
        }
        fprintf(stderr, "unknown --role %s\n", role);
        return 2;
    }
    if (do_mdns) {
        if (multicast && port == 0u) {
            fprintf(stderr, "invalid --port 0 for --multicast (expected 1..65535)\n");
            return 2;
        }
        return run_mdns_exchange(bind_ip, peer_ip, port, multicast);
    }
    fprintf(stderr, "Expected --ipv4ll-sim, --mdns-exchange, or --role box|peer\n");
    return 2;
}
