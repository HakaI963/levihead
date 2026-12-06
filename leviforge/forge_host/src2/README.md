# src2 -- Baritone core C++ headers

Header-only, offline-testable C++20 port of the Baritone process/movement/command
layer. Every header compiles on its own; the umbrella is `bt_baritone.hpp`.

```
g++ -std=c++20 -fsyntax-only -I /home/flux/baritone_bedrock/src -I /home/flux/baritone_bedrock/src2 <header>
```

Java sources are the decompiled tree in `../src_out/sources/baritone/` (jar
`baritone-meteor-26.3.jar`, LGPL-3.0). The 248 settings and the A* machinery live
in `../src/baritone_core.hpp` / `baritone_settings.hpp` and are not duplicated here.

## File map

| Header | Contents | Java reference |
|---|---|---|
| `bt_host_interface.hpp` | The only boundary to the game: `PlayerState`, `EntityView`, `RuntimeSettings` (typed view of the 248-setting registry), `host::Hooks` function table + null-safe wrappers, shared math (`yaw_to`, `pitch_to`, `needs_break`, `is_standable_name`, ...). | `MovementHelper.java`, `IPlayerContext`, `InventoryBehavior` |
| `bt_movements.hpp` | Runtime state machines for all 8 movements (`MovementTraverse/Ascend/Descend/Diagonal/Fall/Downward/Pillar/Parkour`), `MovementState`, `MoveContext`, `IMovement`, break/place cell lists. | `pathing/movement/movements/*.java`, `MovementHelper.java:511-634` |
| `bt_path_executor.hpp` | Continuous executor: no braking at intermediate nodes, world-relative steering (`forward=cos(relYaw)`, `strafe=sin(relYaw)`), node look-ahead, break-before-walk, anti-wedge + pillar escape, strict `<0.5` arrival with zero-velocity stop. | `pathing/path/PathExecutor.java`, `PathingBehavior.java` |
| `bt_processes.hpp` | `IProcess`, `PathingCommand`, `ProcessContext` and 9 processes: Mine, Farm, Follow, Explore, GetToBlock, CustomGoal, Backfill, InventoryPauser, Elytra. | `baritone/process/*.java` |
| `bt_builder.hpp` | `BuilderProcess` + `SelController` (all 20 selection actions) + schematic shape builders. | `BuilderProcess.java`, `SelCommand.java`, `api/schematic/*` |
| `bt_process_manager.hpp` | `ProcessManager` = `PathingControlManager`: active-list maintenance, priority sort, temporary-process rules, pause process, `PathingCommand` application. | `utils/PathingControlManager.java:60-135` |
| `bt_goal_view.hpp` | `GoalView`/`goalToString` over every Goal type (for `proc`, `eta`, and Goal -> GoalSpec bridging). | `Goal.toString()` equivalents |
| `bt_waypoints.hpp` | Waypoint store (HOME/DEATH/BED/USER), tab-separated persistence, tag/name lookup, restore pool. | `IWaypoint.java`, `ForWaypoints.java`, `WaypointsCommand.java` |
| `bt_commands.hpp` | All 38 manifest commands + 4 execution-control commands + 4 aliases, backed by `SettingsRegistry`. | `baritone/command/defaults/*.java` |
| `bt_baritone.hpp` | Facade `BaritoneController`: owns the registry, processes, dispatcher, selection, waypoints and executor; `tick()`, `runCommand()`, `setPath()`. | `Baritone.java`, `PathingBehavior.java:288-315` |

## 1. Include

Add `src2` to the include path and include the facade in `ForgeHost.cpp`:

```cpp
#include "bt_baritone.hpp"     // brings the whole core
using namespace baritone;
using namespace baritone::bt;
```

## 2. Instantiate once

`ForgeHost.cpp` already has `static baritone::SettingsRegistry gSettings;` (:1592).
Share it so `#set` and the existing command code see the same values:

```cpp
static baritone::bt::BaritoneController gBt(&gSettings);   // after gSettings
```

If you prefer the controller to own the registry, construct it with no argument
and replace uses of `gSettings` with `gBt.settings()` (same type/API).

## 3. Fill the host hook table

Do this once at init (after the native offsets are resolved). All hooks are
optional but a missing hook degrades to a no-op, so wire everything that matters:

