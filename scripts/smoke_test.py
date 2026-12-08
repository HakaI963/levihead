#!/usr/bin/env python3
"""Smoke-test the LeviHead MCP server without an AI client.

Run on the device host:
    python3 scripts/smoke_test.py
"""

from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SERVER = ROOT / "levihead" / "mcp_server.py"


def send(proc, obj):
    proc.stdin.write((json.dumps(obj) + "\n").encode())
    proc.stdin.flush()


def recv(proc):
    line = proc.stdout.readline()
    if not line:
        raise RuntimeError("MCP server closed stdout")
    return json.loads(line)


def call(proc, name, args=None, mid=10):
    send(proc, {"jsonrpc": "2.0", "id": mid, "method": "tools/call",
                "params": {"name": name, "arguments": args or {}}})
    while True:
        msg = recv(proc)
        if msg.get("id") == mid:
            return msg


def main() -> int:
    proc = subprocess.Popen([sys.executable, str(SERVER)],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE)
    try:
        send(proc, {"jsonrpc": "2.0", "id": 1, "method": "initialize",
                    "params": {"protocolVersion": "2024-11-05",
                               "capabilities": {},
                               "clientInfo": {"name": "smoke", "version": "1"}}})
        init = recv(proc)
        print("initialize:", init["result"]["serverInfo"])
        send(proc, {"jsonrpc": "2.0", "method": "notifications/initialized"})
        send(proc, {"jsonrpc": "2.0", "id": 2, "method": "tools/list",
                    "params": {}})
        tools = recv(proc)["result"]["tools"]
        print("tools:", len(tools))
        required = {"levihead_status", "levihead_doctor", "levihead_fix",
                    "levihead_world_list", "levihead_world_enter",
                    "levihead_app_start", "levihead_game_exit",
                    "levihead_frame", "levihead_screenshot",
                    "levihead_mods_list", "levihead_mods_enforce",
                    "levihead_mod_add", "levihead_mod_enable",
                    "levihead_mod_disable", "levihead_mod_uninstall",
                    "levihead_mod_restore", "levihead_root", "levihead_logs"}
        names = {t["name"] for t in tools}
        missing = required - names
        if missing:
            raise SystemExit(f"missing tools: {sorted(missing)}")
        # The clean surface must not regrow gameplay/forge tools.
        forbidden = names & {
            "levihead_slash", "levihead_give", "levihead_tp",
            "levihead_gamemode", "levihead_time", "levihead_weather",
            "levihead_attack", "levihead_jump", "levihead_look",
            "levihead_place", "levihead_pick", "levihead_inventory",
            "levihead_move", "levihead_native", "levihead_native_state",
            "levihead_mod_install", "levihead_mod_pack",
        }
        if forbidden or any(n.startswith("forge_") for n in names):
            raise SystemExit(f"unexpected tools present: {sorted(forbidden)}")
        for name in ("levihead_status", "levihead_doctor", "levihead_frame"):
            msg = call(proc, name, {}, mid=hash(name) & 0xffff)
            result = msg.get("result", {})
            text = (result.get("content") or [{}])[0].get("text", "")
            print(name, "isError=", result.get("isError"), text[:160].replace("\n", " "))
        print("SMOKE OK")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except Exception:
            proc.kill()


if __name__ == "__main__":
    raise SystemExit(main())
