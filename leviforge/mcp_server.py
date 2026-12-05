#!/usr/bin/env python3
"""LeviForge MCP server (stdio JSON-RPC 2.0).

Exposes the permanent native host (TCP 27404), offline preview engine,
exporter, and crash watchdog as exact-schema tools.
"""
from __future__ import annotations

import json
import socket
import subprocess
import sys
from pathlib import Path
from typing import Any

ROOT = Path("/home/flux/levihead")
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from levihead.launcher import LauncherShell  # noqa: E402
from leviforge.preview import convert_java_mod, render_preview, verify_visual  # noqa: E402
from leviforge.export import export_levipack, project_status  # noqa: E402
from leviforge.watchdog import Watchdog  # noqa: E402


def _text(v: Any) -> str:
    return v if isinstance(v, str) else json.dumps(v, indent=2, ensure_ascii=False, default=str)


class ForgeMCP:
    def __init__(self) -> None:
        self.launcher = LauncherShell(str(ROOT / "data"))
        self.watchdog = Watchdog(self.launcher)

    def send(self, command: str, timeout: float = 30.0) -> str:
        with socket.create_connection(("127.0.0.1", 27404), 3) as s:
            s.settimeout(timeout)
            s.sendall((command.rstrip("\n") + "\n").encode())
            data = b""
            while not data.endswith(b"\n"):
                chunk = s.recv(65536)
                if not chunk:
                    break
                data += chunk
        return data.decode(errors="replace").strip()

    def tools(self) -> list[dict[str, Any]]:
        def t(name: str, desc: str, props: dict | None = None,
              req: list[str] | None = None) -> dict[str, Any]:
            schema: dict[str, Any] = {"type": "object", "properties": props or {}}
            if req:
                schema["required"] = req
            return {"name": name, "description": desc, "inputSchema": schema}
        s = {"type": "string"}; i = {"type": "integer"}; b = {"type": "boolean"}
        return [
            t("forge_status", "Native Forge host state (build ID, hooks, ticks, faults)."),
            t("forge_capabilities", "Honest checklist of LeviForge phases/tools implemented."),
            t("forge_cmd", "Run a Minecraft command: {command} without leading slash.", {"command": s}, ["command"]),
            t("forge_move", "Move: {direction,seconds,sprint}.", {"direction": s, "seconds": {"type": "number"}, "sprint": i}),
            t("forge_look", "Turn camera: {dx} pixels.", {"dx": i}),
            t("forge_attack", "Attack with held item."),
            t("forge_place", "Place/use held item."),
            t("forge_break", "Break target block: {ms} hold.", {"ms": i}),
            t("forge_resume", "Resume the game from the pause screen."),
            t("forge_mem_maps", "Readable/writable VM maps."),
            t("forge_mem_read", "Guarded memory read: {address,length}.", {"address": s, "length": i}, ["address", "length"]),
            t("forge_mem_write", "Guarded memory write: {address,hex}.", {"address": s, "hex": s}, ["address", "hex"]),
            t("forge_mem_search", "Live scanner: {value,type,scope}; returns scan_id.", {"value": s, "type": s, "scope": s}, ["value"]),
            t("forge_inspect", "Inspect a Minecraft struct: {name} (e.g. minecraft:chest).", {"name": s}, ["name"]),
            t("forge_faults", "Last crash-guard fault event."),
            t("forge_fault_test", "Deliberate guarded nullptr read; game must survive."),
            t("forge_clear_faults", "Clear faults and quarantine flags."),
            t("forge_js_eval", "Hot JS eval (QuickJS-ng, zero restart): {code}.", {"code": s}, ["code"]),
            t("forge_js_list", "List JS mods/tick callbacks."),
            t("forge_js_unload", "Unload JS tick callback."),
            t("forge_convert_java", "Convert a Java .jar mod to Bedrock project: {jar,out}.", {"jar": s, "out": s}, ["jar", "out"]),
            t("forge_preview", "Render deterministic previews: {model,texture,out}.", {"model": s, "texture": s, "out": s}, ["model", "texture", "out"]),
            t("forge_verify_visual", "Compare ground truth with live screenshot: {block,preview,shot,out}.", {"block": s, "preview": s, "shot": s, "out": s}, ["block", "preview", "shot", "out"]),
            t("forge_project_status", "Check an export project: {project}.", {"project": s}, ["project"]),
            t("forge_export", "Export a verified .levipack: {project,out}.", {"project": s, "out": s}, ["project", "out"]),
            t("forge_watchdog_start", "Start the out-of-process crash watchdog."),
            t("forge_watchdog_status", "Watchdog status."),
            t("forge_watchdog_force", "Force a watchdog restore (test)."),
            t("world_enter", "Cold-start a world: {name,retries?}.", {"name": s, "retries": i}, ["name"]),
        ]

    def dispatch(self, name: str, a: dict[str, Any]) -> Any:
        if name == "forge_capabilities":
            return {"ok": True, "phases": {
                "phase1": {"controls": True, "mem_read_write_scan": True,
                           "inspect_block": "static-RVA + bounded live scan",
                           "crash_guard": True},
                "phase2": {"quickjs_hot_eval": True, "tick_callback": True,
                           "indirect_native_router": False,
                           "ram_asset_splicer": False, "gpu_texture_upload": False},
                "phase3": {"java_converter": True, "software_preview": True,
                           "visual_verify": True},
                "phase4": {"levipack_export": True, "watchdog": True,
                           "mcp": True}}}
        if name == "forge_status":
            return json.loads(self.send("state"))
        if name == "forge_cmd":
            return json.loads(self.send("cmd " + str(a["command"])))
        if name == "forge_move":
            return json.loads(self.send("move {} {} {}".format(
                a.get("direction", "forward"), a.get("seconds", 0.3),
                int(a.get("sprint", 0)))))
        if name == "forge_look":
            return json.loads(self.send("look " + str(a.get("dx", 120))))
        if name == "forge_attack":
            return json.loads(self.send("attack"))
        if name == "forge_place":
            return json.loads(self.send("place"))
        if name == "forge_break":
            return json.loads(self.send("break_block " + str(a.get("ms", 600))))
        if name == "forge_resume":
            return json.loads(self.send("resume"))
        if name == "forge_mem_maps":
            return json.loads(self.send("mem_maps"))
        if name == "forge_mem_read":
            return json.loads(self.send("mem_read {} {}".format(
                a["address"], a["length"])))
        if name == "forge_mem_write":
            return json.loads(self.send("mem_write {} {}".format(
                a["address"], a["hex"])))
        if name == "forge_mem_search":
            return json.loads(self.send("mem_search {} {} {}".format(
                a["type"], a["value"], a.get("scope", "all"))))
        if name == "forge_inspect":
            return json.loads(self.send("inspect_block " + a["name"]))
        if name == "forge_faults":
            return json.loads(self.send("faults"))
        if name == "forge_fault_test":
            return json.loads(self.send("fault_test"))
        if name == "forge_clear_faults":
            return json.loads(self.send("clear_faults"))
        if name == "forge_js_eval":
            return json.loads(self.send("js_eval " + str(a["code"])))
        if name == "forge_js_list":
            return json.loads(self.send("js_list_mods"))
        if name == "forge_js_unload":
            return json.loads(self.send("js_unload_mod"))
        if name == "forge_convert_java":
            return convert_java_mod(a["jar"], a["out"])
        if name == "forge_preview":
            return render_preview(a["model"], a["texture"], a["out"])
        if name == "forge_verify_visual":
            return verify_visual(a["block"], a["preview"], a["shot"], a["out"])
        if name == "forge_project_status":
            return project_status(a["project"])
        if name == "forge_export":
            return export_levipack(a["project"], a["out"])
        if name == "forge_watchdog_start":
            return self.watchdog.start()
        if name == "forge_watchdog_status":
            return self.watchdog.status()
        if name == "forge_watchdog_force":
            return self.watchdog.check_once(force=True)
        if name == "world_enter":
            return self.launcher.world_load(str(a["name"]),
                                            retries=int(a.get("retries", 2)))
        raise KeyError(name)

    def handle(self, msg: dict[str, Any]) -> dict[str, Any] | None:
        method = msg.get("method"); mid = msg.get("id")
        p = msg.get("params") or {}
        if method == "initialize":
            return {"jsonrpc": "2.0", "id": mid, "result": {
                "protocolVersion": p.get("protocolVersion", "2024-11-05"),
                "capabilities": {"tools": {}},
                "serverInfo": {"name": "leviforge", "version": "2.0.0"},
                "instructions": "LeviForge controls real Minecraft Bedrock 1.26.66.1 "
                                "on a hidden display. Use forge_* tools with exact "
                                "schemas. Verify with screenshots and forge_status."}}
        if method in ("notifications/initialized", "notifications/cancelled"):
            return None
        if method == "ping":
            return {"jsonrpc": "2.0", "id": mid, "result": {}}
        if method == "tools/list":
            return {"jsonrpc": "2.0", "id": mid,
                    "result": {"tools": self.tools()}}
        if method == "tools/call":
            try:
                r = self.dispatch(str(p.get("name")), p.get("arguments") or {})
                content = [{"type": "text", "text": _text(r)}]
                err = False
            except Exception as exc:
                content = [{"type": "text", "text": f"ERROR: {type(exc).__name__}: {exc}"}]
                err = True
            return {"jsonrpc": "2.0", "id": mid,
                    "result": {"content": content, "isError": err}}
        return {"jsonrpc": "2.0", "id": mid,
                "error": {"code": -32601, "message": f"method not found: {method}"}}


def main() -> int:
    srv = ForgeMCP()
    inp = getattr(sys.stdin, "buffer", sys.stdin)
    out = getattr(sys.stdout, "buffer", sys.stdout)
    for line in inp:
        try:
            msg = json.loads(line)
            res = srv.handle(msg)
        except Exception as exc:
            res = {"jsonrpc": "2.0", "error": {"code": -32700, "message": str(exc)}}
        if res is not None:
            out.write((json.dumps(res, ensure_ascii=False) + "\n").encode())
            out.flush()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
