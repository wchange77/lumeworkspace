/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_mobile_touch.h"

#include <math.h>
#include <string.h>

static bool valid_rotation(LumeMobileRotation rot)
{
    return rot == LUME_ROT_0 || rot == LUME_ROT_90 ||
           rot == LUME_ROT_180 || rot == LUME_ROT_270;
}

static bool valid_viewport(const LumeMobileViewport* vp)
{
    if (vp == NULL || vp->display_width == 0u || vp->display_height == 0u ||
        !valid_rotation(vp->rotation)) {
        return false;
    }
    if (!isfinite(vp->content_x0) || !isfinite(vp->content_y0) ||
        !isfinite(vp->content_x1) || !isfinite(vp->content_y1)) {
        return false;
    }
    if (vp->content_x0 < 0.0 || vp->content_y0 < 0.0 ||
        vp->content_x1 > 1.0 || vp->content_y1 > 1.0 ||
        vp->content_x1 <= vp->content_x0 || vp->content_y1 <= vp->content_y0) {
        return false;
    }
    return true;
}

static double clamp01(double v)
{
    if (v < 0.0) {
        return 0.0;
    }
    if (v > 1.0) {
        return 1.0;
    }
    return v;
}

LumeMobileTouchStatus lume_mobile_viewport_default(uint32_t display_width,
                                                   uint32_t display_height,
                                                   LumeMobileRotation rotation,
                                                   LumeMobileViewport* out_vp)
{
    if (out_vp == NULL || display_width == 0u || display_height == 0u ||
        !valid_rotation(rotation)) {
        return LUME_MOBILE_ERR_INVALID_ARG;
    }
    out_vp->display_width = display_width;
    out_vp->display_height = display_height;
    out_vp->rotation = rotation;
    out_vp->content_x0 = 0.0;
    out_vp->content_y0 = 0.0;
    out_vp->content_x1 = 1.0;
    out_vp->content_y1 = 1.0;
    return LUME_MOBILE_OK;
}

LumeMobileTouchStatus lume_mobile_map_point(const LumeMobileViewport* vp,
                                            double nx,
                                            double ny,
                                            double* out_px,
                                            double* out_py)
{
    if (!valid_viewport(vp) || out_px == NULL || out_py == NULL ||
        !isfinite(nx) || !isfinite(ny)) {
        return LUME_MOBILE_ERR_INVALID_ARG;
    }
    if (nx < 0.0 || nx > 1.0 || ny < 0.0 || ny > 1.0) {
        return LUME_MOBILE_ERR_OUT_OF_RANGE;
    }

    /* Strip letterbox/pillarbox margins and clamp to active video content. */
    double u = clamp01((nx - vp->content_x0) / (vp->content_x1 - vp->content_x0));
    double v = clamp01((ny - vp->content_y0) / (vp->content_y1 - vp->content_y0));

    /* Map tile-space (u, v) into physical display normalized coordinates. */
    double du = u;
    double dv = v;
    switch (vp->rotation) {
    case LUME_ROT_0:
        du = u;
        dv = v;
        break;
    case LUME_ROT_90:
        du = 1.0 - v;
        dv = u;
        break;
    case LUME_ROT_180:
        du = 1.0 - u;
        dv = 1.0 - v;
        break;
    case LUME_ROT_270:
        du = v;
        dv = 1.0 - u;
        break;
    default:
        return LUME_MOBILE_ERR_INVALID_ARG;
    }

    double max_x = (double)(vp->display_width - 1u);
    double max_y = (double)(vp->display_height - 1u);
    *out_px = du * max_x;
    *out_py = dv * max_y;
    return LUME_MOBILE_OK;
}

LumeMobileTouchStatus lume_mobile_touch_init(LumeMobileTouchMachine* m,
                                             const LumeMobileViewport* vp)
{
    if (m == NULL || !valid_viewport(vp)) {
        return LUME_MOBILE_ERR_INVALID_ARG;
    }
    memset(m, 0, sizeof(*m));
    m->viewport = *vp;
    return LUME_MOBILE_OK;
}

LumeMobileTouchStatus lume_mobile_touch_set_viewport(LumeMobileTouchMachine* m,
                                                     const LumeMobileViewport* vp,
                                                     LumeMobileTouchEvent* out_ev)
{
    if (m == NULL || !valid_viewport(vp) || out_ev == NULL) {
        return LUME_MOBILE_ERR_INVALID_ARG;
    }
    memset(out_ev, 0, sizeof(*out_ev));
    if (m->touch_down) {
        m->touch_down = false;
        out_ev->action = LUME_TOUCH_CANCEL;
        out_ev->px = m->cursor_px;
        out_ev->py = m->cursor_py;
    }
    m->viewport = *vp;
    return LUME_MOBILE_OK;
}

