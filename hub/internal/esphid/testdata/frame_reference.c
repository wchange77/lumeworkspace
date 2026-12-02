/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_ehid_bridge.h"
#include "lume_ehid_frame.h"
#include <inttypes.h>
#include <stdio.h>

int main(void) {
    LumeEhidBridge bridge;
    lume_ehid_bridge_init(&bridge);
    LumeBusInputEvent ev = { .tile_id = 1 };
    unsigned kind, down;
    int read;
    while ((read = scanf("%u %lf %lf %" SCNu32 " %u",
                         &kind, &ev.nx, &ev.ny, &ev.code, &down)) == 5) {
        uint8_t frame[LUME_EHID_MAX_FRAME];
        size_t len = 0;
        ev.kind = (LumeBusInputKind)kind;
        ev.down = down != 0;
        LumeEhidBridgeStatus status = kind
            ? lume_ehid_bridge_translate(&bridge, &ev, frame, sizeof(frame), &len)
            : lume_ehid_bridge_focus_lost(&bridge, frame, sizeof(frame), &len);
        if (status != LUME_EHID_BRIDGE_OK) {
            return 1;
        }
        for (size_t i = 0; i < len; ++i) {
            printf("%02x", (unsigned)frame[i]);
        }
        putchar('\n');
    }
    return read == EOF ? 0 : 2;
}
