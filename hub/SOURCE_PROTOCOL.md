# Hub source transport v1

This adapter interface is internal to `hub/`; it doesn't change the frozen `tile.upsert`, `tile.qos`, or `input.event` messages. An adapter may be a native bridge or a test implementation. It should apply commands under the platform's capture and input permissions.

## Remote enrollment and attachment

The owner CLI's `pairing_uri` is `lume://pair?code=CODE&pin=PIN&addr=HOST%3APORT`. The only supported fields are one six-digit ASCII `code`, one 64-hex `pin`, and one to eight ordered `addr` values. Query-encode each address as a whole: `[fe80::1%lan0]:9443` becomes `addr=%5Bfe80%3A%3A1%25lan0%5D%3A9443`. A link-local IPv6 zone is relative to the client; the Hub does not advertise its own link-local zones. A valid URI is not proof that the one-time code is still live: the Hub enforces expiry and consumption.

1. Authenticate the server's Ed25519 key with the pairing pin: lowercase hex SHA-256 of the raw 32-byte public key. Present an Ed25519 client certificate over TLS 1.3. The hub proves the client owns the key in the TLS handshake and identifies the device by the same fingerprint format. The local owner must have opened the window.
2. `POST /v1/pair` with `{"code":"CODE","label":"LABEL","kind":"android"}`. The supported remote kinds are `desktop`, `android`, `ios`, and `miracast`. HTTP 201 returns `{"device_id":"DEVICE_ID","hub_pin":"PIN"}`. Save the pin and local key before reconnecting. No reusable bearer token is issued. `GET /v1/ready` is HTTP 204 for a paired key but does not prove a source is streaming.
3. Request `GET /v1/source` over HTTP/1.1 with `Connection: Upgrade` and `Upgrade: lume-source-v1`. After HTTP 101, attach an online tile using the `tile.upsert` fields with `type: "source.attach"`. Use a stable nonzero tile ID. The hub checks source kind and refuses a tile ID owned by another key. Local sources send the same attach frame after authenticating on a dedicated TileControlBus connection instead of using HTTPS.
4. After the attach ack, the hub sends the saved `tile.qos` (initially hidden). A successful applied ack makes the tile online. Commands and ack frames are serialized per connection. Reply with `{"v":1,"type":"ack","ok":true}` only after applying; return `ok:false` on failure. Use a separate adapter connection for each tile.

### Zero-QR / manual 6-digit code enrollment (`lume-pair-pake-v1`)

When a client does not hold the 64-hex `hub_pin` in advance (LAN discovery or manual `host:port` entry with the 6-digit code displayed on the Hub), it enrolls over TLS 1.3 mTLS using the two-step SPAKE2-P256 exchange (`lume-pair-pake-v1`, RFC 9382 NIST P-256 `M`/`N` generators, 65-byte uncompressed SEC1 points, 574-byte transcript `TT` binding `idA = client device_id` and `idB = hub_pin`). HTTP redirects are refused and there is no plaintext HTTP fallback.

