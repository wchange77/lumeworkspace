# `desktop/` — LumeWorkspace Desktop Host & Client

Rebranded desktop host and client based on [CrossDesk](https://github.com/kunkundi/crossdesk) (`GPL-3.0-only`), following [../docs/BRANDING_SPEC.md](../docs/BRANDING_SPEC.md).

Key extensions over upstream:
- Single-window capture (stream individual application windows into AR space)
- Input coexistence with third-party mouse/keyboard sharing tools
- Multi-NIC resilience (wired-first with automatic Wi-Fi fallback)
- Integrated Windows virtual multi-display control (`usbmmidd_v2`)
