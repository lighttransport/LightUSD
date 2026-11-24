#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise native graph execution and the stdio capture/compare tools."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

try:
    from PIL import Image
except ImportError:
    print("Pillow is required for the render comparison test")
    sys.exit(77)


def run(binary, backend):
    folder = Path(__file__).resolve().parent
    scene = folder.parents[1] / "tests/usda/lusdview-materialx-swizzle.usda"
    with tempfile.TemporaryDirectory(prefix="lightusd-render-compare-") as temp:
        with subprocess.Popen(
            [sys.executable, str(folder / "render_compare_mcp.py"),
             "--lusdquicklook", binary, "--artifacts", temp, "--timeout", "60"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
        ) as server:
            def request(method, params):
                assert server.stdin is not None and server.stdout is not None
                message = dict(jsonrpc="2.0", id=1, method=method, params=params)
                server.stdin.write(json.dumps(message) + "\n")
                server.stdin.flush()
                return json.loads(server.stdout.readline())["result"]

            def invoke(name, arguments):
                result = request("tools/call", {"name": name, "arguments": arguments})
                content = result["content"][0]["text"]
                if result.get("isError"):
                    for log in Path(temp).glob("*/renderer.log"):
                        details = log.read_text(encoding="utf-8", errors="replace")
                        if "GL backend unavailable" in details or "Vulkan unavailable:" in details:
                            print(details)
                            sys.exit(77)
                    raise RuntimeError(content)
                return json.loads(content)

            try:
                request("initialize", {"protocolVersion": "2025-03-26"})
                args = dict(app="lusdquicklook", backend=backend, scene=str(scene),
                            width=480, height=360, mode="albedo",
                            require_graph="/World/Material")
                capture = invoke("capture", args)
                assert capture["actual_backend"] == backend and capture["adapter"]
                material = invoke("inspect_material", {"capture": capture["id"],
                                                       "prim_path": "/World/Material"})
                assert material["material"]["mode"] == "executable-graph"
                with Image.open(capture["image"]) as image:
                    bands = image.convert("RGB")
                    r, g, b = bands.getpixel((bands.width // 2, bands.height // 2))
                    assert r > 2 * g and g > 2 * b and r > 100, (r, g, b)
                result = invoke("compare", {"left": capture["id"], "right": capture["id"]})
                assert result["max_absolute_error"] == 0 and Path(result["image"]).is_file()
                assert result["region"] == "matching foreground"
                assert 100 < result["pixels_compared"] < args["width"] * args["height"]
                strict = request("tools/call", {"name": "capture", "arguments":
                    dict(args, require_graph="/World/MissingMaterial")})
                assert strict.get("isError"), "missing material passed graph validation"
            finally:
                assert server.stdin is not None
                server.stdin.close()


if __name__ == "__main__":
    run(*sys.argv[1:])
