#!/usr/bin/env python3
"""LeviForge Phase 3 — offline Java->Bedrock converter and software preview.

Pure Python + numpy + Pillow. No X11/OpenGL/Blender. Runs in the chroot.
"""
from __future__ import annotations

import io
import json
import math
import zipfile
from pathlib import Path
from typing import Any

import numpy as np
from PIL import Image, ImageChops, ImageDraw, ImageStat

SIDES = ("up", "down", "north", "south", "east", "west")
FACE_SHADE = {"up": 1.0, "down": 0.5, "north": 0.8, "south": 0.8,
              "east": 0.6, "west": 0.6}
BROWN_FALLBACK = ((90, 65, 40), (110, 80, 50))
MAGENTA = (255, 0, 255)


def alpha_method(path: Path) -> str:
    with Image.open(path) as img:
        a = np.asarray(img.convert("RGBA"))[:, :, 3]
    if np.all(a == 255):
        return "opaque"
    if set(np.unique(a)).issubset({0, 255}):
        return "alpha_test"
    return "blend"


def convert_java_mod(jar_path: str | Path, out_dir: str | Path) -> dict[str, Any]:
    jar = Path(jar_path)
    out = Path(out_dir)
    out.mkdir(parents=True, exist_ok=True)
    (out / "bp" / "blocks").mkdir(parents=True, exist_ok=True)
    (out / "rp" / "models" / "blocks").mkdir(parents=True, exist_ok=True)
    (out / "rp" / "textures" / "blocks").mkdir(parents=True, exist_ok=True)
    result: dict[str, Any] = {"source": str(jar), "blocks": [], "archetypes": []}
    with zipfile.ZipFile(jar) as z:
        names = z.namelist()
        textures: dict[str, str] = {}
        for n in names:
            if n.endswith(".png") and "/textures/" in n:
                raw = z.read(n)
                name = Path(n).name
                dest = out / "rp" / "textures" / "blocks" / name
                dest.write_bytes(raw)
                textures[name] = name[:-4]
        for n in names:
            if not n.endswith(".json") or "/models/block/" not in n:
                continue
            model = json.loads(z.read(n))
            stem = Path(n).stem
            elements = model.get("elements") or []
            if not elements:
                result["archetypes"].append({"model": stem, "type": "native-preregistered"})
                continue
            texkey = model.get("textures", {}).get("0", "")
            tex_name = texkey.split("/")[-1] + ".png" if "/" in texkey else texkey + ".png"
            method = alpha_method(out / "rp" / "textures" / "blocks" / tex_name) \
                if tex_name in textures else "opaque"
            cubes = []
            for el in elements:
                frm = el.get("from", [0, 0, 0]); to = el.get("to", [16, 16, 16])
                cubes.append({
                    "origin": frm,
                    "size": [to[i] - frm[i] for i in range(3)],
                    "uv": el.get("faces", {}).get("north", {}).get("uv", [0, 0, 16, 16]),
                })
            geo = {
                "format_version": "1.20.0",
                f"geometry.{stem}": {
                    "texturewidth": 16, "textureheight": 16,
                    "bones": [{"name": "body", "cubes": cubes}],
                },
            }
            (out / "rp" / "models" / "blocks" / f"{stem}.geo.json").write_text(
                json.dumps(geo, indent=2) + "\n")
            block = {
                "format_version": "1.26.50",
                "minecraft:block": {
                    "description": {"identifier": stem},
                    "components": {
                        "minecraft:geometry": f"geometry.{stem}",
                        "minecraft:material_instances": {
                            "*": {"texture": texkey.split("/")[-1],
                                  "render_method": method},
                        },
                    },
                },
            }
            (out / "bp" / "blocks" / f"{stem}.json").write_text(
                json.dumps(block, indent=2) + "\n")
            result["blocks"].append({
                "id": stem, "model": f"{stem}.geo.json", "texture": tex_name,
                "render_method": method,
                "archetype": "cube" if len(cubes) == 1 and
                    all(cubes[0]["size"][i] == 16 for i in range(3)) else "custom-geo",
            })
    (out / "conversion.json").write_text(json.dumps(result, indent=2) + "\n")
    return result


def _sample(img: Image.Image, uv: list[float], shade: float) -> tuple[int, int, int]:
    if img is None:
        return tuple(int(128 * shade) for _ in range(3))
    w, h = img.size
    u1, v1, u2, v2 = uv
    cx = int(np.clip((u1 + u2) / 2, 0, 15) / 16 * w)
    cy = int(np.clip((v1 + v2) / 2, 0, 15) / 16 * h)
    px = img.getpixel((min(cx, w - 1), min(cy, h - 1)))
    return tuple(int(min(255, (px[i] if i < len(px) else 128) * shade)) for i in range(3))


