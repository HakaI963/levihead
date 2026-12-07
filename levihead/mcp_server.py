#!/usr/bin/env python3
"""LeviHead MCP server (stdio JSON-RPC 2.0).

This is the single agent-facing app surface for the headless Minecraft
controller.  It intentionally exposes narrow, strongly typed tools instead of
free-form shell strings, so an agent cannot invent command formats.

Run directly:
    python3 /home/flux/levihead/levihead/mcp_server.py

or through the unified CLI:
    python3 /home/flux/levihead/levihead.py --mode mcp
"""

from __future__ import annotations

import json
import sys
import traceback
from pathlib import Path
from typing import Any, Callable

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from levihead.launcher import LauncherShell  # noqa: E402
from levihead.protocol import CommandError  # noqa: E402

SERVER_NAME = "levihead"
SERVER_VERSION = "1.0.0"
DEFAULT_PROTOCOL = "2024-11-05"

HELP_TEXT = """LeviHead controls the REAL Minecraft Bedrock 1.26.66.1 running on a
hidden virtual display through LeviLauncher. It can list/enter worlds, view the
live frame, run chat commands, inspect logs, and repair the display/mod state.

Key facts:
- The host is rooted. Use levihead_root for device commands.
- Live logs: levihead_logs (logcat). Native hook log:
  /data/user/0/org.levimc.launcher/files/levicontrol-v33.txt
- World entry uses a cold-start URI handled by Minecraft's own connect parser:
  minecraft://connect/?localWorld=<name>. Use levihead_world_enter; do not tap
  the Play button.
- The native control mod listens on 127.0.0.1:27404. The root display engine
  listens on 127.0.0.1:27402.
- Only LeviControl should be enabled. Use levihead_mods_enforce before launching.
- If anything is broken, call levihead_fix first, then levihead_doctor.
"""


def _text(value: Any) -> str:
    if isinstance(value, str):
        return value
    return json.dumps(value, indent=2, ensure_ascii=False, default=str)