1. `POST /v1/pair/pake/start` (JSON body ≤ 1024 bytes): `{"pa":"BASE64_65B_P256_POINT","label":"LABEL","kind":"desktop|android|ios|miracast"}`. The client presents its TLS 1.3 client certificate (Ed25519 or P-256) and verifies the Hub leaf certificate binding (`VerifyHubCertificateBinding`: direct Ed25519 key or bound P-256 extension OID `1.3.6.1.4.1.59999.1.1`) to extract and lock `locked_hub_pin`. HTTP 200 (`Cache-Control: no-store`) returns `{"session_id":"32_HEX","pb":"BASE64_65B_P256_POINT","mac_server":"BASE64_32B_HMAC","hub_pin":"64_HEX"}`; the Hub returns HTTP 400 on malformed requests, HTTP 403 when the pairing window is closed/expired/locked out, or HTTP 429 when 16 concurrent in-flight PAKE sessions are already active.
2. Before calling `/finish`, the client checks in constant time that the response `hub_pin` equals `locked_hub_pin`, derives the SPAKE2-P256 confirmation keys from `TT`, and verifies `mac_server` (`cB`) in constant time. Any mismatch aborts without persisting credentials.
3. `POST /v1/pair/pake/finish` (JSON body ≤ 1024 bytes) over TLS 1.3 mTLS strictly pinned to `locked_hub_pin`: `{"session_id":"32_HEX","mac_client":"BASE64_32B_HMAC"}`. Each session is single-use, bound to the client certificate's `device_id` and the active pairing window's `openedAt`, and expires after 30 s (`DefaultPAKESessionTTL`); wrong MACs and abandoned `/start` attempts count toward the window's 5-attempt lockout limit (`DefaultMaxFailedAttempts`). HTTP 201 (`Cache-Control: no-store`) returns `{"device_id":"DEVICE_ID","hub_pin":"PIN"}`. The client verifies both fields match in constant time, then persists `hub_pin` and its local key for all subsequent pinned TLS 1.3 connections (`/v1/ready`, `/v1/source`, `/v1/media`).

The desktop signaling client presents the same paired key on its WSS connection to `/`. Continue using the upstream consent/password flow for the target session. The native client must not fall back to an ungated public signaling endpoint or an independent unpaired LAN mode.

## scrcpy adapter

Enroll a separate identity with kind `scrcpy` using the same TLS pairing flow. This identity can check `/v1/ready` and upgrade `/v1/scrcpy` with `lume-source-v1`. The route accepts only a paired, unrevoked scrcpy key.

Send a scrcpy `source.request` with `auth_strength: "none"`. The TLS credential identifies the adapter, and the phone's ADB serial is only a label for consent. The Hub gives the owner a connection-specific request ID and returns `source.decision` with the adapter's original ID. Only `allow` on that connection permits a scrcpy `source.attach`. After attachment, the ordinary visibility, input, reset, heartbeat and FIFO eviction exchange applies. Checked `adapter.heartbeat` frames can appear between control replies. The separate local LAU1 socket carries the media.

A Hub build that predates scrcpy enrollment cannot read a trust store containing a scrcpy device. A downgrade needs a compatible trust snapshot.

## Protected LAN media (LAU1)

On the local owner socket (`bus.sock.admin`), send `{"action":"bind-media","tile_id":1,"port":PORT}`. The Hub dials only `127.0.0.1:PORT` over TCP; configure the LAU1 receiver to listen on loopback only. The binding is in memory and is not restored after a Hub restart. Port 0 removes the binding and immediately closes both sides of any open tunnel.

After the source attachment is online, use the same pinned TLS 1.3 endpoint and paired Ed25519 client identity to request `GET /v1/media?tile_id=1 HTTP/1.1` with `Connection: Upgrade` and `Upgrade: lume-media-v1`. A valid nonzero uint32 tile ID must be supplied once. An unpaired or revoked key is denied; a paired key that does not currently own the online source gets HTTP 403. The Hub returns HTTP 404 if the owner has not bound the tile, or HTTP 503 if the receiver is unavailable.

After `101 Switching Protocols` with the matching upgrade headers, the connection carries raw LAU1 bytes in both directions: H.264 access units to the receiver and LAU1 IDR requests back to the sender. There is no additional framing. A new connection for the same tile closes the old tunnel before connecting to the receiver. Source loss, unbinding, revocation or Hub shutdown closes the tunnel. Do not expose a bare LAU1 LAN listener or fall back to one.

## Commands

| Message | Native adapter action |
| --- | --- |
| `tile.qos` | Apply the cap and visibility. Hidden means zero video packets, not just a UI overlay. Leave control alive. Send an IDR on first visible policy after attach or after resume. |
| `input.event` | Apply to this tile only. Do not replay on reconnect. Physically bound tiles are routed by the hub instead; an iOS tile does not receive software input. |
| `{"v":1,"type":"source.reset"}` | Release all keys/buttons held by this control session. |
| `{"v":1,"type":"source.ping"}` | Acknowledge liveness; no media or input side effect. |

