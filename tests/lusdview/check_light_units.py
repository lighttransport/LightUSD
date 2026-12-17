#!/usr/bin/env python3
"""lusdview raster light units vs lusdrender, driven through MCP.

A grey diffuse plane (albedo 0.5) faces the camera under a distant light of
intensity 1 shining straight onto it. Storm (usdrecord) and lusdrender light it
to albedo * cos = 0.5. lusdview's raster preview uses physical units by default
(albedo / pi * irradiance), so it is about pi times darker; with
`viewport set_light_units storm` (View > Storm light units) it must match the
lusdrender capture of the same view.

The viewport adds the same ambient floor f in both units (its no-IBL raster
preview floor), so at the image centre, in linear values:
  physical p = a E / pi + f,   storm s = a E + f,   so a E = (s - p) / (1 - 1/pi).
Checks:
  * that a E is within 5% of lusdrender's value (-usdrecordLook, which writes
    the plain sRGB transform; lusdrender's default display transform adds a
    tone curve);
  * that `viewport get` reports the units set.

usage: check_light_units.py LUSDVIEW OUTDIR
Exits 77 (skip) when lusdview cannot start headless here or Pillow is missing.
"""
import math
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mcp_render_batch import McpClient, capture_when_ready  # noqa: E402

SKIP = 77

SCENE = """#usda 1.0
(
    upAxis = "Y"
    metersPerUnit = 1
)

def Mesh "Plane" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    int[] faceVertexCounts = [4]
    int[] faceVertexIndices = [0, 1, 2, 3]
    point3f[] points = [(-4, -4, 0), (4, -4, 0), (4, 4, 0), (-4, 4, 0)]
    normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (
        interpolation = "vertex"
    )
    uniform token subdivisionScheme = "none"
    rel material:binding = </Looks/Grey>
}

def Scope "Looks"
{
    def Material "Grey"
    {
        token outputs:surface.connect = </Looks/Grey/Surface.outputs:surface>
        def Shader "Surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor = (0.5, 0.5, 0.5)
            float inputs:roughness = 1
            float inputs:metallic = 0
            float inputs:specular = 0
            int inputs:useSpecularWorkflow = 1
            color3f inputs:specularColor = (0, 0, 0)
            token outputs:surface
        }
    }
}

def DistantLight "Sun"
{
    float inputs:intensity = 1
    float inputs:angle = 0.53
}
"""


def srgb_to_linear(c):
    c /= 255.0
    return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4


def centre_linear(path):
    from PIL import Image
    image = Image.open(path).convert("RGB")
    w, h = image.size
    px = image.load()
    vals = [px[x, y][1] for y in range(h // 2 - 4, h // 2 + 4)
            for x in range(w // 2 - 4, w // 2 + 4)]
    return srgb_to_linear(sum(vals) / len(vals))


def screenshot(client, path):
    # A frame rendered after the preceding settings and camera edits.
    capture_when_ready(client, path, timeout=60.0)


def wait_idle(client, timeout=600.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        state = client.call("lusdrender", {"op": "status"})
        if not state["busy"]:
            return state
        time.sleep(0.2)
    raise RuntimeError("lusdrender render did not finish")


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    try:
        import PIL  # noqa: F401
    except ImportError:
        print("SKIP: Pillow unavailable")
        return SKIP
    viewer = Path(sys.argv[1]).resolve()
    out = Path(sys.argv[2]).resolve()
    out.mkdir(parents=True, exist_ok=True)
    scene = out / "light-units.usda"
    scene.write_text(SCENE)
    client = McpClient([str(viewer), "--headless", "--backend", "vk",
                        "--size", "160x120", "--frames", "1000000",
                        "--mcp-stdio", "--no-grid", str(scene)])
    try:
        try:
            client.call("lusdrender", {"op": "status"}, timeout=120)
        except RuntimeError as exc:
            print(f"SKIP: lusdview did not start headless: {exc}")
            print("".join(client.stderr[-15:]))
            return SKIP
        deadline = time.monotonic() + 120
        while True:
            info = client.call("get_scene_info")
            if not info.get("loading") and info.get("loaded"):
                break
            if time.monotonic() > deadline:
                raise RuntimeError(f"scene did not finish loading: {info}")
            time.sleep(0.1)
        # Head-on view of the plane: the light is along +Z, as is the camera.
        client.call("viewport", {"op": "set", "target": [0, 0, 0], "yaw": 0.0,
                                 "pitch": 0.0, "distance": 6.0})
        state = client.call("viewport", {"op": "get"})
        if state.get("light_units") != "physical":
            raise RuntimeError(f"default light units not physical: {state.get('light_units')}")
        physical = out / "physical.png"
        screenshot(client, physical)

        client.call("viewport", {"op": "set_light_units", "units": "storm"})
        if client.call("viewport", {"op": "get"}).get("light_units") != "storm":
            raise RuntimeError("set_light_units storm not reported by get")
        storm = out / "storm.png"
        screenshot(client, storm)

        capture = out / "lusdrender.png"
        started = client.call("lusdrender", {"op": "render", "path": str(capture),
                                             "width": 160, "height": 120,
                                             "usdrecord_look": True})
        if not started.get("started"):
            raise RuntimeError(f"lusdrender render did not start: {started}")
        state = wait_idle(client)
        if not state["status"].startswith("Saved"):
            raise RuntimeError(f"lusdrender render failed: {state['status']}")

        p, s, r = (centre_linear(x) for x in (physical, storm, capture))
        print(f"centre (linear): physical {p:.4f}  storm {s:.4f}  lusdrender {r:.4f}")
        if r < 0.2:
            raise RuntimeError(f"lusdrender centre too dark ({r:.4f}); plane not lit?")
        light = (s - p) / (1.0 - 1.0 / math.pi)
        floor = s - light
        print(f"light term {light:.4f}, ambient floor {floor:.4f}")
        if abs(light - r) > 0.05 * r:
            raise RuntimeError(f"storm-unit light term {light:.4f} differs from "
                               f"lusdrender {r:.4f}")
        if not 0.0 <= floor < 0.25 * r:
            raise RuntimeError(f"implausible ambient floor {floor:.4f}")
        print(f"ok   storm units match lusdrender ({light:.4f} vs {r:.4f})")
        return 0
    except RuntimeError as exc:
        print(f"FAIL: {exc}")
        print("".join(client.stderr[-30:]))
        return 1
    finally:
        client.close()


if __name__ == "__main__":
    sys.exit(main())
