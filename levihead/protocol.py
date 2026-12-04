"""Agent-friendly JSON-lines control protocol.

One request per line on stdin / socket, one response per line on stdout/socket:

    {"id": 7, "cmd": "world create", "args": {"name": "demo", "flat": true}}
    {"id": 7, "ok": true, "data": {...}, "error": null}

Plain shell-style command lines (e.g. ``player move forward 2``) are accepted
on stdin too; they are answered with the same JSON envelope using id=None.
This makes the very same interface usable by an AI agent, by a test harness,
and by the curses TUI's command bar.
"""

from __future__ import annotations

import json
import shlex
from dataclasses import dataclass, field
from typing import Any


class CommandError(Exception):
    """Raised by a command handler for a user/agent-facing error."""


@dataclass
class Request:
    cmd: str
    args: dict[str, Any] = field(default_factory=dict)
    positional: list[str] = field(default_factory=list)
    id: Any = None
    raw: str = ""

    @classmethod
    def parse(cls, line: str) -> "Request":
        line = line.strip()
        if not line:
            raise CommandError("empty request")
        if line.startswith("{"):
            try:
                obj = json.loads(line)
            except json.JSONDecodeError as exc:
                raise CommandError(f"invalid JSON request: {exc}") from exc
            if not isinstance(obj, dict):
                raise CommandError("JSON request must be an object")
            cmd = obj.get("cmd") or obj.get("command")
            if not isinstance(cmd, str):
                raise CommandError("JSON request needs a string 'cmd' field")
            args = obj.get("args") or {}
            if not isinstance(args, dict):
                raise CommandError("'args' must be an object")
            positional = obj.get("argv") or []
            if not isinstance(positional, list):
                positional = []
            return cls(cmd=cmd.strip(), args=args,
                       positional=[str(v) for v in positional],
                       id=obj.get("id"), raw=line)
        parts = shlex.split(line)
        cmd = " ".join(parts[:2])
        # Two-word commands are the norm ("world create", "mod install").
        known2 = {
            "world create", "world open", "world list", "world save",
            "world delete", "world info", "player move", "player look",
            "player teleport", "player place", "player break", "player give",
            "player inventory", "player jump", "player select", "mod install",
            "mod enable", "mod disable", "mod unload", "mod info", "mod list",
            "mod call", "view size", "view mode", "screenshot save",
        }
        prefixes = {"world", "player", "mod", "view"}
        if cmd not in known2 and (not parts or parts[0] not in prefixes):
            cmd = parts[0] if parts else ""
            positional = parts[1:] if parts else []
        else:
            positional = parts[2:]
        # Simple key=value arguments on plain command lines.
        args: dict[str, Any] = {}
        plain: list[str] = []
        for token in positional:
            if "=" in token and not token.startswith("-"):
                key, value = token.split("=", 1)
                args[key] = _coerce(value)
            else:
                plain.append(token)
        return cls(cmd=cmd, args=args, positional=plain, raw=line)


def _coerce(value: str) -> Any:
    low = value.lower()
    if low in ("true", "yes", "on"):
        return True
    if low in ("false", "no", "off"):
        return False
    try:
        return int(value)
    except ValueError:
        pass
    try:
        return float(value)
    except ValueError:
        return value


def response(req_id: Any, ok: bool, data: Any = None, error: str | None = None) -> str:
    obj = {"id": req_id, "ok": bool(ok), "data": data, "error": error}
    return json.dumps(obj, ensure_ascii=False, separators=(",", ":"))


def event(name: str, data: Any = None) -> str:
    """Unsolicited push message (used for logs and game events)."""
    return json.dumps({"event": name, "data": data}, ensure_ascii=False,
                      separators=(",", ":"))
