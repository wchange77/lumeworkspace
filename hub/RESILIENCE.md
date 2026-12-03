# Hub v0.2 resilience

## Ordering and bounds

- Each tile serializes its own exchanges, including attachment, heartbeat, QoS, input and geometry ACKs. The shared state lock protects bounded metadata and nonblocking subscriptions, not network or serial I/O. A focus handoff may wait for the old tile's in-flight exchange and release; it acquires at most one tile guard at a time. Unrelated focus-preserving traffic does not acquire the handoff lock. The order is focus handoff, tile guard, short state section; no call waits for a tile while holding shared state.
- A changed mobile viewport cancels an active stroke before its new coordinates become usable. A negotiated physical orientation change releases held HID input; a legacy encoder-size-only update retains its old behavior. A lost ACK retires the link rather than replaying input. A writable link carries a final cancellation/release where possible; after a physical break the receiving app/firmware has to clear locally. These are ordering guarantees, not delivery guarantees over a severed transport.
- Endpoint priority is policy, not proof of readiness. A candidate needs uninterrupted probes for recovery; endpoints that failed the actual session or media open are deprioritized across reconnects. The source adapter owns only one live native path at a time, so the handoff resumes the same tile but is not a make-before-break media switch.
- Registry readers use an immutable snapshot. A writer prepares a replacement, persists it, then publishes it. Paging is bounded even for JSON-escaped labels, and a changed revision invalidates earlier cursors. Backup uses an atomic, no-overwrite publication; restore cannot revive a tombstone already present in the destination.
- Owner monitoring has a bounded queue and rate per reader, plus timed local writes. An idle watcher does not monopolize owner IPC. On Windows, doctor reads the named pipe's DACL through a metadata handle, without sending any command. [Microsoft's named-pipe security model](https://learn.microsoft.com/en-us/windows/win32/ipc/named-pipe-security-and-access-rights) describes this inspection.

## Measured in the Ubuntu protocol fixtures

| Operation during a 400 ms Android ping | v0.1 baseline | v0.2 |
| --- | ---: | ---: |
| Applied desktop input (race regression) | 400.44 ms | 0.17 ms |
| Desktop QoS (race regression) | 400.41 ms | 0.24 ms |
| Owner status snapshot (race regression) | 400.28 ms | 0.02 ms |
| Desktop benchmark mean, six operations | 400.80 ms/op | 0.011 ms/op |

These are observed fixture results, not tail-latency claims. Three 100-operation bench runs on v0.2 measured 33–40 µs/op at idle and 65–72 µs/op with an unfinished phone ping. Two seeded multi-source runs dropped the primary wired and Wi-Fi paths and restored applied desktop input over the USB test route in about 1.30–1.32 s, without promoting a briefly reachable Wi-Fi path. The tests join the fixture workers and Hub jobs, and verify that held touch or HID state is cleared at the tested boundaries.

Run from `hub/`:

```sh
go test -race -count=1 ./...
go test -race -run TestHubChaosFourTransports -v ./cmd/lumehub
go test -run '^$' -bench '^BenchmarkDesktopInput$' -benchtime=100x -count=3 ./internal/bus
go test -run '^$' -fuzz '^FuzzLocalFrameAuthorization$' -fuzztime=3s -parallel=2 ./internal/bus
go test -run '^$' -fuzz '^FuzzHIDFrameRoundTrip$' -fuzztime=3s -parallel=2 ./internal/esphid
go test -run '^$' -fuzz '^FuzzTouchEventRoundTrip$' -fuzztime=3s -parallel=2 ./internal/mobile
```

The desktop, mobile, ESP-HID and network faults here are protocol fixtures. They do not measure native media capture, Wi-Fi hardware, physical unplugging, or Android/iOS input injection.
