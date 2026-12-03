/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_ehid_hid.h"
#include "lume_ehid_frame.h"

#include <string.h>

void lume_ehid_hid_init(LumeEhidState* st)
{
    if (st != NULL) {
        memset(st, 0, sizeof(*st));
    }
}

static void session_release(LumeEhidSession* st)
{
    st->active = false;
    if (st->next_report == st->report_count) {
        st->next_report = 0;
        st->report_count = lume_ehid_hid_release_all(&st->hid, st->pending);
    }
}

bool lume_ehid_session_poll(LumeEhidSession* st, uint32_t now_ms, LumeEhidSendReport send, void* ctx)
{
    bool expired = st->active && (uint32_t)(now_ms - st->last_ms) >= LUME_EHID_HOST_TIMEOUT_MS;
    if (expired) {
        session_release(st);
    }
    while (st->next_report < st->report_count && send(ctx, &st->pending[st->next_report])) {
        st->next_report++;
    }
    return expired;
}

bool lume_ehid_session_frame(LumeEhidSession* st, uint32_t now_ms, uint8_t cmd,
                             const uint8_t* data, size_t len, LumeEhidSendReport send,
                             void* ctx, uint8_t* nak)
{
    lume_ehid_session_poll(st, now_ms, send, ctx);
    LumeEhidState next = st->hid;
    LumeEhidUsbReport reports[LUME_EHID_MAX_REPORTS_PER_FRAME];
    bool handled;
    int count = lume_ehid_hid_map(&next, cmd, data, len, reports, nak, &handled);
    if (*nak != LUME_EHID_NAK_OK) {
        return handled;
    }
    if (cmd == LUME_EHID_CMD_RELEASE_ALL) {
        session_release(st);
        lume_ehid_session_poll(st, now_ms, send, ctx);
    } else if (handled || cmd == LUME_EHID_CMD_HEARTBEAT) {
        st->active = true;
        st->last_ms = now_ms;
        /* Never put new input ahead of a pending neutral report, or replay it later. */
        if (handled && st->next_report == st->report_count) {
            st->hid = next;
            for (int i = 0; i < count; ++i) {
                send(ctx, &reports[i]);
            }
        }
    }
    return handled;
}

static uint8_t clamp_rel_byte(uint8_t v)
{
    /* HID descriptor logical minimum is -127; remap -128 (0x80) to -127 (0x81). */
    return v == 0x80u ? 0x81u : v;
}

static void put_keyboard(LumeEhidUsbReport* r, const uint8_t* p)
{
    r->itf = LUME_EHID_ITF_KEYBOARD;
    r->id = 0;
    r->len = 8;
    memcpy(r->data, p, 8);
    r->data[1] = 0; /* Reserved OEM byte */
}

static void put_rel(LumeEhidState* st,
                    LumeEhidUsbReport* r,
                    uint8_t btn,
                    uint8_t dx,
                    uint8_t dy,
                    uint8_t wheel)
{
    st->rel_buttons = (uint8_t)(btn & 0x07u);
    r->itf = LUME_EHID_ITF_MOUSE;
    r->id = LUME_EHID_REPORT_REL;
    r->len = 4;
    memset(r->data, 0, sizeof(r->data));
    r->data[0] = st->rel_buttons;
    r->data[1] = clamp_rel_byte(dx);
    r->data[2] = clamp_rel_byte(dy);
    r->data[3] = clamp_rel_byte(wheel);
}

static void put_abs(LumeEhidState* st,
                    LumeEhidUsbReport* r,
                    uint8_t btn,
                    uint16_t x,
                    uint16_t y)
{
    st->abs_buttons = (uint8_t)(btn & 0x07u);
    st->abs_x = x;
    st->abs_y = y;
    st->abs_valid = true;
    r->itf = LUME_EHID_ITF_MOUSE;
    r->id = LUME_EHID_REPORT_ABS;
    r->len = 5;
    memset(r->data, 0, sizeof(r->data));
    r->data[0] = st->abs_buttons;
    r->data[1] = (uint8_t)(x & 0xFFu);
    r->data[2] = (uint8_t)(x >> 8);
    r->data[3] = (uint8_t)(y & 0xFFu);
    r->data[4] = (uint8_t)(y >> 8);
}

static void put_consumer(LumeEhidUsbReport* r, uint16_t usage)
{
    r->itf = LUME_EHID_ITF_MOUSE;
    r->id = LUME_EHID_REPORT_CONSUMER;
    r->len = 2;
    memset(r->data, 0, sizeof(r->data));
    r->data[0] = (uint8_t)(usage & 0xFFu);
    r->data[1] = (uint8_t)(usage >> 8);
}

static uint16_t scale_4k(uint8_t lo, uint8_t hi)
{
    uint32_t v = (uint32_t)lo | ((uint32_t)hi << 8);
    if (v > 4095u) {
        v = 4095u;
    }
    return (uint16_t)((v * LUME_EHID_ABS_RANGE + 2047u) / 4095u);
}

