# LeviHead agent context

This machine is a rooted Android device running a Linux chroot. The working
directory `/home/flux` is on the device; `/proc/1/root` is the Android root.
`sudo -n` is available. The screen stays usable while Minecraft runs on a
hidden virtual display.

## What this project is

LeviHead is **only** a virtual display + MCP surface for the real Minecraft
Bedrock **1.26.66.1** (`libminecraftpe.so` build
`e96ddd68541814923c35460f8b99f27a66c51232`) through LeviLauncher. It is not a
clone or a substitute engine, and **no mod is bundled or required**.

- Root display engine: `127.0.0.1:27402`
- Optional user native mod (if the user installs one): `127.0.0.1:27404`
- Live frame: `/data/user/0/dev.levihead.terminal/files/frame.jpg`
- Mods: `/sdcard/Android/media/org.levimc.launcher/minecraft/com.mojang.minecraftpe/mods`

## Use the MCP tools, not guessed commands

The `levihead` MCP server is configured in OpenCode. Always call the
`levihead_*` tools. Do **not** use `input keyevent`, `input tap`, OCR, or
image-coordinate tapping.

Start with:

1. `levihead_status` — confirm display/game and review `mods_enabled`.
2. `levihead_world_list` — pick a world name (test world: `My World`).
3. Open the game: `levihead_world_enter {"name":"My World"}` — this
   force-stops and cold-starts the real game on the virtual display
   (`restart=true` by default) and waits for `ingame: true`.
4. Verify with `levihead_frame` / `levihead_screenshot` and/or
   `levihead_doctor`. Never claim success from an `ok` field alone.
5. Relaunch: `levihead_world_enter` again (or `levihead_game_exit` then
   `levihead_app_start`). Stop the game with `levihead_game_exit`.

If something is broken, call `levihead_fix` first, then `levihead_doctor`
and `levihead_logs`. The agent has root; `levihead_root` runs a device command.

## Adding a mod

```text
levihead_mod_add {"path":"<host/device path, directory or http(s) URL>","enable":true}
levihead_mods_list                                  # confirm enabled: true, note the id
levihead_world_enter {"name":"My World","require_mods":["<id>"]}
```

- `mod_add` accepts a `.levipack`, a directory containing one (or a source
  directory with its entry `.so`, which it packs), or an `http(s)://` URL.
  `enable` defaults to `true`; set `false` to stage a mod disabled.
- Never omit `require_mods` after adding a mod for that launch. If
  preflight returns `mod preflight failed; game not launched`, fix the
  add/enable; do not retry without `require_mods`.
- Manage mods with `levihead_mod_enable` / `levihead_mod_disable` /
  `levihead_mod_uninstall` / `levihead_mods_enforce` /
  `levihead_mod_restore`. Nothing is auto-enabled just for being installed.
- If a launch crashes after adding a mod, check `levihead_logs`, disable or
  uninstall the new mod (`levihead_mods_enforce` with quarantine), then
  relaunch. Never leave every installed pack enabled.

## CLI (same Python package)

```sh
python3 /home/flux/levihead/levihead.py --mode mcp          # stdio MCP (default)
python3 /home/flux/levihead/levihead.py --mode doctor
python3 /home/flux/levihead/levihead.py --mode world-enter --world "My World"
python3 /home/flux/levihead/levihead.py --mode mcp --size 2400x1080
```

## Display / performance

- Default virtual display is **1920x1080** (the game runs ~60 fps);
  `--size WxH` / `levihead_fix {"width":..,"height":..}` resizes it
  (e.g. `2400x1080` for 20:9). Do not lower it to 720p/20fps.
- `frame.jpg`, `levihead_frame` and `levihead_screenshot` are captured by
  the display app itself and work in the background. Never use Android
  `screencap` or OCR.
- If the monitor is blank/0 fps, reload with `levihead_world_enter`. Never
  start `MinecraftActivity` a second time; that causes the game's
  `BootstrapConfig::initialize() should only be called once` abort.

## Do not

- Do not enable packs you don't need (some cause shader hangs/native
  crashes on Android 16 and hide the real issue).
- Do not hook all vtable slots or use byte-pattern scanning when exact
  1.26.66 RVAs are available in your own mod.
- Do not kill/restart the game while verifying a mod unless the world can
  be re-entered with `levihead_world_enter`.
