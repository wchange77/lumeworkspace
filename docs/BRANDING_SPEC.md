# LumeWorkspace Branding & Upstream Sync Specification

## 1. Brand Identity Table

| Field | Value |
| :--- | :--- |
| **Product Display Name** | `LumeWorkspace` |
| **Repository Slug** | `lumeworkspace` |
| **CLI / Executable Prefix** | `lumeworkspace` / `lume-*` |
| **Bundle / App ID Prefix** | `io.lumeworkspace.*` (Desktop: `io.lumeworkspace.desktop`, Android: `io.lumeworkspace.mobile`, iOS: `io.lumeworkspace.ios`) |
| **Config / Cache / Log Dir** | Linux/macOS: `~/.config/LumeWorkspace`, `~/.cache/LumeWorkspace`; Windows: `%APPDATA%\LumeWorkspace`, `%LOCALAPPDATA%\LumeWorkspace` |
| **Windows Service Name** | `LumeWorkspaceService` |
| **Default Connection Mode** | LAN Direct / Local AR Box Hub first; self-hosted signaling configurable (no hardcoded external third-party relay) |
| **License** | `GPL-3.0-only` (preserving upstream copyrights) |

## 2. Upstream CrossDesk Touchpoints to Parameterize

All CrossDesk rebranding MUST be centralized via a single branding header/config layer rather than scattered ad-hoc string edits:

1. `xmake.lua` & `apps/desktop/xmake/targets.lua` — project/target names and installer metadata.
2. `apps/desktop/src/path_manager/path_manager.cpp` — pass `LumeWorkspace` as `app_name_` so user data never collides with an existing CrossDesk installation.
3. `apps/desktop/src/config_center/` (`config_center.h`, `signal_server_settings.h`) — default signaling host/port pointing to local/self-hosted configuration rather than `api.crossdesk.cn`.
4. `apps/desktop/src/version_checker/version_checker.cpp` & `updater/` — point update check to LumeWorkspace GitHub Releases (or allow disabling in offline box mode).
5. `apps/desktop/resources/` — replace icons, `crossdesk.rc`, macOS `Info.plist`, and remove SignPath official CrossDesk code-signing attribution.
6. `localization/` — replace UI product strings cleanly across supported locales while preserving the "Based on CrossDesk (GPL-3.0-only)" notice in the About dialog.

## 3. Upstream Sync Policy

- Keep an untouched `upstream` remote tracking `https://github.com/kunkundi/crossdesk` (`mcp` branch) and `https://github.com/kunkundi/minirtc` (`mcp` branch).
- Maintain LumeWorkspace modifications in cleanly separated commits (`brand:`, `feat(rkmpp):`, `feat(window-capture):`, `feat(multinic):`) to keep periodic upstream merges painless.