```cpp
auto &h = baritone::bt::host::hooks();
h.block_name = [](int x, int y, int z) {
    uintptr_t bs = resolve_block_source();          // ForgeHost.cpp:1136
    if (!bs) return std::string("minecraft:air");
    return block_name_at(bs, x, y, z, nullptr);      // ForgeHost.cpp:1152
};
h.chunk_loaded = [](int x, int z) { /* snapshot/chunk check */ return true; };
h.entities = [] { /* ECS entity scan -> std::vector<EntityView> */ return std::vector<EntityView>{}; };
h.scan_blocks = [](const std::vector<std::string> &names, int cx, int cy, int cz, int r) {
    // Return "x,y,z,minecraft:name[,age]" rows. Reuse the async snapshot scan
    // (launch_scan, ForgeHost.cpp:2329) or scan_nearest (:2239) on the tick thread.
    return std::vector<std::string>{};
};
h.height_at = [](int x, int z) {
    // MOTION_BLOCKING height: topmost non-air y in the column.
    return 64;
};
h.block_age = [](int x, int y, int z) { return -1; }; // -1 = unknown (farm treats as mature)

h.set_move = [](float fwd, float strafe, bool sprint, bool sneak) {
    // ForgeHost's native input path (ForgeHost.cpp:1891-1988):
    gNativeOffF.store(24); gNativeOffS.store(20);
    gNativeFwd.store(fwd); gNativeStrafe.store(strafe);
    gNativeMove.store(true);
};
h.set_look = [](float yaw, float pitch) {
    gNativeYaw.store(yaw); gNativePitch.store(pitch); gNativeLook.store(true);
};
h.pulse_jump = [](float vy, int ms) { vel_pulse_y(vy, (uint64_t)ms); };  // :2016
h.zero_horizontal_velocity = [] { zero_hvel(); };                        // :2368
h.break_block = [](int x, int y, int z) {
    select_best_tool_for(block_name_at(resolve_block_source(), x, y, z, nullptr)); // :2137
    aim_at_cell(x, y, z);
    break_block_at(x, y, z, face_toward_player(x, y, z));                  // :2028
    return true;
};
h.place_block = [](int x, int y, int z) {
    int slot = -1;
    for (const auto &item : gBt.runtime().acceptableThrowawayItems)
        if ((slot = find_hotbar_slot(item, true)) >= 0) break;
    if (slot < 0) return false;
    select_hotbar_slot(slot);                              // :2112
    aim_at_cell(x, y - 1, z);                              // aim at support face
    place8_call(x, y - 1, z, 1, hotbar_selected(), 1.0f);  // :2163
    return true;
};
h.right_click_block = [](int x, int y, int z) { /* use/place8 on the target */ return true; };
h.select_item = [](const std::string &n) {
    int s = find_hotbar_slot(n, false);                    // :2121
    return s >= 0 && select_hotbar_slot(s);
};
h.has_item = [](const std::string &n) { return find_hotbar_slot(n, true) >= 0; };
h.now_ms = [] { return mono_ms(); };                       // :1472
h.log = [](const std::string &s) { /* log or chat */ };
h.notify = [](const std::string &s, bool err) { /* toast/chat */ };
h.reachable = [](int x, int y, int z, float reach) {
    // distance from StateVector eye position (:0x56c) to the block center
    return true;
};
h.use_firework = [] { return use_firework_native(); };     // elytra only
```

Notes:

* `set_move`/`set_look` write the *same* atomics the current executor writes
  (`gNativeFwd/gNativeStrafe/gNativeYaw/gNativePitch` + `gNativeLook/gNativeMove`),
  and `apply_native_tick()`/`apply_look_tick()` drain them on OnTick. Do not call
  `place8_call`/`break_block_at` from a worker thread.
* The Bedrock native move input only carries forward/strafe floats. Translate the
  `sprint` flag into whatever sprint input ForgeHost already uses (sprint key or
  magnitude), and `sneak` into the sneak input; do not silently drop them --
  bridging and safe-walk placements depend on sneak.
