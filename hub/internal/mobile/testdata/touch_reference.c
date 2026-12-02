/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_mobile_touch.h"
#include <stdio.h>
#include <string.h>

/* Compare the actual C11 ABI payload, not a second handwritten serializer. */
_Static_assert(sizeof(LumeMobileTouchEvent) == 40, "touch event size");
_Static_assert(offsetof(LumeMobileTouchEvent, action) == 0, "action offset");
_Static_assert(offsetof(LumeMobileTouchEvent, px) == 8, "px offset");
_Static_assert(offsetof(LumeMobileTouchEvent, py) == 16, "py offset");
_Static_assert(offsetof(LumeMobileTouchEvent, scroll_dy) == 24, "scroll offset");
_Static_assert(offsetof(LumeMobileTouchEvent, sys_action) == 32, "system action offset");

int main(void)
{
    LumeMobileTouchMachine m = {0};
    unsigned op;
    while (scanf("%u", &op) == 1) {
        LumeMobileTouchEvent e;
        memset(&e, 0, sizeof(e));
        LumeMobileTouchStatus s;
        if (op == 1u || op == 2u) {
            unsigned width, height, rot;
            LumeMobileViewport vp;
            if (scanf("%u %u %u %lf %lf %lf %lf", &width, &height, &rot,
                      &vp.content_x0, &vp.content_y0, &vp.content_x1, &vp.content_y1) != 7) {
                return 2;
            }
            vp.display_width = width;
            vp.display_height = height;
            vp.rotation = (LumeMobileRotation)rot;
            s = op == 1u ? lume_mobile_touch_init(&m, &vp) : lume_mobile_touch_set_viewport(&m, &vp, &e);
        } else if (op == 3u) {
            double x, y;
            if (scanf("%lf %lf", &x, &y) != 2) {
                return 2;
            }
            s = lume_mobile_touch_on_pointer_abs(&m, x, y, &e);
        } else if (op == 4u) {
            unsigned button, down;
            if (scanf("%u %u", &button, &down) != 2) {
                return 2;
            }
            s = lume_mobile_touch_on_button(&m, button, down != 0u, &e);
        } else if (op == 5u) {
            double dy;
            if (scanf("%lf", &dy) != 1) {
                return 2;
            }
            s = lume_mobile_touch_on_wheel(&m, dy, &e);
        } else if (op == 6u) {
            s = lume_mobile_touch_cancel(&m, &e);
        } else {
            return 2;
        }
        printf("%d", (int)s);
        if (s == LUME_MOBILE_OK) {
            const unsigned char* raw = (const unsigned char*)&e;
            putchar(' ');
            for (size_t i = 0; i < sizeof(e); ++i) {
                printf("%02x", (unsigned)raw[i]);
            }
        }
        putchar('\n');
    }
    return ferror(stdin) ? 2 : 0;
}
