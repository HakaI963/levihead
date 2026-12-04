"""Curses TUI for LeviHead: low-latency live frame + command bar.

Capture uses the engine's already-encoded ``frame.jpg`` (no ``screencap`` and
no 2-second polling).  Status collection runs in a background thread so the UI
never blocks on ``dumpsys``.
"""

from __future__ import annotations

import curses
import json
import threading
import time
from pathlib import Path
from typing import Any

from PIL import Image

from .launcher import LauncherShell


def _nearest_color(rgb: tuple[int, int, int]) -> int:
    r, g, b = rgb
    if r > 210 and g > 210 and b > 210:
        return 7
    if b > r and b > g and b > 120:
        return 6 if g > 150 else 4
    if g > r and g > b:
        return 2
    if r > g and r > b and g < 130:
        return 1
    if r > 150 and g > 120:
        return 3
    return 0


def _ansi_preview(img: Image.Image, width: int,
                  height: int) -> list[list[tuple[int, int, int]]]:
    small = img.convert("RGB").resize((width, height), Image.Resampling.BILINEAR)
    pixels = list(small.getdata())
    return [pixels[y * width:(y + 1) * width] for y in range(height)]


def run_tui(shell: LauncherShell) -> int:
    stop = threading.Event()
    lock = threading.Lock()
    shared: dict[str, Any] = {
        "preview": [], "vw": 96, "vh": 26, "fps": 0,
        "frame_error": "", "frame_bytes": 0,
        "state": {}, "state_error": "",
    }
    root = Path(shell.root)

    def frame_loader() -> None:
        last = time.time()
        count = 0
        while not stop.is_set():
            with lock:
                vw, vh = shared["vw"], shared["vh"]
            try:
                shot = shell.latest_frame(str(root / "out" / "tui-live.jpg"))
                with Image.open(shot["path"]) as img:
                    preview = _ansi_preview(img, vw, vh)
                count += 1
                now = time.time()
                fps = shared["fps"]
                if now - last >= 1.0:
                    fps = int(count / max(0.001, now - last))
                    count, last = 0, now
                with lock:
                    shared.update(preview=preview, fps=fps,
                                  frame_error="", frame_bytes=shot["bytes"])
            except Exception as exc:
                with lock:
                    shared["frame_error"] = str(exc)
            stop.wait(0.07)

    def state_loader() -> None:
        while not stop.is_set():
            try:
                state = shell.status()
                with lock:
                    shared["state"] = state
                    shared["state_error"] = ""
            except Exception as exc:
                with lock:
                    shared["state_error"] = str(exc)
            stop.wait(4.0)

    threading.Thread(target=frame_loader, daemon=True).start()
    threading.Thread(target=state_loader, daemon=True).start()

    def main(stdscr: Any) -> int:
        curses.curs_set(0)
        stdscr.timeout(45)
        if curses.has_colors():
            curses.start_color()
            curses.use_default_colors()
            for i in range(8):
                curses.init_pair(i + 1, i, -1)
                curses.init_pair(9 + i, curses.COLOR_BLACK, i)
        typed, typing = "", False
        status = "':' command | p refresh | q quit | gameplay: use the levihead_* MCP tools"
        last_status_at = 0.0
        while not stop.is_set():
            h, w = stdscr.getmaxyx()
            vw = max(8, min(110, w - 2))
            vh = max(4, min(30, h - 8))
            with lock:
                shared["vw"], shared["vh"] = vw, vh
                preview = list(shared["preview"])
                fps = shared["fps"]
                frame_error = shared["frame_error"]
                state = dict(shared["state"])
                state_error = shared["state_error"]

            if time.time() - last_status_at > 4.0:
                last_status_at = time.time()
                if state:
                    status = (f"{state.get('minecraft_version', '?')} | "
                              f"display {state.get('headless_display') or '-'} | "
                              f"mods {state.get('mods_enabled')} | "
                              f"worlds {state.get('worlds')} | "
                              f"{fps} fps")
                elif state_error:
                    status = f"status: {state_error}"

            stdscr.erase()
            header = (f" LeviHead | {fps} fps | "
                      f"display {state.get('headless_display') or '?'} | "
                      f"native {'up' if state.get('native', {}).get('available') else 'down'} | "
                      f"mods {','.join(state.get('mods_enabled') or []) or '-'}")
            try:
                stdscr.addstr(0, 0, header[:w - 1], curses.A_BOLD)
            except curses.error:
                pass
            for y, row in enumerate(preview[:vh]):
                for x, color in enumerate(row[:vw]):
                    try:
                        stdscr.addstr(2 + y, x, " ",
                                      curses.color_pair(9 + _nearest_color(color))
                                      if curses.has_colors() else curses.A_NORMAL)
                    except curses.error:
                        pass
            y0 = 2 + vh + 1
            if frame_error:
                status = f"frame: {frame_error}"
            if 0 <= y0 < h - 2:
                try:
                    stdscr.addstr(y0, 0, status[:w - 1])
                except curses.error:
                    pass
            for i, line in enumerate(shell.events[-3:]):
                if 0 <= y0 + 1 + i < h - 2:
                    try:
                        stdscr.addstr(y0 + 1 + i, 0, line[:w - 1])
                    except curses.error:
                        pass
            prompt = "> " + typed if typing else status
            try:
                stdscr.addstr(h - 1, 0, prompt[:w - 1],
                              curses.A_REVERSE if typing else curses.A_DIM)
            except curses.error:
                pass
            stdscr.refresh()

            ch = stdscr.getch()
            if ch == -1:
                continue
            if typing:
                if ch in (10, 13):
                    typing = False
                    command = typed.lstrip(":")
                    typed = ""
                    from .bus import handle_line
                    result = handle_line(shell, command or "status")
                    try:
                        status = json.loads(result).get("error") or result[:w - 3]
                    except Exception:
                        status = result[:w - 3]
                elif ch in (8, 127):
                    typed = typed[:-1]
                elif 32 <= ch < 127:
                    typed += chr(ch)
                elif ch == 27:
                    typing, typed = False, ""
                continue
            if ch == ord("q"):
                break
            if ch == ord(":"):
                typing = True
                continue
            key = chr(ch).lower() if 0 <= ch < 256 else ""
            if key == "p":
                last_status_at = 0.0
        stop.set()
        return 0

    try:
        return curses.wrapper(main)
    except Exception as exc:
        stop.set()
        print(f"TUI unavailable: {exc}")
        return 1
