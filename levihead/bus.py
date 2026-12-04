"""Agent transport: JSON-lines on stdio, TCP, or a Unix socket."""

from __future__ import annotations

import os
import socketserver
import sys
import threading
from pathlib import Path
from typing import Any, TextIO

from .protocol import CommandError, Request, event, response
from .shell import Shell


def handle_line(shell: Shell, line: str) -> str:
    try:
        req = Request.parse(line)
    except CommandError as exc:
        return response(None, False, error=str(exc))
    try:
        data = shell.execute(req)
        return response(req.id, True, data=data)
    except CommandError as exc:
        return response(req.id, False, error=str(exc))
    except Exception as exc:  # never crash the transport on a bad command
        return response(req.id, False, error=f"{type(exc).__name__}: {exc}")


def serve_stdio(shell: Shell, stdin: TextIO = sys.stdin,
                stdout: TextIO = sys.stdout) -> int:
    stdout.write(event("ready", {"version": "levihead 1.0.0",
                                 "root": str(shell.root)}) + "\n")
    stdout.flush()
    for line in stdin:
        line = line.strip()
        if not line:
            continue
        stdout.write(handle_line(shell, line) + "\n")
        stdout.flush()
        if shell.stopping:
            break
    return 0


class _Handler(socketserver.StreamRequestHandler):
    def handle(self) -> None:
        shell: Shell = self.server.shell  # type: ignore[attr-defined]
        for line in self.rfile:
            text = line.decode("utf-8", errors="replace").strip()
            if not text:
                continue
            out = handle_line(shell, text)
            self.wfile.write((out + "\n").encode("utf-8"))
            self.wfile.flush()
            if shell.stopping:
                break


class _Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


class _UnixServer(socketserver.ThreadingUnixStreamServer):
    daemon_threads = True


def serve_tcp(shell: Shell, host: str = "127.0.0.1", port: int = 27366) -> int:
    with _Server((host, port), _Handler) as server:
        server.shell = shell  # type: ignore[attr-defined]
        print(f"levihead agent listening on tcp://{host}:{port}", flush=True)
        try:
            while not shell.stopping:
                server.handle_request()
        except KeyboardInterrupt:
            pass
    return 0


def serve_unix(shell: Shell, path: str | Path) -> int:
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists():
        path.unlink()
    with _UnixServer(str(path), _Handler) as server:
        server.shell = shell  # type: ignore[attr-defined]
        os.chmod(path, 0o600)
        print(f"levihead agent listening on unix://{path}", flush=True)
        try:
            while not shell.stopping:
                server.handle_request()
        except KeyboardInterrupt:
            pass
    return 0
