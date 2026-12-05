/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * libFuzzer harness for C-side Contract 3 NDJSON control-bus parsers that ingest
 * remote-originated control fields (audio.route, stream.handoff, source.decision,
 * source.evict, tile.qos, input.event):
 *   - box/audio/src/audio_route_json.c: lume_audio_route_parse_json
 *   - box/stream/src/lifecycle.c: lume_stream_bus_parse_event
 *   - box/stream/src/airplay_handoff.c: lume_handoff_parse_json
 *   - box/miracast/src/control_lifecycle.c: lume_miracast_parse_{source_decision,source_evict,tile_qos}
 *   - box/moonlight/src/lifecycle.c: lume_ml_bus_parse_line
 */
#define _POSIX_C_SOURCE 200809L

#include "lume_audio_bus.h"
#include "lume_ml_lifecycle.h"
#include "lume_stream_handoff.h"
#include "lume_stream_lifecycle.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void fuzz_ndjson_miracast_parse(const char *line, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (data == NULL) {
        return 0;
    }

    const char *line = (const char *)data;

    /* 1. Contract 3 audio.route NDJSON parser + round-trip formatter. */
    LumeAudioRoute route;
    memset(&route, 0, sizeof route);
    if (lume_audio_route_parse_json(line, size, &route) == 0) {
        char fmt[256];
        size_t flen = 0;
        if (lume_audio_route_format_json(&route, fmt, sizeof fmt, &flen) == 0) {
            LumeAudioRoute rt;
            if (lume_audio_route_parse_json(fmt, flen, &rt) != 0) {
                abort();
            }
        }
    }

    /* 2. box/stream TileControlBus NDJSON + AirPlay stream.handoff NDJSON parsers. */
    LumeBusEvent sev;
    memset(&sev, 0, sizeof sev);
    (void)lume_stream_bus_parse_event(line, size, &sev);

    LumeHandoffCommand hcmd;
    memset(&hcmd, 0, sizeof hcmd);
    (void)lume_handoff_parse_json(line, size,
                                  LUME_URL_FLAG_DENY_LOOPBACK | LUME_URL_FLAG_DENY_METADATA,
                                  &hcmd);
    (void)lume_handoff_parse_json(line, size, 0u, &hcmd);

    /* 3. box/miracast Contract 3 NDJSON parsers (via separate TU shim). */
    fuzz_ndjson_miracast_parse(line, size);

    /* 4. box/moonlight Contract 3 NDJSON parser (including input.event / source.decision / evict). */
    LumeMlBusMsg mlmsg;
    memset(&mlmsg, 0, sizeof mlmsg);
    (void)lume_ml_bus_parse_line(line, size, &mlmsg);

    return 0;
}