* ForgeHost's strafe axis is **right-positive** (`rxv=-cos, rzv=-sin`,
  ForgeHost.cpp:2808-2813), which is exactly `PathExecutor::strafeSign = +1`.
  Flip it to `-1` only if the input basis changes to left-positive.
* `block_name` is only for the tick thread. Worker code must use the snapshot.

## 4. Wire the pathing sink

`BaritoneHost` is what `PathingCommand`s are applied to. Convert goals to the
existing `GoalSpec` (:1761) with `goalView()`:

```cpp
static baritone::bt::BaritoneHost makeHost() {
    baritone::bt::BaritoneHost host;
    host.sink.setGoal = [](const baritone::Goal *g) {
        baritone::bt::GoalView v = baritone::bt::goalView(g);
        // remember the goal for later (or let the process keep owning it)
    };
    host.sink.pathTo = [](const baritone::Goal *g) {
        baritone::bt::GoalView v = baritone::bt::goalView(g);
        GoalSpec spec;
        switch (v.kind) {
            case baritone::bt::GoalKind::BLOCK:     spec.type = 0; break;
            case baritone::bt::GoalKind::XZ:        spec.type = 1; break;
            case baritone::bt::GoalKind::YLEVEL:    spec.type = 2; break;
            case baritone::bt::GoalKind::NEAR:      spec.type = 3; break;
            case baritone::bt::GoalKind::TWO_BLOCKS: spec.type = 4; break;
            case baritone::bt::GoalKind::GET_TO_BLOCK: spec.type = 5; break;
            case baritone::bt::GoalKind::AXIS:      spec.type = 6; break;
            default:                               spec.type = 0; break;
        }
        spec.x = v.x; spec.y = v.y; spec.z = v.z; spec.range = std::max(1, v.range);
        spec.desc = v.text;
        start_pathfinding(spec);                      // ForgeHost.cpp:1853
    };
    host.sink.cancel = [] {
        gCalcGen.fetch_add(1);
        gExec.active = false; gExec.paused = false; gPendingPath = false;
        native_move_off(); gNativeLook.store(false);
    };
    host.sink.pause = [] { gExec.paused = true; native_move_off(); };
    host.sink.isPathing = [] { return gExec.active && !gExec.paused; };
    host.requestPath = [](const baritone::bt::GoalRequest &r) {
        // Same mapping as makeGoal (:1766); GoalReqType matches GoalSpec.type.
        GoalSpec spec; spec.type = (int)r.type; spec.x = r.x; spec.y = r.y; spec.z = r.z;
        spec.range = r.range; spec.desc = r.desc;
        start_pathfinding(spec);
    };
    host.commandServices.saveAll  = [] { /* persist snapshot/waypoints */ };
    host.commandServices.reloadAll = [] { /* reload from disk */ };
    host.commandServices.repack   = [] { return repack_loaded_chunks(); };
    host.commandServices.render   = [] { /* mark chunks dirty */ };
    host.commandServices.gc       = [] { /* optional */ };
    host.commandServices.openClick = [] { /* open UI or no-op */ };
    host.commandServices.eta = [] {
        return std::string("Next segment: ...\nGoal: ...";  // from gExec/gCalc
    };
    host.commandServices.cameraPos = [] { /* freecam pos or player feet */ return baritone::BlockPos{}; };
    return host;
}
gBt.host() = makeHost();
```

Goal lifetime: a `PathingCommand.goal` points at a goal owned by the process
that produced it. Convert it to a `GoalSpec` synchronously (as above); never keep
the raw pointer past the next `tick()`.

## 5. Wire commands

Replace the body of `cmd_baritone` (:2936) with the dispatcher:

```cpp
static void cmd_baritone(const std::string &raw) {
    baritone::bt::CommandResult r = gBt.runCommand(raw, mono_ms());
    gReply = std::string("{\"ok\":") + (r.ok ? "true" : "false") +
             (r.ok ? ",\"output\":\"" : ",\"error\":\"") + jsonEscape(r.output) + "\"}";
}
```

The dispatcher covers every manifest command, including `set` (all 248
settings), `sel` (20 subcommands), `wp` (8 actions), `goal`, `goto`, `path`,
`mine`, `farm`, `follow`, `pickup`, `explore`, `explorefilter`, `build`,
`litematica`, `elytra`, `proc`, `eta`, `pause/resume/paused/cancel`,
`forcecancel` and the four aliases. Unknown commands return
`Unknown command '<x>'`.