class McpServer:
    def __init__(self) -> None:
        self.shell = LauncherShell(str(ROOT / "data"))
        self.running = True

    # -- tool implementations -------------------------------------------
    def _status(self, a: dict[str, Any]) -> Any:
        return self.shell.status()

    def _doctor(self, a: dict[str, Any]) -> Any:
        return self.shell.doctor()

    def _fix(self, a: dict[str, Any]) -> Any:
        return self.shell.fix(world=a.get("world"), timeout=int(a.get("timeout", 75)),
                              width=a.get("width"), height=a.get("height"))

    def _logs(self, a: dict[str, Any]) -> Any:
        return self.shell.logs(int(a.get("lines", 80)), a.get("grep"))

    def _root(self, a: dict[str, Any]) -> Any:
        return self.shell.device.root(str(a["command"]), int(a.get("timeout", 60)))

    def _world_list(self, a: dict[str, Any]) -> Any:
        return {"worlds": self.shell.world_list()}

    def _world_enter(self, a: dict[str, Any]) -> Any:
        return self.shell.world_load(
            str(a["name"]),
            restart=bool(a.get("restart", True)),
            wait=bool(a.get("wait", True)),
            quarantine=bool(a.get("quarantine", True)),
            timeout=int(a.get("timeout", 75)),
            retries=int(a.get("retries", 3)),
            performance=bool(a.get("performance", True)),
            require_mods=a.get("require_mods"),
        )

    def _screenshot(self, a: dict[str, Any]) -> Any:
        return self.shell.screenshot(a.get("path"), fresh=bool(a.get("fresh", False)))

    def _frame(self, a: dict[str, Any]) -> Any:
        return self.shell.latest_frame(a.get("path"))

    def _mods_list(self, a: dict[str, Any]) -> Any:
        return {"mods": self.shell.mod_list(),
                "quarantined": self.shell.disabled_mods()}

    def _mods_enforce(self, a: dict[str, Any]) -> Any:
        only = a.get("only")
        if isinstance(only, str):
            only = [x.strip() for x in only.split(",") if x.strip()]
        return self.shell.enforce_mods(only, bool(a.get("quarantine", True)))

    def _mod_install(self, a: dict[str, Any]) -> Any:
        return self.shell.mod_install(str(a["path"]),
                                      bool(a.get("force", False)),
                                      a.get("enable"))



    def _mod_add(self, a: dict[str, Any]) -> Any:
        return self.shell.mod_add(str(a["path"]),
                                  bool(a.get("enable", True)),
                                  bool(a.get("force", True)))

    def _mod_pack(self, a: dict[str, Any]) -> Any:
        return self.shell.mod_pack(
            str(a["source"]), a.get("name"), str(a.get("version", "1.0.0")),
            a.get("entry"), a.get("out"))



    def _mod_enable(self, a: dict[str, Any]) -> Any:
        return self.shell.mod_enable(str(a["id"]), bool(a.get("enabled", True)))

    def _mod_disable(self, a: dict[str, Any]) -> Any:
        return self.shell.mod_enable(str(a["id"]), False)

    def _mod_uninstall(self, a: dict[str, Any]) -> Any:
        return {"uninstalled": self.shell.mod_uninstall(str(a["id"]))}

    def _mod_restore(self, a: dict[str, Any]) -> Any:
        return self.shell.restore_mod(str(a["id"]),
                                      bool(a.get("enable", True)))

    def _native(self, a: dict[str, Any]) -> Any:
        return {"response": self.shell.native(str(a["command"]))}

    def _native_state(self, a: dict[str, Any]) -> Any:
        return self.shell.native_state()

    def _slash(self, a: dict[str, Any]) -> Any:
        return self.shell.control("slash", command=str(a["command"]))

    def _give(self, a: dict[str, Any]) -> Any:
        return self.shell.control(
            "slash", command=f"give @s {a['item']} {int(a.get('count', 1))}")

    def _tp(self, a: dict[str, Any]) -> Any:
        return self.shell.control(
            "slash", command=f"tp @s {a['x']} {a['y']} {a['z']}")

    def _gamemode(self, a: dict[str, Any]) -> Any:
        return self.shell.control("slash", command=f"gamemode {a['mode']}")

    def _time(self, a: dict[str, Any]) -> Any:
        return self.shell.control("slash", command=f"time set {a.get('value', 'day')}")

    def _weather(self, a: dict[str, Any]) -> Any:
        return self.shell.control(
            "slash", command=f"weather {a.get('value', 'clear')}")

    def _engine(self, action: str) -> Callable[[dict[str, Any]], Any]:
        def run(a: dict[str, Any]) -> Any:
            payload = {k: v for k, v in a.items() if v is not None}
            return self.shell.control(action, **payload)
        return run

    def _inventory(self, a: dict[str, Any]) -> Any:
        try:
            return {"path": "native", "response": self.shell.native("openinv")}
        except CommandError as exc:
            return {"ok": False, "error": str(exc),
                    "hint": "native LocalPlayer slot 196 not captured yet; "
                            "use levihead_doctor"}

    def _move(self, a: dict[str, Any]) -> Any:
        return {"ok": False,
                "error": "native movement slot is not mapped yet",
                "hint": "use levihead_tp or levihead_look for now; "
                        "attack/jump are available"}

    def _app_start(self, a: dict[str, Any]) -> Any:
        self.shell.enforce_mods(quarantine=True)
        return self.shell.launch(a.get("world"))

    def _game_exit(self, a: dict[str, Any]) -> Any:
        return self.shell.device.root("am force-stop org.levimc.launcher")

    # -- tool catalog ----------------------------------------------------
    def tools(self) -> list[dict[str, Any]]:
        def tool(name: str, desc: str, props: dict[str, Any] | None = None,
                 required: list[str] | None = None) -> dict[str, Any]:
            schema: dict[str, Any] = {"type": "object", "properties": props or {}}
            if required:
                schema["required"] = required
            return {"name": name, "description": desc, "inputSchema": schema}

        s = {"type": "string"}
        i = {"type": "integer"}
        b = {"type": "boolean"}
        return [
            tool("levihead_status", "Current device/game/display/mods/native state."),
            tool("levihead_doctor", "Check root, display, ports, mods, frame, and list issues."),
            tool("levihead_fix", "Quarantine extra mods, repair display/engine and cold-start a world. "
                 "Optional width/height resize the virtual display (e.g. 2400x1080 for 20:9 phones).",
                 {"world": s, "timeout": i, "width": i, "height": i}),
            tool("levihead_logs", "Live logcat plus the native LeviControl hook log, optionally filtered by a regex.",
                 {"lines": i, "grep": s}),
            tool("levihead_root", "Run a command as root on the Android device.",
                 {"command": s, "timeout": i}, ["command"]),
            tool("levihead_world_list", "List real Minecraft worlds with id/name/modified."),
            tool("levihead_world_enter",
                 "Cold-start the real game into a world using Minecraft's localWorld URI. "
                 "This is the reliable world-entry path; wait=true returns once HUD ticks.",
                 {"name": s, "restart": b, "wait": b, "quarantine": b,
                  "timeout": i, "retries": i, "performance": b,
                  "require_mods": {"type": "array", "items": s}}, ["name"]),
            tool("levihead_screenshot", "Take an app-side screenshot from the live frame pipeline; works while the game is in the background. No Android screencap.",
                 {"path": s, "fresh": b}),
            tool("levihead_frame", "Copy the engine's current app-side frame (background-safe, no Android screencap).",
                 {"path": s}),
            tool("levihead_mods_list", "List installed mods, enabled flags, and quarantined mods."),
            tool("levihead_mods_enforce",
                 "Apply the enabled-mod policy. With no 'only', preserve explicitly "
                 "enabled mods and always keep LeviControl; with 'only', reset to exactly that set.",
                 {"only": {"type": "array", "items": s}, "quarantine": b}),
            tool("levihead_mod_install", "Install a .levipack; disabled unless enable=true.",
                 {"path": s, "force": b, "enable": b}, ["path"]),
            tool("levihead_mod_enable", "Enable an installed mod by its root directory id.",
                 {"id": s, "enabled": b}, ["id"]),
            tool("levihead_mod_disable", "Disable an installed mod by its root directory id.",
                 {"id": s}, ["id"]),
            tool("levihead_mod_uninstall", "Remove an installed mod by its root directory name.",
                 {"id": s}, ["id"]),
            tool("levihead_mod_restore", "Restore a quarantined mod and optionally enable it.",
                 {"id": s, "enable": b}, ["id"]),
            tool("levihead_mod_add",
                 "Direct mod add from any host/device/root path, a directory, or an http(s) URL. "
                 "Enabled by default; set enable=false to stage it disabled.",
                 {"path": s, "enable": b, "force": b}, ["path"]),
            tool("levihead_mod_pack",
                 "Build a .levipack (preload-native) from a source directory. "
                 "Source must contain the entry .so; manifest.json is optional.",
                 {"source": s, "name": s, "version": s, "entry": s, "out": s},
                 ["source"]),
            tool("levihead_native", "Raw LeviControl mod command (state/openinv/hud N/ci N/lp N).",
                 {"command": s}, ["command"]),
            tool("levihead_native_state", "Parsed LeviControl state (hud, scr, ci, lp, gm)."),
            tool("levihead_slash", "Run a Minecraft slash command (without the leading /).",
                 {"command": s}, ["command"]),
            tool("levihead_give", "Give an item to the player.",
                 {"item": s, "count": i}, ["item"]),
            tool("levihead_tp", "Teleport the player to absolute coordinates.",
                 {"x": {"type": "number"}, "y": {"type": "number"},
                  "z": {"type": "number"}}, ["x", "y", "z"]),
            tool("levihead_gamemode", "Set game mode (survival/creative/spectator).",
                 {"mode": s}, ["mode"]),
            tool("levihead_time", "Set world time (day/noon/night/midnight or ticks).",
                 {"value": s}),
            tool("levihead_weather", "Set weather (clear/rain/thunder).", {"value": s}),
            tool("levihead_attack", "Attack with the held item (verified frame effect)."),
            tool("levihead_jump", "Jump (verified frame effect)."),
            tool("levihead_look", "Turn the camera by dx pixels (verified frame effect).",
                 {"dx": i}),
            tool("levihead_place", "Place/use the held item (experimental)."),
            tool("levihead_pick", "Pick block (experimental)."),
            tool("levihead_inventory", "Open the inventory through the native mod if its "
                 "LocalPlayer pointer is captured."),
            tool("levihead_move", "Move the player (not yet mapped; returns an explicit error).",
                 {"direction": s, "seconds": {"type": "number"}, "sprint": b}),
            tool("levihead_app_start", "Ensure display and simply launch the game/launcher.",
                 {"world": s}),
            tool("levihead_game_exit", "Force-stop the Minecraft process."),
        ]

    def dispatch(self, name: str, args: dict[str, Any]) -> Any:
        table: dict[str, Callable[[dict[str, Any]], Any]] = {
            "levihead_status": self._status,
            "levihead_doctor": self._doctor,
            "levihead_fix": self._fix,
            "levihead_logs": self._logs,
            "levihead_root": self._root,
            "levihead_world_list": self._world_list,
            "levihead_world_enter": self._world_enter,
            "levihead_screenshot": self._screenshot,
            "levihead_frame": self._frame,
            "levihead_mods_list": self._mods_list,
            "levihead_mods_enforce": self._mods_enforce,
            "levihead_mod_install": self._mod_install,
            "levihead_mod_add": self._mod_add,
            "levihead_mod_enable": self._mod_enable,
            "levihead_mod_disable": self._mod_disable,
            "levihead_mod_uninstall": self._mod_uninstall,
            "levihead_mod_restore": self._mod_restore,
            "levihead_mod_pack": self._mod_pack,
            "levihead_native": self._native,
            "levihead_native_state": self._native_state,
            "levihead_slash": self._slash,
            "levihead_give": self._give,
            "levihead_tp": self._tp,
            "levihead_gamemode": self._gamemode,
            "levihead_time": self._time,
            "levihead_weather": self._weather,
            "levihead_attack": self._engine("attack"),
            "levihead_jump": self._engine("jump"),
            "levihead_look": self._engine("look"),
            "levihead_place": self._engine("place"),
            "levihead_pick": self._engine("pick"),
            "levihead_inventory": self._inventory,
            "levihead_move": self._move,
            "levihead_app_start": self._app_start,
            "levihead_game_exit": self._game_exit,
        }
        if name not in table:
            raise CommandError(f"unknown tool {name!r}")
        return table[name](args or {})

    # -- JSON-RPC --------------------------------------------------------
    def handle(self, msg: dict[str, Any]) -> dict[str, Any] | None:
        method = msg.get("method")
        mid = msg.get("id")
        params = msg.get("params") or {}
        if method == "initialize":
            return {"jsonrpc": "2.0", "id": mid, "result": {
                "protocolVersion": params.get("protocolVersion", DEFAULT_PROTOCOL),
                "capabilities": {"tools": {"listChanged": False},
                                 "resources": {"subscribe": False,
                                               "listChanged": False},
                                 "prompts": {"listChanged": False}},
                "serverInfo": {"name": SERVER_NAME, "version": SERVER_VERSION},
                "instructions": HELP_TEXT,
            }}
        if method in ("notifications/initialized", "notifications/cancelled",
                      "notifications/roots/list_changed"):
            return None
        if method == "ping":
            return {"jsonrpc": "2.0", "id": mid, "result": {}}
        if method == "tools/list":
            return {"jsonrpc": "2.0", "id": mid,
                    "result": {"tools": self.tools()}}
        if method == "tools/call":
            name = params.get("name")
            args = params.get("arguments") or {}
            try:
                result = self.dispatch(str(name), args)
                return {"jsonrpc": "2.0", "id": mid, "result": {
                    "content": [{"type": "text", "text": _text(result)}],
                    "isError": False,
                }}
            except Exception as exc:
                detail = str(exc)
                if not isinstance(exc, CommandError):
                    detail = f"{type(exc).__name__}: {exc}"
                return {"jsonrpc": "2.0", "id": mid, "result": {
                    "content": [{"type": "text", "text": "ERROR: " + detail}],
                    "isError": True,
                }}
        if method == "resources/list":
            return {"jsonrpc": "2.0", "id": mid, "result": {"resources": [
                {"uri": "levihead://commands", "name": "LeviHead command reference",
                 "description": "Exact MCP tools and usage rules.",
                 "mimeType": "text/markdown"},
                {"uri": "levihead://status", "name": "LeviHead live status",
                 "description": "Current device/game state.",
                 "mimeType": "application/json"},
            ]}}
        if method == "resources/read":
            uri = params.get("uri")
            if uri == "levihead://commands":
                text = HELP_TEXT
            elif uri == "levihead://status":
                text = _text(self.shell.status())
            else:
                raise CommandError(f"unknown resource {uri!r}")
            return {"jsonrpc": "2.0", "id": mid, "result": {"contents": [
                {"uri": uri, "mimeType": "text/plain", "text": text}]}}
        if method == "prompts/list":
            return {"jsonrpc": "2.0", "id": mid, "result": {"prompts": []}}
        if method == "logging/setLevel":
            return {"jsonrpc": "2.0", "id": mid, "result": {}}
        if method == "shutdown":
            self.running = False
            return {"jsonrpc": "2.0", "id": mid, "result": {}}
        if method == "exit":
            self.running = False
            return None
        return {"jsonrpc": "2.0", "id": mid,
                "error": {"code": -32601,
                          "message": f"method not found: {method}"}}


