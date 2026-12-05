---
name: leviforge
description: "LeviForge: real Minecraft Bedrock 1.26.66.1 headless control, live memory/struct inspector, Crash Guard, QuickJS hot mods, Java->Bedrock converter, deterministic previews, .levipack exporter and crash watchdog. Use forge_* MCP tools with exact schemas."
license: MIT
metadata:
  author: leviforge
  version: "2.0.0"
---

# LeviForge skill

LeviForge runs the **real** Minecraft Bedrock 1.26.66.1 on a hidden 1920x1080
virtual display. It replaces the old LeviControl mod with one permanent
`libforge_host.so` preload mod (`PL_REGISTER_MOD`, TCP `127.0.0.1:27404`).
No app restarts are needed to load scripts.

## Golden rules

1. Use `forge_*` MCP tools; schemas are exact — do not invent command formats.
2. Verify every change with `forge_status`, `levihead_frame`/screenshots, and
   `forge_faults`. Never trust an `ok` field alone.
3. The agent has root: live logs, memory, process control, and watchdog are
   available. The Crash Guard catches SIGSEGV/SIGBUS/SIGILL/SIGFPE/SIGABRT
   inside guarded operations and returns a structured `fault_caught` event.
4. Cold-start worlds with `world_enter {"name":"My World"}`; gameplay handling
   is in `forge_*` tools.
5. Only LeviForge is enabled by default; explicitly added content mods are
   preserved. Never re-enable every installed pack.

## Phase status (honest)

- **Phase 1 verified:** commands, move, look, attack, place/break, `mem_search`,
  `mem_maps`, `mem_read/write`, `inspect_block` (static-RVA + bounded live
  scan), deliberate nullptr read → `fault_caught` with game alive at 59 FPS.
- **Phase 2 partial:** QuickJS-ng `forge_js_eval` hot eval and tick callbacks
  work; indirect native router, RAM asset splicer and GPU texture upload are
  still pending (check `forge_capabilities`).
- **Phase 3 verified:** Java `.jar` converter, alpha classifier, deterministic
  isometric/GUI/sheet previews, `forge_verify_visual`.
- **Phase 4 verified:** clean `.levipack` export with collision/symbol checks,
  out-of-process crash watchdog, MCP tools.

## Workflow

```text
forge_status
world_enter {"name":"My World"}
forge_cmd {"command":"time set day"}
forge_move {"direction":"forward","seconds":0.4}
forge_look {"dx":220}
forge_attack
forge_inspect {"name":"minecraft:chest"}
forge_mem_search {"value":"ff 83 03 d1","type":"aob","scope":"mc"}
forge_js_eval {"code":"mc.log('hello')"}
forge_fault_test        # must return fault_caught and keep the game alive
forge_convert_java / forge_preview / forge_verify_visual
forge_export / forge_watchdog_start
```

## Files

- Native host: `leviforge/forge_host/ForgeHost.cpp`, `Crash Guard` inline,
  QuickJS-ng under `quickjs/`.
- Resolver: `leviforge/resolver.py` (build-ID + FDE + unique signature cache).
- Python engine: `leviforge/preview.py`, `export.py`, `watchdog.py`,
  `mcp_server.py`.
- APK: `dist/LeviHead-v1.1.apk`; native pack: `packs/LeviForge-2.0.0-*.levipack`.

Do not hardcode unverified RVAs; everything comes from the on-disk
`libminecraftpe.so` keyed by build ID `e96ddd68541814923c35460f8b99f27a66c51232`.
