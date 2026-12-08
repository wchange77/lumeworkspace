/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Separate TU shim for box/miracast Contract 3 NDJSON parsers so
 * lume_miracast_lifecycle.h and lume_stream_lifecycle.h do not share a TU.
 */
#define _POSIX_C_SOURCE 200809L

#include "lume_miracast_lifecycle.h"

#include <stddef.h>
#include <string.h>

void fuzz_ndjson_miracast_parse(const char *line, size_t size);

void fuzz_ndjson_miracast_parse(const char *line, size_t size) {
    LumeMiracastSourceDecision mdec;
    memset(&mdec, 0, sizeof mdec);
    (void)lume_miracast_parse_source_decision(line, size, &mdec);

    LumeMiracastSourceEvict mev;
    memset(&mev, 0, sizeof mev);
    (void)lume_miracast_parse_source_evict(line, size, &mev);

    LumeMiracastTileQos mqos;
    memset(&mqos, 0, sizeof mqos);
    (void)lume_miracast_parse_tile_qos(line, size, &mqos);
}
