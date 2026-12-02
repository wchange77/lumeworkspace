# Hub source transport v1

This adapter interface is internal to `hub/`; it doesn't change the frozen `tile.upsert`, `tile.qos`, or `input.event` messages. An adapter may be a native bridge or a test implementation. It should apply commands under the platform's capture and input permissions.

## Remote enrollment and attachment

1. Authenticate the server's Ed25519 key with the pairing pin: lowercase hex SHA-256 of the raw 32-byte public key. Present an Ed25519 client certificate over TLS 1.3. The hub proves the client owns the key in the TLS handshake and identifies the device by the same fingerprint format. The local owner must have opened the window.
2. `POST /v1/pair` with `{"code":"CODE","label":"LABEL","kind":"android"}`. The supported remote kinds are `desktop`, `android`, `ios`, and `miracast`. HTTP 201 returns `{"device_id":"DEVICE_ID","hub_pin":"PIN"}`. Save the pin and local key before reconnecting. No reusable bearer token is issued. `GET /v1/ready` is HTTP 204 for a paired key but does not prove a source is streaming.
3. Request `GET /v1/source` over HTTP/1.1 with `Connection: Upgrade` and `Upgrade: lume-source-v1`. After HTTP 101, attach an online tile using the `tile.upsert` fields with `type: "source.attach"`. Use a stable nonzero tile ID. The hub checks source kind and refuses a tile ID owned by another key. Local sources send the same attach frame after authenticating on a dedicated TileControlBus connection instead of using HTTPS.
4. After the attach ack, the hub sends the saved `tile.qos` (initially hidden). A successful applied ack makes the tile online. Commands and ack frames are serialized per connection. Reply with `{"v":1,"type":"ack","ok":true}` only after applying; return `ok:false` on failure. Use a separate adapter connection for each tile.

The desktop signaling client presents the same paired key on its WSS connection to `/`. Continue using the upstream consent/password flow for the target session. The native client must not fall back to an ungated public signaling endpoint or an independent unpaired LAN mode.

## Commands

| Message | Native adapter action |
| --- | --- |
| `tile.qos` | Apply the cap and visibility. Hidden means zero video packets, not just a UI overlay. Leave control alive. Send an IDR on first visible policy after attach or after resume. |
| `input.event` | Apply to this tile only. Do not replay on reconnect. Physically bound tiles are routed by the hub instead; an iOS tile does not receive software input. |
| `{"v":1,"type":"source.reset"}` | Release all keys/buttons held by this control session. |
| `{"v":1,"type":"source.ping"}` | Acknowledge liveness; no media or input side effect. |

To report orientation changes, a source may add `"size":{"width":1080,"height":1920}` to its `source.ping` acknowledgment. The authenticated, current source can change only its own dimensions. The hub emits a normal `tile.upsert` without changing its slot, focus, or QoS. Go adapters can embed `source.Geometry` and call `SetSize` from the capture callback. A newly attached adapter advertises its latest dimensions. Omit the extension when talking to a hub that predates live sizing.

Close the source on a broken command exchange or heartbeat timeout (the Go adapter times out after 1.25 s without commands). On loss, release all held input and stop the orphaned stream. For Go integrations, `OpenPath` establishes the native media/control transport before attachment, with the selected local IP and wired/Wi-Fi/relay class. A ready HTTP socket alone is not a restored media session.

LAN resolution uses UDP group `239.255.77.77:39444` on configured interfaces. Discovery v2 uses a fresh client nonce and a signed, single-use hub challenge bound to the sender's IP and port. The challenge expires on the hub's local timer; the peers do not need synchronized clocks. Both ends must speak discovery v2, or use an explicit address. Use [`internal/discovery`](./internal/discovery/) as the reference implementation and verify TLS again on the chosen path.

The Lume self-signed certificates carry pinned/trusted Ed25519 keys, so an unset wall clock does not block their TLS proof. This does not relax PKI verification for the private CrossDesk HTTPS backend.
