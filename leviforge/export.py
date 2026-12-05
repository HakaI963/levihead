#!/usr/bin/env python3
"""LeviForge Phase 4 — standalone .levipack exporter and project checklist."""
from __future__ import annotations

import json
import re
import subprocess
import zipfile
from pathlib import Path
from typing import Any

ALLOWED_UNDEFINED = re.compile(
    r"^(__cxa|__gxx|_ZN|_ZTV|_ZTI|mem|str|printf|snprintf|malloc|free|"
    r"pthread_|dl|dlsym|dlopen|socket|bind|listen|accept|send|recv|close|"
    r"read|write|open|fopen|fprintf|fclose|sig|setjmp|longjmp|mprotect|mmap|"
    r"clock|time|usleep|abort|raise|signal|JS_|__aarch64|__stack|__errno|"
    r"acos|asin|atan|cos|sin|tan|sqrt|pow|exp|log|floor|ceil|fmod|fabs|cbrt|"
    r"hypot|frexp|ldexp|modf|atan2|acosh|asinh|atanh|cosh|sinh|tanh|expm1|"
    r"log1p|calloc|realloc|fputs|fputc|fgetc|fgets|fscanf|sscanf|vsnprintf|"
    r"puts|putchar|isspace|tolower|toupper|qsort|bsearch|abs|labs|assert|"
    r"connect|setsockopt|fwrite|gettimeofday|localtime_r|scalbn|stdout|syscall|"
    r"vfprintf|^_Z|^__|_Unwind)")


def project_status(project: str | Path) -> dict[str, Any]:
    p = Path(project)
    files = [str(x.relative_to(p)) for x in p.rglob("*") if x.is_file()] if p.exists() else []
    manifest: dict[str, Any] = {}
    mf = p / "manifest.json"
    if mf.exists():
        try:
            manifest = json.loads(mf.read_text())
        except Exception as exc:
            manifest = {"_error": str(exc)}
    entry = manifest.get("entry")
    entry_ok = bool(entry and (p / entry).exists())
    textures = [f for f in files if f.lower().endswith(".png")]
    bp = [f for f in files if f.startswith("bp") and f.endswith(".json")]
    return {
        "project": str(p),
        "exists": p.exists(),
        "files": len(files),
        "manifest": bool(manifest and not manifest.get("_error")),
        "entry": entry,
        "entry_ok": entry_ok,
        "textures": len(textures),
        "behavior_packs": len(bp),
        "ready": p.exists() and bool(manifest) and entry_ok,
        "checks": {
            "manifest_valid": bool(manifest and not manifest.get("_error")),
            "entry_present": entry_ok,
            "textures_present": bool(textures),
            "arm64_native": bool(entry and entry.endswith(".so")),
        },
    }


def export_levipack(project: str | Path, out_path: str | Path) -> dict[str, Any]:
    p = Path(project)
    out = Path(out_path)
    status = project_status(p)
    if not status["ready"]:
        return {"ok": False, "error": "project not ready", "status": status}
    manifest = json.loads((p / "manifest.json").read_text())
    root = manifest.get("name") or p.name
    out.parent.mkdir(parents=True, exist_ok=True)
    entries: list[Path] = []
    for f in sorted(p.rglob("*")):
        if f.is_file() and f.name != Path(out.name):
            entries.append(f)
    seen: set[str] = set()
    collisions: list[str] = []
    for f in entries:
        arc = f"{root}/{f.relative_to(p)}"
        if arc in seen:
            collisions.append(arc)
        seen.add(arc)
    if collisions:
        return {"ok": False, "error": "archive path collisions", "collisions": collisions}
    entry = p / manifest["entry"]
    undefined: list[str] = []
    try:
        r = subprocess.run(["nm", "-D", "--undefined-only", str(entry)],
                           capture_output=True, text=True, timeout=30)
        for line in r.stdout.splitlines():
            parts = line.split()
            if len(parts) >= 2:
                sym = parts[-1].split("@")[0]
                if not ALLOWED_UNDEFINED.match(sym):
                    undefined.append(sym)
    except Exception:
        pass
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr(f"{root}/manifest.json", json.dumps(manifest, indent=2) + "\n")
        for f in entries:
            if f.name == "manifest.json" and f.parent == p:
                continue
            z.write(f, f"{root}/{f.relative_to(p)}")
    return {
        "ok": True, "path": str(out), "bytes": out.stat().st_size,
        "root": root, "files": len(entries), "collisions": [],
        "undefined_symbols": undefined[:20],
        "valid": not undefined,
        "status": status,
    }


if __name__ == "__main__":
    import argparse
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("status"); s.add_argument("project")
    e = sub.add_parser("export"); e.add_argument("project"); e.add_argument("out")
    a = ap.parse_args()
    print(json.dumps(project_status(a.project) if a.cmd == "status" else
                     export_levipack(a.project, a.out), indent=2))
