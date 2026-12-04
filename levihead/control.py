#!/usr/bin/env python3
"""High-level agent control over the headless LeviHead game.

Uses the root engine's TCP control port (27402) and the in-game command
system/touch injection.  No OCR, no UI automation for gameplay.
"""
from __future__ import annotations

import json
import socket
import time
from typing import Any

PORT = 27402


def call(action: str, **kw: Any) -> dict[str, Any]:
    request = {"action": action, **kw}
    with socket.create_connection(("127.0.0.1", PORT), 4) as s:
        s.settimeout(20)
        s.sendall((json.dumps(request) + "\n").encode())
        data = s.recv(8192).decode().strip()
    try:
        return json.loads(data)
    except Exception:
        return {"ok": False, "raw": data}


def slash(command: str) -> dict[str, Any]:
    return call("slash", command=command)


def status() -> dict[str, Any]:
    return call("status")


def play(world: str = "My World") -> dict[str, Any]:
    return call("play", world=world)


def exit_world() -> dict[str, Any]:
    return call("exit")


def enter() -> dict[str, Any]:
    return call("enter")


def inventory() -> dict[str, Any]:
    return call("inventory")


def attack() -> dict[str, Any]:
    return call("attack")


def place() -> dict[str, Any]:
    return call("place")


def pick() -> dict[str, Any]:
    return call("pick")


def scroll(x: int = 960, y: int = 540, delta: int = 200) -> dict[str, Any]:
    return call("scroll", x=x, y=y, delta=delta)


def look(dx: int = 120) -> dict[str, Any]:
    return call("look", dx=dx)


def give(item: str, count: int = 1) -> dict[str, Any]:
    return slash(f"give @s {item} {count}")


def teleport(x: int, y: int, z: int) -> dict[str, Any]:
    return slash(f"tp @s {x} {y} {z}")


def gamemode(mode: str) -> dict[str, Any]:
    return slash(f"gamemode {mode}")


def set_time(value: str = "day") -> dict[str, Any]:
    return slash(f"time set {value}")


def weather(value: str = "clear") -> dict[str, Any]:
    return slash(f"weather {value}")


def cheat(command: str) -> dict[str, Any]:
    return call("cheat", command=command)


def tap(x: int, y: int) -> dict[str, Any]:
    return call("tap", x=x, y=y)


def ui_tap(resource_id: str) -> dict[str, Any]:
    return call("ui_tap", id=resource_id)


def screenshot(path: str) -> dict[str, Any]:
    return call("shot", path=path)


if __name__ == "__main__":
    import sys
    action = sys.argv[1]
    params = [v for v in sys.argv[2:]]
    handler = globals().get(action)
    if handler is None:
        print(json.dumps({"ok": False, "error": f"unknown action {action}"}))
    else:
        if handler is call:
            print(json.dumps(call(params[0])))
        else:
            print(json.dumps(handler(*[int(p) if p.lstrip('-').isdigit() else p
                                       for p in params])))
