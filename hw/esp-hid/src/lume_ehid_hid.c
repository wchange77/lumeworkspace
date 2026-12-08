/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_ehid_hid.h"

#include <string.h>

void lume_ehid_hid_init(LumeEhidState* st)
{
    if (st != NULL) {
        memset(st, 0, sizeof(*st));
    }
}

bool lume_ehid_key_usage_valid(uint32_t usage)
{
    return (usage >= 0x04u && usage <= 0xA4u) || (usage >= 0xB0u && usage <= 0xDDu);
}

static void put_keyboard(LumeEhidUsbReport* r, const uint8_t* p)
{
    r->itf = LUME_EHID_ITF_KEYBOARD;
    r->id = 0u;
    r->len = 8u;
    memcpy(r->data, p, 8u);
}

static int map_keyboard(const uint8_t* p, LumeEhidUsbReport* out, uint8_t* nak)
{
    if (p[1] != 0u) {
        *nak = LUME_EHID_NAK_BAD_VALUE;
        return 0;
    }
    for (size_t i = 2u; i < 8u; ++i) {
        if (p[i] != 0u && (!lume_ehid_key_usage_valid(p[i]) || memchr(p + 2, p[i], i - 2u))) {
            *nak = LUME_EHID_NAK_BAD_VALUE;
            return 0;
        }
    }
    put_keyboard(out, p);
    return 1;
}

static void put_rel(LumeEhidState* st,
                    LumeEhidUsbReport* r,
                    uint8_t btn,
                    uint8_t dx,
                    uint8_t dy,
                    uint8_t wheel)
{
    st->rel_buttons = btn;
    *r = (LumeEhidUsbReport){LUME_EHID_ITF_MOUSE, LUME_EHID_REPORT_REL, 4u, {btn, dx, dy, wheel}};
}

static void put_abs(LumeEhidState* st,
                    LumeEhidUsbReport* r,
                    uint8_t btn,
                    uint16_t x,
                    uint16_t y)
{
    st->abs_buttons = btn;
    st->abs_x = x;
    st->abs_y = y;
    st->abs_valid = true;
    *r = (LumeEhidUsbReport){LUME_EHID_ITF_MOUSE, LUME_EHID_REPORT_ABS, 5u,
                             {btn, (uint8_t)x, (uint8_t)(x >> 8), (uint8_t)y, (uint8_t)(y >> 8)}};
}

static void put_consumer(LumeEhidUsbReport* r, uint16_t usage)
{
    *r = (LumeEhidUsbReport){LUME_EHID_ITF_MOUSE, LUME_EHID_REPORT_CONSUMER, 2u,
                             {(uint8_t)usage, (uint8_t)(usage >> 8)}};
}

