# `hub/` — Unified Control Plane, Pairing & Failover Daemon

Zero-dependency Go (`std` library only) control-plane daemon for **LumeWorkspace** (`GPL-3.0-only`), implementing Contract 3 (`TileControlBus` v1) from [../docs/CONTRACTS.md](../docs/CONTRACTS.md).

## Architecture

```text
cmd/lumehub/           CLI daemon entrypoint (SIGINT/SIGTERM graceful shutdown)
├── internal/pairing/  On-demand 10m 6-digit pairing + Ed25519 TrustStore (0600 atomic save)
├── internal/failover/ Multi-NIC priority registry (Wired > WiFi > SelfHostedRelay) + anti-flap recovery
└── internal/bus/      Contract 3 TileControlBus v1 NDJSON server & client over Unix domain socket
```

### Key Invariants

1. **Zero-Trust Pairing & Identity (`internal/pairing`)**:
   - Pairing mode is **OFF by default** and must be opened explicitly on demand.
   - An opened window issues a cryptographically random one-time 6-digit numeric code valid for **10 minutes**, expires automatically, consumes immediately on enrollment, and locks out on repeated wrong guesses (default max 5 failed attempts).
   - Paired peers are stored as long-term Ed25519 public keys in `TrustStore` with atomic rename persistence and `0600` file permissions.
   - Unknown, unauthenticated, or revoked peers receive zero access (`ErrUnauthorized`).

2. **Multi-NIC Resilience (`internal/failover`)**:
   - Candidate endpoints sort deterministically: `Wired > WiFi > SelfHostedRelay`, then `Preference`, then `ID`.
   - Default probe cadence (`500ms` interval, `3` consecutive failures) completes failover in **1.5s** (within the `<= 3s` budget).
   - Automatic recovery back to higher-priority wired links requires consecutive healthy probes, a continuous hold window, and post-switch cooldown to eliminate link flapping.

3. **Contract 3 `TileControlBus` v1 (`internal/bus`)**:
   - NDJSON framing over a `0600` local Unix domain socket with strict schema version (`"v": 1`) and unknown-field rejection.
   - **Zero-trust gate**: peers complete an Ed25519 challenge-response (`auth.challenge` -> `auth.verify`) before any control action is accepted; every subsequent action re-validates `Authorizer.Authorize`, so revoking a peer cuts off live sessions immediately.
   - **`tile.upsert`**: validates `desktop | android | ios | miracast | local`; marking the focused tile `online: false` immediately releases input focus.
   - **`tile.qos`**: validates `focus | peripheral | hidden`; `hidden` dispatches stream pause (`EffectiveFPS = 0`, `EffectiveBitrateKbps = 0`), and leaving `hidden` dispatches resume with `RequestIDR = true`.
   - **`input.event`**: enforces **single-focus arbitration** — events targeting unfocused or offline tiles are rejected cleanly, and moving `focus` to another tile immediately demotes and releases the previous focused tile.

## Protocol Usage (NDJSON v1)

Each request is a single newline-terminated JSON object (`"v": 1`); the server replies with a single-line `ack` JSON object.

### 1. Authenticate (Ed25519 Challenge-Response)

```json
{"v":1,"type":"auth.challenge","device_id":"workstation-1"}
```
Response:
```json
{"v":1,"type":"ack","ok":true,"nonce":"<base64-32-byte-nonce>"}
```
Sign the canonical payload `"lume-bus-v1\n" + device_id + "\n" + nonce` with the device's Ed25519 private key and send:
```json
{"v":1,"type":"auth.verify","device_id":"workstation-1","signature":"<base64-ed25519-sig>"}
```

### 2. Tile State Update (`tile.upsert`)

```json
{"v":1,"type":"tile.upsert","tile_id":1,"kind":"desktop","label":"Workstation","width":1920,"height":1080,"online":true,"audio_active":true,"single_window":false}
```

### 3. Spatial Visibility & QoS Directive (`tile.qos`)

```json
{"v":1,"type":"tile.qos","tile_id":1,"visibility":"focus","target_fps":60,"max_width":1920,"max_bitrate_kbps":12000}
```
Pause off-FOV stream (`hidden`):
```json
{"v":1,"type":"tile.qos","tile_id":1,"visibility":"hidden","target_fps":0,"max_width":0,"max_bitrate_kbps":0}
```

### 4. Input Event (`input.event`)

```json
{"v":1,"type":"input.event","tile_id":1,"kind":"pointer_abs","nx":0.5,"ny":0.5,"code":0,"down":true}
```

## Running `lumehub`

```bash
go run ./cmd/lumehub \
  -socket /tmp/lumeworkspace-bus.sock \
  -trust-store ./trust.json \
  -wired 198.51.100.10:9443 \
  -wifi 198.51.100.20:9443 \
  -relay 203.0.113.10:9443
```

Pass `-open-pairing` only when intentionally enrolling a new device (opens a bounded 10-minute 6-digit pairing window). Send `SIGINT` or `SIGTERM` for graceful shutdown and socket cleanup.

## Testing & Verification

Run from inside `hub/`:

```bash
go test -race -count=3 -v ./...
go vet ./...
```
