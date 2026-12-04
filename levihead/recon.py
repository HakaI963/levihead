"""Static reverse-engineering report for the provided Minecraft binaries.

Everything here is real analysis of the on-disk files: ELF headers, build id,
imports/exports, APK contents, signature-rule matching against executable
mapped ranges, and a Capstone disassembly of each signature match.  No game
process is required.
"""

from __future__ import annotations

import json
import os
import re
import subprocess
import zipfile
from pathlib import Path
from typing import Any

from capstone import Cs, CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN

DEFAULT_RULES = Path(__file__).resolve().parent.parent / "data" / \
    "preloader_signature_rules_source.json"


def _run(cmd: list[str]) -> str:
    result = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    return result.stdout


def _build_id(lib: Path) -> str | None:
    text = _run(["readelf", "-n", str(lib)])
    m = re.search(r"Build ID:\s*([0-9a-fA-F]+)", text)
    return m.group(1) if m else None


def _program_headers(lib: Path) -> list[dict[str, Any]]:
    text = _run(["readelf", "-lW", str(lib)])
    out: list[dict[str, Any]] = []
    for line in text.splitlines():
        parts = line.split()
        if parts and parts[0] == "LOAD" and len(parts) >= 6:
            try:
                flags = "".join(p for p in parts[6:] if re.fullmatch(r"[RWE]{1,3}", p))
                out.append({"offset": int(parts[1], 16), "vaddr": int(parts[2], 16),
                            "filesz": int(parts[4], 16), "flags": flags})
            except ValueError:
                continue
    return out


def _needed(lib: Path) -> list[str]:
    text = _run(["readelf", "-d", str(lib)])
    return re.findall(r"\(NEEDED\)\s+Shared library: \[([^\]]+)\]", text)


def _dynamic_symbols(lib: Path) -> dict[str, Any]:
    text = _run(["readelf", "-Ws", str(lib)])
    defined = undefined = 0
    names: list[str] = []
    for line in text.splitlines():
        parts = line.split()
        if len(parts) >= 8 and parts[1].isdigit():
            ndx = parts[6]
            name = parts[7]
            if ndx != "UND":
                defined += 1
                if name and len(names) < 40 and ("minecraft" in name.lower() or
                                                  "android" in name.lower()):
                    names.append(name)
            else:
                undefined += 1
    return {"defined": defined, "undefined": undefined,
            "sample_android_symbols": names[:20]}


def _find_strings(data: bytes, tokens: list[bytes], limit: int = 40) -> dict[str, int]:
    out: dict[str, int] = {}
    for token in tokens:
        pos = data.find(token)
        if pos >= 0:
            out[token.decode(errors="replace")] = pos
        if len(out) >= limit:
            break
    return out


def _signature_rules(rules_path: Path, version: str) -> dict[str, str] | None:
    if not rules_path.is_file():
        return None
    data = json.loads(rules_path.read_text(encoding="utf-8"))
    # Rules are ordered from newest to oldest with a 'min' version gate.
    target = tuple(int(v) for v in version.split(".")[:4])
    target = target + (0,) * (4 - len(target))
    best_min: tuple[int, ...] = (-1, -1, -1, -1)
    best: dict[str, str] | None = None
    for rule in data.get("rules", []):
        minimum = tuple(int(v) for v in re.findall(r"\d+", rule.get("min", "0")))
        minimum = (minimum + (0, 0, 0, 0))[:4]
        if minimum <= target and minimum > best_min:
            best_min, best = minimum, rule.get("sigs")
    return best


def _compile_pattern(spec: str) -> re.Pattern[bytes] | None:
    parts = spec.split()
    if not parts:
        return None
    out = bytearray()
    for token in parts:
        if token == "?":
            out += b"."
        else:
            try:
                out.append(int(token, 16))
            except ValueError:
                return None
    return re.compile(bytes(out), re.DOTALL)


