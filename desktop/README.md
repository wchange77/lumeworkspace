# `desktop/` — LumeWorkspace Desktop Host & Client

Rebranded desktop host and client based on [CrossDesk](https://github.com/kunkundi/crossdesk) (`mcp` branch, `GPL-3.0-only`), following [../docs/BRANDING_SPEC.md](../docs/BRANDING_SPEC.md) and preserving upstream copyright notices ([../THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md)).

## Key Extensions Over Upstream

- Single-window capture on Windows via WGC `HWND` targeting (stream individual application windows into AR space)
- Input coexistence with third-party mouse/keyboard sharing tools
- Multi-NIC resilience (wired-first with automatic Wi-Fi fallback)
- Integrated Windows virtual multi-display toggle (`usbmmidd_v2`) and macOS stable local self-signing workflow

See [ENHANCEMENTS.md](./ENHANCEMENTS.md) for the concrete patch and upstream merge-seam specification.

## Directory Layout

- [`branding.json`](./branding.json) — Single source of truth for all `LumeWorkspace` rebranding constants (product/CLI names, bundle IDs, config directories, Windows service name, local default signaling host, release update feed, license, and upstream attribution).
- [`scripts/apply_branding.py`](./scripts/apply_branding.py) — Idempotent Python 3 (stdlib-only) script that generates `apps/desktop/src/branding/lume_branding.h`, parameterizes upstream CrossDesk touchpoints, strips hardcoded `crossdesk.cn` production endpoints and SignPath attribution, and verifies GPL-3.0 + upstream copyright preservation.
- [`scripts/test_apply_branding.py`](./scripts/test_apply_branding.py) — Isolated `unittest` suite using `tempfile.TemporaryDirectory()`.
- [`ENHANCEMENTS.md`](./ENHANCEMENTS.md) — Patch specification for desktop extensions layered atop `upstream/mcp`.

## Rebranding Usage

Given a local checkout of `kunkundi/crossdesk` (`mcp` branch) at `<CROSSDESK_SRC>`:

```bash
# 1. Preview planned file creations/modifications without touching disk
python3 desktop/scripts/apply_branding.py --source <CROSSDESK_SRC> --dry-run

# 2. Apply LumeWorkspace branding (idempotent; safe to re-run after upstream merges)
python3 desktop/scripts/apply_branding.py --source <CROSSDESK_SRC>

# 3. Verify zero leaked upstream crossdesk.cn endpoints and intact GPL-3.0 / copyright notices
python3 desktop/scripts/apply_branding.py --source <CROSSDESK_SRC> --verify
```

Pass `--config <PATH>` to override the default `desktop/branding.json`.

## Running Tests & Public Audit

Run the branding unit test suite (runs strictly inside temporary directories):

```bash
python3 -m unittest discover -s desktop/scripts -v
```

Run the repository-wide public hygiene & compliance audit:

```bash
bash ./tools/audit-public.sh
```
