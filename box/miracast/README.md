<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace Miracast receiver

This Tier 2 adapter runs on demand in a separate process. Its Contract 6 settings are in [adapter-manifest.json](./adapter-manifest.json). The default CMake gate builds zero targets and keeps the adapter out of the default RK3566 APK.

## Build and test

An opt-in build needs a C11 compiler, CMake and OpenSSL 3.0 or newer. The Linux loopback test also needs Python 3 and shared OpenSSL libraries. The adapter uses system OpenSSL for DTLS. Its Apache-2.0 license is compatible with the adapter's GPL-3.0-only license. [OpenSSL license](https://openssl-library.org/source/license/index.html)

```bash
cmake -S box/miracast -B "$BUILD_DIR" \
  -DLUME_ENABLE_MIRACAST=ON \
  -DLUME_MIRACAST_ENABLE_SANITIZERS=ON
cmake --build "$BUILD_DIR"
ctest --test-dir "$BUILD_DIR" --output-on-failure
"$BUILD_DIR/lume-miracast" --self-test
```

The loopback test starts the adapter binary with a synthetic sender. It verifies denied and stale consent, concurrent connection rejection, M1–M7 at 720p and 1080p, DTLS/PIN, unaligned TS, fragmented and zero-length video PES, loss recovery, Annex-B and LPCM output, and resource cleanup.

## Run the LAN receiver

Run the adapter from the process that supplies Contract 3 NDJSON on stdin and reads it on stdout. Pass the receiver's LAN IPv4 address to enable LAN access. The default bind is `127.0.0.1`. Set `LAU1_PORT` and `LAF1_SOCKET` to local consumers. In this example the supervisor passes the control pipes as fds 3 and 4.

```bash
"$BUILD_DIR/lume-miracast" --serve --listen-address "$LAN_IP" \
  --profile 1080p --lau1-host 127.0.0.1 --lau1-port "$LAU1_PORT" \
  --audio-unix "$LAF1_SOCKET" <&3 >&4
```

- The adapter accepts one MICE peer at a time on TCP 7250. A valid `SOURCE_READY` produces `source.request`. Reply with the matching `req_id` and `action` of `allow` or `deny`. Media frames are emitted only after consent and successful RTSP PLAY. `source.evict`, a control disconnect or lost media consumers tear down the session.
- Open mode reports `auth_strength: none`. With `--pin-required`, a local terminal displays a fresh eight-digit PIN and the sender proves it inside DTLS 1.2. MICE TLVs after the handshake and RTP are encrypted. Proof yields `auth_strength: token` and still requires a separate `source.decision`. `allow_remember` is rejected in both modes. The one-shot `--pin` flag is for headless fixtures. Repeated verified PIN mismatches trigger per-IP (from 2nd failure) and global (from 3rd failure) exponential cooldowns up to 1 hour (cleared upon a valid PIN; connections during cooldown are closed before DTLS/PIN display). Pre-PIN handshake timeouts (from 1st timeout) and repeated post-PIN-display disconnects (from 2nd abandon) incur per-IP exponential cooldowns up to 1 hour without locking out other devices.
- After consent the adapter connects back to the source IP and its announced RTSP port. Optional `--rtsp-port` restricts the announced port. The negotiated source IP and UDP port select the RTP peer. The default local RTP port is 15550.
- `--profile 720p30` advertises the WFD Table 6-1 720p30 mode. `--profile 1080p` adds 720p60, 1080p30 and 1080p60. Video is H.264 Annex-B. `--media-unix` selects the D2 transport with LAU1 TCP as fallback when supplied. Audio is 48 kHz stereo 16-bit LPCM over the local LAF1 socket when configured.

## Discovery and current limits

- `--print-mdns-avahi --name NAME` renders a template for the system `_display._tcp` service. Provision its `container_id` to match the sink advertised through the Wi-Fi Display capability information. Windows Win+K discovery also depends on the P2P/WSC advertisement. `--serve` handles sessions after discovery.
- The receiver covers one IPv4 source, UDP MPEG-TS with single-packet PAT and PMT sections, and unprotected WFD H.264/LPCM. Recovery waits for the next IDR and retains the parameter sets. Win+K discovery and interoperability with real Windows and box hardware await HIL.
- The existing Wi-Fi Direct path uses system MiracleCast as external processes. Its single-radio netmode guard remains available separately. The LAN session path needs no Wi-Fi Direct process.

Protocol implementation uses the published MICE framing and challenge, and WFD Table 6-1, M1–M7 and MPEG-TS/LPCM definitions. [Microsoft MS-MICE](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-mice/9598ca72-d937-466c-95f6-70401bb10bdb), [Wi-Fi Display Technical Specification v2.1](https://tools.barco.com/kb-downloads/4814/Wi-Fi_Display_Technical_Specification_v2.pdf)
