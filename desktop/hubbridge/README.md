# LumeWorkspace local Hub bridge

The bridge attaches one desktop capture to a Hub running under the same OS account. It uses the owner-enrolled local TileControlBus transport in [Hub source protocol v1](../../hub/SOURCE_PROTOCOL.md) and forwards commands to a desktop capture backend over private pipes. The standard desktop launch leaves the bridge off. The bridge binary requires an explicit config with `"enabled": true`.

## Connect a desktop backend

Build from this directory with Go 1.22 or later.

```sh
go build -o lume-hubbridge .
go test -race -count=3 ./...
```

The test suite runs the Hub bus server in-process with temporary Ed25519 identities. It restarts Hub six times with a key held at each disconnect, checks that each new backend starts paused and requests an IDR on focus, and verifies that every child exits after releasing input.

Use an `.exe` suffix for the output on Windows. Desktop installers built with `--bundle-hubbridge` place the tool next to the desktop executable. Run Hub and prepare its owner-only local socket or named pipe. Choose a private directory for the persistent desktop identity. Run these commands with `KEY_FILE` and `HUB_SOCKET` pointing to that setup.

```sh
PUBLIC_KEY=$(lumehub identity --key "$KEY_FILE")
lumehub admin --socket "$HUB_SOCKET" --id desktop-editor --label "Desktop editor" \
  --public-key "$PUBLIC_KEY" trust-local
```

Create a private JSON configuration and run the bridge with `--config` pointing to it. Use a stable `tile_id` unique to this capture and set the dimensions to those of the captured display or window. Set `single_window` when the backend captures an individual window.

```json
{
  "enabled": true,
  "socket": "\\\\.\\pipe\\lumeworkspace-tilebus",
  "device_id": "desktop-editor",
  "key_file": "<absolute path to the enrolled identity file>",
  "tile_id": 11,
  "label": "Desktop editor",
  "width": 1920,
  "height": 1080,
  "single_window": true,
  "audio_active": false,
  "command": ["<absolute path to the capture backend executable>"]
}
```

On macOS, set `socket` to the owner's Hub Unix socket path. Start a separate bridge process per tile. The bridge launches the configured executable directly in the current user session. This local control interface requires a separate native backend implementing the protocol below. The backend supplies capture, encoding, video delivery and OS input under the usual desktop consent and permission rules.

## Backend protocol

The bridge sends one UTF-8 JSON object per line on the backend's stdin and waits for one flushed `{"v":1,"type":"ack","ok":true}` line on stdout after the operation applies. Send diagnostics to stderr. Return `"ok":false` on failure. The bridge ends the session on rejection, a missing or invalid reply, or a disconnect. The initial readiness exchange has five seconds and subsequent operations have 350 ms.

| Request | Backend operation |
| --- | --- |
| `tile.qos` | Apply the Hub's `target_fps`, `max_width` and `max_bitrate_kbps`. The focus tier receives the higher allocation and peripheral uses the lower allocation set by the Hub. For `hidden`, suspend outgoing video, including queued frames, while keeping control alive. When `request_idr` is true, arrange for the next visible output to start with an IDR. |
| `input.event` | Apply the unmodified [Contract 3](../../docs/CONTRACTS.md#contract-3--tilecontrolbus-hub--renderer--desktopmobile-sources) event to this tile only. Scope held keys and buttons to this bridge session. |
| `source.reset` | Release every key and button held by this bridge session. |

The first request is a hidden `tile.qos` with zero caps and `"request_idr":false`. Confirm the native session is ready and paused before acknowledging it. Hub then attaches the tile and sends its saved policy. The bridge forwards input only while the tile is focused. On EOF, loss of the native session or pipe failure, the backend releases held input and stops this tile's video.

After disconnection the bridge reaps the previous backend and launches a fresh paused backend under the same tile ID. Hub sends the current policy again. Input belongs to a single attachment. The bridge chooses a random retry delay between half and all of a ceiling that starts at 200 ms and doubles up to 4 seconds. At least five seconds with an applied Hub policy resets the ceiling. Stopping the bridge cancels the wait and closes the backend.

## Local QoS statistics

Run with `--config bridge.json --stats` to stream JSON snapshots on stdout. Each includes the tile ID, online state, latest applied visibility and caps, cumulative attempts, sessions, disconnects, reaped backends, accepted and rejected QoS commands, IDR requests and the scheduled retry delay in milliseconds. Counters start when the bridge process starts. Local backend readiness is excluded from the QoS counts. Offline snapshots report hidden and zero caps. A slow reader receives the latest pending snapshot and cumulative counters. Backend and retry diagnostics go to stderr.

## Zero-QR LAN pairing (6-digit code)

The same `lume-hubbridge` binary supports cross-platform LAN discovery and zero-QR SPAKE2-P256 enrollment (Windows, macOS, and Linux) without scanning a QR code or typing a Hub pin or IP address:

```sh
# Discover Hubs on the LAN whose pairing window is currently open
lume-hubbridge scan-pair --json   # alias: lume-hubbridge discover --json

# Pair using only the 6-digit code displayed on the Hub (auto-discovers when one Hub is open)
lume-hubbridge enroll-code --code 123456 --label "Workstation" --json
```

When multiple Hubs have pairing open simultaneously, `enroll-code` refuses to guess and asks for `--addr host:port`. Legacy QR/pin enrollment remains available via `lume-hubbridge enroll --addr host:port --pin <64-hex> --code 123456`.