def render_preview(model_path: str | Path, texture_path: str | Path,
                   out_dir: str | Path, size: int = 256) -> dict[str, str]:
    model = json.loads(Path(model_path).read_text())
    out = Path(out_dir); out.mkdir(parents=True, exist_ok=True)
    tex = Image.open(texture_path).convert("RGBA") if Path(texture_path).exists() else None
    geo_key = next((k for k in model if k.startswith("geometry.")), None)
    cubes = model.get(geo_key, {}).get("bones", [{}])[0].get("cubes", [{}])
    cube = cubes[0]
    origin = cube.get("origin", [0, 0, 0]); dim = cube.get("size", [16, 16, 16])
    uv = cube.get("uv", [0, 0, 16, 16])
    x0, y0, z0 = origin; x1, y1, z1 = (origin[i] + dim[i] for i in range(3))
    verts = {
        "000": (x0, y0, z0), "100": (x1, y0, z0), "110": (x1, y1, z0),
        "010": (x0, y1, z0), "001": (x0, y0, z1), "101": (x1, y0, z1),
        "111": (x1, y1, z1), "011": (x0, y1, z1),
    }

    def project(p: tuple[float, float, float], view: str = "iso") -> tuple[float, float]:
        x, y, z = p
        if view == "iso":
            return (size / 2 + (x - z) * size / 80,
                    size * 0.72 + (x + z) * size / 160 - y * size / 80)
        if view == "front":
            return (size / 2 + (x - 8) * size / 24, size / 2 + (8 - y) * size / 24)
        if view == "side":
            return (size / 2 + (z - 8) * size / 24, size / 2 + (8 - y) * size / 24)
        return (size / 2 + (x - 8) * size / 24, size / 2 + (8 - z) * size / 24)

    faces = [
        (["011", "111", "110", "010"], "up"),
        (["000", "100", "101", "001"], "down"),
        (["000", "010", "110", "100"], "north"),
        (["001", "101", "111", "011"], "south"),
        (["100", "110", "111", "101"], "east"),
        (["000", "001", "011", "010"], "west"),
    ]

    def draw(view: str) -> Image.Image:
        im = Image.new("RGBA", (size, size), (12, 14, 20, 255))
        d = ImageDraw.Draw(im)
        order = sorted(faces, key=lambda f: sum(project(verts[v], view)[1] for v in f[0]))
        for idx, (keys, face) in enumerate(order):
            pts = [project(verts[k], view) for k in keys]
            col = _sample(tex, uv, FACE_SHADE[face])
            d.polygon(pts, fill=col + (255,), outline=(30, 30, 30, 255))
        return im

    iso = draw("iso"); iso.save(out / "preview_iso.png")
    views = [draw(v) for v in ("iso", "front", "side", "top")]
    gui = Image.new("RGBA", (128, 128), (35, 38, 45, 255))
    d = ImageDraw.Draw(gui)
    d.rectangle((8, 8, 119, 119), outline=(190, 190, 190, 255), width=3)
    small = iso.resize((96, 96), Image.Resampling.NEAREST)
    gui.paste(small, (16, 16))
    gui.save(out / "preview_gui.png")
    sheet = Image.new("RGBA", (size * 3, size * 2), (20, 22, 28, 255))
    for i, v in enumerate(views):
        sheet.paste(v, ((i % 3) * size, (i // 3) * size))
    sheet.paste(gui.resize((size, size)), (size * 2, size))
    uvimg = (tex or Image.new("RGBA", (16, 16), (128, 128, 128, 255)))
    sheet.paste(uvimg.resize((size, size), Image.Resampling.NEAREST), (0, size))
    sheet.save(out / "preview_sheet.png")
    return {"iso": str(out / "preview_iso.png"), "gui": str(out / "preview_gui.png"),
            "sheet": str(out / "preview_sheet.png")}


def verify_visual(block_id: str, preview_png: str | Path, game_ss_png: str | Path,
                  out_dir: str | Path) -> dict[str, Any]:
    out = Path(out_dir); out.mkdir(parents=True, exist_ok=True)
    exp = Image.open(preview_png).convert("RGB")
    got = Image.open(game_ss_png).convert("RGB")
    a = np.asarray(exp.resize((128, 128))).astype(np.int16)
    b = np.asarray(got.resize((128, 128))).astype(np.int16)
    diff = np.abs(a - b).mean()
    magenta = int(np.sum(np.all(b > np.array(MAGENTA) - 12, axis=2)))
    brown = 0
    for c in BROWN_FALLBACK:
        brown += int(np.sum(np.all(np.abs(b - np.array(c)) < 10, axis=2)))
    sky_leak = int(np.sum((b[:, :, 2] > 180) & (b[:, :, 0] < 150) &
                          (b[:, :, 1] > 150)))
    edge_exp = float(ImageStat.Stat(ImageChops.difference(
        exp.convert("L").resize((128, 128)),
        exp.convert("L").resize((128, 128)).filter(__import__("PIL.ImageFilter", fromlist=["GaussianBlur"]).GaussianBlur(1))
    )).mean[0])
    checks = {
        "missing_texture": magenta < 32,
        "brown_fallback": brown < 200,
        "xray_sky_leak": sky_leak < 400,
        "silhouette": edge_exp > 0.5,
    }
    side = Image.new("RGB", (256, 128))
    side.paste(exp.resize((128, 128)), (0, 0))
    side.paste(got.resize((128, 128)), (128, 0))
    side.save(out / "diff_report.png")
    result = {"block": block_id, "ok": all(checks.values()), "checks": checks,
              "mean_diff": round(float(diff), 3),
              "report": str(out / "diff_report.png")}
    (out / "verify.json").write_text(json.dumps(result, indent=2) + "\n")
    return result


if __name__ == "__main__":
    import argparse
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("convert"); c.add_argument("jar"); c.add_argument("out")
    r = sub.add_parser("render"); r.add_argument("model"); r.add_argument("texture"); r.add_argument("out")
    v = sub.add_parser("verify"); v.add_argument("id"); v.add_argument("preview"); v.add_argument("shot"); v.add_argument("out")
    a = ap.parse_args()
    if a.cmd == "convert":
        print(json.dumps(convert_java_mod(a.jar, a.out), indent=2))
    elif a.cmd == "render":
        print(json.dumps(render_preview(a.model, a.texture, a.out), indent=2))
    else:
        print(json.dumps(verify_visual(a.id, a.preview, a.shot, a.out), indent=2))
