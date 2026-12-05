#!/usr/bin/env python3
"""LeviForge watchdog: restores Minecraft after an unrecoverable crash."""
from __future__ import annotations

import json
import socket
import threading
import time
from pathlib import Path
from typing import Any

STATE = Path("/home/flux/levihead/data/leviforge_watchdog.json")
ENGINE = 27402
FORGE = 27404


def _rpc(port: int, payload: str, timeout: float = 3.0) -> str:
    with socket.create_connection(("127.0.0.1", port), timeout) as s:
        s.settimeout(timeout)
        s.sendall((payload + "\n").encode())
        return s.recv(65536).decode(errors="replace").strip()


def port_ok(port: int) -> bool:
    try:
        _rpc(port, '{"action":"status"}' if port == ENGINE else "state", 1.0)
        return True
    except Exception:
        return False


class Watchdog:
    def __init__(self, launcher: Any, world: str = "My World",
                 interval: float = 2.0) -> None:
        self.launcher = launcher
        self.world = world
        self.interval = interval
        self.running = False
        self.thread: threading.Thread | None = None
        self.events: list[dict[str, Any]] = []
        self.restores = 0
        self.last_ok = time.time()

    def status(self) -> dict[str, Any]:
        return {"running": self.running, "world": self.world,
                "restores": self.restores, "events": self.events[-10:],
                "engine": port_ok(ENGINE), "forge": port_ok(FORGE),
                "pid": self.launcher.device.sh("pidof org.levimc.launcher").strip()}

    def _save(self) -> None:
        STATE.parent.mkdir(parents=True, exist_ok=True)
        STATE.write_text(json.dumps(self.status(), indent=2) + "\n")

    def check_once(self, force: bool = False) -> dict[str, Any]:
        pid = self.launcher.device.sh("pidof org.levimc.launcher").strip()
        forge = port_ok(FORGE)
        if pid and forge and not force:
            self.last_ok = time.time()
            self._save()
            return {"ok": True, "restored": False, "pid": pid}
        event = {"time": time.time(), "pid_before": pid,
                 "engine": port_ok(ENGINE), "forge_before": forge,
                 "reason": "forced" if force else "game/forge unavailable"}
        try:
            self.launcher.write_config([{"name": "LeviForge", "enabled": True,
                                         "order": 0}])
            result = self.launcher.world_load(self.world, retries=1, timeout=45)
            event.update({"ok": bool(result.get("ingame")),
                          "display": result.get("display"),
                          "attempt": result.get("attempt"),
                          "pid_after": self.launcher.device.sh(
                              "pidof org.levimc.launcher").strip(),
                          "forge_after": port_ok(FORGE)})
            if event["ok"] and event["forge_after"]:
                self.restores += 1
                self.last_ok = time.time()
        except Exception as exc:
            event.update({"ok": False, "error": f"{type(exc).__name__}: {exc}"})
        self.events.append(event)
        self._save()
        return event

    def _loop(self) -> None:
        while self.running:
            try:
                self.check_once()
            except Exception as exc:
                self.events.append({"error": str(exc), "time": time.time()})
            time.sleep(self.interval)

    def start(self) -> dict[str, Any]:
        if self.running:
            return {"ok": True, "already_running": True}
        self.running = True
        self.thread = threading.Thread(target=self._loop, daemon=True,
                                       name="leviforge-watchdog")
        self.thread.start()
        return {"ok": True, "started": True}

    def stop(self) -> dict[str, Any]:
        self.running = False
        return {"ok": True, "stopped": True}


if __name__ == "__main__":
    import argparse
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("status")
    sub.add_parser("check")
    sub.add_parser("force")
    sub.add_parser("daemon")
    a = ap.parse_args()
    import sys
    sys.path.insert(0, "/home/flux/levihead")
    from levihead.launcher import LauncherShell
    w = Watchdog(LauncherShell("/home/flux/levihead/data"))
    if a.cmd == "status":
        print(json.dumps(w.status(), indent=2))
    elif a.cmd == "check":
        print(json.dumps(w.check_once(), indent=2))
    elif a.cmd == "force":
        print(json.dumps(w.check_once(force=True), indent=2))
    elif a.cmd == "daemon":
        print(json.dumps(w.start(), indent=2))
        while w.running:
            time.sleep(1)