def _read_message(stream: Any) -> dict[str, Any] | None:
    line = stream.readline()
    if not line:
        return None
    text = line.decode("utf-8", errors="replace").strip() if isinstance(line, bytes) else line.strip()
    if not text:
        return None
    if text.lower().startswith("content-length:"):
        length = int(text.split(":", 1)[1].strip())
        while True:
            header = stream.readline()
            if not header or not header.strip():
                break
        body = stream.read(length)
        return json.loads(body.decode("utf-8", errors="replace"))
    return json.loads(text)


def _write_message(out: Any, msg: dict[str, Any]) -> None:
    data = json.dumps(msg, ensure_ascii=False, separators=(",", ":")) + "\n"
    out.write(data.encode("utf-8") if hasattr(out, "buffer") is False else data)
    out.flush()


def main() -> int:
    server = McpServer()
    stdin = getattr(sys.stdin, "buffer", sys.stdin)
    stdout = getattr(sys.stdout, "buffer", sys.stdout)
    while server.running:
        try:
            msg = _read_message(stdin)
        except Exception:
            traceback.print_exc(file=sys.stderr)
            break
        if msg is None:
            break
        try:
            response = server.handle(msg)
        except Exception as exc:
            response = {"jsonrpc": "2.0", "id": msg.get("id"),
                        "error": {"code": -32603,
                                  "message": f"{type(exc).__name__}: {exc}"}}
        if response is not None:
            data = (json.dumps(response, ensure_ascii=False,
                               separators=(",", ":")) + "\n").encode("utf-8")
            stdout.write(data)
            stdout.flush()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