def scan_signatures(lib: Path, sigs: dict[str, str]) -> dict[str, Any]:
    """Resolve wildcard prologue signatures inside executable PT_LOAD ranges."""
    if not sigs:
        return {}
    phdrs = [p for p in _program_headers(lib) if "E" in p["flags"]]
    if not phdrs:
        return {}
    data = lib.read_bytes()
    md = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
    results: dict[str, Any] = {}
    for name, spec in sigs.items():
        pattern = _compile_pattern(spec)
        if pattern is None:
            continue
        matches: list[dict[str, Any]] = []
        for ph in phdrs:
            start, end = ph["offset"], ph["offset"] + ph["filesz"]
            blob = data[start:end]
            for m in pattern.finditer(blob):
                rva = ph["vaddr"] + m.start()
                snippet = blob[m.start():m.start() + 32]
                disasm = [f"{i.address:x}: {i.mnemonic} {i.op_str}"
                          for i in md.disasm(snippet, rva)]
                matches.append({"rva": hex(rva), "file_offset": hex(start + m.start()),
                                "bytes": snippet[:16].hex(), "disasm": disasm[:6]})
        results[name] = {"unique": len(matches) == 1, "matches": matches[:5],
                         "count": len(matches)}
    return results


def _apk_report(apk: Path) -> dict[str, Any]:
    if not apk.is_file():
        return {"error": "missing"}
    with zipfile.ZipFile(apk) as zf:
        names = zf.namelist()
        libs = [n for n in names if n.endswith(".so")]
        dex = [n for n in names if n.endswith(".dex")]
        version = None
        for name in names:
            if name.endswith(".so") and "libminecraftpe" in name:
                version = None
        manifest = "AndroidManifest.xml" in names
        result: dict[str, Any] = {
            "entries": len(names), "native_libraries": libs[:30],
            "dex_files": dex, "has_manifest": manifest,
            "size_bytes": apk.stat().st_size,
        }
        # dex strings are plain UTF-8 in the string pool; a raw scan is enough
        for name in dex[:1]:
            try:
                blob = zf.read(name)
                hits = _find_strings(blob, [
                    b"com/mojang/minecraftpe/MainActivity",
                    b"libminecraftpe.so", b"android_main",
                    b"onCreate", b"nativeKeyHandler", b"minecraftpe",
                ])
                result["dex_string_hits"] = hits
            except Exception:
                pass
        return result


def recon(lib: Path, apk: Path, out_dir: Path,
          rules_path: Path = DEFAULT_RULES) -> dict[str, Any]:
    out_dir.mkdir(parents=True, exist_ok=True)
    report: dict[str, Any] = {
        "target": {"lib": str(lib), "apk": str(apk)},
        "minecraft_version": "1.26.66.1",
    }
    if lib.is_file():
        data = lib.read_bytes()
        header = _run(["readelf", "-h", str(lib)])
        m = re.search(r"Machine:\s+(.+)", header)
        report["elf"] = {
            "size_bytes": lib.stat().st_size,
            "machine": m.group(1).strip() if m else "unknown",
            "build_id": _build_id(lib),
            "needed": _needed(lib),
            "program_headers": _program_headers(lib),
            "symbols": _dynamic_symbols(lib),
            "string_hits": _find_strings(data, [
                b"1.26.66", b"1.26.66.1", b"libminecraftpe.so",
                b"ClientInstance", b"android_main", b"minecraftpe",
                b"block_definitions", b"blocks.json", b"terrain_texture.json",
                b"LevelDB", b"Bedrock", b"Mojang",
            ]),
        }
        sigs = _signature_rules(rules_path, "1.26.66.1")
        report["preloader_signatures"] = scan_signatures(lib, sigs or {})
    report["apk"] = _apk_report(apk)
    path = out_dir / "recon.json"
    path.write_text(json.dumps(report, indent=2), encoding="utf-8")
    report["report_path"] = str(path)
    return report
