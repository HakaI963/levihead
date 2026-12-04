"""Scene rendering: ANSI art for the TUI and real PNG screenshots for agents."""

from __future__ import annotations

import math
from pathlib import Path
from typing import Any

from .engine import BLOCKS, Engine, PLAYER_EYE, shade

_FACE_LIGHT = {None: 0.62, "x": 0.78, "y_top": 1.0, "y_bottom": 0.5, "z": 0.68}


class Renderer:
    def __init__(self, engine: Engine, width: int = 160, height: int = 90) -> None:
        self.engine = engine
        self.width = width
        self.height = height

    # -- core ray caster ---------------------------------------------------
    def rasterize(self, width: int, height: int) -> list[list[tuple[int, int, int]]]:
        engine = self.engine
        world = engine.world
        if world is None:
            return [[(12, 16, 24) for _ in range(width)] for _ in range(height)]
        p = engine.player
        fov = 1.20
        aspect = width / max(1, height)
        tan_x = math.tan(fov / 2)
        tan_y = tan_x / aspect
        sy, cy = math.sin(p.yaw), math.cos(p.yaw)
        sp, cp = math.sin(p.pitch), math.cos(p.pitch)
        ox, oy, oz = p.x, p.y + PLAYER_EYE, p.z
        t = world.time
        daylight = 0.32 + 0.68 * max(0.0, math.sin(math.pi * (t % 24000) / 24000))
        if world.weather == "rain":
            daylight *= 0.75
        sky_top = shade("#5b8fd6", daylight)
        sky_low = shade("#bcd7f2", daylight)
        rows: list[list[tuple[int, int, int]]] = []
        reach = 22.0
        step = 0.10
        for py in range(height):
            v = 1.0 - 2.0 * (py + 0.5) / height
            row: list[tuple[int, int, int]] = []
            for px in range(width):
                u = 2.0 * (px + 0.5) / width - 1.0
                # forward/right/up basis, then a pinhole ray through this pixel
                dx2 = sy * cp + u * tan_x * cy - v * tan_y * sy * sp
                dy2 = sp + v * tan_y * cp
                dz2 = -cy * cp + u * tan_x * sy + v * tan_y * cy * sp
                prev = (math.floor(ox), math.floor(oy), math.floor(oz))
                hit_color: tuple[int, int, int] | None = None
                for i in range(1, int(reach / step)):
                    d = i * step
                    x, y, z = (math.floor(ox + dx2 * d),
                               math.floor(oy + dy2 * d),
                               math.floor(oz + dz2 * d))
                    if (x, y, z) == prev:
                        continue
                    name = world.get(x, y, z)
                    block = BLOCKS.get(name)
                    if block and block.solid:
                        face = "x" if (x, z) != (prev[0], prev[2]) else (
                            "y_top" if y > prev[1] else "y_bottom" if y < prev[1] else "z")
                        light = _FACE_LIGHT.get(face, 0.7) * daylight
                        light += block.emit * (1.0 - daylight * 0.4)
                        fog = max(0.30, 1.0 - d / reach * 0.72)
                        hit_color = shade(block.color, light * fog)
                        if block.emit:
                            er, eg, eb = shade(block.color, block.emit)
                            hit_color = (max(hit_color[0], er),
                                         max(hit_color[1], eg),
                                         max(hit_color[2], eb))
                        break
                    prev = (x, y, z)
                if hit_color is None:
                    f = max(0.0, min(1.0, (v + 1.0) / 2.0))
                    hit_color = tuple(int(sky_low[i] * f + sky_top[i] * (1 - f))
                                      for i in range(3))
                row.append(hit_color)
            rows.append(row)
        return rows

    # -- terminal ---------------------------------------------------------
    def ansi(self, width: int = 72, height: int = 20) -> str:
        rows = self.rasterize(width, height)
        out: list[str] = []
        for row in rows:
            line = "".join(f"\x1b[48;2;{r};{g};{b}m  " for r, g, b in row)
            out.append(line + "\x1b[0m")
        return "\n".join(out)

    # -- screenshot -------------------------------------------------------
    def screenshot(self, path: str | Path, width: int = 200, height: int = 112,
                   scale: int = 4, hud: bool = True) -> dict[str, Any]:
        from PIL import Image, ImageDraw, ImageFont

        path = Path(path)
        path.parent.mkdir(parents=True, exist_ok=True)
        rows = self.rasterize(width, height)
        img = Image.new("RGB", (width, height))
        img.putdata([c for row in rows for c in row])
        img = img.resize((width * scale, height * scale), Image.Resampling.NEAREST)
        if hud:
            draw = ImageDraw.Draw(img)
            try:
                font = ImageFont.load_default()
            except Exception:
                font = None
            p = self.engine.player
            w = self.engine.world
            lines = [
                f"LeviHead  |  world: {w.name if w else '-'}",
                f"pos ({p.x:.1f}, {p.y:.1f}, {p.z:.1f})  yaw {math.degrees(p.yaw):.0f}  "
                f"pitch {math.degrees(p.pitch):.0f}",
                f"time {w.time if w else 0:>5}  held: {p.selected}  tick {self.engine.ticks}",
            ]
            y0 = 10
            for line in lines:
                draw.text((12, y0), line, fill=(255, 255, 255),
                          stroke_width=2, stroke_fill=(0, 0, 0), font=font)
                y0 += 18
            cx, cy = img.width // 2, img.height // 2
            draw.line((cx - 10, cy, cx - 3, cy), fill=(255, 255, 255), width=2)
            draw.line((cx + 3, cy, cx + 10, cy), fill=(255, 255, 255), width=2)
            draw.line((cx, cy - 10, cx, cy - 3), fill=(255, 255, 255), width=2)
            draw.line((cx, cy + 3, cx, cy + 10), fill=(255, 255, 255), width=2)
        img.save(path)
        return {"path": str(path), "width": img.width, "height": img.height,
                "bytes": path.stat().st_size}
