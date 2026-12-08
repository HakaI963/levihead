#!/usr/bin/env python3
"""levihead — virtual display + MCP for the real Minecraft Bedrock.

Modes
  mcp         stdio MCP server (default) — the agent surface
  doctor      print device/display/mod/frame health as JSON
  world-enter cold-start a world on the virtual display and print JSON
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from levihead.launcher import LauncherShell  # noqa: E402


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mode", choices=("mcp", "doctor", "world-enter"),
                    default="mcp")
    ap.add_argument("--root", default=str(Path.home() / "levihead-data"))
    ap.add_argument("--world", default=None,
                    help="world name for --mode world-enter")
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
    # world-enter
    world = args.world or (shell.world_list()[0]["name"]
                           if shell.world_list() else None)
    if not world:
        print(json.dumps({"ok": False, "error": "no worlds installed"}))
        return 1
    print(json.dumps(shell.world_load(world), indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
