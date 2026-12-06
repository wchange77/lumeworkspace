/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * libFuzzer harness for clean-room RFC 6762 / RFC 6763 mDNS / DNS-SD UDP port 5353
 * wire packet parser (box/capture/offline/ipv4ll_mdns.c: lume_mdns_parse_packet).
 */
#define _POSIX_C_SOURCE 200809L

#include "lume_offline_net.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (data == NULL) {
        return 0;
    }

    LumeMdnsParsedPacket pkt;
    memset(&pkt, 0, sizeof pkt);
    if (lume_mdns_parse_packet(data, size, &pkt) == 0) {
        if (pkt.has_service &&
            pkt.service.service_type[0] != '\0' &&
            pkt.service.instance_name[0] != '\0' &&
            pkt.service.target_host[0] != '\0') {
            uint8_t wire[1500];
            size_t wlen = 0;
            if (lume_mdns_build_service_response(&pkt.service, wire, sizeof wire, &wlen) == 0) {
                LumeMdnsParsedPacket rt;
                memset(&rt, 0, sizeof rt);
                if (lume_mdns_parse_packet(wire, wlen, &rt) != 0) {
                    abort();
                }
            }
        }
    }

    return 0;
}
