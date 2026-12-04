"""A small, deterministic voxel world and player simulation.

This is the local execution backend of levihead: it gives an AI agent a real
world to alter, a player that obeys physics, and a scene that can be rendered
both as ANSI art (TUI) and as a PNG screenshot.  It intentionally mirrors the
shape of a Bedrock world (block ids, tick time, inventory, raycast placement)
without needing Android, bionic, GLES or a device.
"""

from __future__ import annotations

import json
import math
import os
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable


@dataclass(frozen=True)
class Block:
    name: str
    ident: int
    color: str          # hex rgb
    solid: bool = True
    emit: float = 0.0   # emissive light 0..1


def _b(name: str, ident: int, color: str, solid: bool = True, emit: float = 0.0) -> Block:
    return Block(name, ident, color, solid, emit)


BLOCKS: dict[str, Block] = {b.name: b for b in [
    _b("air", 0, "#000000", False),
    _b("grass", 1, "#5f9e3a"),
    _b("dirt", 2, "#7c5433"),
    _b("stone", 3, "#8d8d8d"),
    _b("cobblestone", 4, "#6e6e6e"),
    _b("oak_planks", 5, "#b58b52"),
    _b("sand", 6, "#ded1a0"),
    _b("gravel", 7, "#8b8378"),
    _b("glass", 8, "#bfe9f2"),
    _b("oak_log", 9, "#7b5a35"),
    _b("oak_leaves", 10, "#4c8c3a"),
    _b("water", 11, "#3a6fd8", False),
    _b("bedrock", 12, "#242424"),
    _b("coal_ore", 13, "#4b4b4b"),
    _b("iron_ore", 14, "#a88876"),
    _b("gold_ore", 15, "#b6a043"),
    _b("diamond_ore", 16, "#5aa8a0"),
    _b("bricks", 17, "#9c5a47"),
    _b("glowstone", 18, "#ffd978", True, 0.95),
    _b("obsidian", 19, "#211b2c"),
    _b("snow", 20, "#f2f7fa"),
    _b("torch", 21, "#ffb02e", False, 0.85),
    _b("chest", 22, "#a5743a"),
    _b("furnace", 23, "#666666"),
    _b("tnt", 24, "#c0392b"),
    _b("white_wool", 25, "#f5f5f5"),
    _b("red_wool", 26, "#c93939"),
    _b("blue_wool", 27, "#3a5bd8"),
    _b("green_wool", 28, "#3f9b48"),
    _b("yellow_wool", 29, "#e6d33c"),
    _b("blue_cube", 30, "#2a7fff"),   # block added by the Levi mod template
]}

BLOCK_IDS = {b.ident: b.name for b in BLOCKS.values()}

DEFAULT_SELECTED = "grass"
REACH = 5.5
PLAYER_EYE = 1.62
PLAYER_HEIGHT = 1.8
PLAYER_RADIUS = 0.3


def _clamp(v: float, lo: float, hi: float) -> float:
    return max(lo, min(hi, v))


def _hex_rgb(value: str) -> tuple[int, int, int]:
    value = value.lstrip("#")
    return (int(value[0:2], 16), int(value[2:4], 16), int(value[4:6], 16))


def shade(color: str, factor: float) -> tuple[int, int, int]:
    r, g, b = _hex_rgb(color)
    return (int(_clamp(r * factor, 0, 255)),
            int(_clamp(g * factor, 0, 255)),
            int(_clamp(b * factor, 0, 255)))


@dataclass
class Player:
    x: float = 0.5
    y: float = 12.0
    z: float = 6.5
    yaw: float = 0.0            # radians, 0 looks toward -z
    pitch: float = -0.1
    vy: float = 0.0
    on_ground: bool = False
    fly: bool = False
    health: int = 20
    selected: str = DEFAULT_SELECTED
    inventory: dict[str, int] = field(default_factory=lambda: {
        "grass": 64, "dirt": 64, "stone": 64, "oak_planks": 64,
        "glass": 32, "glowstone": 16, "torch": 32, "blue_cube": 16,
    })

    def as_dict(self) -> dict[str, Any]:
        return {
            "pos": [round(self.x, 3), round(self.y, 3), round(self.z, 3)],
            "yaw": round(self.yaw, 4), "pitch": round(self.pitch, 4),
            "on_ground": self.on_ground, "fly": self.fly,
            "health": self.health, "selected": self.selected,
            "inventory": dict(self.inventory),
        }


