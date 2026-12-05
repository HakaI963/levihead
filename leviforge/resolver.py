#!/usr/bin/env python3
"""LeviForge RVA resolver.

Resolves every hook target from /emulated/libminecraftpe-1.26.66.so using:
  - ELF build ID (cache key),
  - .eh_frame_hdr FDE starts,
  - RTTI vtable map,
  - unique 32-byte prologue signatures,
  - .rodata string xrefs (ADRP + ADD).

No phase may hardcode an unverified RVA.  Output is cached in
forge_offsets/<build-id>.json and consumed by build_host.py.
"""
from __future__ import annotations

import hashlib
import json
import mmap
import re
import struct
import subprocess
from pathlib import Path

import numpy as np

LIB = Path("/emulated/libminecraftpe-1.26.66.so")
ROOT = Path(__file__).resolve().parent.parent
CACHE = ROOT / "forge_offsets"


def build_id() -> str:
    out = subprocess.run(["readelf", "-n", str(LIB)],
                         capture_output=True, text=True, check=True).stdout
    m = re.search(r"Build ID:\s*([0-9a-f]+)", out, re.I)
    if not m:
        raise RuntimeError("no build id")
    return m.group(1).lower()


def fde_starts(mm: mmap.mmap) -> np.ndarray:
    # GNU_EH_FRAME_hdr: version, encodings, eh_frame_ptr, fde_count, table.
    base = 0x40f7dc4  # verified from readelf -lW for this exact library
    if mm[base] != 1:
        raise RuntimeError("unexpected .eh_frame_hdr version")
    count = struct.unpack_from("<I", mm, base + 8)[0]
    table = base + 12
    arr = np.frombuffer(mm[table:table + count * 8], dtype="<i4").reshape(-1, 2)
    # DW_EH_PE_datarel is relative to the .eh_frame_hdr section start.
    return base + arr[:, 0].astype(np.int64)


def sig(mm: mmap.mmap, addr: int, n: int = 32) -> str:
    return " ".join(f"{b:02x}" for b in mm[addr:addr + n])


def unique(mm: mmap.mmap, pattern: str) -> bool:
    raw = bytes(int(x, 16) for x in pattern.split())
    first = mm.find(raw)
    return first >= 0 and mm.find(raw, first + 1) < 0


def string_vas(mm: mmap.mmap, text: str) -> list[int]:
    needle = text.encode()
    out: list[int] = []
    p = mm.find(needle)
    while p >= 0:
        out.append(p)
        p = mm.find(needle, p + 1)
    return out


def adrp_add_xrefs(mm: mmap.mmap, va: int, text_end: int = 0x13687520) -> list[int]:
    w = np.frombuffer(mm[:text_end], dtype="<u4")
    adrp = (w & np.uint32(0x9F000000)) == np.uint32(0x90000000)
    idx = np.flatnonzero(adrp)
    hi = ((w[idx] >> 5) & 0x7FFFF).astype(np.int64)
    lo = ((w[idx] >> 29) & 3).astype(np.int64)
    imm = (hi << 2) | lo
    imm = np.where(imm & (1 << 20), imm - (1 << 21), imm)
    tgt = ((idx.astype(np.int64) * 4) & ~np.int64(0xFFF)) + (imm << 12)
    rd = (w[idx] & 0x1f).astype(np.int64)
    out: list[int] = []
    for j in np.flatnonzero(tgt == (va & ~0xFFF)):
        i = int(idx[j])
        add = int(w[i + 1])
        if (add & 0xFF800000) != 0x91000000:
            continue
        if ((add >> 5) & 0x1f) != int(rd[j]) or ((add >> 22) & 1):
            continue
        if int(tgt[j]) + ((add >> 10) & 0xfff) == va:
            out.append(i * 4)
    return out


def nearest_fde(starts: np.ndarray, addr: int) -> int:
    i = np.searchsorted(starts, addr, side="right") - 1
    return int(starts[i]) if i >= 0 else 0


def main() -> int:
    bid = build_id()
    CACHE.mkdir(parents=True, exist_ok=True)
    f = LIB.open("rb")
    mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    starts = fde_starts(mm)
    vt = json.loads((ROOT / "re" / "vtables-1.26.66.json").read_text())

    resolved: dict[str, dict] = {"build_id": bid, "targets": {}, "xrefs": {}}

    def add(name: str, addr: int, kind: str) -> None:
        ok_fde = nearest_fde(starts, addr) == addr
        chosen_n, s = 32, sig(mm, addr, 32)
        for n in (48, 64, 96, 128, 160):
            candidate = sig(mm, addr, n)
            if unique(mm, candidate):
                chosen_n, s = n, candidate
                break
        resolved["targets"][name] = {
            "rva": hex(addr), "fde_start": ok_fde,
            "signature": s, "signature_len": chosen_n,
            "signature_unique": unique(mm, s),
            "kind": kind,
        }

    # Verified exact targets: shared ScreenController slot 20 and HUD slot 7.
    add("screen_tick", vt["MinecraftScreenController"][0]["vfuncs"][20], "vtable")
    add("hud_update", vt["HudScreenController"][0]["vfuncs"][7], "vtable")

    # String xrefs used by Phase 1/2 native inspectors.
    for name, text in (("chest", "minecraft:chest"),
                       ("command_output", "commands.generic"),
                       ("asset_contents", "contents.json"),
                       ("swapbuffers", "eglSwapBuffers")):
        vas = string_vas(mm, text)
        xs: list[dict] = []
        for va in vas[:12]:
            for a in adrp_add_xrefs(mm, va)[:12]:
                fde = nearest_fde(starts, a)
                if not fde:
                    continue
                s = sig(mm, fde)
                xs.append({"string": text, "string_va": hex(va),
                           "xref": hex(a), "fde": hex(fde),
                           "signature": s,
                           "signature_unique": unique(mm, s)})
        resolved["xrefs"][name] = xs[:16]
        resolved.setdefault("string_vas", {})[text] = [hex(v) for v in vas[:8]]

    out = CACHE / f"{bid}.json"
    out.write_text(json.dumps(resolved, indent=2) + "\n")
    print("build_id", bid, "fde", len(starts))
    for k, v in resolved["targets"].items():
        print(k, v["rva"], "fde", v["fde_start"], "unique", v["signature_unique"])
    for k, xs in resolved["xrefs"].items():
        print(k, "xrefs", len(xs), [x["fde"] for x in xs[:4]])
    print("cached", out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
