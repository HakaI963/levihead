"""Command dispatcher shared by the TUI, the agent socket and single-shot CLI."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

from .engine import Engine
from .levipack import LevipackManager, is_compatible
from .mods import ModRuntime
from .protocol import CommandError, Request
from .render import Renderer

HELP = {
    "help": "list commands",
    "status": "world, player and control state",
    "ping": "liveness check",
    "world create": "create a world: name=demo seed=0 flat=true",
    "world list": "list saved worlds",
    "world open": "open a saved world: name",
    "world save": "save the current world",
    "world delete": "delete a saved world: name",
    "world info": "details of the current world",
    "player move": "move: direction seconds sprint=true|false",
    "player jump": "jump",
    "player look": "set view: yaw pitch (radians)",
    "player teleport": "teleport: x y z",
    "player place": "place a block: [block] [x y z]",
    "player break": "break the targeted block: [x y z]",
    "player give": "add to inventory: block count",
    "player inventory": "show inventory and held block",
    "player select": "hold a block: name",
    "view render": "render the view as ANSI art",
    "view size": "set TUI render size: width height",
    "screenshot": "capture a PNG screenshot: [path]",
    "mod list": "list installed/loaded mods",
    "mod install": "install a .levipack: path force=true",
    "mod validate": "validate a .levipack without installing: path",
    "mod enable": "enable a mod: id",
    "mod disable": "disable a mod: id",
    "mod load": "load a headless mod: id",
    "mod unload": "unload a mod: id",
    "mod info": "mod details: id",
    "mod call": "call a mod command: id command [args...]",
    "mod scan": "rescan mods directory",
    "tick": "advance simulation: [steps]",
    "keys": "set or clear held keys: set forward true | clear",
    "chat": "send a chat message",
    "events": "recent game log",
    "recon": "reverse-engineering report of the supplied binaries",
    "quit": "stop the agent server",
}


class Shell:
    def __init__(self, root: Path, minecraft_version: str = "1.26.66.1") -> None:
        self.root = Path(root)
        self.root.mkdir(parents=True, exist_ok=True)
        self.engine = Engine(self.root)
        self.manager = LevipackManager(self.root, minecraft_version)
        self.renderer = Renderer(self.engine)
        self.mods = ModRuntime(self.engine, self.manager)
        self.stopping = False

    # -- helpers ----------------------------------------------------------
    @staticmethod
    def _need(args: list[str], n: int, usage: str) -> None:
        if len(args) < n:
            raise CommandError(f"usage: {usage}")

    def _num(self, value: Any, name: str = "number") -> float:
        try:
            return float(value)
        except (TypeError, ValueError) as exc:
            raise CommandError(f"{name} must be a number, got {value!r}") from exc

    # -- dispatch ---------------------------------------------------------
    def execute(self, req: Request) -> Any:
        cmd = req.cmd.strip().lower()
        args = list(req.positional)
        a = dict(req.args)

        if cmd in ("help", "?"):
            return {"commands": HELP}

        if cmd in ("ping",):
            return {"pong": True, "version": "levihead 1.0.0"}

        if cmd == "status":
            return self.engine.status()

        if cmd == "quit":
            self.stopping = True
            return {"stopping": True}

        if cmd.startswith("world "):
            return self._world(cmd[6:], args, a)

        if cmd.startswith("player "):
            return self._player(cmd[7:], args, a)

        if cmd == "view render":
            return {"ansi": self.renderer.ansi()}
        if cmd == "view size":
            self._need(args, 2, "view size width height")
            self.renderer.width = max(16, int(self._num(args[0], "width")))
            self.renderer.height = max(8, int(self._num(args[1], "height")))
            return {"width": self.renderer.width, "height": self.renderer.height}

        if cmd == "screenshot":
            path = a.get("path") or (args[0] if args else None)
            path = path or str(self.root / "out" /
                               f"screenshot-{self.engine.ticks:06d}.png")
            return self.renderer.screenshot(path)

        if cmd.startswith("mod "):
            return self._mod(cmd[4:], args, a)

        if cmd == "tick":
            steps = int(a.get("steps", args[0] if args else 1))
            return self.engine.tick(steps)

        if cmd == "keys":
            if not args or args[0] == "clear":
                self.engine.keys.clear()
                return {"keys": {}}
            if args[0] == "set" and len(args) >= 3:
                self.engine.set_key(args[1], str(args[2]).lower() in
                                    ("true", "1", "yes", "on", "down"))
                return {"keys": {k: v for k, v in self.engine.keys.items() if v}}
            raise CommandError("usage: keys set <name> <true|false> | keys clear")

        if cmd == "chat":
            return self.engine.chat(" ".join(args) or str(a.get("message", "")))

        if cmd == "events":
            n = int(a.get("n", len(self.engine.events)))
            return {"events": self.engine.events[-n:]}

        if cmd == "recon":
            from .recon import recon
            return recon(Path(a.get("lib") or "/emulated/libminecraftpe-1.26.66.so"),
                         Path(a.get("apk") or "/emulated/minecraft-26-66.apk"),
                         self.root / "out")

        # Mod-provided commands are directly callable too.
        if cmd in self.engine.mod_shell_commands:
            fn = self.engine.mod_shell_commands[cmd]
            result = fn(None, *args)
            return {"mod_command": cmd, "result": result}

        # Chat-style aliases.
        if cmd.startswith("/"):
            return self.engine.chat(req.raw)

        raise CommandError(f"unknown command {cmd!r}; use 'help'")

    # -- groups -----------------------------------------------------------
    def _world(self, sub: str, args: list[str], a: dict[str, Any]) -> Any:
        e = self.engine
        if sub == "create":
            name = a.get("name") or (args[0] if args else None)
            self._need([name] if name else [], 1, "world create name=demo seed=0 flat=true")
            return e.create_world(str(name), int(a.get("seed", 0)),
                                  bool(a.get("flat", False)),
                                  str(a.get("dimension", "overworld")))
        if sub == "list":
            return {"worlds": e.list_worlds(), "open": (e.world.name if e.world else None)}
        if sub == "open":
            name = a.get("name") or (args[0] if args else None)
            self._need([name] if name else [], 1, "world open name")
            return e.open_world(str(name))
        if sub == "save":
            return e.save_world()
        if sub == "delete":
            name = a.get("name") or (args[0] if args else None)
            self._need([name] if name else [], 1, "world delete name")
            return {"deleted": e.delete_world(str(name))}
        if sub == "info":
            return e.require_world().info()
        raise CommandError(f"unknown world subcommand {sub!r}")

    def _player(self, sub: str, args: list[str], a: dict[str, Any]) -> Any:
        e = self.engine
        if sub == "move":
            direction = a.get("direction") or (args[0] if args else "forward")
            seconds = a.get("seconds", args[1] if len(args) > 1 else 0.5)
            return e.move_for(str(direction), self._num(seconds, "seconds"),
                              bool(a.get("sprint", False)))
        if sub == "jump":
            return e.jump()
        if sub == "look":
            if "yaw" in a or "pitch" in a:
                return e.look(a.get("yaw"), a.get("pitch"))
            self._need(args, 2, "player look yaw pitch")
            return e.look_degrees(self._num(args[0], "yaw"), self._num(args[1], "pitch"))
        if sub == "teleport":
            if "x" in a:
                return e.teleport(self._num(a.get("x")), self._num(a.get("y")),
                                  self._num(a.get("z")))
            self._need(args, 3, "player teleport x y z")
            return e.teleport(*(self._num(v) for v in args[:3]))
        if sub == "place":
            block = a.get("block") or (args[0] if args else None)
            pos = None
            if len(args) >= 4:
                pos = [int(self._num(v)) for v in args[1:4]]
            return e.place(block, pos)
        if sub == "break":
            pos = None
            if len(args) >= 3:
                pos = [int(self._num(v)) for v in args[:3]]
            return e.break_block(pos)
        if sub == "give":
            block = a.get("block") or (args[0] if args else None)
            count = a.get("count", args[1] if len(args) > 1 else 1)
            self._need([block] if block else [], 1, "player give block count")
            return e.give(str(block), int(self._num(count, "count")))
        if sub == "inventory":
            return {"inventory": e.player.inventory, "selected": e.player.selected}
        if sub == "select":
            block = a.get("block") or (args[0] if args else None)
            self._need([block] if block else [], 1, "player select block")
            return e.select(str(block))
        raise CommandError(f"unknown player subcommand {sub!r}")

    def _mod(self, sub: str, args: list[str], a: dict[str, Any]) -> Any:
        m = self.manager
        if sub == "list":
            return {"mods": self.mods.list(), "minecraft_version": m.minecraft_version}
        if sub == "scan":
            return {"mods": [x.info() for x in m.scan()]}
        if sub == "validate":
            path = a.get("path") or (args[0] if args else None)
            self._need([path] if path else [], 1, "mod validate path")
            return m.validate(Path(str(path)))
        if sub == "install":
            path = a.get("path") or (args[0] if args else None)
            self._need([path] if path else [], 1, "mod install path force=true")
            return m.install(Path(str(path)), bool(a.get("force", False)))
        if sub == "enable":
            self._need(args, 1, "mod enable id")
            result = m.set_enabled(args[0], True)
            if args[0] in self.mods.loaded:
                self.mods.enable(args[0])
            return result
        if sub == "disable":
            self._need(args, 1, "mod disable id")
            result = m.set_enabled(args[0], False)
            if args[0] in self.mods.loaded:
                self.mods.disable(args[0])
            return result
        if sub == "load":
            self._need(args, 1, "mod load id")
            return self.mods.load(args[0])
        if sub == "unload":
            self._need(args, 1, "mod unload id")
            return {"unloaded": self.mods.unload(args[0])}
        if sub == "info":
            self._need(args, 1, "mod info id")
            mod = m.get(args[0])
            return {**mod.info(),
                    "compatible": is_compatible(mod.manifest, m.minecraft_version),
                    "cache": m.load_status()}
        if sub == "call":
            self._need(args, 2, "mod call id command [args...]")
            return self.mods.call(args[0], args[1], args[2:])
        raise CommandError(f"unknown mod subcommand {sub!r}")
