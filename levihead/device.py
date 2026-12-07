"""Bridge to the real rooted Android host from this terminal chroot.

Commands run inside the device's own root through ``chroot /proc/1/root`` so
the real `am`, `pm`, `input`, `screencap` and launcher files are used.  No
emulation, no Frida, no replacement engine.
"""

from __future__ import annotations

import os
import re
import subprocess
import json
import socket
import time
from pathlib import Path
from typing import Any

HOST_ROOT = "/proc/1/root"
SHELL = "/system/bin/sh"
FRAME_PATH = "/data/user/0/dev.levihead.terminal/files/frame.jpg"
FRAME_ENGINE = 27402
FRAME_NATIVE = 27404


class Android:
    def __init__(self, host_root: str = HOST_ROOT) -> None:
        self.host_root = host_root

    # -- low level --------------------------------------------------------
    def sh(self, command: str, timeout: int = 60, binary: bool = False,
           check: bool = False) -> Any:
        cmd = ["sudo", "-n", "chroot", self.host_root, SHELL, "-c", command]
        result = subprocess.run(cmd, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, timeout=timeout)
        if binary:
            out: Any = result.stdout
        else:
            out = result.stdout.decode("utf-8", errors="replace")
        if check and result.returncode != 0:
            raise RuntimeError(
                f"device command failed ({result.returncode}): {command}\n"
                f"{result.stderr.decode('utf-8', errors='replace')}")
        return out

    def su_shell(self, command: str, timeout: int = 90) -> str:
        """Run a device command as the `shell` uid (allowed to target displays)."""
        return self.sh(f"/system/bin/su 2000 -c {self.quote(command)}",
                       timeout=timeout)

    def quote(self, value: str) -> str:
        return "'" + value.replace("'", "'\\''") + "'"

    # -- device state -----------------------------------------------------
    def version(self, package: str) -> str | None:
        out = self.sh(f"dumpsys package {package} | grep -m1 versionName")
        m = re.search(r"versionName=(\S+)", out)
        return m.group(1) if m else None

    def top_activity(self) -> str:
        out = self.sh("dumpsys activity activities | grep -m1 topResumedActivity")
        m = re.search(r"topResumedActivity=ActivityRecord\{\S+ \S+ (\S+)", out)
        return m.group(1) if m else out.strip()

    def is_game_running(self) -> bool:
        # The game and launcher share org.levimc.launcher, so pidof alone is
        # misleading. Check whether a MinecraftActivity exists on any display.
        out = self.sh("dumpsys activity activities 2>/dev/null | "
                      "grep -c 'core.minecraft.MinecraftActivity'")
        try:
            return int(out.strip() or "0") > 0
        except ValueError:
            return "MinecraftActivity" in out

    def game_top_activity(self, display: str | None = None) -> str:
        """Top resumed component on the virtual display (or any display)."""
        display = display or self.virtual_display_id()
        if not display:
            return ""
        out = self.sh("dumpsys activity activities 2>/dev/null | "
                      f"grep -A16 'Display #{display}' | "
                      "grep -m1 'topResumedActivity='")
        m = re.search(r"topResumedActivity=ActivityRecord\{\S+ \S+ (\S+)", out)
        return m.group(1) if m else out.strip()

    def display_id(self) -> str:
        out = self.sh("dumpsys SurfaceFlinger --display-id")
        m = re.search(r"Display (\d+)", out)
        return m.group(1) if m else ""

    def virtual_display_id(self) -> str:
        """Id of the live off-screen display owned by the LeviHead monitor app."""
        out = self.sh("cat /data/user/0/dev.levihead.terminal/files/vd_id.txt "
                      "2>/dev/null").strip()
        if not out.isdigit():
            return ""
        displays = self.sh("dumpsys activity activities 2>/dev/null | "
                           "grep -oE 'Display #[0-9]+'")
        return out if f"Display #{out}" in displays else ""

    def set_display_size(self, width: int, height: int, density: int = 240) -> None:
        """Persist virtual-display size (HeadlessService reads display.conf
        at engine start; RootDisplayMain accepts width/height directly)."""
        self.sh("printf 'width=%d\\nheight=%d\\ndensity=%d\\n' > "
                "/data/user/0/dev.levihead.terminal/files/display.conf"
                % (int(width), int(height), int(density)), timeout=30)

    def _restart_headless_display(self) -> str:
        import time
        self.sh("am force-stop dev.levihead.terminal 2>&1", timeout=60)
        self.sh("rm -f /data/user/0/dev.levihead.terminal/files/vd_id.txt "
                "2>/dev/null", timeout=60)
        self.sh("am start-foreground-service -n "
                "dev.levihead.terminal/.HeadlessService 2>&1", timeout=60)
        for _ in range(30):
            time.sleep(0.5)
            vid = self.virtual_display_id()
            if vid:
                self.sh(f"cmd display enable-display {vid} 2>/dev/null; "
                        f"cmd display power-reset {vid} 2>/dev/null", timeout=30)
                return vid
        return ""

    def ensure_headless_display(self, width: int | None = None,
                                  height: int | None = None) -> str:
        if width and height:
            self.set_display_size(width, height)
            return self._restart_headless_display()
        vid = self.virtual_display_id()
        if vid:
            return vid
        return self._restart_headless_display()

    # -- launcher paths ---------------------------------------------------
    @property
    def media_root(self) -> str:
        return "/sdcard/Android/media/org.levimc.launcher/minecraft"

    @property
    def mods_dir(self) -> str:
        return f"{self.media_root}/com.mojang.minecraftpe/mods"

    def version_mods_dir(self, version: str | None = None) -> str:
        version = version or self.version("com.mojang.minecraftpe") or "1.26.66.1"
        return f"{self.media_root}/{version}/mods"

    @property
    def config_file(self) -> str:
        return f"{self.mods_dir}/mods_config.json"

    @property
    def worlds_dir(self) -> str:
        return (f"{self.media_root}/com.mojang.minecraftpe/internal/games/"
                "com.mojang/minecraftWorlds")

    # -- actions ----------------------------------------------------------
    def start(self, component: str, extras: str = "",
              display: str | None = None) -> str:
        flag = f"--display {display} " if display else ""
        command = f"am start {flag}-n {component} {extras} 2>&1"
        return self.su_shell(command, timeout=90) if display else self.sh(command, timeout=90)

    def view_uri(self, uri: str, display: str | None = None,
                 component: str | None = None) -> str:
        flag = f"--display {display} " if display else ""
        comp = f"-n {component} " if component else ""
        command = (f"am start {flag}-a android.intent.action.VIEW {comp}"
                   f"-d {self.quote(uri)} 2>&1")
        return self.su_shell(command, timeout=90) if display else self.sh(command, timeout=90)

    def keyevent(self, key: str, hold_ms: int = 0,
                 display: str | None = None) -> str:
        flag = f"-d {display} " if display else ""
        if hold_ms:
            return self.sh(f"input {flag}keyevent --duration {hold_ms} {key}")
        return self.sh(f"input {flag}keyevent {key}")

    def tap(self, x: int, y: int, display: str | None = None) -> str:
        flag = f"-d {display} " if display else ""
        return self.sh(f"input {flag}tap {int(x)} {int(y)}")

    def swipe(self, x1: int, y1: int, x2: int, y2: int, duration: int = 300,
              display: str | None = None) -> str:
        flag = f"-d {display} " if display else ""
        return self.sh(f"input {flag}swipe {int(x1)} {int(y1)} {int(x2)} {int(y2)} {int(duration)}")

    def text(self, text: str, display: str | None = None) -> str:
        flag = f"-d {display} " if display else ""
        return self.sh(f"input {flag}text {self.quote(text)}")

    def port_open(self, port: int, host: str = "127.0.0.1",
                  timeout: float = 0.6) -> bool:
        try:
            with socket.create_connection((host, int(port)), timeout):
                return True
        except OSError:
            return False

    def _rpc(self, port: int, payload: dict[str, Any],
             timeout: float = 20.0) -> Any:
        with socket.create_connection(("127.0.0.1", int(port)), 3) as s:
            s.settimeout(timeout)
            s.sendall((json.dumps(payload) + "\n").encode("utf-8"))
            data = b""
            while not data.endswith(b"\n"):
                chunk = s.recv(65536)
                if not chunk:
                    break
                data += chunk
        text = data.decode("utf-8", errors="replace").strip()
        try:
            return json.loads(text)
        except Exception:
            return {"ok": False, "raw": text}

    def engine(self, action: str, timeout: float = 20.0,
               **payload: Any) -> Any:
        """Call the root display engine (27402)."""
        return self._rpc(FRAME_ENGINE, {"action": action, **payload}, timeout)

    def native(self, command: str, timeout: float = 5.0) -> Any:
        """Call the LeviControl native mod (27404) with a raw one-line command."""
        with socket.create_connection(("127.0.0.1", FRAME_NATIVE), 3) as s:
            s.settimeout(timeout)
            s.sendall((command.rstrip("\n") + "\n").encode("utf-8"))
            data = b""
            while not data.endswith(b"\n"):
                chunk = s.recv(65536)
                if not chunk:
                    break
                data += chunk
        return data.decode("utf-8", errors="replace").strip()

    def native_state(self) -> dict[str, Any]:
        try:
            raw = self.native("state")
        except OSError as exc:
            return {"available": False, "error": str(exc)}
        out: dict[str, Any] = {"available": True, "raw": raw}
        if raw.startswith("{"):
            try:
                parsed = json.loads(raw)
                if isinstance(parsed, dict):
                    out.update(parsed)
            except Exception:
                pass
        for key, val in re.findall(r"(\w+)=([^\s]+)", raw):
            out[key] = val
        return out

    def latest_frame(self, path: str | Path) -> dict[str, Any]:
        """Copy the engine's already-encoded live frame (no screencap)."""
        target = Path(path)
        target.parent.mkdir(parents=True, exist_ok=True)
        src = self.host_root + FRAME_PATH
        result = subprocess.run(
            ["sudo", "-n", "cp", src, str(target)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10)
        if result.returncode != 0 or not target.exists() or \
                target.stat().st_size < 100:
            raise RuntimeError(
                "live frame unavailable: " +
                result.stderr.decode("utf-8", errors="replace").strip())
        return {"path": str(target), "bytes": target.stat().st_size,
                "mtime": target.stat().st_mtime,
                "source": FRAME_PATH}

    def logs(self, lines: int = 80, grep: str | None = None) -> list[str]:
        out = self.sh(f"logcat -d -t {max(1, int(lines))} 2>/dev/null",
                      timeout=60)
        rows = out.splitlines()
        if grep:
            pat = re.compile(grep, re.I)
            rows = [r for r in rows if pat.search(r)]
        return rows

    def root(self, command: str, timeout: int = 60) -> dict[str, Any]:
        """Run a command through the device's root shell."""
        cmd = ["sudo", "-n", "chroot", self.host_root, SHELL, "-c", command]
        result = subprocess.run(cmd, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, timeout=timeout)
        return {"command": command, "returncode": result.returncode,
                "stdout": result.stdout.decode("utf-8", errors="replace"),
                "stderr": result.stderr.decode("utf-8", errors="replace")}

    def screenshot(self, path: str | Path, display: str | None = None) -> dict[str, Any]:
        path = Path(path)
        path.parent.mkdir(parents=True, exist_ok=True)
        flag = f"-d {display}" if display else ""
        # Stream the PNG through the device shell into a local file.
        cmd = ["sudo", "-n", "chroot", self.host_root, SHELL, "-c",
               f"screencap -p {flag}"]
        with open(path, "wb") as fh:
            result = subprocess.run(cmd, stdout=fh, stderr=subprocess.PIPE,
                                    timeout=60)
        if result.returncode != 0 or path.stat().st_size < 100:
            raise RuntimeError("screencap failed: " +
                               result.stderr.decode(errors="replace"))
        return {"path": str(path), "bytes": path.stat().st_size,
                "display": display or self.display_id()}

    def move_game_to_display(self, display_id: str) -> list[str]:
        """Move only Minecraft tasks (never other apps) to the headless display."""
        import re
        out = self.sh("am stack list 2>/dev/null")
        moved: list[str] = []
        for block in re.split(r"(?=RootTask id=)", out):
            if "MinecraftActivity" not in block and \
               "MinecraftLoadingActivity" not in block:
                continue
            root = re.match(r"RootTask id=(\d+).*?displayId=(\d+)", block, re.S)
            if not root:
                continue
            task_id, current = root.group(1), root.group(2)
            if current == display_id:
                continue
            result = self.sh(
                f"am display move-stack {task_id} {display_id} 2>&1")
            moved.append(f"task {task_id} {current}->{display_id}: "
                         f"{result.strip()}")
        return moved

    def uiautomator_dump(self) -> str:
        self.sh("uiautomator dump /sdcard/levihead_ui.xml >/dev/null 2>&1",
                timeout=60)
        return self.sh("cat /sdcard/levihead_ui.xml 2>/dev/null")

    def copy_to_device(self, local: str | Path, remote: str) -> str:
        """Copy a file from this chroot into the device filesystem."""
        local = str(local)
        target = self.host_root + remote
        subprocess.run(["sudo", "-n", "mkdir", "-p", str(Path(target).parent)],
                       check=True)
        subprocess.run(["sudo", "-n", "cp", local, target], check=True)
        return remote
