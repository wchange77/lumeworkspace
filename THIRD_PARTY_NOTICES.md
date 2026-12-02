# Third-Party Open-Source Notices

LumeWorkspace is released under the **GNU General Public License v3.0 (`GPL-3.0-only`)**.
It builds upon and integrates the following open-source projects, whose copyrights and licenses are respectfully preserved below.

## Upstream Projects

| Project | Repository | Copyright | License | Usage in LumeWorkspace |
| :--- | :--- | :--- | :--- | :--- |
| **CrossDesk** | https://github.com/kunkundi/crossdesk | Copyright (c) 2026 JUNKUN DI | `GPL-3.0-only` | Base for rebranded desktop host/client (`desktop/`), virtual display integration, and multi-device DeskHub control protocols |
| **MiniRTC** | https://github.com/kunkundi/minirtc | Copyright (c) 2026 JUNKUN DI | `LGPL-3.0-only` | Low-latency real-time audio/video/data transport engine (`rtc/`), extended with Linux ARM64 hardware decode |
| **CrossDesk Server** | https://github.com/kunkundi/crossdesk-server | Copyright (c) 2026 JUNKUN DI | `LGPL-3.0` | Self-hosted signaling and TURN relay backend wrapped by `hub/` |
| **Slint** | https://github.com/slint-ui/slint | SixtyFPS GmbH | `GPL-3.0-only` | Declarative desktop GUI toolkit used by the upstream desktop client |

## Attribution & Modification Notice

- LumeWorkspace is an independent open-source project **based on CrossDesk (`GPL-3.0-only`) and MiniRTC (`LGPL-3.0-only`)**, not affiliated with or endorsed by official CrossDesk services (`crossdesk.cn`).
- All modifications made to upstream components in LumeWorkspace are published in full source form under `GPL-3.0-only` in accordance with Section 5 of the GNU GPLv3.
- Complete license text is located in [LICENSE](./LICENSE).
