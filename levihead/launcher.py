"""Terminal LeviLauncher: mod installation, worlds, launch and control.

All state lives in the launcher's real directories on the device. Commands are
the same JSON-lines shape used by the rest of levihead, so an agent can drive
this from stdin, a socket, or an interactive curses TUI.
"""

from __future__ import annotations

import json
import os
import re
import shlex
import tempfile
import threading
import time
import zipfile
from pathlib import Path
from typing import Any

from .device import Android
from .levipack import Manifest, is_compatible, matches_pattern, sanitize_entry
from .protocol import CommandError

LAUNCHER = "org.levimc.launcher/.ui.activities.MainActivity"
INTENT_HANDLER = "org.levimc.launcher/.ui.activities.IntentHandler"
NATIVE_PORT = 27404
ENGINE_PORT = 27402

# Only these mods are enabled automatically.  Everything else stays disabled
# until the user explicitly enables it.  This prevents the launcher's mod
# sync from turning every installed pack back on.
AUTO_ENABLE = frozenset({"LeviControl"})

KEYCODES = {
    "w": 51, "a": 29, "s": 47, "d": 32, "space": 62, "shift": 59,
    "jump": 62, "forward": 51, "back": 47, "left": 29, "right": 32,
    "esc": 111, "escape": 111, "enter": 66, "tab": 61,
    "1": 8, "2": 9, "3": 10, "4": 11, "5": 12,
}


