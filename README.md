# LeviHead

Virtual display + MCP control for the **real** Minecraft Bedrock
**1.26.66.1** (through LeviLauncher) on a rooted Android device.
The game runs on a hidden virtual display; an AI agent drives it over MCP.

That's all this repo is:

- `android/` — the display app (`dev.levihead.terminal`): creates the
  hidden virtual display, hosts the real game off-screen, streams the
  live frame, and shows a monitor preview. Built from source in
  GitHub Actions into `LeviHead-v1.1.apk` (nothing prebuilt is committed).
- `levihead/` — stdlib-only Python: the device bridge (`device.py`),
  launcher logic (`launcher.py`: mods, worlds, launch), `.levipack`
  manifest rules (`levipack.py`), and the MCP server (`mcp_server.py`).

## MCP tools (18)

| Area | Tools |
|---|---|
| State | `levihead_status`, `levihead_doctor`, `levihead_fix` |
| Logs | `levihead_logs`, `levihead_root` |
| Worlds / launch | `levihead_world_list`, `levihead_world_enter` (restart+relaunch by default), `levihead_app_start`, `levihead_game_exit` |
| Frame | `levihead_frame`, `levihead_screenshot` |
| Mods | `levihead_mods_list`, `levihead_mod_add`, `levihead_mod_enable`, `levihead_mod_disable`, `levihead_mod_uninstall`, `levihead_mods_enforce`, `levihead_mod_restore` |

No mod is bundled or required to open a world. Add your own with
`levihead_mod_add {"path": "...", "enable": true}`, confirm with
`levihead_mods_list`, then `levihead_world_enter {"name": "My World",
"require_mods": ["<id>"]}`.

## Install

On the rooted device host (Linux chroot; see `AGENTS.md`):

```sh
git clone https://github.com/HakaI963/levihead.git ~/levihead
cd ~/levihead && ./install.sh
```

`install.sh`:

1. installs the `levihead` CLI shim (`~/.local/bin/levihead`),
2. installs the agent skill + agent context,
3. registers the `levihead` MCP server (OpenCode merge + `~/.levihead/mcp.json`),
4. installs the display APK **if** `dist/LeviHead-v1.1.apk` is present
   (download it from the Actions artifact / GitHub release of tag `v*`;
   CI builds it, this repo never commits an APK).

## CLI

```sh
python3 levihead.py --mode mcp          # stdio MCP server (default)
python3 levihead.py --mode doctor       # health JSON
python3 levihead.py --mode world-enter --world "My World"
python3 levihead.py --mode mcp --size 2400x1080   # 20:9 virtual display
```

Generic MCP configs: `mcp.json.example`, `opencode-mcp.json.example`.

## Build (CI only)

`.github/workflows/build.yml` runs on every push/PR:

- **python** — byte-compile check + `scripts/smoke_test.py` (MCP surface).
- **apk** — builds `dist/LeviHead-v1.1.apk` from `android/` source with
  `aapt2`/`d8`/`zipalign`/`apksigner` (Android 35), uploads it as an
  artifact, and attaches it to the GitHub release on `v*` tags.

## Notes

- Root display engine port: `127.0.0.1:27402`. Live frame:
  `/data/user/0/dev.levihead.terminal/files/frame.jpg`.
- Frames come from the app's own pipeline — never Android `screencap`/OCR.
- Python core is standard-library only; there are no dependencies to install.

License: MIT.