static uint16_t read_le16(const uint8_t* p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint16_t scale_4k(uint16_t v)
{
    return (uint16_t)(((uint32_t)v * LUME_EHID_ABS_RANGE + 2047u) / 4095u);
}

static int map_rel(LumeEhidState* st, const uint8_t* p, LumeEhidUsbReport* out, uint8_t* nak)
{
    if (p[0] > LUME_EHID_BUTTON_MASK || p[1] == 0x80u || p[2] == 0x80u || p[3] == 0x80u) {
        *nak = LUME_EHID_NAK_BAD_VALUE;
        return 0;
    }

    int n = 0;
    // Button-free wheel reports can scroll without taking over an absolute drag.
    bool wheel_only = p[0] == 0u && p[1] == 0u && p[2] == 0u && p[3] != 0u;
    if (!wheel_only && st->abs_buttons != 0u) {
        put_abs(st, &out[n++], 0u, st->abs_x, st->abs_y);
    }
    put_rel(st, &out[n++], p[0], p[1], p[2], p[3]);
    return n;
}

static int map_abs(LumeEhidState* st, const uint8_t* p, bool legacy, LumeEhidUsbReport* out,
                   uint8_t* nak)
{
    uint16_t x = read_le16(p + 1);
    uint16_t y = read_le16(p + 3);
    uint16_t limit = legacy ? 4095u : LUME_EHID_ABS_RANGE;
    if (p[0] > LUME_EHID_BUTTON_MASK || x > limit || y > limit || (legacy && p[5] == 0x80u)) {
        *nak = LUME_EHID_NAK_BAD_VALUE;
        return 0;
    }

    int n = 0;
    if (st->rel_buttons != 0u) {
        put_rel(st, &out[n++], 0u, 0u, 0u, 0u);
    }
    if (legacy) {
        x = scale_4k(x);
        y = scale_4k(y);
    }
    put_abs(st, &out[n++], p[0], x, y);
    if (legacy && p[5] != 0u) {
        put_rel(st, &out[n++], 0u, 0u, 0u, p[5]);
    }
    return n;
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
    *out_nak = LUME_EHID_NAK_OK;
    *out_handled = true;
    if (len > 0u && data == NULL) {
        *out_nak = LUME_EHID_NAK_BAD_LENGTH;
        return 0;
    }

    switch (cmd) {
    case LUME_EHID_CMD_KEYBOARD:
        if (len == 8u) {
            return map_keyboard(data, out, out_nak);
        }
        break;
    case LUME_EHID_CMD_ABS4K:
        if (len == 7u) {
            if (data[0] != 0x02u) {
                *out_nak = LUME_EHID_NAK_BAD_VALUE;
                return 0;
            }
            return map_abs(st, data + 1, true, out, out_nak);
        }
        break;
    case LUME_EHID_CMD_REL:
        if (len == 5u) {
            if (data[0] != 0x01u) {
                *out_nak = LUME_EHID_NAK_BAD_VALUE;
                return 0;
            }
            return map_rel(st, data + 1, out, out_nak);
        }
        break;
    case LUME_EHID_CMD_HID_REPORT:
        if (len == 0u) {
            break;
        }
        switch (data[0]) {
        case LUME_EHID_REPORT_KEYBOARD:
            if (len == 9u) {
                return map_keyboard(data + 1, out, out_nak);
            }
            break;
        case LUME_EHID_REPORT_REL:
            if (len == 5u) {
                return map_rel(st, data + 1, out, out_nak);
            }
            break;
        case LUME_EHID_REPORT_ABS:
            if (len == 6u) {
                return map_abs(st, data + 1, false, out, out_nak);
            }
            break;
        case LUME_EHID_REPORT_CONSUMER:
            if (len == 3u) {
                uint16_t usage = read_le16(data + 1);
                if (usage > LUME_EHID_CONSUMER_MAX) {
                    *out_nak = LUME_EHID_NAK_BAD_VALUE;
                    return 0;
                }
                put_consumer(out, usage);
                return 1;
            }
            break;
        default:
            *out_nak = LUME_EHID_NAK_BAD_REPORT_ID;
            return 0;
        }
        break;
    case LUME_EHID_CMD_RELEASE_ALL:
        if (len == 0u) {
            return lume_ehid_hid_release_all(st, out);
        }
        break;
    case LUME_EHID_CMD_STATUS_REQ:
    case LUME_EHID_CMD_HEARTBEAT:
    case LUME_EHID_CMD_ECHO_REQ:
        *out_handled = false;
        if (len <= (cmd == LUME_EHID_CMD_ECHO_REQ ? LUME_EHID_MAX_ECHO : 0u)) {
            return 0;
        }
        break;
    default:
        *out_nak = LUME_EHID_NAK_UNKNOWN_CMD;
        return 0;
    }
    *out_nak = LUME_EHID_NAK_BAD_LENGTH;
    return 0;
}

static void queue_neutral_reports(LumeEhidSession* st)
{
    st->active = false;
    if (st->next_report == st->report_count) {
        st->next_report = 0;
        st->report_count = lume_ehid_hid_release_all(&st->hid, st->pending);
    }
}

void lume_ehid_session_disconnect(LumeEhidSession* st)
{
    st->rx.used = 0u;
    st->needs_release = true;
    // A HID report queued before disconnect may not have reached the last host.
    st->next_report = st->report_count;
    queue_neutral_reports(st);
}

static bool session_expired(const LumeEhidSession* st, uint32_t now_ms)
{
    return st->active && (uint32_t)(now_ms - st->last_ms) >= LUME_EHID_HOST_TIMEOUT_MS;
}

bool lume_ehid_session_poll(LumeEhidSession* st, uint32_t now_ms, LumeEhidSendReport send, void* ctx)
{
    bool expired = session_expired(st, now_ms);
    if (expired) {
        lume_ehid_session_disconnect(st);
    }
    while (st->next_report < st->report_count && send(ctx, &st->pending[st->next_report])) {
        st->next_report++;
        st->reports_emitted++;
    }
    return expired;
}

bool lume_ehid_session_frame(LumeEhidSession* st, uint32_t now_ms, uint8_t cmd,
                             const uint8_t* data, size_t len, LumeEhidSendReport send,
                             void* ctx, uint8_t* nak)
{
    if (session_expired(st, now_ms)) {
        lume_ehid_session_disconnect(st);
    }

    LumeEhidState next = st->hid;
    LumeEhidUsbReport reports[LUME_EHID_MAX_REPORTS_PER_FRAME];
    bool handled;
    int count = lume_ehid_hid_map(&next, cmd, data, len, reports, nak, &handled);
    if (*nak == LUME_EHID_NAK_OK && cmd == LUME_EHID_CMD_RELEASE_ALL) {
        st->needs_release = false;
        queue_neutral_reports(st);
        lume_ehid_session_poll(st, now_ms, send, ctx);
        return true;
    }
    lume_ehid_session_poll(st, now_ms, send, ctx);
    if (*nak != LUME_EHID_NAK_OK) {
        return handled;
    }

    if (st->needs_release || st->next_report != st->report_count) {
        if (handled) {
            *nak = LUME_EHID_NAK_NOT_READY;
        }
        return handled;
    }
    if (handled) {
        for (int i = 0; i < count; ++i) {
            if (!send(ctx, &reports[i])) {
                lume_ehid_session_disconnect(st);
                *nak = LUME_EHID_NAK_NOT_READY;
                return true;
            }
            st->reports_emitted++;
            if (reports[i].id == LUME_EHID_REPORT_ABS) {
                // A later report in this frame can fail. Release at the last accepted position.
                st->hid.abs_x = next.abs_x;
                st->hid.abs_y = next.abs_y;
                st->hid.abs_valid = true;
            }
        }
        st->hid = next;
    }
    if (handled || cmd == LUME_EHID_CMD_HEARTBEAT) {
        st->active = true;
        st->last_ms = now_ms;
    }
    return handled;
}

bool lume_ehid_session_byte(LumeEhidSession* st, uint32_t now_ms, uint8_t byte,
                            bool usb_ready, LumeEhidSendReport send, void* ctx,
                            LumeEhidReply* reply)
{
    if (session_expired(st, now_ms)) {
        lume_ehid_session_disconnect(st);
    }
    if ((uint32_t)(now_ms - st->last_rx_ms) >= LUME_EHID_HOST_TIMEOUT_MS) {
        st->rx.used = 0u;
    }
    st->last_rx_ms = now_ms;

    uint8_t cmd;
    const uint8_t* data;
    size_t len;
    if (lume_ehid_stream_byte(&st->rx, byte, &cmd, &data, &len) <= 0) {
        return false;
    }

    uint8_t nak;
    bool handled = lume_ehid_session_frame(st, now_ms, cmd, data, len, send, ctx, &nak);
    if (nak != LUME_EHID_NAK_OK) {
        reply->cmd = LUME_EHID_CMD_NAK;
        reply->len = 2u;
        reply->data[0] = cmd;
        reply->data[1] = nak;
        return true;
    }
    if (handled) {
        return false;
    }
    switch (cmd) {
    case LUME_EHID_CMD_STATUS_REQ:
        reply->cmd = LUME_EHID_CMD_STATUS;
        reply->len = 4u;
        reply->data[0] = usb_ready ? 1u : 0u;
        reply->data[1] = st->hid.rel_buttons;
        reply->data[2] = st->hid.abs_buttons;
        reply->data[3] = st->reports_emitted;
        return true;
    case LUME_EHID_CMD_ECHO_REQ:
        reply->cmd = LUME_EHID_CMD_ECHO_REPLY;
        reply->len = len;
        memcpy(reply->data, data, len);
        return true;
    case LUME_EHID_CMD_HEARTBEAT:
        reply->cmd = LUME_EHID_CMD_HEARTBEAT;
        reply->len = 0u;
        return true;
    default:
        return false;
    }
}
