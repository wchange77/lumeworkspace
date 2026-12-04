# Tier 2 Experimental Remote Desktop Plugin Points (`box/remote/` — D4)

Optional, strictly process-isolated experimental plugin points for zero-install PC control protocols:

1. **FreeRDP (`Apache-2.0`)** — `manifests/freerdp-manifest.json` (`adapter: "rdp"`, `auth_strength: "cryptographic"`):
   - Emits Contract 3 `tile.upsert` (`kind: "rdp"`) and constructs argv-only launch specs for external `xfreerdp` / `wlfreerdp` subprocesses.
   - Fail-closed NLA + TLS certificate pinning: always passes `/sec:nla`, `/cert:deny`, and `/cert:fingerprint:sha256:<hex>` (never `/cert:tofu` or `/cert:ignore`); if NLA/TLS verification fails, refuses session establishment and never escalates `auth_strength`.
2. **libvncserver / RFB (`GPL-2.0-or-later`, separate process)** — `manifests/vnc-manifest.json` (`adapter: "vnc"`, `auth_strength: "token"`):
   - Emits Contract 3 `tile.upsert` (`kind: "vnc"`) and coordinates an external isolated RFB/VNC process boundary using `--` option terminators.
   - Declares `auth_strength: "token"` (never `"cryptographic"`), so `allow_remember` is rejected with `remember_forbidden`.
3. **Deskflow (`GPL-2.0-only`, strict external process boundary)** — `manifests/deskflow-manifest.json` (`adapter: "deskflow"`, `auth_strength: "cryptographic"`):
   - **Legal Isolation Invariant**: Deskflow is licensed under `GPL-2.0-only`, which is link-incompatible with LumeWorkspace's `GPL-3.0-only`. Deskflow source/libraries are **NEVER** statically or dynamically linked into any LumeWorkspace binary; Deskflow is orchestrated strictly as an external standalone process (`deskflow-core` / `deskflow-client`) with `--enable-crypto`, pinned SHA-256 TLS fingerprint (`0600` `trusted-servers` trust store managed outside GPL-3.0 core), `--` option terminators, and `TileControlBus` `input.event` / `input.release_all` coordination.

## Mandatory Feature Gate (Default OFF)

All switches default strictly to `OFF`:
- `LUME_ENABLE_EXPERIMENTAL_REMOTE=OFF` (umbrella gate — produces **zero targets and zero artifacts** when `OFF`)
- `LUME_ENABLE_FREERDP=OFF`
- `LUME_ENABLE_LIBVNCSERVER=OFF`
- `LUME_ENABLE_DESKFLOW=OFF`

These experimental plugin points are excluded from the default RK3566 APK and never block v1.0 release.

## Verification

```bash
# Default OFF gate: zero binaries / static libraries built
cmake -S box/remote -B box/remote/build-off
cmake --build box/remote/build-off

# Experimental ON gate with ASan/UBSan
cmake -S box/remote -B box/remote/build-on \
  -DLUME_ENABLE_EXPERIMENTAL_REMOTE=ON \
  -DLUME_REMOTE_ENABLE_SANITIZERS=ON
cmake --build box/remote/build-on
ctest --test-dir box/remote/build-on --output-on-failure -V
./box/remote/build-on/lume-remote-experimental --self-test
```
