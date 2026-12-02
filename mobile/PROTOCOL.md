# LumeWorkspace Mobile Source & Control Protocol (v1)

> **Contracts**: Registers with `hub/` via `hub/SOURCE_PROTOCOL.md` + Contract 3 (`TileControlBus` NDJSON v1) and feeds decoded video frames into Contract 1 (`FrameIngress`).

---

## 1. Zero-Trust Pairing & Session Lifecycle

1. Mobile clients MUST pair via the Hub's bounded 10-minute 6-digit one-time pairing code and pin the Hub's long-term Ed25519 identity key. Unpaired mobile devices receive zero access to device lists, streams, clipboard, or input.
2. On connect, a mobile source attaches via `source.attach` with `kind: "android"` or `kind: "ios"`, current encoded `width` and `height`, and updates orientation in place on rotation without dropping its tile slot or focus.
3. On receiving `tile.qos` with `visibility: "hidden"`, the mobile encoder MUST pause video output (0 bps video packets; control link stays alive) and emit an immediate IDR keyframe when transitioning back to `focus` or `peripheral`.

---

## 2. Rotation & Touch Mapping (`mobile/bridge`)

- Spatial pointer hits arrive in normalized tile coordinates `(nx, ny) ∈ [0, 1]`.
- `lume_mobile_touch` removes any letterbox/pillarbox border and applies the current device rotation (`0°`, `90°`, `180°`, `270°` clockwise) before emitting native touch coordinates `(px, py)` in the phone's physical display pixel frame.
- **Left button down/move/up** maps to a continuous touch gesture (`DOWN` → `MOVE` → `UP`); **right button down** maps to Android system `BACK`; **wheel** maps to bounded vertical scroll/fling vectors.
- **Focus-loss safety**: Whenever focus leaves the mobile tile, the device rotates mid-drag, or the link drops, `lume_mobile_touch_cancel()` MUST emit `LUME_TOUCH_CANCEL` so no phantom finger-down state remains on the phone.

---

## 3. iOS Physical Input Boundary

- iOS/iPadOS blocks software OS-wide input injection. All `kind: "ios"` tiles MUST route `input.event` strictly through an operator-bound `hw/esp-hid` physical HID bridge (`hub/internal/esphid`). Unbound iOS tiles remain strictly view-only (`source_unavailable`).

---

## 4. Clipboard & Privacy Hygiene

- Clipboard transfer payloads are capped at `64 KiB` (`LUME_MOBILE_MAX_CLIPBOARD_BYTES`).
- Sensitive clipboard items (e.g., passwords / OTPs) MUST set `sensitive = true` so mobile OSes mark them with `ClipDescription.EXTRA_IS_SENSITIVE` and diagnostic logs never record clipboard contents.