Legacy branches in `cmd_baritone` (the current `gProc`-based mine/farm/follow
code, :3296-3398) can be removed once the process path is enabled; keeping both
would double-drive the world.

## 6. Tick it

Call once per game tick on the tick thread, before/after your current executor
block. The recommended order is: read player state -> `gBt.tick` -> the host
applies the sink callbacks.

```cpp
static void bt_tick() {
    baritone::bt::PlayerState ps;
    uintptr_t lp = gLocalPlayer.load();
    if (!lp || !in_maps(lp + 0x56c, 12, "r", nullptr)) return;
    float p[3]; memcpy(p, (void *)(lp + 0x56c), 12);
    ps.x = p[0]; ps.y = p[1]; ps.z = p[2];             // eye position
    // velocity from StateVector (ForgeHost.cpp:1943, 2842)
    // ps.vx/vy/vz = ...
    float pitch = 0, yaw = 0;
    if (read_rot(pitch, yaw)) { ps.yaw = yaw; ps.pitch = pitch; }
    ps.onGround = /* from StateVector / collision */;
    ps.horizontalCollision = /* collision flag */;
    ps.inWater = /* block at feet == water */;
    ps.inLava  = /* block at feet == lava */;

    bool safeToInterrupt = true;       // PathingBehavior.a()
    bool calcFailed = /* last A* returned no path */ false;
    baritone::bt::PathingCommand cmd = gBt.tick(ps, mono_ms(), safeToInterrupt, calcFailed);
    (void)cmd;
}
```

If you keep the existing A* worker, hand its result to the executor instead of
`gExec.steps`:

```cpp
gBt.setPath(gCalcResult);        // in the gCalcDone block (:2590)
```

and let `BaritoneController::tick` drive `PathExecutor`. To migrate gradually,
run `gBt.tick` only for commands/processes while `gExec` still executes, and
switch the executor last. Never run both executors on the same tick.

## 7. What is ported vs host-only

Ported 1:1 in the core headers: movement cost calculators (`src/baritone_core.hpp`),
all 8 movement state machines, path executor behaviour, all 10 processes,
process selection/priority, the 248-setting registry, command parsing and
selection/schematic generation.

Needs host data or a host action (documented callbacks above): world block reads,
entity lists, crop ages, inventory, breaking/placing/using items, look/move
injection, heightmaps, chunk cache save/reload/repack, render invalidation, and
the elytra's native nether pathfinder (the `dev.babbaj.pathfinder` library;
`ElytraProcess` drives flight through the host but terrain prediction needs the
native library, which has no Bedrock build).

Known platform deviations:

* Block classification is name-based (Bedrock returns block names, not Java
  `BlockState` properties), so slab/stair orientation and some shapes fall back
  to conservative defaults (`src/baritone_core.hpp`).
* `SchematicaCommand` is not registered by `DefaultCommands.java`; it exists as a
  class only and is not in the dispatcher.
* Settings persistence uses `name=value` lines instead of Java's structured
  `settings.txt`; the registry API is identical.
* Java-only settings (`logger`, `notifier`, `toaster`) are rejected by `#set`,
  as in `SetCommand.java`.
* Waypoints are stored per game directory in Java; here they use the existing
  `/data/user/0/org.levimc.launcher/files/baritone_waypoints.txt` file.

## 8. Verification checklist

1. Each header: `g++ -std=c++20 -fsyntax-only -I src -I src2 src2/<header>`.
2. Unity: include `bt_baritone.hpp` from one translation unit (no ODR clashes --
   every function is `inline` or a member).
3. Offline smoke test: instantiate `BaritoneController`, run
   `help`, `set allowBreak false`, `goal 10 20 30`, `path`, `proc`, `pause`,
   `resume`, `wp save home`, `sel pos1`, `tunnel`, `axis`, then `cancel`.
4. In game: `#goto 0 64 0`, confirm the executor keeps full speed through
   intermediate nodes and stops with zero velocity within 0.5 blocks of the
   final node; `#mine diamond_ore`, `#farm`, `#follow players`, `#build <file>`.
