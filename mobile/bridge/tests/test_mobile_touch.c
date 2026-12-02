/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_mobile_touch.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

static bool near(double a, double b)
{
    return fabs(a - b) < 1e-6;
}

static void test_all_four_rotations_and_letterbox(void)
{
    LumeMobileViewport vp;
    double px = 0.0, py = 0.0;

    /* 1080x2400 portrait display, top-left (0, 0) across all 4 rotations */
    assert(lume_mobile_viewport_default(1080u, 2400u, LUME_ROT_0, &vp) == LUME_MOBILE_OK);
    assert(lume_mobile_map_point(&vp, 0.0, 0.0, &px, &py) == LUME_MOBILE_OK);
    assert(near(px, 0.0) && near(py, 0.0));

    assert(lume_mobile_viewport_default(1080u, 2400u, LUME_ROT_90, &vp) == LUME_MOBILE_OK);
    assert(lume_mobile_map_point(&vp, 0.0, 0.0, &px, &py) == LUME_MOBILE_OK);
    assert(near(px, 1079.0) && near(py, 0.0));

    assert(lume_mobile_viewport_default(1080u, 2400u, LUME_ROT_180, &vp) == LUME_MOBILE_OK);
    assert(lume_mobile_map_point(&vp, 0.0, 0.0, &px, &py) == LUME_MOBILE_OK);
    assert(near(px, 1079.0) && near(py, 2399.0));

    assert(lume_mobile_viewport_default(1080u, 2400u, LUME_ROT_270, &vp) == LUME_MOBILE_OK);
    assert(lume_mobile_map_point(&vp, 0.0, 0.0, &px, &py) == LUME_MOBILE_OK);
    assert(near(px, 0.0) && near(py, 2399.0));

    /* Letterbox pillarbox stripping: active video sits in [0.25, 0.75] horizontally. */
    assert(lume_mobile_viewport_default(1001u, 2001u, LUME_ROT_0, &vp) == LUME_MOBILE_OK);
    vp.content_x0 = 0.25;
    vp.content_x1 = 0.75;
    assert(lume_mobile_map_point(&vp, 0.5, 0.5, &px, &py) == LUME_MOBILE_OK);
    assert(near(px, 500.0) && near(py, 1000.0));
    /* Click inside left black pillar clamps cleanly to left edge (0). */
    assert(lume_mobile_map_point(&vp, 0.1, 0.5, &px, &py) == LUME_MOBILE_OK);
    assert(near(px, 0.0) && near(py, 1000.0));
}

static void test_drag_back_scroll_and_focus_cancel(void)
{
    LumeMobileViewport vp;
    assert(lume_mobile_viewport_default(1080u, 2400u, LUME_ROT_0, &vp) == LUME_MOBILE_OK);

    LumeMobileTouchMachine m;
    assert(lume_mobile_touch_init(&m, &vp) == LUME_MOBILE_OK);

    LumeMobileTouchEvent ev;
    /* Hover without button down produces NONE. */
    assert(lume_mobile_touch_on_pointer_abs(&m, 0.5, 0.5, &ev) == LUME_MOBILE_OK);
    assert(ev.action == LUME_TOUCH_NONE);

    /* Left press -> DOWN; duplicate press -> NONE; move while down -> MOVE; release -> UP. */
    assert(lume_mobile_touch_on_button(&m, 0u, true, &ev) == LUME_MOBILE_OK);
    assert(ev.action == LUME_TOUCH_DOWN);
    assert(lume_mobile_touch_on_button(&m, 0u, true, &ev) == LUME_MOBILE_OK);
    assert(ev.action == LUME_TOUCH_NONE);
    assert(lume_mobile_touch_on_pointer_abs(&m, 0.75, 0.5, &ev) == LUME_MOBILE_OK);
    assert(ev.action == LUME_TOUCH_MOVE);
    assert(lume_mobile_touch_on_button(&m, 0u, false, &ev) == LUME_MOBILE_OK);
    assert(ev.action == LUME_TOUCH_UP);

    /* Right press -> Android BACK. */
    assert(lume_mobile_touch_on_button(&m, 1u, true, &ev) == LUME_MOBILE_OK);
    assert(ev.action == LUME_TOUCH_SYS_ACTION && ev.sys_action == LUME_SYS_BACK);

    /* Wheel clamped to [-12, 12]. */
    assert(lume_mobile_touch_on_wheel(&m, 99.0, &ev) == LUME_MOBILE_OK);
    assert(ev.action == LUME_TOUCH_SCROLL && near(ev.scroll_dy, LUME_MOBILE_SCROLL_CLAMP));

    /* Mid-drag rotation or focus loss emits CANCEL and clears touch_down. */
    assert(lume_mobile_touch_on_button(&m, 0u, true, &ev) == LUME_MOBILE_OK);
    assert(ev.action == LUME_TOUCH_DOWN);
    LumeMobileViewport rotated;
    assert(lume_mobile_viewport_default(1080u, 2400u, LUME_ROT_90, &rotated) == LUME_MOBILE_OK);
    assert(lume_mobile_touch_set_viewport(&m, &rotated, &ev) == LUME_MOBILE_OK);
    assert(ev.action == LUME_TOUCH_CANCEL);
    assert(lume_mobile_touch_cancel(&m, &ev) == LUME_MOBILE_OK);
    assert(ev.action == LUME_TOUCH_NONE);
}

static void test_boundary_and_clipboard_guards(void)
{
    LumeMobileViewport vp;
    assert(lume_mobile_viewport_default(1080u, 2400u, LUME_ROT_0, &vp) == LUME_MOBILE_OK);
    double px = 0.0, py = 0.0;
    assert(lume_mobile_map_point(&vp, NAN, 0.5, &px, &py) == LUME_MOBILE_ERR_INVALID_ARG);
    assert(lume_mobile_map_point(&vp, -0.1, 0.5, &px, &py) == LUME_MOBILE_ERR_OUT_OF_RANGE);
    assert(lume_mobile_map_point(&vp, 1.1, 0.5, &px, &py) == LUME_MOBILE_ERR_OUT_OF_RANGE);

    assert(lume_mobile_validate_clipboard("hello", 5u, false) == LUME_MOBILE_OK);
    assert(lume_mobile_validate_clipboard("otp", 3u, true) == LUME_MOBILE_OK);
    assert(lume_mobile_validate_clipboard("", 0u, false) == LUME_MOBILE_ERR_INVALID_ARG);
    assert(lume_mobile_validate_clipboard("x", LUME_MOBILE_MAX_CLIPBOARD_BYTES + 1u, false) ==
           LUME_MOBILE_ERR_OUT_OF_RANGE);
}

int main(void)
{
    test_all_four_rotations_and_letterbox();
    test_drag_back_scroll_and_focus_cancel();
    test_boundary_and_clipboard_guards();
    printf("[mobile/bridge] ALL 3 mobile touch/rotation suites passed.\n");
    return 0;
}
