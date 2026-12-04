"""Headless mod runtime.

A pack's ``headless_entry`` Python file is loaded with the same lifecycle names
as the native ``PLGetModRegistration`` callbacks (load / enable / disable /
unload).  Mods receive a small API object; they can add tick hooks, mutate the
world and register agent-visible commands, so mod effects are testable in the
headless engine without a device.
"""

from __future__ import annotations

import importlib.util
import sys
import uuid
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable

from .engine import Engine
from .levipack import InstalledMod, LevipackManager
from .protocol import CommandError


@dataclass
class ModAPI:
    engine: Engine
    mod: InstalledMod
    _commands: dict[str, Callable[..., Any]] = field(default_factory=dict)
    _hooks: list[tuple[str, Callable[..., Any]]] = field(default_factory=list)

    @property
    def name(self) -> str:
        return self.mod.manifest.name

    def log(self, message: str) -> None:
        self.engine.log(f"[{self.mod.id}] {message}")

    def register_command(self, name: str, fn: Callable[..., Any]) -> None:
        key = name.strip().lstrip("/")
        if not key:
            raise ValueError("command name cannot be empty")
        self._commands[key] = fn
        self.engine.mod_shell_commands[key] = fn

    def add_hook(self, name: str, fn: Callable[..., Any]) -> None:
        self.engine.add_hook(name, fn)
        self._hooks.append((name, fn))

    def data_dir(self) -> Path:
        d = self.mod.root / "data"
        d.mkdir(exist_ok=True)
        return d

    def config_dir(self) -> Path:
        d = self.mod.root / "config"
        d.mkdir(exist_ok=True)
        return d

    def cleanup(self) -> None:
        for name, fn in self._hooks:
            self.engine.remove_hook(name, fn)
        for key in self._commands:
            self.engine.mod_shell_commands.pop(key, None)
        self._hooks.clear()
        self._commands.clear()


@dataclass
class LoadedMod:
    mod: InstalledMod
    api: ModAPI
    module: Any
    enabled: bool = True

    def info(self) -> dict[str, Any]:
        return {**self.mod.info(), "runtime": "headless",
                "enabled": self.enabled,
                "commands": sorted(self.api._commands)}


class ModRuntime:
    def __init__(self, engine: Engine, manager: LevipackManager) -> None:
        self.engine = engine
        self.manager = manager
        self.loaded: dict[str, LoadedMod] = {}

    def _module(self, mod: InstalledMod) -> Any:
        if not mod.manifest.headless_entry:
            raise CommandError(
                f"mod {mod.id} has no headless_entry (native-only pack; "
                f"deploy the .levipack to a device to load its .so)")
        path = mod.root / mod.manifest.headless_entry
        if not path.is_file():
            raise CommandError(f"headless entry missing: {path}")
        name = f"levihead_mod_{mod.id}_{uuid.uuid4().hex[:8]}"
        spec = importlib.util.spec_from_file_location(name, path)
        if spec is None or spec.loader is None:
            raise CommandError(f"cannot import {path}")
        module = importlib.util.module_from_spec(spec)
        sys.modules[name] = module
        spec.loader.exec_module(module)
        return module

    def _call(self, module: Any, name: str, api: ModAPI) -> bool:
        fn = getattr(module, name, None)
        if fn is None:
            return True
        result = fn(api)
        if result is False:
            raise CommandError(f"mod {name}() returned false")
        return True

    def load(self, mod_id: str) -> dict[str, Any]:
        mod = self.manager.get(mod_id)
        if mod.id in self.loaded:
            raise CommandError(f"mod {mod.id} is already loaded")
        module = self._module(mod)
        api = ModAPI(self.engine, mod)
        self._call(module, "on_load", api)
        loaded = LoadedMod(mod, api, module,
                           enabled=mod.enabled and
                           is_enabled(self.manager, mod_id))
        self.loaded[mod.id] = loaded
        if loaded.enabled:
            self._call(module, "on_enable", api)
        self.engine.log(f"loaded mod {mod.id} ({mod.manifest.name})")
        return loaded.info()

    def enable(self, mod_id: str) -> dict[str, Any]:
        entry = self.loaded.get(mod_id)
        if entry is None:
            return self.load(mod_id)
        if not entry.enabled:
            self._call(entry.module, "on_enable", entry.api)
            entry.enabled = True
        return entry.info()

    def disable(self, mod_id: str) -> dict[str, Any]:
        entry = self.loaded.get(mod_id)
        if entry is None:
            raise CommandError(f"mod {mod_id} is not loaded")
        if entry.enabled:
            self._call(entry.module, "on_disable", entry.api)
            entry.enabled = False
        return entry.info()

    def unload(self, mod_id: str) -> bool:
        entry = self.loaded.pop(mod_id, None)
        if entry is None:
            return False
        if entry.enabled:
            self._call(entry.module, "on_disable", entry.api)
        self._call(entry.module, "on_unload", entry.api)
        entry.api.cleanup()
        self.engine.log(f"unloaded mod {mod_id}")
        return True

    def unload_all(self) -> None:
        for mod_id in list(self.loaded):
            self.unload(mod_id)

    def list(self) -> list[dict[str, Any]]:
        installed = self.manager.scan()
        out = []
        for mod in installed:
            loaded = self.loaded.get(mod.id)
            if loaded:
                info = loaded.info()
                info["enabled"] = is_enabled(self.manager, mod.id)
                out.append(info)
            else:
                out.append({**mod.info(), "runtime": "not-loaded",
                            "enabled": mod.enabled, "commands": []})
        return out

    def call(self, mod_id: str, command: str, args: list[str]) -> dict[str, Any]:
        entry = self.loaded.get(mod_id)
        if entry is None:
            raise CommandError(f"mod {mod_id} is not loaded")
        # Plain shell lines cannot quote a two-word command; accept the longest
        # registered command that is a prefix of the argument list.
        words = [command, *args]
        fn, used = None, 1
        for count in range(min(len(words), 4), 0, -1):
            candidate = " ".join(words[:count])
            if candidate in entry.api._commands:
                fn, used = entry.api._commands[candidate], count
                command = candidate
                break
        if fn is None:
            raise CommandError(f"mod {mod_id} has no command {command!r}; "
                               f"available: {', '.join(sorted(entry.api._commands)) or 'none'}")
        result = fn(entry.api, *words[used:])
        return {"mod": mod_id, "command": command, "result": result}


def is_enabled(manager: LevipackManager, mod_id: str) -> bool:
    for entry in manager.read_config():
        if isinstance(entry, dict) and entry.get("name") == mod_id:
            return bool(entry.get("enabled", True))
    return True
