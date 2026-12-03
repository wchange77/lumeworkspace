# LumeWorkspace Hub

`lumehub` is the unified control plane behind [Contract 3](../docs/CONTRACTS.md#contract-3--tilecontrolbus-hub--renderer--desktopmobile-sources). It doesn't capture or encode video, inject OS input, or replace CrossDesk's session consent. Its source adapters call those functions in the native clients.

## Run and pair

1. Run `go run ./cmd/lumehub -listen 127.0.0.1:9443` for a local trial. Leave out `-listen` to expose only local IPC. Linux/macOS use an owner-only Unix socket; Windows uses an owner-only named pipe. For remote sources, bind to the intended network and use the actual address on the client.
2. Run `lumehub pair` on the hub. This opens one 10-minute window and prints a six-digit code, the Hub public-key fingerprint, LAN addresses, and a QR-ready pairing URI. Set `--ttl 2m` for a shorter window. For a QR encoder use the decoded `pairing_uri` string from `lumehub pair --json`, not the surrounding JSON. Share it over a trusted channel and never log it. **The six digits alone do not authenticate a new hub.** Never accept a pin from a discovery packet.
3. A source uses [`hub/source`](./source/source.go) or the [wire protocol](./SOURCE_PROTOCOL.md) to prove possession of an Ed25519 key over pinned TLS 1.3 and submit the code. The code is consumed after enrollment; five wrong guesses close the window. Save the hub pin and the local private key in protected app settings. The hub stores only device public keys and keeps its own identity across restarts.
4. Use `lumehub admin close` to close the window early. Use `lumehub devices` to list trusted and revoked IDs, and `lumehub revoke DEVICE_ID` to stop future access and close the current sessions. Revoking a source releases input on its physical HID binding, if active.

Keep runtime identity, trust, and signaling data outside the checkout. The CLI creates the identity with owner-only permissions on Unix; on Windows keep it in the owning account's protected profile. If a key is lost or replaced, provision the new identity intentionally rather than bypassing verification.

The [pairing URI](./SOURCE_PROTOCOL.md#remote-enrollment-and-attachment) contains up to eight listener addresses, a public pin, and the one-time code, never keys or session tokens. `pairing_uri` is empty when there is no usable listener address. An explicitly loopback-bound Hub produces a URI for local testing only.

## Operator status

```sh
lumehub status
lumehub status --socket HUB_SOCKET --json
lumehub devices --json
```

`pair`, `status`, `devices`, and `revoke` all accept `--json` and use the owner-only local management socket or pipe, never HTTP. Run them as the daemon's OS user. If the daemon uses a custom `-socket`, pass that same base path to `--socket`, without the `.admin` suffix. Keep pairing codes out of logs.

`status` reports registered tiles, focus, QoS, actual Hub-side network endpoints and interface names when identifiable, and configured HID bindings with their link state. Offline tiles have no active path; local tiles use IPC rather than a network path. It does not guess which NIC a remote peer selected.

Opted-in mobile sources also report their live viewport and supported software touch in `status --json`; `devices` distinguishes an attached source from a trusted but offline device. See [mobile source framing](./SOURCE_PROTOCOL.md#mobile-viewport-and-touch-opt-in). iOS input still requires a physical HID binding.

```sh
lumehub watch --json
lumehub doctor --json --socket HUB_SOCKET --trust-store TRUST_FILE --listen :9443
lumehub doctor --hid-serial TTY_DEVICE --coturn-conf TURN_CONFIG_FILE
lumehub devices --json --limit 20
lumehub devices --json --limit 20 --cursor CURSOR
```

`watch` uses the running Hub's owner IPC and sends NDJSON metadata only. Take a `status` snapshot first; the stream has no replay. Each reader gets at most 20 events per second with a 32-event queue; a `dropped` count reports loss without delaying input. `doctor` checks the supplied local configuration, not the Internet; missing offline endpoints are warnings and insecure files are failures. It does not open or reset a serial device, inspect the trust file's contents, or print TURN secret values. Its TURN check covers the generated file's permissions and policy, not the running container's flags.

### Device profiles and recovery

```sh
lumehub device-config DEVICE_ID --alias "Editing tablet" --slot 11
lumehub backup --file PRIVATE_DIR/trust-backup.json
lumehub restore --file PRIVATE_DIR/trust-backup.json
lumehub rotate DEVICE_ID --public-key PUBLIC_KEY
```

A profile reconnects the source so the renderer uses the saved alias. A fixed slot is exclusive: configure the source with that same tile ID. The Hub rejects mismatches instead of rewriting Contract 3 IDs. `--slot 0` clears a reservation. With no paging flags, `devices --json` keeps its original `devices` array and reads the bounded pages internally; if the registry changes during a scan, restart it.

Confirm a replacement **public** key over a trusted channel. Remote IDs are derived from the new key; for a local adapter also supply `--new-id` and update its configuration. Update any operator-configured `-hid` binding to use the replacement ID. The old identity is revoked and disconnected; its alias and reserved slot transfer in the same trust transaction. Backups exclude identity seeds, codes and backend credentials. Use a private directory on a filesystem that supports hard links. Restore merges rather than overwrites: existing revocations cannot be rolled back, conflicting keys or slot assignments fail, and imported revocations disconnect currently attached devices. On a blank registry use the latest approved backup; it cannot reconstruct revocations that were never recorded in the file.

## Local TileControlBus

Examples here use NDJSON and `"v":1`; the three frozen messages are unchanged. `lumehub identity -key KEY_FILE` creates an adapter identity and prints only its base64 public key. The owner provisions a local renderer or bridge with `lumehub admin -id DEVICE_ID -label LABEL -public-key PUBLIC_KEY trust-local`. Remote pairing credentials do not grant this permission.

- Authenticate on each local IPC connection: send `auth.challenge` with `device_id`. Sign `lume-bus-v1\n<device_id>\n<nonce>` using Ed25519 and send `auth.verify` with the same `device_id` and base64 `signature`. A request receives one `ack`. See [`bus/client.go`](./internal/bus/client.go).
- On a dedicated authenticated connection, send `{"v":1,"type":"tile.watch"}`. After the ack, the hub emits a snapshot and live `tile.upsert` updates. On disconnect, start a new authenticated watch.
- Use a separate authenticated connection to send `tile.qos` or `input.event`. Success means the adapter acknowledged applying a command (or the hub suppressed an orphan input release). Only the owning adapter can publish a tile. Supported sources: CrossDesk desktop, Android, iOS, Miracast, and local capture.
- A new tile is paused until the scene sends a visible QoS directive. Hidden sets width, frame rate, and bitrate to zero, without terminating the session. Resume requests an IDR. Focus can use the scene's higher bitrate cap; the previous focus goes back to its peripheral cap.
- The old focus releases held keys/buttons before the new focus receives input. A held key stays suppressed across the switch until the corresponding physical release. Input is not replayed on reconnect. If a link loses an ack, the hub reports unconfirmed delivery and the adapter must release held input when the connection goes away.

## Physical input for an iPhone or another tile

Run the hub with a repeatable owner-only binding:

```sh
lumehub -listen :9443 -hid '3@DEVICE_ID=serial:/dev/ttyUSB0'
lumehub -listen :9443 -hid '3@DEVICE_ID=tcp:127.0.0.1:9240'
```

`DEVICE_ID` is the source's paired fingerprint or the provisioned local adapter ID. A different paired identity cannot claim the bound tile. iOS without a physical binding remains view-only; a failed HID write does not fall back to software input. Use one dedicated dongle/endpoint per binding.

Serial uses a Linux raw TTY at 115200 baud, 8N1 and no flow control. Opening it discards queued input left over before raw mode. TCP works on all supported hub platforms but only to a literal loopback address; do not expose the unauthenticated HID wire to the LAN. The endpoint is a dongle or a trusted local serial forwarder. Input uses USB HID usages for keys and button codes 0–2. Text is not translated into keystrokes.

The hub sends `RELEASE_ALL` on focus loss and video source loss, clears held inputs on a HID transport failure, and sends `RELEASE_ALL` first after every HID reconnect. A physically disconnected link cannot carry a release frame; dongle firmware must also clear its reports on loss of the host link. A successful bus acknowledgment means the entire frame was written, not that a USB/BLE recipient acknowledged it.

## Network paths and self-hosting

Configure discovery with `-listen :9443 -discover LAN_INTERFACE,SECOND_LAN_INTERFACE`, and classify the source's eligible interfaces as wired, Wi-Fi or USB. Discovery answers signed queries from paired devices only. It is IPv4 link-local multicast; use an explicit path when multicast is unavailable. The source binds LAN dials to the matching interface address. Selection is wired, Wi-Fi, USB tether or authenticated loopback, then the configured relay. A recently failed path waits behind viable paths across reconnects. On a planned switch, the proven target is tried first and the previous live path is retained as a fallback. A better path must earn a continuous healthy window before promotion. The same tile reattaches with its last QoS, but input is never replayed.

See [deployment](./deploy/README.md) for LAN box, public Docker, and public relay modes. The WSS gateway accepts paired desktop keys only. It does not expose upstream administration or status endpoints. A stock desktop client without the paired TLS transport hook cannot connect through this gateway. Native CrossDesk/MiniRTC and phone bridges must implement the adapter operations; the Go tests exercise those boundaries with controlled adapters rather than claiming physical video, HID, or ICE failover results.

## Verify

To build without CGO from the repository root:

```sh
bash hub/scripts/build-targets.sh RELEASE_DIR --version 0.3.0
```

```powershell
.\hub\scripts\build-targets.ps1 RELEASE_DIR --version 0.3.0
```

Both scripts write Linux AMD64 and ARM64, macOS Intel and Apple Silicon, and Windows AMD64 binaries with a sorted `SHA256SUMS.txt`. Omit the directory to use `hub/dist/`, or the version option to use the source default. Check the manifest in the release directory and start the native binary with `--version`. A box running Android must also grant the launch environment permission to execute the binary and use its private socket and any bound USB serial device.

From `hub/`:

```sh
go vet ./...
go test -race -count=3 ./...
go test -race -count=5 -v ./...
bash ../tools/audit-public.sh
```

The failover integration test drops all traffic on an existing path and new dials to it, then measures until the same focused tile applies input on the next path. This is a simulated network fault, not a physical cable test.

On Linux the HID tests also use a temporary pseudo-terminal for binary serial I/O and a local TCP dongle fixture. With a C11 compiler (`cc`) available, Go tests compile the repository's `hw/esp-hid` and `mobile/bridge` references and compare emitted bytes. The paired mobile fixture covers rotation, focus-loss cancellation, and disconnect without replay; it does not run native screen capture or the phone OS.

`TestMixedSourcesControlPlaneEndToEnd` runs one Hub with desktop, Android, Miracast, and two iOS sources (one view-only, one bound to a loopback HID fixture). It pairs by URI, checks Android rotation and touch and the iOS keyboard/mouse and release reports, and measures desktop failover through the first applied input. It does not run the native capture apps.

The E2E feeds the scene's NDJSON wire fixture directly to the bus. To compare that fixture with the current Rust renderer, point `LUME_TEST_RUSTC` at an installed compiler binary and run `go test ./cmd/lumehub -run TestSceneQoSFixtureMatchesRust`. The Go E2E itself does not require Rust.

### Simulate a phone from another machine

In a test Hub, open a fresh pairing window for each simulator. From `hub/`, run the following command and paste the URI on stdin. Use a distinct key path and tile ID for each source; `--kind ios` simulates an iOS source instead.

```sh
go run ./cmd/lume-mobile-sim --key PHONE_KEY --tile 2 --rotation 90 --pair
```

To reconnect with the same identity and exercise failover, give the simulator the same Hub pin and two reachable paths to that Hub:

```sh
go run ./cmd/lume-mobile-sim --key PHONE_KEY --tile 2 --pin HUB_PIN \
  --path wired@WIRED_LOCAL_IP=WIRED_HUB_ADDRESS --path wifi@WIFI_LOCAL_IP=WIFI_HUB_ADDRESS
```

Use `host:port` (bracket IPv6), and omit `@LOCAL_IP` to let the OS choose the source address. Supply these flags on one line in PowerShell. A paired renderer can send focus, QoS, and input through the Hub; the simulator prints the applied path, IDR requests, and touch events without capturing video or injecting OS input. During a path outage, check that the same tile reattaches on the other route. The commands do not change OS network settings.

See [v0.2 resilience design and measurements](./RESILIENCE.md) for the latency regression, fault injection, and fuzz commands.
