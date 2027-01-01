#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""A translated skeleton stays visible when its rest bounds are off camera."""

from pathlib import Path
import sys
import tempfile

from mcp_render_batch import McpClient, SKIP
from mcp_oit_promotion import capture, pixels


def check(root):
    fixture = (
        Path(__file__).resolve().parents[2] / "examples/lusdview/tests/deform-skin-animation.usda"
    )
    text = fixture.read_text().replace("(0, 1.5, 12)", "(50, 1.5, 12)")
    text = text.replace("[(0, 0, 0), (0, 2, 0)]", "[(50, 0, 0), (0, 2, 0)]")
    scene = root / "pose.usda"
    scene.write_text(text)
    client = McpClient(
        [
            sys.argv[1],
            "--core",
            "--headless",
            "--backend",
            "vk",
            "--mcp-stdio",
            "--frames",
            "1000000",
            "--size",
            "320x180",
            "--no-grid",
            "--no-axes",
            "--no-skeleton",
            "--time",
            "1",
            "--camera",
            "Cam",
            "--skinning",
            "gpu",
            str(scene),
        ]
    )
    try:
        if client.call("get_scene_info", timeout=90)["backend"] != "vk":
            return SKIP
        before = client.call("timeline", dict(op="get"))
        for rest, x in ((False, 50), (True, 0)):
            joints = client.call(
                "timeline", dict(op="pose", path="/Scene/Rig/Skeleton", rest=rest, time=1)
            )["joints"]
            if [j["parent"] for j in joints] != [-1, 0]:
                raise RuntimeError("incorrect topology")
            for joint, y in zip(joints, [0, 2]):
                if joint["world"][12:] != [x, y, 0, 1]:
                    raise RuntimeError(f"wrong pose {joint}")
        if before != client.call("timeline", dict(op="get")):
            raise RuntimeError("pose query changed timeline")
        image = root / "pose.ppm"
        capture(client, image)
        _, data = pixels(image)
        if sum(data[i : i + 3] != data[:3] for i in range(0, len(data), 3)) < 500:
            raise RuntimeError("mesh culled at rest location")
    finally:
        client.close()
    return 0


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        sys.exit(check(Path(directory)))
