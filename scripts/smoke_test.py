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
        required = {"levihead_status", "levihead_doctor", "levihead_world_enter",
                    "levihead_screenshot", "levihead_mods_enforce",
                    "levihead_mod_pack", "levihead_mod_add",
                    "levihead_mod_enable", "levihead_mod_disable",
                    "levihead_mod_uninstall", "levihead_root", "levihead_logs"}
        missing = required - {t["name"] for t in tools}
        if missing:
            raise SystemExit(f"missing tools: {sorted(missing)}")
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
