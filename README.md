# LeviForge

**LeviForge** upgrades LeviHead Terminal into a modular, single-player-only,
realtime AI mod-building engine for the **real Minecraft Bedrock 1.26.66.1**.
It runs the actual APK/`libminecraftpe.so` on a hidden 1920x1080 virtual
display — never a clone. It compiles no app code at runtime; one permanent
native `.levipack` hosts every capability.

## Components

1. `libforge_host.so` — one permanent Preloader mod (`PL_REGISTER_MOD`,
   ARM64, TCP `127.0.0.1:27404`, game-thread command queue). Houses controls,
   live memory/struct inspector, Crash Guard, QuickJS-ng VM, and the native
   control surface.
2. `leviforge/` Python engine — build-ID/FDE/signature RVA resolver, Java→Bedrock
   converter, deterministic software 3D preview/visual verifier, `.levipack`
   exporter, crash watchdog, MCP server.
3. `levihead` MCP server + Android display APK — retained for world lifecycle,
   frame streaming, multi-touch, and terminal UI.

## Install

```sh
curl -fsSL https://raw.githubusercontent.com/HakaI963/levihead/main/install.sh | bash
```

or:

```sh
git clone https://github.com/HakaI963/levihead.git ~/levihead
cd ~/levihead && ./install.sh
```

The installer installs the display APK and the **LeviForge** native pack,
enables only LeviForge, registers `levihead` and `leviforge` MCP servers, and
installs the `leviforge` skill. Old LeviControl is removed.

**APK:** `dist/LeviHead-v1.1.apk` (debug-signed display/input component)  
**Permanent native host:** `packs/LeviForge-2.0.0-arm64-v8a.levipack`

## MCP

Two local stdio servers:

- `levihead` (35 tools): world/status/logs/root/screenshot/controls.
- `leviforge` (29 tools): `forge_status`, `forge_capabilities`, `forge_cmd`,
  `forge_move/look/attack/place/break`, `forge_mem_maps/read/write/search`,
  `forge_inspect`, `forge_faults`, `forge_fault_test`, `forge_js_eval`,
  `forge_convert_java`, `forge_preview`, `forge_verify_visual`,
  `forge_export`, `forge_watchdog_*`.

Generic MCP config: `leviforge/mcp.json.example`. OpenCode config is updated
automatically.

## Phase status (honest)

- **Phase 1 VERIFIED (live):** commands, move, look, attack, place/break,
  `mem_maps`, `mem_search` (4096 hits), `inspect_block("minecraft:chest")`,
  deliberate `nullptr` read → `fault_caught` SIGSEGV with PC/LR/SP/RVAs,
  quarantine set, Minecraft alive at **59 FPS** (tick hits kept rising).
- **Phase 2 PARTIAL:** QuickJS-ng hot `forge_js_eval` verified (`1+2`→3,
  `mc.log`, syntax errors structured in ~10–50 ms). Indirect native router,
  RAM asset splicer, and GPU `glTexSubImage2D` upload are **not implemented yet**;
  `forge_capabilities` reports this honestly.
- **Phase 3 VERIFIED:** Java `.jar` converter with RGBA alpha classifier
  (opaque/alpha_test/blend), `.geo.json` + BP JSON generation, deterministic
  isometric/GUI/sheet PNGs, `verify_visual` with missing-texture/brown-fallback/
  sky-leak/silhouette checks. Tested with a synthetic Java block mod.
- **Phase 4 VERIFIED:** clean `.levipack` export with collision and undefined
  symbol checks, `project_status`, out-of-process watchdog with a real forced
  restore, all tools exposed over MCP.

## Verification evidence

- Build ID: `e96ddd68541814923c35460f8b99f27a66c51232`; hook RVAs are FDE
  starts with unique 48-byte signatures in `forge_offsets/<buildid>.json`.
- Guard fault JSON:
  `{"fault_caught":true,"signal":11,"addr":"0x0","pc":"0x...","lr":"0x...",
  "sp":"0x...","mcpe_rva":"0x...","host_rva":"0x...","op":"fault_test",
  "quarantined":true}`.
- Converter test produced `preview_iso.png`, `preview_gui.png`,
  `preview_sheet.png`, `verify.json` (all checks pass).
- Watchdog forced restore: game PID changed, forge port back up, `ingame:true`.

## Paths

- `leviforge/resolver.py` — FDE + signature + build-ID resolver/cache.
- `leviforge/forge_host/ForgeHost.cpp` — permanent native host + Crash Guard +
  QuickJS-ng.
- `leviforge/preview.py`, `export.py`, `watchdog.py`, `mcp_server.py`.
- `android/` — display app source; `levihead/` — original terminal app/MCP.

## Limitations

No Frida/OCR/coordinate tapping; touch uses the virtual display's input
injection. Place/break require a valid targeted block and held item. Native
`LocalPlayer` semantic slots, indirect hook router, RAM asset splicing and live
GPU textures remain future work (see `forge_capabilities`). The APK is
debug-signed and device paths assume KernelSU `/proc/1/root`.

## License

MIT.
