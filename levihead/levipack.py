"""`.levipack` installation and manifest rules, ported from LeviLauncher.

The parsing/version-matching/cache-fingerprint logic mirrors
``ModManager.java`` and ``ModNativeLoader.java`` of LiteLDev/LeviLauncher-Android
so a pack that works here follows the same rules on a device.  The only
extension is ``headless_entry``: an optional Python entry point that lets the
same pack be executed by levihead's local voxel engine when no Android runtime
is available.  Device-ready packs can omit it.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import zipfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from .protocol import CommandError

PRELOAD_NATIVE = "preload-native"
CACHE_MANIFEST_VERSION = 4
FORBIDDEN_SUFFIXES = (".png", ".jpg", ".jpeg", ".webp", ".apk")
FORBIDDEN_DIRS = ("resource_packs", "behavior_packs", "resources")


@dataclass
class Manifest:
    type: str
    name: str
    entry: str
    minecraft_versions: list[str] = field(default_factory=list)
    author: str = "Unknown"
    version: str = "1.0.0"
    icon: str = ""
    description: str = ""
    headless_entry: str | None = None
    raw: dict[str, Any] = field(default_factory=dict)

    @classmethod
    def parse(cls, data: dict[str, Any]) -> "Manifest":
        if not isinstance(data, dict):
            raise CommandError("manifest.json must be a JSON object")
        if data.get("type") != PRELOAD_NATIVE:
            raise CommandError(f"unsupported manifest type {data.get('type')!r}; "
                               f"expected {PRELOAD_NATIVE!r}")
        entry = sanitize_entry(data.get("entry"))
        if not entry or not entry.lower().endswith(".so"):
            raise CommandError("manifest 'entry' must be a safe relative .so path")
        versions = data.get("minecraft_versions", [])
        if isinstance(versions, (str, int, float)):
            versions = [versions]
        if not isinstance(versions, list):
            versions = []
        return cls(
            type=PRELOAD_NATIVE,
            name=str(data.get("name") or "").strip() or "mod",
            entry=entry,
            minecraft_versions=[str(v).strip() for v in versions if str(v).strip()],
            author=str(data.get("author") or "Unknown"),
            version=str(data.get("version") or "1.0.0"),
            icon=str(data.get("icon") or ""),
            description=str(data.get("description") or ""),
            headless_entry=(sanitize_entry(data.get("headless_entry"))
                            if data.get("headless_entry") else None),
            raw=data,
        )

    def info(self) -> dict[str, Any]:
        return {
            "type": self.type, "name": self.name, "entry": self.entry,
            "minecraft_versions": self.minecraft_versions,
            "author": self.author, "version": self.version,
            "icon": self.icon, "description": self.description,
            "headless_entry": self.headless_entry,
        }


def sanitize_entry(value: Any) -> str | None:
    """Same path rules as ModManager.sanitizeEntryPath."""
    if not isinstance(value, str):
        return None
    normalized = value.strip().replace("\\", "/")
    if not normalized or normalized.startswith("/"):
        return None
    for part in normalized.split("/"):
        if part in ("", ".", ".."):
            return None
    return normalized


def compare_versions(left: str, right: str) -> int:
    a, b = left.split("."), right.split(".")
    for i in range(max(len(a), len(b))):
        lv = int(a[i]) if i < len(a) and a[i].isdigit() else 0
        rv = int(b[i]) if i < len(b) and b[i].isdigit() else 0
        if lv != rv:
            return (lv > rv) - (lv < rv)
    return 0


def matches_pattern(pattern: str, version: str) -> bool:
    if pattern.startswith(">="):
        minimum = pattern[2:].strip()
        return bool(minimum) and compare_versions(version, minimum) >= 0
    if "*" not in pattern and "x" not in pattern.lower():
        return version == pattern
    expression = ["^"]
    chars = list(pattern)
    for i, ch in enumerate(chars):
        if ch == "*":
            expression.append(".*")
        elif ch in ("x", "X"):
            whole = ((i == 0 or chars[i - 1] == ".") and
                     (i == len(chars) - 1 or chars[i + 1] == "."))
            expression.append(r"\d+" if whole else r"\d")
        else:
            expression.append(re.escape(ch))
    expression.append("$")
    return re.match("".join(expression), version) is not None


def is_compatible(manifest: Manifest, version: str) -> bool:
    patterns = [p for p in manifest.minecraft_versions if p]
    if not patterns:
        return True
    return any(matches_pattern(p, version) for p in patterns)


@dataclass
class InstalledMod:
    id: str
    root: Path
    manifest: Manifest
    enabled: bool = True

    def info(self) -> dict[str, Any]:
        return {
            "id": self.id, "name": self.manifest.name,
            "version": self.manifest.version, "author": self.manifest.author,
            "entry": self.manifest.entry,
            "minecraft_versions": self.manifest.minecraft_versions,
            "enabled": self.enabled,
            "headless_entry": self.manifest.headless_entry,
            "path": str(self.root),
        }


class LevipackManager:
    """Manages both launcher mod directories plus an optional isolated sandbox root."""

    def __init__(self, root: Path, minecraft_version: str = "1.26.66.1",
                 strict_layout: bool = True) -> None:
        self.root = Path(root)
        self.minecraft_version = minecraft_version
        self.strict_layout = strict_layout
        # Mirrors the two locations described in the launcher README.
        media = self.root / "Android" / "media" / "org.levimc.launcher" / "minecraft"
        self.mods_dir = media / "com.mojang.minecraftpe" / "mods"
        self.version_mods_dir = media / minecraft_version / "mods"
        self.cache_dir = self.root / "levihead" / "cache" / "mods"
        self.config_file = self.mods_dir / "mods_config.json"
        for d in (self.mods_dir, self.version_mods_dir, self.cache_dir):
            d.mkdir(parents=True, exist_ok=True)

    # -- validation -------------------------------------------------------
    def validate(self, levipack: Path) -> dict[str, Any]:
        path = Path(levipack)
        errors: list[str] = []
        warnings: list[str] = []
        if not path.is_file():
            return {"ok": False, "errors": [f"not a file: {path}"], "warnings": []}
        try:
            with zipfile.ZipFile(path) as zf:
                names = [n for n in zf.namelist() if not n.endswith("/")]
        except zipfile.BadZipFile as exc:
            return {"ok": False, "errors": [f"bad zip: {exc}"], "warnings": []}
        if not names:
            errors.append("archive is empty")
            return {"ok": False, "errors": errors, "warnings": warnings}
        roots = {n.split("/", 1)[0] for n in names}
        if len(roots) != 1:
            errors.append(f"archive must have exactly one root folder, got {sorted(roots)}")
            return {"ok": False, "errors": errors, "warnings": warnings}
        root_name = next(iter(roots))
        if "/" in root_name or root_name in (".", ".."):
            errors.append(f"unsafe root folder {root_name!r}")
        manifest_path = f"{root_name}/manifest.json"
        if manifest_path not in names:
            errors.append("manifest.json missing at pack root")
            manifest = None
        else:
            with zipfile.ZipFile(path) as zf:
                try:
                    manifest = Manifest.parse(json.loads(zf.read(manifest_path)))
                except Exception as exc:
                    errors.append(f"invalid manifest: {exc}")
                    manifest = None
        if manifest is not None:
            if f"{root_name}/{manifest.entry}" not in names:
                errors.append(f"entry .so missing: {manifest.entry}")
            if manifest.headless_entry and f"{root_name}/{manifest.headless_entry}" not in names:
                warnings.append(f"headless entry missing: {manifest.headless_entry}")
            if not is_compatible(manifest, self.minecraft_version):
                warnings.append(f"version {self.minecraft_version} not listed in "
                                f"minecraft_versions={manifest.minecraft_versions}")
        for name in names:
            low = name.lower()
            parts = low.split("/")
            if any(p in FORBIDDEN_DIRS for p in parts[1:-1]):
                errors.append(f"forbidden pack folder in {name}")
            if low.endswith(FORBIDDEN_SUFFIXES) and not low.endswith(".levipack"):
                errors.append(f"forbidden file in .levipack: {name}")
            if low.endswith(".json") and any("ui" in p for p in parts[1:-1]):
                warnings.append(f"possible UI json: {name}")
        return {"ok": not errors, "errors": errors, "warnings": warnings,
                "root": root_name, "manifest": manifest.info() if manifest else None,
                "files": names}

    # -- config -----------------------------------------------------------
    def read_config(self) -> list[dict[str, Any]]:
        if not self.config_file.exists():
            return []
        try:
            data = json.loads(self.config_file.read_text(encoding="utf-8"))
            return data if isinstance(data, list) else []
        except Exception:
            return []

    def write_config(self, entries: list[dict[str, Any]]) -> None:
        self.config_file.parent.mkdir(parents=True, exist_ok=True)
        tmp = self.config_file.with_suffix(".tmp")
        tmp.write_text(json.dumps(entries, indent=2), encoding="utf-8")
        os.replace(tmp, self.config_file)

    def _sync_config(self, discovered: list[str]) -> None:
        entries = self.read_config()
        known = {e.get("name") for e in entries if isinstance(e, dict)}
        changed = False
        for mod_id in discovered:
            if mod_id not in known:
                entries.append({"name": mod_id, "enabled": True, "order": len(entries)})
                changed = True
        cleaned = [e for e in entries if isinstance(e, dict) and e.get("name") in discovered]
        if len(cleaned) != len(entries):
            changed = True
        if changed:
            self.write_config(cleaned)

    # -- install / scan ----------------------------------------------------
    def install(self, levipack: Path, force: bool = False) -> dict[str, Any]:
        result = self.validate(levipack)
        if not result["ok"]:
            raise CommandError("invalid .levipack: " + "; ".join(result["errors"]))
        root_name: str = result["root"]
        manifest: Manifest = Manifest.parse(
            json.loads(zipfile.ZipFile(levipack).read(f"{root_name}/manifest.json")))
        mod_id = root_name
        target = self.mods_dir / mod_id
        target2 = self.version_mods_dir / mod_id
        if (target.exists() or target2.exists()) and not force:
            raise CommandError(f"mod {mod_id} is already installed (use force=true)")
        for dest in (target, target2):
            if dest.exists():
                shutil.rmtree(dest)
            dest.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(levipack) as zf:
            prefix = root_name + "/"
            for info in zf.infolist():
                if info.is_dir() or not info.filename.startswith(prefix):
                    continue
                rel = info.filename[len(prefix):]
                if not rel:
                    continue
                for base in (target, target2):
                    out = base / rel
                    out.parent.mkdir(parents=True, exist_ok=True)
                    with zf.open(info) as src, open(out, "wb") as fh:
                        shutil.copyfileobj(src, fh)
        (target / "config").mkdir(exist_ok=True)
        (target2 / "config").mkdir(exist_ok=True)
        self._sync_config(self.discover_ids())
        self.prepare_cache(mod_id)
        return {"installed": mod_id, "name": manifest.name,
                "targets": [str(target), str(target2)],
                "entry": manifest.entry, "warnings": result["warnings"]}

    def discover_ids(self) -> list[str]:
        if not self.mods_dir.is_dir():
            return []
        return sorted(p.name for p in self.mods_dir.iterdir()
                      if p.is_dir() and (p / "manifest.json").is_file())

    def scan(self) -> list[InstalledMod]:
        config = {e.get("name"): e for e in self.read_config()
                  if isinstance(e, dict) and e.get("name")}
        mods: list[InstalledMod] = []
        for mod_id in self.discover_ids():
            root = self.mods_dir / mod_id
            try:
                manifest = Manifest.parse(
                    json.loads((root / "manifest.json").read_text(encoding="utf-8")))
            except Exception:
                continue
            if not (root / manifest.entry).is_file():
                continue
            entry = config.get(mod_id, {})
            mods.append(InstalledMod(
                mod_id, root, manifest,
                enabled=bool(entry.get("enabled", True))))
        self._sync_config([m.id for m in mods])
        return mods

    def get(self, mod_id: str) -> InstalledMod:
        for mod in self.scan():
            if mod.id == mod_id:
                return mod
        raise CommandError(f"mod {mod_id!r} is not installed")

    def set_enabled(self, mod_id: str, enabled: bool) -> dict[str, Any]:
        mod = self.get(mod_id)
        entries = self.read_config()
        for entry in entries:
            if entry.get("name") == mod_id:
                entry["enabled"] = bool(enabled)
        self.write_config(entries)
        return {"id": mod_id, "enabled": bool(enabled)}

    def uninstall(self, mod_id: str) -> bool:
        self.get(mod_id)
        for base in (self.mods_dir, self.version_mods_dir, self.cache_dir):
            target = base / mod_id
            if target.exists():
                shutil.rmtree(target)
        self._sync_config(self.discover_ids())
        return True

    # -- cache fingerprint (ModNativeLoader.java parity) ------------------
    def fingerprint(self, mod: InstalledMod) -> str:
        lines = [f"loader={CACHE_MANIFEST_VERSION}",
                 f"id={mod.id}", f"entry={mod.manifest.entry}"]
        files = [p for p in mod.root.rglob("*") if p.is_file()
                 and p.parent.name not in ("data", "config")]
        for p in sorted(files, key=lambda f: str(f.relative_to(mod.root))):
            st = p.stat()
            lines.append(f"file={p.relative_to(mod.root).as_posix()}|{st.st_size}|"
                         f"{int(st.st_mtime)}")
        return "\n".join(lines) + "\n"

    def prepare_cache(self, mod_id: str) -> dict[str, Any]:
        mod = self.get(mod_id)
        target = self.cache_dir / mod_id
        target.mkdir(parents=True, exist_ok=True)
        fp = self.fingerprint(mod)
        marker = target / ".mod_cache_manifest"
        marker.write_text(fp, encoding="utf-8")
        entry = target / mod.manifest.entry
        entry.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(mod.root / mod.manifest.entry, entry)
        entry.chmod(0o444)
        return {"id": mod_id, "cache": str(target), "fingerprint_sha256":
                __import__("hashlib").sha256(fp.encode()).hexdigest()}

    def load_status(self) -> list[dict[str, Any]]:
        out = []
        for mod in self.scan():
            cached = self.cache_dir / mod.id / ".mod_cache_manifest"
            out.append({
                **mod.info(),
                "compatible": is_compatible(mod.manifest, self.minecraft_version),
                "cached": cached.is_file() and
                          cached.read_text(encoding="utf-8") == self.fingerprint(mod),
                "entry_in_cache": (self.cache_dir / mod.id / mod.manifest.entry).is_file(),
            })
        return out