To report orientation changes, a source may add `"size":{"width":1080,"height":1920}` to its `source.ping` acknowledgment. The authenticated, current source can change only its own dimensions. The hub emits a normal `tile.upsert` without changing its slot, focus, or QoS. Go adapters can embed `source.Geometry` and call `SetSize` from the capture callback. A newly attached adapter advertises its latest dimensions. Omit the extension when talking to a hub that predates live sizing.

Close the source on a broken command exchange or heartbeat timeout (the Go adapter times out after 1.25 s without commands). On loss, release all held input and stop the orphaned stream. For Go integrations, `OpenPath` establishes the native media/control transport before attachment, with the selected local IP and wired/Wi-Fi/relay class. A ready HTTP socket alone is not a restored media session.

## Mobile viewport and touch (opt-in)

A paired Android or iOS source can include a `mobile_viewport` object in `source.attach` and in subsequent `source.ping` acknowledgments. This extends only the source link, not Contract 3. A peer omitting the field keeps the original protocol. A desktop, Miracast or local IPC adapter cannot opt in.

The object follows [`LumeMobileViewport`](../mobile/bridge/include/lume_mobile_touch.h): positive `display_width` and `display_height` in physical pixels; clockwise `rotation` (0, 90, 180 or 270); and `content_x0`, `content_y0`, `content_x1`, `content_y1` for the active video rectangle in tile-normalized coordinates. Use 0/0/1/1 for full-frame video. When rotating or changing the rectangle, report the new viewport and any changed encoded `size` in the same acknowledgment. The hub cancels a held touch before applying the geometry and keeps the existing tile ID and focus. A new stroke needs a fresh pointer position and press.

Only an opted-in Android tile without a physical binding receives software touch. For it, the Hub maps absolute pointer, left/right buttons and vertical wheel (`ny`) to the [C11 touch actions](../mobile/PROTOCOL.md#2-rotation--touch-mapping-mobilebridge). Right press is Android BACK; its release is a no-op. A hover updates the cursor without injecting a touch. Other input kinds are rejected for this mode. iOS may send viewport metadata, but software input never reaches it; it uses a physical binding or is view-only.

Touch commands are NDJSON `{"v":1,"type":"mobile.touch","data":"BASE64"}`. The decoded payload matches the 40-byte little-endian AMD64/ARM64 `LumeMobileTouchEvent` layout: action at offset 0 (uint32), x/y and vertical scroll at offsets 8/16/24 (IEEE 754 doubles), and system action at offset 32 (uint32). Padding at 4–7 and 36–39 is zero. Action values are down=1, move=2, up=3, cancel=4, scroll=5, system=6; BACK is system action 1. Apply each command before sending the usual ack.

The Hub sends CANCEL on focus loss or an active geometry change. On teardown it attempts one final CANCEL if a stroke may be active, without waiting for an ack. A device must also cancel locally on a broken link or heartbeat timeout: a severed cable cannot carry the final frame. Never replay the old stroke on reconnect.

## LAN discovery

LAN resolution uses UDP group `239.255.77.77:39444` on configured interfaces. Discovery v2 uses a fresh client nonce and a signed, single-use hub challenge bound to the sender's IP and port. The challenge expires on the hub's local timer; the peers do not need synchronized clocks. Both ends must speak discovery v2, or use an explicit address. Use [`internal/discovery`](./internal/discovery/) as the reference implementation and verify TLS again on the chosen path.

The Lume self-signed certificates carry pinned/trusted Ed25519 keys, so an unset wall clock does not block their TLS proof. This does not relax PKI verification for the private CrossDesk HTTPS backend.