class LauncherShell:
    def __init__(self, root: str | Path = "/home/flux/levihead-data") -> None:
        self.root = Path(root)
        self.root.mkdir(parents=True, exist_ok=True)
        self.device = Android()
        self.minecraft_version = self.device.version("com.mojang.minecraftpe") or "1.26.66.1"
        self.launcher_version = self.device.version("org.levimc.launcher") or "?"
        self.events: list[str] = []
        self.stopping = False
        self.log(f"device ready: Minecraft {self.minecraft_version}, "
                 f"LeviLauncher {self.launcher_version}")

    def log(self, text: str) -> None:
        stamp = time.strftime("%H:%M:%S")
        self.events.append(f"[{stamp}] {text}")
        if len(self.events) > 200:
            self.events = self.events[-200:]
        # Feed the small on-screen monitor window.
        import base64
        feed = "\n".join(self.events[-30:]) + "\n"
        encoded = base64.b64encode(feed.encode("utf-8")).decode("ascii")
        try:
            self.device.sh("echo " + encoded + " | base64 -d > "
                           "/data/user/0/dev.levihead.terminal/files/agent_status.txt",
                           timeout=10)
        except Exception:
            pass

    # -- mod helpers ------------------------------------------------------
    def _cat(self, path: str) -> str:
        return self.device.sh(f"cat {shlex.quote(path)} 2>/dev/null")

    def _write(self, path: str, content: str) -> None:
        import base64
        encoded = base64.b64encode(content.encode("utf-8")).decode("ascii")
        self.device.sh(f"echo {encoded} | base64 -d > {shlex.quote(path)}",
                       check=True)

    def read_config(self) -> list[dict[str, Any]]:
        text = self._cat(self.device.config_file)
        try:
            data = json.loads(text) if text.strip() else []
            return data if isinstance(data, list) else []
        except Exception:
            return []

    def write_config(self, entries: list[dict[str, Any]]) -> None:
        self._write(self.device.config_file, json.dumps(entries, indent=2))

    def _sync_config(self, enable: str | None = None) -> None:
        mods = self._discover_mod_ids()
        entries = self.read_config()
        known = {e.get("name") for e in entries if isinstance(e, dict)}
        for mod_id in mods:
            if mod_id not in known:
                entries.append({"name": mod_id,
                                "enabled": mod_id in AUTO_ENABLE or mod_id == enable,
                                "order": len(entries)})
        entries = [e for e in entries if isinstance(e, dict) and e.get("name") in mods]
        self.write_config(entries)

    @property
    def disabled_mods_dir(self) -> str:
        return self.device.mods_dir + "_disabled"

    def disabled_mods(self) -> list[str]:
        out = self.device.sh(f"ls -1 {self.disabled_mods_dir} 2>/dev/null")
        return sorted(x.strip() for x in out.splitlines() if x.strip())

    def enforce_mods(self, only: list[str] | None = None,
                     quarantine: bool = False) -> dict[str, Any]:
        """Apply the enabled-mod policy without erasing explicit additions.

        ``only=None`` preserves every mod explicitly enabled in
        ``mods_config.json`` and always keeps LeviControl.  ``only=[...]`` is an
        explicit reset to exactly that set.  ``quarantine`` moves only disabled
        packs out of the loader directory.
        """
        entries = self.read_config()
        mods = self._discover_mod_ids()
        if only is None:
            allowed = {e.get("name") for e in entries
                       if isinstance(e, dict) and e.get("enabled")}
            allowed |= (set(AUTO_ENABLE) & set(mods))
            if not allowed:
                allowed = set(AUTO_ENABLE) & set(mods)
        else:
            allowed = set(only)
        by_name = {e.get("name"): e for e in entries if isinstance(e, dict)}
        result: list[dict[str, Any]] = []
        for i, mod_id in enumerate(mods):
            entry = by_name.get(mod_id, {"name": mod_id, "order": i})
            entry["enabled"] = mod_id in allowed
            entry["order"] = i
            result.append(entry)
        self.write_config(result)
        moved: list[str] = []
        if quarantine:
            self.device.sh(f"mkdir -p {shlex.quote(self.disabled_mods_dir)}")
            for mod_id in mods:
                if mod_id in allowed:
                    continue
                src = f"{self.device.mods_dir}/{mod_id}"
                dst = f"{self.disabled_mods_dir}/{mod_id}"
                self.device.sh(f"rm -rf {shlex.quote(dst)}; "
                               f"mv {shlex.quote(src)} {shlex.quote(dst)}")
                moved.append(mod_id)
            # Entries for quarantined mods are no longer installed.
            self.write_config([e for e in result if e["name"] in allowed])
        self.log(f"enforced mods: {', '.join(sorted(allowed)) or '(none)'}"
                 + (f"; quarantined {', '.join(moved)}" if moved else ""))
        return {"enabled": sorted(allowed), "quarantined": moved,
                "config": self.device.config_file}

    def restore_mod(self, mod_id: str, enable: bool = True) -> dict[str, Any]:
        src = f"{self.disabled_mods_dir}/{mod_id}"
        dst = f"{self.device.mods_dir}/{mod_id}"
        exists = self.device.sh(
            f"[ -d {shlex.quote(src)} ] && echo yes || echo no").strip()
        if exists != "yes":
            raise CommandError(f"mod {mod_id!r} is not quarantined")
        self.device.sh(f"rm -rf {shlex.quote(dst)}; "
                       f"mv {shlex.quote(src)} {shlex.quote(dst)}")
        self._sync_config()
        if enable:
            self.mod_enable(mod_id, True)
        self.log(f"restored mod {mod_id}")
        return {"restored": mod_id, "enabled": enable}

    def _discover_mod_ids(self) -> list[str]:
        out = self.device.sh(f"ls -1 {self.device.mods_dir} 2>/dev/null")
        ids = []
        for line in out.splitlines():
            name = line.strip()
            if not name:
                continue
            if self._cat(f"{self.device.mods_dir}/{name}/manifest.json").strip():
                ids.append(name)
        return sorted(ids)

    def mod_list(self) -> list[dict[str, Any]]:
        config = {e.get("name"): e for e in self.read_config()
                  if isinstance(e, dict)}
        out = []
        for mod_id in self._discover_mod_ids():
            try:
                manifest = Manifest.parse(
                    json.loads(self._cat(
                        f"{self.device.mods_dir}/{mod_id}/manifest.json")))
            except Exception as exc:
                out.append({"id": mod_id, "error": str(exc)})
                continue
            entry = config.get(mod_id, {})
            out.append({
                "id": mod_id, "name": manifest.name,
                "version": manifest.version, "author": manifest.author,
                "entry": manifest.entry,
                "minecraft_versions": manifest.minecraft_versions,
                "compatible": is_compatible(manifest, self.minecraft_version),
                "enabled": bool(entry.get("enabled", False)),
                "path": f"{self.device.mods_dir}/{mod_id}",
            })
        return out

    def mod_validate(self, path: str) -> dict[str, Any]:
        p = self._device_path(path)
        data = Path(p).read_bytes() if Path(p).exists() else b""
        errors: list[str] = []
        manifest: Manifest | None = None
        root = ""
        try:
            with zipfile.ZipFile(Path(p)) as zf:
                names = zf.namelist()
                roots = {n.split("/", 1)[0] for n in names if not n.endswith("/")}
                if len(roots) != 1:
                    errors.append(f"expected one root folder, got {sorted(roots)}")
                else:
                    root = next(iter(roots))
                    raw = next((n for n in names
                                if n.count("/") == 1 and
                                n.endswith("manifest.json")), None)
                    if not raw:
                        errors.append("manifest.json missing at pack root")
                    else:
                        try:
                            manifest = Manifest.parse(json.loads(zf.read(raw)))
                        except Exception as exc:
                            errors.append(f"invalid manifest: {exc}")
                        if manifest and f"{root}/{manifest.entry}" not in names:
                            errors.append(f"entry .so missing: {manifest.entry}")
        except Exception as exc:
            return {"ok": False, "errors": [f"cannot open zip: {exc}"]}
        return {"ok": not errors, "errors": errors, "root": root,
                "manifest": manifest.info() if manifest else None,
                "path": p, "size": len(data)}

    def _device_path(self, path: str) -> str:
        if path.startswith("/storage/emulated/0/"):
            return "/sdcard/" + path[len("/storage/emulated/0/"):]
        return path


    def _resolve_pack(self, path: str) -> str:
        """Resolve a .levipack from host, device root, directory, or URL.

        Returns a host-readable file path.  Device paths are copied through
        /proc/1/root; URLs are downloaded on the host.
        """
        raw = str(path).strip()
        if raw.startswith("file://"):
            raw = raw[7:]
        if raw.startswith(("http://", "https://")):
            import urllib.request
            name = raw.split("?", 1)[0].rstrip("/").split("/")[-1] or "download.levipack"
            target = Path("/tmp/opencode") / (
                f"{int(time.time() * 1000)}-levihead-{name}")
            target.parent.mkdir(parents=True, exist_ok=True)
            urllib.request.urlretrieve(raw, str(target))
            return str(target)
        # Device paths (visible under /proc/1/root, possibly not in the host /).
        device_prefixes = ("/sdcard/", "/storage/", "/data/", "/root/",
                           "/system/", "/vendor/", "/product/", "/mnt/",
                           "/apex/", "/proc/1/root/")
        if raw.startswith(device_prefixes):
            dev = raw[len("/proc/1/root"):] if raw.startswith("/proc/1/root/") else raw
            q = shlex.quote(dev)
            kind = self.device.sh(
                f"if [ -d {q} ]; then echo dir; elif [ -f {q} ]; then echo file; fi"
            ).strip()
            target = None
            chosen = None
            if kind == "dir":
                chosen = self.device.sh(
                    f"find {q} -type f -name '*.levipack' 2>/dev/null | "
                    "xargs -r ls -t 2>/dev/null | head -1").strip()
                if not chosen:
                    raise CommandError(f"no .levipack in device directory {dev}")
            elif kind == "file":
                chosen = dev
            else:
                raise CommandError(f"device path not found: {dev}")
            target = Path("/tmp/opencode") / (
                f"{int(time.time() * 1000)}-{Path(chosen).name}")
            target.parent.mkdir(parents=True, exist_ok=True)
            # Stage through /data/local/tmp: the host can't reliably read
            # /proc/1/root/sdcard directly, but the device root can.
            staged = "/data/local/tmp/levihead/resolve-" + Path(chosen).name
            self.device.sh(f"mkdir -p /data/local/tmp/levihead; "
                           f"cp {shlex.quote(chosen)} {shlex.quote(staged)}",
                           check=True)
            import subprocess
            subprocess.run(["sudo", "-n", "cp",
                            self.device.host_root + staged, str(target)],
                           check=True, capture_output=True)
            subprocess.run(["sudo", "-n", "chmod", "644", str(target)],
                           check=False, capture_output=True)
            return str(target)
        p = Path(raw)
        if not p.is_absolute():
            p = (Path.cwd() / p).resolve()
        if p.is_dir():
            found = sorted(p.glob("*.levipack"),
                           key=lambda x: x.stat().st_mtime, reverse=True)
            if found:
                return str(found[0])
            # A source directory: build a pack, then use it.
            packed = self.mod_pack(str(p))
            return packed["path"]
        if not p.is_file():
            raise CommandError(f"mod path not found: {raw}")
        return str(p)

    def mod_add(self, path: str, enable: bool = True,
                force: bool = True) -> dict[str, Any]:
        """Direct mod add from any path/URL; enabled by default."""
        result = self.mod_install(path, force=force, enable=enable)
        result["added"] = True
        return result

    def mod_install(self, path: str, force: bool = False,
                    enable: bool | None = None) -> dict[str, Any]:
        local = Path(self._resolve_pack(path))
        result = self.mod_validate(str(local))
        if not result["ok"]:
            raise CommandError("invalid .levipack: " + "; ".join(result["errors"]))
        root = result["root"]
        manifest_info: dict[str, Any] = result["manifest"] or {}
        remote = ("/data/local/tmp/levihead/"
                  f"{int(time.time() * 1000)}-{local.name}")
        self.device.sh("mkdir -p /data/local/tmp/levihead", timeout=30)
        self.device.copy_to_device(str(local), remote)
        src = remote
        targets = [self.device.mods_dir, self.device.version_mods_dir()]
        installed = []
        for base in targets:
            dest = f"{base}/{root}"
            exists = self.device.sh(
                f"[ -d {shlex.quote(dest)} ] && echo yes || echo no").strip()
            if exists == "yes" and not force:
                raise CommandError(f"mod {root} already installed in {base} "
                                   f"(use force=true)")
            if exists == "yes":
                self.device.sh(f"rm -rf {shlex.quote(dest)}")
            tmpdir = ("/data/local/tmp/levihead/unzip-" +
                      str(int(time.time() * 1000)))
            cmd = (f"mkdir -p {shlex.quote(tmpdir)} && "
                   f"unzip -o -q {shlex.quote(src)} -d {shlex.quote(tmpdir)} && "
                   f"mkdir -p {shlex.quote(dest)} && "
                   f"cp -r {shlex.quote(tmpdir + '/' + root)}/. {shlex.quote(dest)}/ && "
                   f"rm -rf {shlex.quote(tmpdir)}")
            self.device.sh(cmd, timeout=120, check=True)
            installed.append(dest)
        # Never silently enable every installed pack.  LeviControl is the only
        # auto-enabled mod; other packs need an explicit enable=true.
        auto = root in AUTO_ENABLE
        self._sync_config(enable=root if (auto or enable is True) else None)
        if enable is True and not auto:
            self.mod_enable(root, True)
        info = result["manifest"] or {}
        patterns = info.get("minecraft_versions") or []
        compatible = (not patterns or any(
            matches_pattern(str(p), self.minecraft_version) for p in patterns))
        self.log(f"installed .levipack {root} ({info.get('name', root)})")
        return {"installed": root, "name": info.get("name", root),
                "version": info.get("version", "?"), "targets": installed,
                "entry": info.get("entry"), "compatible": compatible,
                "enabled": auto or enable is True}


    def mod_pack(self, source: str, name: str | None = None,
                 version: str = "1.0.0", entry: str | None = None,
                 out: str | None = None) -> dict[str, Any]:
        """Build a .levipack from a directory (manifest optional)."""
        src = Path(source)
        if not src.is_absolute():
            src = (Path.cwd() / src).resolve()
        if not src.is_dir():
            raise CommandError(f"source directory not found: {src}")
        manifest: dict[str, Any] = {}
        mf = src / "manifest.json"
        if mf.exists():
            try:
                manifest = json.loads(mf.read_text())
            except Exception as exc:
                raise CommandError(f"invalid manifest.json: {exc}") from exc
        name = name or manifest.get("name") or src.name
        entry = entry or manifest.get("entry")
        if not entry:
            raise CommandError("entry .so is required (entry=...)")
        if not (src / entry).exists():
            raise CommandError(f"entry file not found: {src / entry}")
        manifest.update({
            "type": "preload-native",
            "name": name,
            "version": version,
            "entry": entry,
        })
        manifest.setdefault("author", "levihead")
        manifest.setdefault("minecraft_versions", ["1.26.*"])
        target = Path(out) if out else (
            Path("/home/flux/levihead/packs") /
            f"{name}-{version}-arm64-v8a.levipack")
        target.parent.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(target, "w", zipfile.ZIP_DEFLATED) as zf:
            zf.writestr(f"{name}/manifest.json",
                        json.dumps(manifest, indent=2) + "\n")
            for f in sorted(src.rglob("*")):
                if not f.is_file():
                    continue
                if f.name == "manifest.json" and f.parent == src:
                    continue
                zf.write(f, f"{name}/{f.relative_to(src)}")
        result = self.mod_validate(str(target))
        result.update({"path": str(target), "bytes": target.stat().st_size,
                       "manifest": manifest})
        return result

    def mod_enable(self, mod_id: str, enabled: bool) -> dict[str, Any]:
        entries = self.read_config()
        found = False
        for entry in entries:
            if entry.get("name") == mod_id:
                entry["enabled"] = bool(enabled)
                found = True
        if not found:
            where = "quarantined" if mod_id in self.disabled_mods() else "not installed"
            raise CommandError(
                f"mod {mod_id!r} {where}; call levihead_mod_add/restore first")
        self.write_config(entries)
        self.log(f"mod {mod_id} {'enabled' if enabled else 'disabled'}")
        return {"id": mod_id, "enabled": bool(enabled)}

    def mod_uninstall(self, mod_id: str) -> bool:
        for base in (self.device.mods_dir, self.device.version_mods_dir()):
            self.device.sh(f"rm -rf {shlex.quote(base + '/' + mod_id)}")
        self._sync_config()
        self.log(f"uninstalled {mod_id}")
        return True

    # -- worlds -----------------------------------------------------------
    def world_list(self) -> list[dict[str, Any]]:
        out = self.device.sh(f"ls -1 {self.device.worlds_dir} 2>/dev/null")
        worlds = []
        for line in out.splitlines():
            wid = line.strip()
            if not wid:
                continue
            name = self._cat(
                f"{self.device.worlds_dir}/{wid}/levelname.txt").strip()
            info = self.device.sh(
                f"stat -c %Y {shlex.quote(self.device.worlds_dir + '/' + wid + '/level.dat')} 2>/dev/null").strip()
            worlds.append({"id": wid, "name": name or wid,
                           "modified": int(info) if info.isdigit() else 0})
        return sorted(worlds, key=lambda w: w["modified"], reverse=True)

    def _watch_game(self, vid: str) -> None:
        """Keep the in-process game off the phone screen."""
        for _ in range(80):
            time.sleep(0.5)
            try:
                current = self.device.virtual_display_id()
                if current:
                    vid = current
                moved = self.device.move_game_to_display(vid)
                for line in moved:
                    self.log("moved game task " + line)
            except Exception as exc:
                self.log(f"task mover: {exc}")


    def apply_performance(self) -> dict[str, Any]:
        """Set the graphics keys that keep 1080p Bedrock near 60 fps."""
        path = ("/sdcard/Android/media/org.levimc.launcher/minecraft/"
                "com.mojang.minecraftpe/internal/games/com.mojang/"
                "minecraftpe/options.txt")
        text = self._cat(path)
        if not text.strip():
            return {"ok": False, "error": "options.txt not found", "path": path}
        self.device.sh(f"cp {shlex.quote(path)} {shlex.quote(path + '.levihead.bak')} "
                       f"2>/dev/null")
        want = {
            "gfx_viewdistance": "8",
            "gfx_transparentleaves": "0",
            "gfx_smoothlighting": "0",
            "gfx_fancyskies": "0",
            "gfx_msaa": "0",
            "gfx_max_framerate": "60",
        }
        seen = set()
        out: list[str] = []
        for line in text.splitlines():
            if ":" in line:
                key = line.split(":", 1)[0]
                if key in want:
                    out.append(f"{key}:{want[key]}")
                    seen.add(key)
                    continue
            out.append(line)
        for key, value in want.items():
            if key not in seen:
                out.append(f"{key}:{value}")
        self._write(path, "\n".join(out) + "\n")
        self.log("performance options applied (render distance 8, fast graphics)")
        return {"ok": True, "path": path, "keys": want}



    def preflight_mods(self, require: list[str] | None = None) -> dict[str, Any]:
        """Fail before touching the game if the requested mod is not loaded.

        This is the 'never launch without the mod' guard.  Required entries may
        be mod directory ids or manifest display names.
        """
        mods = self.mod_list()
        by_id = {m["id"]: m for m in mods}
        by_name = {str(m.get("name", "")).lower(): m for m in mods}
        quarantined = self.disabled_mods()
        problems: list[str] = []
        for req in (require or []):
            m = by_id.get(str(req)) or by_name.get(str(req).lower())
            if not m:
                why = "quarantined" if str(req) in quarantined else "not installed"
                problems.append(f"{req}: {why}")
            elif not m.get("enabled"):
                problems.append(f"{m['id']}: disabled")
            elif m.get("error"):
                problems.append(f"{m['id']}: {m['error']}")
        for m in mods:
            if m.get("enabled") and m.get("error"):
                problems.append(f"{m['id']}: {m['error']}")
        if problems:
            raise CommandError(
                "mod preflight failed; game not launched: " + "; ".join(problems)
                + ". Call levihead_mods_list and levihead_mod_add "
                  "(enable=true), then retry.")
        return {"ok": True, "enabled": sorted(m["id"] for m in mods if m.get("enabled")),
                "require": list(require or []),
                "quarantined": quarantined}

    def _world_load_once(self, name: str, restart: bool = True,
                         wait: bool = True, quarantine: bool = False,
                         timeout: int = 75, performance: bool = True,
                         require_mods: list[str] | None = None) -> dict[str, Any]:
        self.preflight_mods(require_mods)
        self.enforce_mods(quarantine=quarantine)
        if restart:
            self.device.sh("am force-stop org.levimc.launcher 2>/dev/null",
                           timeout=30)
            time.sleep(1.5)
        if performance:
            try:
                self.apply_performance()
            except Exception as exc:
                self.log(f"performance options: {exc}")
        vid = self.device.ensure_headless_display()
        if not vid:
            raise CommandError("headless display is not available")
        uri = ("minecraft://connect/?localWorld=" + name.replace(" ", "%20"))
        out = self.device.view_uri(uri, display=vid, component=INTENT_HANDLER)
        self.log(f"requested world load off-screen: {name} (display {vid})")
        threading.Thread(target=self._watch_game, args=(vid,), daemon=True).start()
        result = {"world": name, "uri": uri, "display": vid,
                  "am": out.strip(), "restarted": restart}
        if wait:
            result.update(self.wait_ingame(vid, timeout=timeout))
        return result

    def world_load(self, name: str, restart: bool = True,
                   wait: bool = True, quarantine: bool = False,
                   timeout: int = 75, retries: int = 3,
                   performance: bool = True,
                   require_mods: list[str] | None = None) -> dict[str, Any]:
        """Cold-start a world, retrying the whole launch if the game crashes."""
        attempts: list[dict[str, Any]] = []
        last: dict[str, Any] = {}
        for attempt in range(1, max(1, int(retries)) + 1):
            last = self._world_load_once(name, restart=restart, wait=wait,
                                         quarantine=quarantine, timeout=timeout,
                                         performance=performance,
                                         require_mods=require_mods)
            last["attempt"] = attempt
            attempts.append({"attempt": attempt, "ingame": last.get("ingame"),
                             "top": last.get("top_activity"),
                             "error": last.get("error")})
            if last.get("ingame"):
                return last
            self.log(f"world load attempt {attempt} failed; retrying")
            if attempt < max(1, int(retries)):
                time.sleep(2.0)
        last["attempts"] = attempts
        return last

    def wait_ingame(self, vid: str | None = None, timeout: int = 75) -> dict[str, Any]:
        """Wait until the game is running and the HUD/frame pipeline is alive."""
        import time as _time
        deadline = _time.time() + max(5, int(timeout))
        last: dict[str, Any] = {}
        while _time.time() < deadline:
            current_vid = vid or self.device.virtual_display_id()
            last = {"game_running": self.device.is_game_running(),
                    "display": current_vid,
                    "top_activity": self.device.game_top_activity(current_vid),
                    "native": self.device.native_state()}
            hud = last["native"].get("hud",
                                      last["native"].get("hud_hits", 0))
            scr = last["native"].get("scr",
                                      last["native"].get("tick_hits", 0))
            try:
                top_ok = "MinecraftActivity" in (last.get("top_activity") or "")
                ingame = (int(str(hud)) > 0 and int(str(scr)) > 100
                          and top_ok and last.get("game_running"))
            except Exception:
                ingame = False
            if ingame:
                last["ingame"] = True
                return last
            _time.sleep(1.0)
        last["ingame"] = False
        last["timeout"] = True
        return last

    # -- launch / input / screenshot --------------------------------------
    def launch(self, world: str | None = None) -> dict[str, Any]:
        if world:
            return self.world_load(world)
        self.enforce_mods(quarantine=True)
        vid = self.device.ensure_headless_display()
        out = self.device.start(LAUNCHER, display=vid)
        self.log(f"started LeviLauncher off-screen (display {vid})")
        threading.Thread(target=self._watch_game, args=(vid,), daemon=True).start()
        return {"activity": LAUNCHER, "display": vid, "am": out.strip()}

    def watch(self) -> int:
        """Keep Minecraft on the current off-screen display until interrupted."""
        vid = self.device.ensure_headless_display()
        self.log(f"watching display {vid}; Minecraft tasks will be pulled off-screen")
        while not self.stopping:
            try:
                current = self.device.virtual_display_id()
                if current and current != vid:
                    vid = current
                    self.log(f"headless display changed to {vid}")
                if not current:
                    vid = self.device.ensure_headless_display()
                for line in self.device.move_game_to_display(vid):
                    if "Unknown displayId" in line:
                        vid = self.device.ensure_headless_display()
                    else:
                        self.log("moved game " + line)
            except Exception as exc:
                self.log(f"watch error: {exc}")
            time.sleep(0.5)
        return 0

    def monitor(self) -> dict[str, Any]:
        """Open the small on-screen window that watches the agent."""
        out = self.device.start("dev.levihead.terminal/.MonitorActivity")
        self.log("opened LeviHead monitor window")
        return {"activity": "dev.levihead.terminal/.MonitorActivity",
                "am": out.strip()}

    def status(self) -> dict[str, Any]:
        mods = self.mod_list()
        enabled = [m["id"] for m in mods if m.get("enabled")]
        native = (self.device.native_state()
                  if self.device.port_open(NATIVE_PORT) else {"available": False})
        return {
            "minecraft_version": self.minecraft_version,
            "launcher_version": self.launcher_version,
            "top_activity": self.device.top_activity(),
            "game_running": self.device.is_game_running(),
            "display_id": self.device.display_id(),
            "headless_display": self.device.virtual_display_id(),
            "mods": len(mods),
            "mods_enabled": sorted(enabled),
            "mods_disabled": sorted(m["id"] for m in mods if not m.get("enabled")),
            "quarantined": self.disabled_mods(),
            "engine": self.device.port_open(ENGINE_PORT),
            "native": native,
            "worlds": len(self.world_list()),
            "events": self.events[-10:],
        }

    def screenshot(self, path: str | None = None,
                   fresh: bool = False) -> dict[str, Any]:
        """Snapshot from the app's own frame pipeline (never Android screencap).

        ``fresh`` is accepted for compatibility but ignored; the engine keeps a
        current frame even while the game/monitor is in the background.
        """
        path = path or str(self.root / "out" /
                           f"screen-{int(time.time())}.jpg")
        return self.latest_frame(path)

    def latest_frame(self, path: str | None = None) -> dict[str, Any]:
        path = path or str(self.root / "out" / "live.jpg")
        return self.device.latest_frame(path)

    def control(self, action: str, **payload: Any) -> Any:
        if not self.device.port_open(ENGINE_PORT):
            raise CommandError("root engine is not running (port 27402)")
        return self.device.engine(action, **payload)

    def native(self, command: str) -> str:
        if not self.device.port_open(NATIVE_PORT):
            raise CommandError("LeviControl native mod is not loaded (port 27404)")
        return self.device.native(command)

    def native_state(self) -> dict[str, Any]:
        return self.device.native_state()

    def logs(self, lines: int = 80, grep: str | None = None) -> dict[str, Any]:
        native_path = "/data/user/0/org.levimc.launcher/files/levicontrol-v33.txt"
        native = self.device.sh(
            f"tail -n {max(1, int(lines))} {shlex.quote(native_path)} 2>/dev/null")
        native_lines = native.splitlines()
        if grep:
            import re as _re
            pat = _re.compile(grep, _re.I)
            native_lines = [x for x in native_lines if pat.search(x)]
        return {"lines": self.device.logs(lines, grep),
                "native": native_lines, "path": native_path}

    def doctor(self) -> dict[str, Any]:
        enabled: list[str] = []
        disabled: list[str] = []
        try:
            for entry in self.read_config():
                if not isinstance(entry, dict):
                    continue
                (enabled if entry.get("enabled") else disabled).append(
                    str(entry.get("name")))
        except Exception:
            pass
        vid = self.device.virtual_display_id()
        native = self.device.native_state()
        frame_info: dict[str, Any] = {}
        try:
            out = self.device.sh(
                "stat -c '%s %Y' /data/user/0/dev.levihead.terminal/files/frame.jpg "
                "2>/dev/null").strip()
            size, mtime = (out.split() + ["0", "0"])[:2]
            frame_info = {"bytes": int(size or 0)}
            try:
                frame_info["age_s"] = round(time.time() - int(mtime))
            except Exception:
                pass
        except Exception:
            pass
        game_pid = self.device.sh("pidof org.levimc.launcher 2>/dev/null").strip()
        issues: list[str] = []
        if not vid:
            issues.append("headless display is missing")
        if not self.device.port_open(ENGINE_PORT):
            issues.append("root engine port 27402 is not listening")
        if not native.get("available"):
            issues.append("LeviControl mod port 27404 is not listening")
        elif str(native.get("hud", "0")) == "0":
            issues.append("HUD hook has not fired (world not fully loaded)")
        if not game_pid:
            issues.append("Minecraft is not running")
        # Explicitly enabled add-on mods are valid; only broken/missing mods
        # are issues.  LeviControl is the default, not the only allowed mod.
        if frame_info.get("age_s") is not None and frame_info["age_s"] > 5:
            issues.append("live frame is stale")
        return {
            "ok": not issues, "issues": issues,
            "root": self.device.root("id").get("stdout", "").strip(),
            "display": vid, "game_pid": game_pid,
            "engine": self.device.port_open(ENGINE_PORT),
            "native": native,
            "mods_enabled": sorted(enabled), "mods_disabled": sorted(disabled),
            "quarantined": self.disabled_mods(),
            "frame": frame_info,
            "top_activity": self.device.top_activity(),
            "worlds": len(self.world_list()),
        }

    def fix(self, world: str | None = None, timeout: int = 75,
            width: int | None = None, height: int | None = None) -> dict[str, Any]:
        steps: list[str] = []
        self.enforce_mods(quarantine=True)
        steps.append("mods: only LeviControl enabled; others quarantined")
        if width and height:
            vid = self.device.ensure_headless_display(width, height)
            steps.append(f"display resized to {width}x{height} (display {vid or '?'})")
        elif not self.device.port_open(ENGINE_PORT) or not self.device.virtual_display_id():
            self.device.sh("am force-stop dev.levihead.terminal 2>/dev/null")
            self.device.sh("rm -f /data/user/0/dev.levihead.terminal/files/vd_id.txt")
            vid = self.device.ensure_headless_display()
            steps.append(f"display/engine restarted (display {vid or '?'})")
        else:
            steps.append("display/engine already healthy")
        target = world
        if not target:
            worlds = self.world_list()
            target = worlds[0]["name"] if worlds else None
        if not target:
            raise CommandError("no worlds available to load")
        result = self.world_load(target, restart=True, wait=True, quarantine=False,
                                 timeout=timeout)
        steps.append(f"world load requested: {target}")
        if result.get("ingame"):
            steps.append("in-game confirmed")
        else:
            steps.append("world did not confirm in-game before timeout")
        return {"ok": bool(result.get("ingame")), "steps": steps,
                "world": target, "result": result,
                "doctor": self.doctor()}

    def key(self, name: str, hold_ms: int = 0) -> dict[str, Any]:
        code = KEYCODES.get(name.lower(), name)
        out = self.device.keyevent(str(code), hold_ms,
                                   self.device.virtual_display_id())
        return {"key": name, "keycode": code, "ms": hold_ms,
                "result": out.strip()}

    def execute(self, req: Any) -> Any:
        """Bus-compatible entry point (same shape as the old local shell)."""
        return self.dispatch(req.cmd, list(req.positional), dict(req.args))

    def dispatch(self, cmd: str, args: list[str], opts: dict[str, Any]) -> Any:
        c = cmd.strip().lower()
        if c in ("help", "?"):
            return {
                "status": "device state",
                "mod list": "installed mods (real launcher dirs)",
                "mod install": "path=... [force=true] — install any .levipack",
                "mod validate": "path=... — check a .levipack",
                "mod enable": "id [true|false]", "mod disable": "id",
                "mod uninstall": "id",
                "world list": "real Minecraft worlds",
                "world load": "name — cold-start the real game into a world",
                "world enter": "name [restart=true] [wait=true] — same, explicit",
                "launch": "[world] — launch via LeviLauncher",
                "screenshot": "[path] — live frame (fast) or screenshot",
                "frame": "[path] — copy the live frame without screencap",
                "doctor": "check root/display/ports/mods/frame and report issues",
                "fix": "[world] — quarantine extra mods and cold-start a world",
                "logs": "lines=80 grep=... — live logcat tail",
                "native": "state|openinv|hud <slot>|ci <slot>|lp <slot> — native mod",
                "input key": "name [hold_ms]", "input tap": "x y",
                "input swipe": "x1 y1 x2 y2 [ms]", "input text": "text",
                "events": "recent terminal-launcher log", "quit": "stop",
            }
        if c == "status":
            return self.status()
        if c == "doctor":
            return self.doctor()
        if c == "fix":
            return self.fix(opts.get("world") or (args[0] if args else None))
        if c == "logs":
            return self.logs(int(opts.get("lines", args[0] if args else 80)),
                             opts.get("grep"))
        if c == "native":
            command = " ".join(args) or str(opts.get("command") or "state")
            if command == "state":
                return {"state": self.native_state()}
            return {"command": command, "response": self.native(command)}
        if c == "frame":
            return self.latest_frame(opts.get("path") or (args[0] if args else None))
        if c == "root":
            return self.device.root(" ".join(args) or str(opts.get("command") or "id"))
        if c == "quit":
            self.stopping = True
            return {"stopping": True}
        if c == "events":
            return {"events": self.events}
        if c.startswith("mod "):
            sub = c[4:]
            if sub == "list":
                return {"mods": self.mod_list(),
                        "minecraft_version": self.minecraft_version}
            if sub == "validate":
                return self.mod_validate(str(opts.get("path") or args[0]))
            if sub == "install":
                return self.mod_install(str(opts.get("path") or args[0]),
                                        bool(opts.get("force", False)),
                                        opts.get("enable"))
            if sub in ("enable", "disable"):
                return self.mod_enable(args[0], sub == "enable")
            if sub in ("add", "direct"):
                return self.mod_add(str(opts.get("path") or args[0]),
                                    bool(opts.get("enable", True)),
                                    bool(opts.get("force", True)))
            if sub == "pack":
                return self.mod_pack(
                    str(opts.get("source") or args[0]),
                    opts.get("name"), str(opts.get("version", "1.0.0")),
                    opts.get("entry"), opts.get("out"))
            if sub in ("enforce", "only"):
                only = opts.get("only") or args
                if isinstance(only, str):
                    only = [x.strip() for x in only.split(",") if x.strip()]
                return self.enforce_mods(
                    list(only) if only else None,
                    bool(opts.get("quarantine", True)))
            if sub in ("disabled", "quarantine"):
                return {"quarantined": self.disabled_mods(),
                        "dir": self.disabled_mods_dir}
            if sub == "restore":
                return self.restore_mod(args[0], bool(opts.get("enable", True)))
            if sub in ("uninstall", "remove", "delete"):
                return {"uninstalled": self.mod_uninstall(args[0])}
            raise CommandError(f"unknown mod command {sub!r}")
        if c.startswith("world "):
            sub = c[6:]
            if sub == "list":
                return {"worlds": self.world_list()}
            if sub in ("load", "open", "enter", "play"):
                return self.world_load(
                    str(opts.get("name") or args[0]),
                    restart=bool(opts.get("restart", True)),
                    wait=bool(opts.get("wait", True)),
                    quarantine=bool(opts.get("quarantine", True)),
                    timeout=int(opts.get("timeout", 75)))
            raise CommandError(f"unknown world command {sub!r}")
        if c == "launch":
            return self.launch(args[0] if args else None)
        if c == "screenshot":
            return self.screenshot(opts.get("path") or (args[0] if args else None))
        if c == "monitor":
            return self.monitor()
        if c.startswith("input "):
            sub = c[6:]
            vid = self.device.virtual_display_id()
            if sub == "key":
                return self.key(args[0], int(args[1]) if len(args) > 1 else 0)
            if sub == "tap":
                return {"tap": [int(args[0]), int(args[1])], "display": vid,
                        "result": self.device.tap(args[0], args[1], vid).strip()}
            if sub == "swipe":
                return {"swipe": args[:4], "display": vid,
                        "result": self.device.swipe(*args[:5], vid).strip()}
            if sub == "text":
                return {"text": " ".join(args), "display": vid,
                        "result": self.device.text(" ".join(args), vid).strip()}
            raise CommandError(f"unknown input command {sub!r}")
        raise CommandError(f"unknown command {cmd!r}; use 'help'")
