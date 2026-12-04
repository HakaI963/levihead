---
name: levihead
description: "Control the real Minecraft Bedrock 1.26.66.1 running headless on the hidden LeviHead virtual display. Use for: Minecraft control, world enter/load, screenshots, live frame, inventory, attack, give/tp/gamemode, mods, logs, root fixes, LeviHead app/MCP troubleshooting. Tools are levihead_* MCP tools with exact JSON schemas."
argument-hint: "[world|status|fix|control|logs]"
license: MIT
metadata:
  author: levihead
  version: "1.0.0"
---

# LeviHead

LeviHead runs the **real** Minecraft Bedrock 1.26.66.1 APK/`libminecraftpe.so`
through LeviLauncher on a **hidden virtual display**. It is not a clone, not a
web remake, and not a substitute engine. The phone screen stays usable.

## Golden rules

1. **Use the `levihead_*` MCP tools.** Do not invent command strings, do not
   use `input keyevent`, `input tap`, OCR, or image-coordinate tapping for
   gameplay. Those paths are banned and unreliable.
2. **World entry is `levihead_world_enter` with a world name.** It cold-starts
   the game with Minecraft's own connect URI:
   `minecraft://connect/?localWorld=<name>`. Do not tap the Play button.
3. **Only LeviControl should be enabled.** If status shows other mods enabled,
   call `levihead_mods_enforce` (or `levihead_fix`). Never auto-enable all mods.
4. **If something is broken, call `levihead_fix` first**, then
   `levihead_doctor`. The agent has root: `levihead_root` runs device commands.
5. **Never claim success from an `ok` field alone.** Check `levihead_doctor`,
   the live frame, or `levihead_native_state` (HUD ticks) after a change.

## What the tools do

| Tool | Use |
|---|---|
| `levihead_status` | display, game, mods, ports, worlds |
| `levihead_doctor` | root/display/ports/mods/frame checks + issues |
| `levihead_fix` | quarantine extra mods, repair engine, cold-start a world |
| `levihead_world_list` | real worlds: `id`, `name`, `modified` |
| `levihead_world_enter` | `{name}` cold-start into a world; waits for HUD |
| `levihead_screenshot` | copy the current live frame (fast) |
| `levihead_frame` | same, no fresh `screencap` |
| `levihead_logs` | `{lines, grep}` logcat + native hook log |
| `levihead_root` | `{command}` root shell on the device |
| `levihead_native_state` | parsed native mod state (`hud`, `scr`, `ci`, `lp`) |
| `levihead_native` | raw mod command (`openinv`, `hud N`, `ci N`, `lp N`) |
| `levihead_mods_list` | installed/enabled/quarantined mods |
| `levihead_mods_enforce` | enable only LeviControl (or `only`) |
| `levihead_mod_add` | direct add from any host/device/root path, dir, or URL |
| `levihead_mod_enable` | enable an installed mod: `{id}` |
| `levihead_mod_disable` | disable an installed mod: `{id}` |
| `levihead_mod_uninstall` | remove an installed mod |
| `levihead_mod_pack` | build a `.levipack` from a source directory |
| `levihead_mod_install` | install a `.levipack`; disabled unless `enable=true` |
| `levihead_mod_restore` | restore a quarantined mod |
| `levihead_slash` | `{command}` Minecraft slash command, no leading `/` |
| `levihead_give` | `{item, count}` |
| `levihead_tp` | `{x, y, z}` |
| `levihead_gamemode` | `{mode}` survival/creative/spectator |
| `levihead_time` | `{value}` day/noon/night/midnight/ticks |
| `levihead_weather` | `{value}` clear/rain/thunder |
| `levihead_attack` | attack with held item (verified frame effect) |
| `levihead_jump` | jump (verified frame effect) |
| `levihead_look` | `{dx}` turn camera (verified frame effect) |
| `levihead_place` | place/use held item (experimental) |
| `levihead_pick` | pick block (experimental) |
| `levihead_inventory` | native inventory open when LocalPlayer is captured |
| `levihead_move` | not mapped yet; returns an explicit error |
| `levihead_app_start` | ensure display and launch the game |
| `levihead_game_exit` | force-stop Minecraft |

## Normal workflow

1. `levihead_status` — confirm display, game, `mods_enabled: ["LeviControl"]`.
2. `levihead_world_list` — pick the world name (default test world: `My World`).
3. `levihead_world_enter` `{"name":"My World"}` — cold-start, retry on a
   crash, and wait for the game activity to be top + HUD ticks.
4. `levihead_frame` / `levihead_screenshot` — see the real game.
5. `levihead_give`, `levihead_tp`, `levihead_gamemode`, `levihead_time`,
   `levihead_weather`, `levihead_attack`, `levihead_jump`, `levihead_look`.
6. If broken: `levihead_fix` → `levihead_doctor` → `levihead_logs`.

## Building a mod safely

1. Create the source directory with the entry `.so` (and optional
   `manifest.json`).
2. Build with `levihead_mod_pack` `{"source":"/path/src","name":"MyMod","entry":"libmymod.so"}`,
   or use a ready `.levipack`.
3. Add it with `levihead_mod_add` `{"path":"...levipack","enable":false}`.
   `path` may be a host file, `/sdcard/...`, `/data/...`, `/root/...`,
   a directory containing a pack or source, or an `http(s)://` URL.
4. `levihead_world_enter` `{"name":"My World","retries":3}`.
5. If it crashes/retries fail: `levihead_mods_enforce`
   `{"only":["LeviControl"],"quarantine":true}` then `levihead_world_enter`
   again; read `levihead_logs` and fix the mod before re-enabling.
6. Never leave all mods enabled; only LeviControl is auto-enabled.

## Performance / display

- The virtual display is **1920×1080** and the game runs at ~60 fps (the game's
  own FPS overlay shows 58–63).
- The monitor preview uses a raw `levihead.video` local-socket stream and a
  3-buffer free list. It has been verified at **60 fps raw at 1920×1080**.
- Multi-touch is supported: the monitor sends full pointer snapshots and the
  shell-UID injector builds multi-pointer MotionEvents.
- `frame.jpg` is only a low-rate snapshot for the terminal/MCP; do not use
  `screencap` for the live view and do not reduce the display to 720p/20fps.
- Screenshots/`frame.jpg` are produced by the app's frame pipeline, even in
  the background. Never use Android `screencap` or OCR.
- If the monitor shows 0 fps or a blank frame, the game task may not be the top
  task on the virtual display. Reload with `levihead_world_enter`; do not start
  `MinecraftActivity` a second time (that triggers the game's
  `BootstrapConfig::initialize() should only be called once` abort).

## Paths

- Project: `/home/flux/levihead`
- Native mod log: `/data/user/0/org.levimc.launcher/files/levicontrol-v33.txt`
- Live frame: `/data/user/0/dev.levihead.terminal/files/frame.jpg`
- Mods: `/sdcard/Android/media/org.levimc.launcher/minecraft/com.mojang.minecraftpe/mods`
- World data: `.../internal/games/com.mojang/minecraftWorlds`
- Root engine: `127.0.0.1:27402`; native mod: `127.0.0.1:27404`

## CLI (when MCP is not wired)

```sh
python3 /home/flux/levihead/levihead.py --mode doctor
python3 /home/flux/levihead/levihead.py --mode world-enter --world "My World"
python3 /home/flux/levihead/levihead.py --mode app
python3 /home/flux/levihead/levihead.py --mode mcp        # stdio MCP
```
