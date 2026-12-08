# Real Open-Source Protocol Adapter E2E Suite (`tools/e2e_real/`)

End-to-end integration harness launching real independent OS processes across Go (`-race`), C11 (`ASan+UBSan+LSan`), Rust (`--locked`), pinned MediaMTX (`v1.22.1`), and live FFmpeg:

- Core services: `lumehub` (Go `-race`), `lume-e2e-rtc` (C11 `rtc/`), `lume-real-box-audio` (C11 `box/audio/` + canonical 32-byte little-endian `LAF1` `AF_UNIX` server), `lume-e2e-box-runtime` (Rust `lume-box` + `lume-hud` + `lume-scene`).
- Real C11 adapters (each in its own OS process):
  1. `lume-real-stream` (`box/stream`): live MediaMTX v1.22.1 + live FFmpeg RTSP (H.264/Opus) and SRT (H.264/AAC) pull + real HTTP UPnP/SOAP DLNA DMR gated by Contract 3 `source.request` -> `allow` (verifying XXE, loopback SSRF, and `allow_remember` rejection).
  2. `lume-real-airplay` (`box/airplay`): real clean-room ALAC + AAC callback decoding & 48 kHz cubic Hermite resampling -> `LAF1`, real D2 video -> `rtc`, real persistent `stream.handoff` NDJSON (`PLAY`/`SCRUB`/`RATE`/`STOP`) into `box/stream`, and `0600` Ed25519 trusted-client reconnect.
  3. `lume-real-miracast` (`box/miracast`): real `[MS-MICE]` TCP SHA-256 PIN challenge/response, WFD RTSP M1–M7 + M16 keepalive + M8 TEARDOWN, and live FFmpeg H.264 MPEG-TS + 48 kHz stereo WFD `0x83` LPCM over RTP/UDP under a fail-closed consent gate.
  4. `lume-real-moonlight` (`box/moonlight`): `0700`/`0600` X.509 cert SHA-256 trust store (seeded as a GameStream pairing leaves it; the pairing itself is tested in `box/moonlight` ctest against a host stand-in), streaming from a local Sunshine-compatible peer stub, live H.264/PCM ingress, anti-stuck-key `input.release_all < source.evict < stop`, and dual-fence reclamation.
- Surround 3-slot + 4th-adapter FIFO eviction: runs `stream`, `airplay`, and `miracast` concurrently across the 3 surround slots, verifies `focus` / `mix_all` / `lock` audio routing (non-silent RMS, monotonic PTS, 0 NaN/Inf/clipping), attaches `moonlight` as the 4th adapter, and asserts clean FIFO eviction (`input.release_all < source.evict`, dual-fence `-EBUSY` -> `RELEASE` -> `rc=0`, slot reuse) with 0 sanitizer/race alerts and 0 leaked processes or FDs.

## Usage

```bash
# 1. Fetch pinned MediaMTX binary into an external cache directory (never commit binaries)
bash box/stream/fetch_mediamtx.sh --out /path/to/cache

# 2. Run offline unit tests (macOS or Linux)
python3 -m unittest discover -s tools/e2e_real -p 'test_*.py' -v

# 3. Run full live E2E suite (auto-uses rootless unshare -rn on Linux when available)
python3 tools/e2e_real/run_real_adapters_e2e.py \
  --mediamtx-bin /path/to/cache/mediamtx \
  --build-dir /path/to/build \
  --report /path/to/report.json
```
