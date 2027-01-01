# SPDX-License-Identifier: Apache-2.0
"""Linux resource sampling and local Blender comparison RPC."""

import json
from pathlib import Path
import socket
import time

RSS_LIMIT_MIB, VRAM_LIMIT_MIB = 16384, 8192


def memory(pid):
    proc = Path("/proc") / str(pid)
    rss = 0
    clients = {}
    try:
        for line in (proc / "status").read_text().splitlines():
            if line.startswith("VmRSS:"):
                rss = int(line.split()[1])
        for file in (proc / "fdinfo").iterdir():
            try:
                info = dict(
                    line.split(":", 1)
                    for line in file.read_text().splitlines()
                    if line.startswith("drm-")
                )
            except (OSError, UnicodeError):
                continue
            if "drm-memory-vram" in info:
                value, unit = info["drm-memory-vram"].split()
                clients[info["drm-client-id"]] = (
                    int(value) * {"KiB": 1, "MiB": 1024, "bytes": 1 / 1024}[unit]
                )
    except FileNotFoundError:
        pass
    return rss, sum(clients.values()) if clients else None


def over_budget(rss, vram):
    return rss >= RSS_LIMIT_MIB or (vram is not None and vram >= VRAM_LIMIT_MIB)


def measure(pid, wait, child=None):
    started = time.monotonic()
    peak, gpu = 0, None
    while True:
        rss, vram = memory(pid)
        peak = max(peak, rss)
        if vram is not None:
            gpu = max(gpu or 0, vram)
        # Only stop processes this comparison launched. The Blender MCP
        # server is a user session, so its limits are checked after capture.
        if child is not None and over_budget(rss / 1024, (vram or 0) / 1024):
            child.kill()
            child.wait()
            break
        if wait(0.05):
            break
    return dict(
        seconds=round(time.monotonic() - started, 2),
        rss_MiB=round(peak / 1024, 1),
        vram_MiB=None if gpu is None else round(gpu / 1024, 1),
    )


def blender(code, port):
    with socket.create_connection(("127.0.0.1", port), timeout=10) as s:
        s.settimeout(300)
        s.sendall(json.dumps(dict(type="execute", code=code, strict_json=False)).encode() + b"\x00")
        data = bytearray()
        while True:
            part = s.recv(65536)
            if not part:
                raise RuntimeError("Blender disconnected")
            data.extend(part)
            if len(data) > 16 * 1024 * 1024:
                raise RuntimeError("Blender reply exceeds 16 MiB")
            if data.endswith((b"\x01", b"\x00")):
                break
        reply = json.loads(data[:-1])
        if reply.get("status") != "ok":
            raise RuntimeError(reply)
        return reply.get("stdout", "").strip()