class World:
    """Voxel store with deterministic, seed-based terrain."""

    def __init__(self, name: str, seed: int = 0, flat: bool = False,
                 dimension: str = "overworld") -> None:
        self.name = name
        self.seed = int(seed)
        self.flat = bool(flat)
        self.dimension = dimension
        self.blocks: dict[tuple[int, int, int], str] = {}
        self.time = 6000          # ticks; 0 dawn, 6000 noon, 18000 night
        self.weather = "clear"
        self.spawn = (0.5, 12.0, 6.5)
        self._generate()

    # -- generation -------------------------------------------------------
    def _height(self, x: int, z: int) -> int:
        if self.flat:
            return 4
        s = self.seed % 997
        return int(_clamp(
            6 + 2.6 * math.sin((x + s) * 0.09) +
            2.0 * math.cos((z - s) * 0.11) +
            1.4 * math.sin((x + z) * 0.045) +
            0.8 * math.cos(x * 0.23 - z * 0.17), 2, 13))

    def _generate(self) -> None:
        r = 48
        for x in range(-r, r + 1):
            for z in range(-r, r + 1):
                h = self._height(x, z)
                for y in range(0, h + 1):
                    if y == 0:
                        b = "bedrock"
                    elif y == h:
                        b = "snow" if h >= 12 else "grass"
                    elif y >= h - 2:
                        b = "dirt"
                    else:
                        b = "stone"
                    self.blocks[(x, y, z)] = b
                if h < 4:
                    for y in range(h + 1, 5):
                        self.blocks[(x, y, z)] = "water"
                # sparse ore veins / decorations
                n = (x * 73856093) ^ (z * 19349663) ^ (self.seed * 83492791)
                if n % 47 == 0 and h > 4:
                    self.blocks[(x, max(1, h - 3), z)] = (
                        "coal_ore" if n % 4 else "diamond_ore")
                if n % 131 == 0:
                    self.blocks[(x, h + 1, z)] = "oak_log"
                if abs(x) <= 2 and abs(z) <= 2:
                    self.blocks.pop((x, h + 1, z), None)

        # A small starter platform so the player never spawns in a hole.
        for x in range(-2, 3):
            for z in range(3, 7):
                self.blocks[(x, 5, z)] = "oak_planks"
        self.spawn = (0.5, 6.0, 5.5)

    # -- block access -----------------------------------------------------
    def get(self, x: int, y: int, z: int) -> str:
        return self.blocks.get((x, y, z), "air")

    def set(self, x: int, y: int, z: int, block: str) -> bool:
        if block not in BLOCKS:
            return False
        if y < 0 or y > 255:
            return False
        key = (x, y, z)
        if block == "air":
            self.blocks.pop(key, None)
        else:
            self.blocks[key] = block
        return True

    def is_solid(self, x: int, y: int, z: int) -> bool:
        b = BLOCKS.get(self.get(x, y, z))
        return bool(b and b.solid)

    def count_blocks(self) -> dict[str, int]:
        out: dict[str, int] = {}
        for name in self.blocks.values():
            out[name] = out.get(name, 0) + 1
        return out

    def info(self) -> dict[str, Any]:
        top = max((y for (_, y, _) in self.blocks), default=0)
        return {
            "name": self.name, "seed": self.seed, "flat": self.flat,
            "dimension": self.dimension, "blocks": len(self.blocks),
            "highest_y": top, "time": self.time,
            "day_time": "day" if 0 <= self.time < 13000 else "night",
            "weather": self.weather, "spawn": list(self.spawn),
            "block_counts": self.count_blocks(),
        }

    # -- persistence ------------------------------------------------------
    def save(self, path: Path) -> None:
        path.parent.mkdir(parents=True, exist_ok=True)
        payload = {
            "format": "levihead-world-v1", "name": self.name,
            "seed": self.seed, "flat": self.flat,
            "dimension": self.dimension, "time": self.time,
            "weather": self.weather, "spawn": list(self.spawn),
            "blocks": [f"{x},{y},{z}={n}" for (x, y, z), n in self.blocks.items()],
        }
        tmp = path.with_suffix(".tmp")
        tmp.write_text(json.dumps(payload), encoding="utf-8")
        os.replace(tmp, path)

    @classmethod
    def load(cls, path: Path) -> "World":
        data = json.loads(path.read_text(encoding="utf-8"))
        w = cls(data["name"], data.get("seed", 0), data.get("flat", False),
                data.get("dimension", "overworld"))
        w.blocks.clear()
        for entry in data.get("blocks", []):
            coords, name = entry.split("=", 1)
            x, y, z = (int(v) for v in coords.split(","))
            w.blocks[(x, y, z)] = name
        w.time = data.get("time", 6000)
        w.weather = data.get("weather", "clear")
        w.spawn = tuple(data.get("spawn", w.spawn))
        return w


