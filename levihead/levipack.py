"""`.levipack` manifest rules, ported from LeviLauncher.

Parsing/version-matching mirrors ``ModManager.java`` of
LiteLDev/LeviLauncher-Android so a pack that validates here follows the
same rules on a device.
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from typing import Any

from .protocol import CommandError

PRELOAD_NATIVE = "preload-native"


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
        )

    def info(self) -> dict[str, Any]:
        return {
            "type": self.type, "name": self.name, "entry": self.entry,
            "minecraft_versions": self.minecraft_versions,
            "author": self.author, "version": self.version,
            "icon": self.icon, "description": self.description,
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