LumeMobileTouchStatus lume_mobile_touch_on_pointer_abs(LumeMobileTouchMachine* m,
                                                       double nx,
                                                       double ny,
                                                       LumeMobileTouchEvent* out_ev)
{
    if (m == NULL || out_ev == NULL) {
        return LUME_MOBILE_ERR_INVALID_ARG;
    }
    memset(out_ev, 0, sizeof(*out_ev));

    double px = 0.0;
    double py = 0.0;
    LumeMobileTouchStatus st = lume_mobile_map_point(&m->viewport, nx, ny, &px, &py);
    if (st != LUME_MOBILE_OK) {
        return st;
    }

    m->cursor_px = px;
    m->cursor_py = py;
    m->has_cursor = true;

    if (m->touch_down) {
        out_ev->action = LUME_TOUCH_MOVE;
        out_ev->px = px;
        out_ev->py = py;
    }
    return LUME_MOBILE_OK;
}

LumeMobileTouchStatus lume_mobile_touch_on_button(LumeMobileTouchMachine* m,
                                                  uint32_t button,
                                                  bool down,
                                                  LumeMobileTouchEvent* out_ev)
{
    if (m == NULL || out_ev == NULL) {
        return LUME_MOBILE_ERR_INVALID_ARG;
    }
    memset(out_ev, 0, sizeof(*out_ev));

    if (button == 0u) {
        if (!m->has_cursor) {
            return LUME_MOBILE_ERR_INVALID_ARG;
        }
        if (down) {
            if (!m->touch_down) {
                m->touch_down = true;
                out_ev->action = LUME_TOUCH_DOWN;
                out_ev->px = m->cursor_px;
                out_ev->py = m->cursor_py;
            }
        } else {
            if (m->touch_down) {
                m->touch_down = false;
                out_ev->action = LUME_TOUCH_UP;
                out_ev->px = m->cursor_px;
                out_ev->py = m->cursor_py;
            }
        }
        return LUME_MOBILE_OK;
    }

    if (button == 1u) {
        if (down) {
            out_ev->action = LUME_TOUCH_SYS_ACTION;
            out_ev->sys_action = LUME_SYS_BACK;
        }
        return LUME_MOBILE_OK;
    }

    return LUME_MOBILE_ERR_OUT_OF_RANGE;
}

LumeMobileTouchStatus lume_mobile_touch_on_wheel(LumeMobileTouchMachine* m,
                                                 double dy,
                                                 LumeMobileTouchEvent* out_ev)
{
    if (m == NULL || out_ev == NULL || !isfinite(dy)) {
        return LUME_MOBILE_ERR_INVALID_ARG;
    }
    memset(out_ev, 0, sizeof(*out_ev));
    if (dy == 0.0) {
        return LUME_MOBILE_OK;
    }
    double clamped = dy;
    if (clamped > LUME_MOBILE_SCROLL_CLAMP) {
        clamped = LUME_MOBILE_SCROLL_CLAMP;
    } else if (clamped < -LUME_MOBILE_SCROLL_CLAMP) {
        clamped = -LUME_MOBILE_SCROLL_CLAMP;
    }
    out_ev->action = LUME_TOUCH_SCROLL;
    out_ev->px = m->has_cursor ? m->cursor_px : (double)(m->viewport.display_width / 2u);
    out_ev->py = m->has_cursor ? m->cursor_py : (double)(m->viewport.display_height / 2u);
    out_ev->scroll_dy = clamped;
    return LUME_MOBILE_OK;
}

LumeMobileTouchStatus lume_mobile_touch_cancel(LumeMobileTouchMachine* m,
                                               LumeMobileTouchEvent* out_ev)
{
    if (m == NULL || out_ev == NULL) {
        return LUME_MOBILE_ERR_INVALID_ARG;
    }
    memset(out_ev, 0, sizeof(*out_ev));
    if (m->touch_down) {
        m->touch_down = false;
        out_ev->action = LUME_TOUCH_CANCEL;
        out_ev->px = m->cursor_px;
        out_ev->py = m->cursor_py;
    }
    return LUME_MOBILE_OK;
}

LumeMobileTouchStatus lume_mobile_validate_clipboard(const char* text,
                                                     size_t text_len,
                                                     bool sensitive)
{
    (void)sensitive;
    if (text == NULL || text_len == 0u) {
        return LUME_MOBILE_ERR_INVALID_ARG;
    }
    if (text_len > LUME_MOBILE_MAX_CLIPBOARD_BYTES) {
        return LUME_MOBILE_ERR_OUT_OF_RANGE;
    }
    return LUME_MOBILE_OK;
}
