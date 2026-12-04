# LeviHead agent context

This machine is a rooted Android device running a Linux chroot. The working
directory `/home/flux` is on the device; `/proc/1/root` is the Android root.
`sudo -n` is available. The screen stays usable while Minecraft runs on a
hidden virtual display.

## What this project is

`/home/flux/levihead` is **LeviHead**: a terminal/agent front-end for the real
Minecraft Bedrock **1.26.66.1** (`libminecraftpe.so`, build
`e96ddd68541814923c35460f8b99f27a66c51232`). It uses the real APK through
LeviLauncher; it is not a clone or a substitute engine.

- Root display engine: `127.0.0.1:27402`
- Native control mod (`LeviControl`): `127.0.0.1:27404`
- Live frame: `/data/user/0/dev.levihead.terminal/files/frame.jpg`
- Native mod log: `/data/user/0/org.levimc.launcher/files/levicontrol-v33.txt`
- Mods: `/sdcard/Android/media/org.levimc.launcher/minecraft/com.mojang.minecraftpe/mods`

## Use the MCP tools, not guessed commands

The `levihead` MCP server is configured in OpenCode. Always call the
`levihead_*` tools. Do **not** use `input keyevent`, `input tap`, OCR, or
image-coordinate tapping for gameplay.

Start with:

1. `levihead_status` — confirm display/game and review `mods_enabled`
   (LeviControl plus any explicitly added mods).
2. `levihead_world_list` — pick a world name (test world: `My World`).
3. If adding a mod: `levihead_mod_add`, then `levihead_mods_list` and confirm
   `enabled: true`. Call `levihead_world_enter` with
   `{"name":"My World","require_mods":["<id>"]}` — preflight aborts before
   launch if the mod is missing/disabled. Never omit `require_mods` after an add.
4. Otherwise: `levihead_world_enter` `{"name":"My World"}` — this cold-starts
   the game with Minecraft's own connect URI. Wait for `ingame: true`.
5. `levihead_frame` or `levihead_screenshot` — verify the real game frame.
6. Control with `levihead_give`, `levihead_tp`, `levihead_gamemode`,
   `levihead_time`, `levihead_weather`, `levihead_attack`, `levihead_jump`,
   `levihead_look`.

If something is broken, call `levihead_fix` first, then `levihead_doctor` and
`levihead_logs`. The agent has root; `levihead_root` runs a device command.

## Building/loading a mod

Use `levihead_mod_pack` to build a `.levipack`, or `levihead_mod_add` to add
one directly from a host file, `/sdcard`, `/data`, `/root`, a directory, or an
`http(s)://` URL. New mods are disabled unless `enable=true`. Then
`levihead_world_enter {"name":"My World","retries":3}`. If it crashes, call
`levihead_mods_enforce` (only LeviControl, quarantine=true), reload the world,
and read `levihead_logs` before trying again. Never leave all mods enabled.

## Mod policy (important)

Only `LeviControl` is enabled by default, but it is **not** the only allowed
mod. `levihead_mod_add` enables an added pack by default; `enforce_mods()` and
`world_enter` preserve explicitly enabled mods. `doctor` no longer treats
add-ons as errors.

Never launch after adding a mod without checking it:
1. `levihead_mod_add` (enabled by default) or `levihead_mod_enable`.
2. `levihead_mods_list` — confirm `enabled: true` and note the id.
3. `levihead_world_enter {"name":"...","require_mods":["<id>"]}`.

If preflight returns `mod preflight failed; game not launched`, fix the
add/enable; do not retry `world_enter` without `require_mods`.

## LeviControl

LeviControl is the native Preloader bridge (exact 1.26.66.1 ScreenController
tick / HUD update hooks, `127.0.0.1:27404`), not a content mod. It supplies the
HUD/tick readiness used by `world_enter`, native state/commands, and doctor.
Keep it enabled. To reset all add-ons to the bridge only:
`levihead_mods_enforce {"only":["LeviControl"],"quarantine":true}`.

## Unified app

One Python package handles everything:

```sh
python3 /home/flux/levihead/levihead.py --mode app          # TUI, live frame
python3 /home/flux/levihead/levihead.py --mode mcp          # stdio MCP
python3 /home/flux/levihead/levihead.py --mode doctor
python3 /home/flux/levihead/levihead.py --mode world-enter --world "My World"
python3 /home/flux/levihead/levihead.py --mode once --cmd 'status'
```

The TUI uses the engine's already-encoded `frame.jpg` (no `screencap`) and
refreshes status in a background thread. Do not reintroduce 2-second polling or
full-resolution `screencap` for the live view.

## Display / performance

- Virtual display is **1920x1080** and the real game runs at 58-63 fps.
- The monitor preview is a raw `levihead.video` local-socket stream, verified at
  **60 fps raw at 1920x1080** with a 3-buffer free list.
- Multi-touch is supported: full pointer snapshots -> shell-UID multi-pointer
  MotionEvents. Do not swap it for
  JPEG/`screencap` and do not lower the display to 720p/20fps.
- `frame.jpg` and `levihead_screenshot` are app-side captures; they work in the
  background. Never use Android `screencap` or OCR.
- If the monitor is blank/0 fps, reload with `levihead_world_enter`. Never start
  `MinecraftActivity` a second time; that causes the game's
  `BootstrapConfig::initialize() should only be called once` abort.

## Verified vs experimental

- Verified: world enter, live frame, `give`, `tp`, `gamemode`, `time`,
  `weather`, `attack`, `jump`, `look`.
- Experimental: `place`, `pick`, native inventory open (`levihead_inventory`),
  native movement (`levihead_move` explicitly reports not mapped).
- Never claim success from an `ok` field alone; check `levihead_doctor`, the
  frame, or `levihead_native_state` (`hud`/`scr`).

## Do not

- Do not enable `IriOptic`, `CubicaBlockAPI`, `Way Too Many Blocks`, etc.
  They cause shader hangs/native crashes on Android 16 and hide the real issue.
- Do not hook all vtable slots or use byte-pattern scanning when exact 1.26.66
  RVAs are available.
- Do not kill/restart the game while verifying a native hook unless the world
  can be re-entered with `levihead_world_enter`.
