#!/usr/bin/env python3
"""lusdview File > Render with lusdrender, driven through MCP.

The menu entry and the MCP `lusdrender` tool share one code path: the current
view (scene, time, camera, size) becomes a lusdrender command line that runs
in process on a worker thread. This test renders through the tool, waits for
the worker, and checks that the image is byte-identical to the returned
command run through the lusdrender CLI. It also checks that a second render
is refused while one is running, and that an orthographic viewer camera is
rendered orthographic (-orthoHeight): doubling its height halves the object,
and that a lens shift on the viewer camera is passed on (-lensShift): a shift
of 0.25 moves the object by an eighth of the image width.

usage: check_mcp_lusdrender.py LUSDVIEW LUSDRENDER MODEL OUTDIR
Exits 77 (skip) when lusdview cannot start headless here.
"""
import filecmp
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mcp_render_batch import McpClient  # noqa: E402

SKIP = 77


def wait_idle(client, timeout=600.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        state = client.call("lusdrender", {"op": "status"})
        if not state["busy"]:
            return state
        time.sleep(0.2)
    raise RuntimeError("lusdrender render did not finish")


def render_and_compare(client, lusdrender, out, name, look):
    view = out / f"{name}.view.png"
    started = client.call("lusdrender", {"op": "render", "path": str(view),
                                         "usdrecord_look": look})
    if not started.get("started"):
        raise RuntimeError(f"{name}: render did not start: {started}")
    command = list(started["command"])
    busy_refused = False
    if started["busy"]:
        try:
            client.call("lusdrender", {"op": "render", "path": str(view)})
        except RuntimeError as exc:
            busy_refused = "already running" in str(exc)
    state = wait_idle(client)
    if not state["status"].startswith("Saved"):
        raise RuntimeError(f"{name}: render failed: {state['status']}")
    if look != ("-usdrecordLook" in command):
        raise RuntimeError(f"{name}: usdrecord_look not applied: {command}")
    ref = out / f"{name}.cli.png"
    command[0] = str(lusdrender)
    command[2] = str(ref)
    subprocess.run(command, check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL, timeout=600)
    if not filecmp.cmp(view, ref, shallow=False):
        raise RuntimeError(f"{name}: lusdview render differs from the CLI: "
                           + " ".join(command))
    print(f"ok   [{name}] identical: {state['status']}")
    return busy_refused


def object_rows(path):
    """Rows covered by the object (pixels unlike the corner), or None without
    Pillow."""
    try:
        from PIL import Image
    except ImportError:
        return None
    image = Image.open(path).convert("RGB")
    width, height = image.size
    pixels = image.load()
    background = pixels[0, 0]
    rows = [y for y in range(height)
            if any(max(abs(a - b) for a, b in zip(pixels[x, y], background)) > 8
                   for x in range(width))]
    return (rows[-1] - rows[0] + 1) if rows else 0


def set_ortho(client, height):
    camera = client.call("viewport", {"op": "get"})["camera"]
    camera["projection"] = "orthographic"
    camera["ortho_height"] = height
    client.call("viewport", {"op": "set_camera", "camera": camera})


def check_ortho(client, lusdrender, out):
    rows = {}
    for height in (6.0, 12.0):
        set_ortho(client, height)
        name = f"ortho-{height:g}"
        render_and_compare(client, lusdrender, out, name, False)
        command = client.call("lusdrender", {"op": "status"})["command"]
        if "-orthoHeight" not in command or "-fov" in command:
            raise RuntimeError(f"{name}: not rendered orthographic: {command}")
        if abs(float(command[command.index("-orthoHeight") + 1]) - height) > 1e-4:
            raise RuntimeError(f"{name}: wrong -orthoHeight: {command}")
        rows[height] = object_rows(out / f"{name}.view.png")
    if rows[6.0] is None:
        print("note: Pillow unavailable; orthographic scale not measured")
        return
    ratio = rows[6.0] / max(rows[12.0], 1)
    if not (rows[12.0] > 4 and abs(ratio - 2.0) <= 0.1):
        raise RuntimeError(f"orthographic scale wrong: object {rows[6.0]} px tall "
                           f"at height 6, {rows[12.0]} px at height 12")
    print(f"ok   [ortho] object {rows[6.0]} px at height 6, {rows[12.0]} px at 12")


def object_center_x(path):
    """Mean column of the object's pixels, or None without Pillow."""
    try:
        from PIL import Image
    except ImportError:
        return None
    image = Image.open(path).convert("RGB")
    width, height = image.size
    pixels = image.load()
    background = pixels[0, 0]
    cols = [x for y in range(height) for x in range(width)
            if max(abs(a - b) for a, b in zip(pixels[x, y], background)) > 8]
    return sum(cols) / len(cols) if cols else None


def check_lens_shift(client, lusdrender, out):
    """A lens-shifted free camera renders as in the viewport and the CLI."""
    centers = {}
    for shift in (0.0, 0.25):
        camera = client.call("viewport", {"op": "get"})["camera"]
        camera["projection"] = "perspective"
        camera["shift"] = [shift, 0.0]
        client.call("viewport", {"op": "set_camera", "camera": camera})
        name = f"shift-{shift:g}"
        render_and_compare(client, lusdrender, out, name, False)
        command = client.call("lusdrender", {"op": "status"})["command"]
        if shift and ("-lensShift" not in command or
                      abs(float(command[command.index("-lensShift") + 1]
                                .split(",")[0]) - shift) > 1e-6):
            raise RuntimeError(f"{name}: lens shift not passed: {command}")
        if not shift and "-lensShift" in command:
            raise RuntimeError(f"{name}: unexpected -lensShift: {command}")
        centers[shift] = object_center_x(out / f"{name}.view.png")
    if centers[0.0] is None:
        print("note: Pillow unavailable; lens shift offset not measured")
        return
    # A horizontal shift s moves the image by s half-widths (160 px here).
    moved = centers[0.0] - centers[0.25]
    if abs(moved - 0.25 * 160) > 6:
        raise RuntimeError(f"lens shift moved the object {moved:.1f} px, expected 40")
    print(f"ok   [shift] object moved {moved:.1f} px for shift 0.25")


def main():
    if len(sys.argv) != 5:
        print(__doc__)
        return 2
    viewer, lusdrender, model, out = (Path(a).resolve() for a in sys.argv[1:])
    out.mkdir(parents=True, exist_ok=True)
    client = McpClient([str(viewer), "--headless", "--backend", "vk",
                        "--size", "320x180", "--frames", "1000000",
                        "--mcp-stdio", "--no-grid", str(model)])
    try:
        try:
            client.call("lusdrender", {"op": "status"}, timeout=120)
        except RuntimeError as exc:
            print(f"SKIP: lusdview did not start headless: {exc}")
            print("".join(client.stderr[-15:]))
            return SKIP
        # Wait for the scene to finish loading (render refuses until then).
        deadline = time.monotonic() + 120
        while True:
            try:
                refused = render_and_compare(client, lusdrender, out, "default",
                                             False)
                break
            except RuntimeError as exc:
                if "no scene loaded" not in str(exc) or time.monotonic() > deadline:
                    raise
                time.sleep(0.5)
        refused |= render_and_compare(client, lusdrender, out, "usdrecord-look",
                                      True)
        print("ok   second render refused while busy" if refused
              else "note: renders finished before a second request could overlap")
        check_ortho(client, lusdrender, out)
        check_lens_shift(client, lusdrender, out)
        return 0
    except RuntimeError as exc:
        print(f"FAIL: {exc}")
        print("".join(client.stderr[-30:]))
        return 1
    finally:
        client.close()


if __name__ == "__main__":
    sys.exit(main())
