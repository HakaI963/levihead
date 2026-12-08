---
name: levihead
description: "LeviHead: virtual-display + MCP control for the real Minecraft Bedrock 1.26.66.1 — open/relaunch worlds, add .levipack mods, view the live frame and read logs. Use levihead_* MCP tools with exact schemas."
license: MIT
metadata:
  author: levihead
  version: "1.1.0"
---

# LeviHead skill

LeviHead runs the **real** Minecraft Bedrock 1.26.66.1 on a hidden virtual
display (1920x1080 by default) through LeviLauncher. This repo is only the
virtual display plus the MCP surface — no mod is bundled or required.

## Golden rules

1. Use `levihead_*` MCP tools; schemas are exact — do not invent commands.
2. Verify with `levihead_frame`/`levihead_screenshot`, `levihead_doctor` and
   the `ingame` result of `levihead_world_enter`. Never trust an `ok` alone.
3. Open worlds with `levihead_world_enter {"name":"My World"}` (it
   force-stops and relaunches by default). Never tap Play / screencap / OCR.
4. If broken: `levihead_fix` → `levihead_doctor` → `levihead_logs`.

## Tools (18)

```text
levihead_status        levihead_doctor        levihead_fix
levihead_logs          levihead_root
levihead_world_list    levihead_world_enter   levihead_app_start   levihead_game_exit
levihead_frame         levihead_screenshot
levihead_mods_list     levihead_mod_add       levihead_mod_enable
levihead_mod_disable   levihead_mod_uninstall levihead_mods_enforce levihead_mod_restore
```

## Adding a mod

```text
levihead_mod_add {"path":"...","enable":true}
levihead_mods_list                                   # confirm enabled, note id
levihead_world_enter {"name":"My World","require_mods":["<id>"]}
```

`mod_add` takes a `.levipack`, a directory, or an `http(s)://` URL.
No pack is auto-enabled merely for being installed.

## Files

- Display app: `android/` (built in GitHub Actions → `LeviHead-v1.1.apk`)
- MCP server: `levihead/mcp_server.py`
- Launcher/mods/worlds: `levihead/launcher.py`
- Device/display bridge: `levihead/device.py`
- `.levipack` manifest rules: `levihead/levipack.py`
- Entry point: `levihead.py --mode mcp|doctor|world-enter`
