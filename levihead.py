#!/usr/bin/env python3
"""levihead — LeviLauncher in the terminal.

Install and load any `.levipack`, list/load real Minecraft worlds, launch the
real game through LeviLauncher, inject input and capture screenshots — all from
a TUI or a JSON-lines agent API, with no GUI needed to operate it.

Modes
  agent   JSON-lines on stdin/stdout (default)
  socket  TCP JSON-lines server
  tui     curses terminal UI with a live screenshot
  once    run --cmd commands and print JSON responses
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from levihead.bus import handle_line, serve_stdio, serve_tcp, serve_unix  # noqa: E402
from levihead.launcher import LauncherShell  # noqa: E402


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mode", choices=("agent", "socket", "unix", "tui",
                                       "watch", "once", "mcp", "doctor",
                                       "world-enter", "app"),
                    default="agent")
    ap.add_argument("--root", default=str(Path.home() / "levihead-data"))
    ap.add_argument("--port", type=int, default=27366)
    ap.add_argument("--socket-path", default=None)
    ap.add_argument("--world", default=None,
                    help="world name for --mode world-enter/app")
    ap.add_argument("--cmd", action="append", default=[],
                    help="command to run in 'once' mode (repeatable)")
    ap.add_argument("--size", default=None,
                    help="virtual display size WxH (e.g. 2400x1080 for 20:9); "
                         "applied before the selected mode runs")
    args = ap.parse_args(argv)

    shell = LauncherShell(args.root)
    if args.size:
        try:
            w_s, h_s = args.size.lower().split("x", 1)
            vid = shell.device.ensure_headless_display(int(w_s), int(h_s))
            print(json.dumps({"ok": bool(vid), "display": vid,
                              "size": args.size}))
        except Exception as exc:
            print(json.dumps({"ok": False, "error": f"bad --size: {exc}"}))
            return 1
    if args.mode == "mcp":
        from levihead.mcp_server import main as mcp_main
        return mcp_main()
    if args.mode == "doctor":
        print(json.dumps(shell.doctor(), indent=2))
        return 0
    if args.mode == "world-enter":
        world = args.world or (shell.world_list()[0]["name"]
                              if shell.world_list() else None)
        if not world:
            print(json.dumps({"ok": False, "error": "no worlds installed"}))
            return 1
        print(json.dumps(shell.world_load(world), indent=2))
        return 0
    if args.mode == "app":
        # One entrypoint: ensure the engine/mods, optionally enter a world,
        # then show the live terminal UI.  The same package also serves MCP.
        shell.enforce_mods(quarantine=True)
        if args.world:
            shell.world_load(args.world)
        from levihead.tui import run_tui
        return run_tui(shell)
    if args.mode == "agent":
        return serve_stdio(shell)
    if args.mode == "socket":
        return serve_tcp(shell, port=args.port)
    if args.mode == "unix":
        return serve_unix(shell, args.socket_path or
                          str(Path(args.root) / "levihead.sock"))
    if args.mode == "tui":
        from levihead.tui import run_tui
        return run_tui(shell)
    if args.mode == "watch":
        return shell.watch()
    for command in args.cmd:
        print(handle_line(shell, command))
    if any(c.strip().lower().startswith(("launch", "world load"))
           for c in args.cmd):
        import time
        time.sleep(25)  # let the background task-mover catch the game
    return 0


if __name__ == "__main__":
    sys.exit(main())