static uint16_t clamp_abs(uint8_t lo, uint8_t hi)
{
    uint32_t v = (uint32_t)lo | ((uint32_t)hi << 8);
    return (uint16_t)(v > LUME_EHID_ABS_RANGE ? LUME_EHID_ABS_RANGE : v);
}

int lume_ehid_hid_release_all(LumeEhidState* st,
                              LumeEhidUsbReport out[LUME_EHID_MAX_REPORTS_PER_FRAME])
{
    if (st == NULL || out == NULL) {
        return 0;
    }
    static const uint8_t zero[8] = {0};
    int n = 0;
    put_keyboard(&out[n++], zero);
    put_rel(st, &out[n++], 0, 0, 0, 0);
    if (st->abs_valid) {
        put_abs(st, &out[n++], 0, st->abs_x, st->abs_y);
    }
    put_consumer(&out[n++], 0);
    return n;
}

int lume_ehid_hid_map(LumeEhidState* st,
                      uint8_t cmd,
                      const uint8_t* data,
                      size_t len,
                      LumeEhidUsbReport out[LUME_EHID_MAX_REPORTS_PER_FRAME],
                      uint8_t* out_nak,
                      bool* out_handled)
{
    if (st == NULL || out == NULL || out_nak == NULL || out_handled == NULL) {
        return 0;
    }
    if (len > 0 && data == NULL) {
        *out_nak = LUME_EHID_NAK_BAD_LENGTH;
        *out_handled = true;
        return 0;
    }

    *out_nak = LUME_EHID_NAK_OK;
    *out_handled = true;

    switch (cmd) {
    case LUME_EHID_CMD_KEYBOARD:
        if (len != 8u) {
            *out_nak = LUME_EHID_NAK_BAD_LENGTH;
            return 0;
        }
        put_keyboard(&out[0], data);
        return 1;

    case LUME_EHID_CMD_ABS4K:
        if (len != 7u) {
            *out_nak = LUME_EHID_NAK_BAD_LENGTH;
            return 0;
        }
        if (data[0] != 0x02u) {
            *out_nak = LUME_EHID_NAK_BAD_VALUE;
            return 0;
        }
        put_abs(st, &out[0], data[1], scale_4k(data[2], data[3]), scale_4k(data[4], data[5]));
        if (data[6] != 0u) {
            put_rel(st, &out[1], st->rel_buttons, 0, 0, data[6]);
            return 2;
        }
        return 1;

    case LUME_EHID_CMD_REL:
        if (len != 5u) {
            *out_nak = LUME_EHID_NAK_BAD_LENGTH;
            return 0;
        }
        if (data[0] != 0x01u) {
            *out_nak = LUME_EHID_NAK_BAD_VALUE;
            return 0;
        }
        put_rel(st, &out[0], data[1], data[2], data[3], data[4]);
        return 1;

    case LUME_EHID_CMD_HID_REPORT: {
        if (len < 1u) {
            *out_nak = LUME_EHID_NAK_BAD_LENGTH;
            return 0;
        }
        uint8_t id = data[0];
        const uint8_t* p = data + 1;
        size_t pl = len - 1u;
        switch (id) {
        case LUME_EHID_REPORT_KEYBOARD:
            if (pl != 8u) {
                *out_nak = LUME_EHID_NAK_BAD_LENGTH;
                return 0;
            }
            put_keyboard(&out[0], p);
            return 1;
        case LUME_EHID_REPORT_REL:
            if (pl != 4u) {
                *out_nak = LUME_EHID_NAK_BAD_LENGTH;
                return 0;
            }
            put_rel(st, &out[0], p[0], p[1], p[2], p[3]);
            return 1;
        case LUME_EHID_REPORT_ABS:
            if (pl != 5u) {
                *out_nak = LUME_EHID_NAK_BAD_LENGTH;
                return 0;
            }
            put_abs(st, &out[0], p[0], clamp_abs(p[1], p[2]), clamp_abs(p[3], p[4]));
            return 1;
        case LUME_EHID_REPORT_CONSUMER: {
            if (pl != 2u) {
                *out_nak = LUME_EHID_NAK_BAD_LENGTH;
                return 0;
            }
            uint16_t usage = (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
            if (usage > LUME_EHID_CONSUMER_MAX) {
                *out_nak = LUME_EHID_NAK_BAD_VALUE;
                return 0;
            }
            put_consumer(&out[0], usage);
            return 1;
        }
        default:
            *out_nak = LUME_EHID_NAK_BAD_REPORT_ID;
            return 0;
        }
    }

    case LUME_EHID_CMD_RELEASE_ALL:
        if (len != 0u) {
            *out_nak = LUME_EHID_NAK_BAD_LENGTH;
            return 0;
        }
        return lume_ehid_hid_release_all(st, out);

    case LUME_EHID_CMD_STATUS_REQ:
    case LUME_EHID_CMD_ECHO_REQ:
    case LUME_EHID_CMD_HEARTBEAT:
        *out_handled = false;
        return 0;

    default:
        *out_nak = LUME_EHID_NAK_UNKNOWN_CMD;
        return 0;
    }
}