class Engine:
    """World + player + tick loop + hooks used by headless mods."""

    def __init__(self, root: Path) -> None:
        self.root = Path(root)
        self.worlds_dir = self.root / "worlds"
        self.worlds_dir.mkdir(parents=True, exist_ok=True)
        self.world: World | None = None
        self.player = Player()
        self.keys: dict[str, bool] = {}
        self.events: list[str] = []
        self.ticks = 0
        self.hooks: dict[str, list[Callable[..., Any]]] = {
            "tick": [], "move": [], "place": [], "break": [],
            "chat": [], "screenshot": [], "world": [],
        }
        self.mod_shell_commands: dict[str, Callable[..., Any]] = {}

    # -- hooks ------------------------------------------------------------
    def add_hook(self, name: str, fn: Callable[..., Any]) -> None:
        if name not in self.hooks:
            self.hooks[name] = []
        self.hooks[name].append(fn)

    def remove_hook(self, name: str, fn: Callable[..., Any]) -> None:
        if fn in self.hooks.get(name, []):
            self.hooks[name].remove(fn)

    def _fire(self, name: str, *args: Any) -> None:
        for fn in list(self.hooks.get(name, [])):
            try:
                fn(*args)
            except Exception as exc:  # a bad mod must not kill the game
                self.log(f"mod hook '{name}' failed: {exc}")

    def log(self, text: str) -> None:
        self.events.append(f"[{self.ticks:06d}] {text}")
        if len(self.events) > 300:
            self.events = self.events[-300:]

    # -- world management -------------------------------------------------
    def require_world(self) -> World:
        if self.world is None:
            raise RuntimeError("no world is open; use 'world create' or 'world open'")
        return self.world

    def create_world(self, name: str, seed: int = 0, flat: bool = False,
                     dimension: str = "overworld") -> dict[str, Any]:
        if not name or any(c in name for c in "/\\.."):
            raise ValueError("invalid world name")
        self.world = World(name, seed, flat, dimension)
        self.player = Player()
        self.player.x, self.player.y, self.player.z = self.world.spawn
        self.keys.clear()
        self.ticks = 0
        self.log(f"created world {name!r} (seed={seed}, flat={flat})")
        self._fire("world", "create", self.world)
        self.save_world()  # make it immediately listable/openable
        return self.world.info()

    def open_world(self, name: str) -> dict[str, Any]:
        path = self.world_path(name)
        if not path.exists():
            raise FileNotFoundError(f"world {name!r} does not exist")
        self.world = World.load(path)
        self.player = Player()
        self.player.x, self.player.y, self.player.z = self.world.spawn
        self.ticks = 0
        self.log(f"opened world {name!r}")
        self._fire("world", "open", self.world)
        return self.world.info()

    def world_path(self, name: str) -> Path:
        return self.worlds_dir / f"{name}.json"

    def list_worlds(self) -> list[dict[str, Any]]:
        out = []
        for p in sorted(self.worlds_dir.glob("*.json")):
            try:
                data = json.loads(p.read_text(encoding="utf-8"))
                out.append({"name": data.get("name", p.stem),
                            "seed": data.get("seed", 0),
                            "blocks": len(data.get("blocks", [])),
                            "file": str(p)})
            except Exception:
                out.append({"name": p.stem, "error": "unreadable", "file": str(p)})
        return out

    def save_world(self) -> dict[str, Any]:
        w = self.require_world()
        w.save(self.world_path(w.name))
        self.log(f"saved world {w.name!r}")
        return {"path": str(self.world_path(w.name)), **w.info()}

    def delete_world(self, name: str) -> bool:
        path = self.world_path(name)
        if not path.exists():
            return False
        path.unlink()
        if self.world and self.world.name == name:
            self.world = None
        self.log(f"deleted world {name!r}")
        return True

    # -- player -----------------------------------------------------------
    def look(self, yaw: float | None = None, pitch: float | None = None) -> dict[str, Any]:
        if yaw is not None:
            self.player.yaw = float(yaw)
        if pitch is not None:
            self.player.pitch = _clamp(float(pitch), -1.5, 1.5)
        return {"yaw": round(self.player.yaw, 4), "pitch": round(self.player.pitch, 4)}

    def look_degrees(self, yaw: float, pitch: float) -> dict[str, Any]:
        return self.look(math.radians(yaw), math.radians(pitch))

    def teleport(self, x: float, y: float, z: float) -> dict[str, Any]:
        self.player.x, self.player.y, self.player.z = float(x), float(y), float(z)
        self.player.vy = 0.0
        self.log(f"teleported to ({x:.2f}, {y:.2f}, {z:.2f})")
        return self.player.as_dict()

    def set_key(self, key: str, down: bool = True) -> None:
        self.keys[key.lower()] = bool(down)

    def _collides(self, x: float, y: float, z: float) -> bool:
        w = self.require_world()
        x0, x1 = math.floor(x - PLAYER_RADIUS), math.floor(x + PLAYER_RADIUS)
        z0, z1 = math.floor(z - PLAYER_RADIUS), math.floor(z + PLAYER_RADIUS)
        y0, y1 = math.floor(y), math.floor(y + PLAYER_HEIGHT - 0.01)
        for xx in range(x0, x1 + 1):
            for zz in range(z0, z1 + 1):
                for yy in range(y0, y1 + 1):
                    if w.is_solid(xx, yy, zz):
                        return True
        return False

    def tick(self, steps: int = 1, dt: float = 0.05) -> dict[str, Any]:
        w = self.require_world()
        p = self.player
        for _ in range(max(0, int(steps))):
            self.ticks += 1
            w.time = (w.time + 1) % 24000
            yaw = p.yaw
            forward = (math.sin(yaw), -math.cos(yaw))
            right = (math.cos(yaw), math.sin(yaw))
            mx = mz = 0.0
            if self.keys.get("forward"):
                mx += forward[0]; mz += forward[1]
            if self.keys.get("back"):
                mx -= forward[0]; mz -= forward[1]
            if self.keys.get("right"):
                mx += right[0]; mz += right[1]
            if self.keys.get("left"):
                mx -= right[0]; mz -= right[1]
            length = math.hypot(mx, mz)
            if length > 0:
                mx /= length; mz /= length
            speed = 7.6 if (self.keys.get("sprint") and not p.fly) else 4.3
            if p.fly:
                speed = 9.0
                if self.keys.get("jump"):
                    p.vy = 5.0
                elif self.keys.get("sneak"):
                    p.vy = -5.0
                else:
                    p.vy = 0.0
            else:
                if self.keys.get("jump") and p.on_ground:
                    p.vy = 5.4
                    p.on_ground = False
                p.vy -= 16.0 * dt
                p.vy = max(p.vy, -40.0)
            # axis-separated collision
            dx, dz, dy = mx * speed * dt, mz * speed * dt, p.vy * dt
            if dx and not self._collides(p.x + dx, p.y, p.z):
                p.x += dx
            if dz and not self._collides(p.x, p.y, p.z + dz):
                p.z += dz
            if dy:
                if not self._collides(p.x, p.y + dy, p.z):
                    p.y += dy
                    p.on_ground = False
                else:
                    if dy < 0:
                        # snap onto the top of the block we landed on
                        p.y = math.floor(p.y + dy) + 1.0
                        p.on_ground = True
                    p.vy = 0.0
            if p.y < -20:
                p.x, p.y, p.z = w.spawn
                p.vy = 0
                self.log("fell into the void; respawned")
            if mx or mz or dy:
                self._fire("move", self)
            self._fire("tick", self)
        return {"ticks": self.ticks, "player": p.as_dict(),
                "time": w.time}

    def move_for(self, direction: str, seconds: float, sprint: bool = False) -> dict[str, Any]:
        direction = direction.lower()
        aliases = {"w": "forward", "s": "back", "a": "left", "d": "right",
                   "f": "forward", "b": "back", "l": "left", "r": "right"}
        direction = aliases.get(direction, direction)
        if direction not in ("forward", "back", "left", "right", "up", "down"):
            raise ValueError(f"unknown direction {direction!r}")
        steps = max(1, int(float(seconds) / 0.05))
        if direction in ("up", "down"):
            was_fly = self.player.fly
            self.player.fly = True
            self.set_key("jump" if direction == "up" else "sneak", True)
            result = self.tick(steps)
            self.set_key("jump", False); self.set_key("sneak", False)
            self.player.fly = was_fly
            return result
        self.set_key(direction, True)
        self.set_key("sprint", sprint)
        try:
            result = self.tick(steps)
        finally:
            self.set_key(direction, False)
            self.set_key("sprint", False)
        return result

    def jump(self) -> dict[str, Any]:
        self.player.vy = 5.4
        self.player.on_ground = False
        return self.tick(4)  # mid-air, so the caller can see the jump

    # -- raycast / blocks -------------------------------------------------
    def raycast(self, reach: float = REACH) -> dict[str, Any]:
        w = self.require_world()
        p = self.player
        dx = math.sin(p.yaw) * math.cos(p.pitch)
        dy = math.sin(p.pitch)
        dz = -math.cos(p.yaw) * math.cos(p.pitch)
        ox, oy, oz = p.x, p.y + PLAYER_EYE, p.z
        step = 0.05
        prev = (math.floor(ox), math.floor(oy), math.floor(oz))
        for i in range(int(reach / step)):
            d = i * step
            x, y, z = math.floor(ox + dx * d), math.floor(oy + dy * d), math.floor(oz + dz * d)
            if (x, y, z) != prev and w.is_solid(x, y, z):
                return {"hit": True, "block": w.get(x, y, z),
                        "pos": [x, y, z], "prev": list(prev),
                        "distance": round(d, 3)}
            prev = (x, y, z)
        return {"hit": False, "pos": list(prev), "distance": reach}

    def place(self, block: str | None = None, pos: list[int] | None = None) -> dict[str, Any]:
        w = self.require_world()
        block = block or self.player.selected
        if block not in BLOCKS:
            raise ValueError(f"unknown block {block!r}")
        if pos is None:
            hit = self.raycast()
            if not hit["hit"]:
                raise RuntimeError("nothing in reach to place against")
            pos = hit["prev"]
        x, y, z = (int(v) for v in pos)
        if self._collides(x, y, z):
            # do not place a block inside the player
            px, py, pz = math.floor(self.player.x), math.floor(self.player.y), math.floor(self.player.z)
            if abs(px - x) <= 1 and abs(pz - z) <= 1 and py <= y <= py + 2:
                raise RuntimeError("cannot place a block inside the player")
        w.set(x, y, z, block)
        self.player.inventory[block] = max(0, self.player.inventory.get(block, 0) - 1)
        self.log(f"placed {block} at {x},{y},{z}")
        self._fire("place", self, x, y, z, block)
        return {"placed": block, "pos": [x, y, z], "success": True}

    def break_block(self, pos: list[int] | None = None) -> dict[str, Any]:
        w = self.require_world()
        if pos is None:
            hit = self.raycast()
            if not hit["hit"]:
                raise RuntimeError("nothing in reach to break")
            pos = hit["pos"]
        x, y, z = (int(v) for v in pos)
        block = w.get(x, y, z)
        if block == "air":
            raise RuntimeError("nothing to break there")
        w.set(x, y, z, "air")
        self.player.inventory[block] = self.player.inventory.get(block, 0) + 1
        self.log(f"broke {block} at {x},{y},{z}")
        self._fire("break", self, x, y, z, block)
        return {"broken": block, "pos": [x, y, z], "success": True}

    def give(self, block: str, count: int = 1) -> dict[str, Any]:
        if block not in BLOCKS:
            raise ValueError(f"unknown block {block!r}")
        self.player.inventory[block] = self.player.inventory.get(block, 0) + int(count)
        return {"block": block, "count": self.player.inventory[block]}

    def select(self, block: str) -> dict[str, Any]:
        if block not in BLOCKS:
            raise ValueError(f"unknown block {block!r}")
        self.player.selected = block
        return {"selected": block}

    def chat(self, message: str) -> dict[str, Any]:
        self.log(f"<player> {message}")
        self._fire("chat", self, message)
        # A few commands work in chat too, like in the real game.
        lowered = message.strip().lower()
        if lowered == "/time set day":
            self.require_world().time = 6000
        elif lowered == "/time set night":
            self.require_world().time = 18000
        elif lowered.startswith("/tp "):
            try:
                parts = [float(v) for v in lowered[4:].split()]
                if len(parts) == 3:
                    self.teleport(*parts)
            except ValueError:
                pass
        return {"message": message, "echo": True}

    def status(self) -> dict[str, Any]:
        p = self.player
        w = self.world
        return {
            "world": w.name if w else None,
            "world_info": w.info() if w else None,
            "player": p.as_dict(),
            "ticks": self.ticks,
            "raycast": self.raycast() if w else None,
            "keys": {k: v for k, v in self.keys.items() if v},
        }
