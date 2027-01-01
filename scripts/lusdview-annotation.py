#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Fetch the last browser review via local MCP and render its overlay."""

import argparse
import json
from pathlib import Path
import sys
from PIL import Image, ImageDraw

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("output", type=Path, help="PNG overlay destination")
parser.add_argument("--port", type=int, default=8082)
args = parser.parse_args()
output = args.output.resolve()
source = output.with_suffix(".source")
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools/view_control"))
from references import viewer_client

report = viewer_client(args.port).call("stream_annotation", {"path": str(source)})
if not report["available"]:
    sys.exit("No review has been submitted yet.")
image = Image.open(source).convert("RGB")
draw = ImageDraw.Draw(image)
for shape in report["shapes"]:
    points = [
        (round(x * (image.width - 1)), round(y * (image.height - 1))) for x, y in shape["points"]
    ]
    kind = shape["kind"]
    if kind in ("line", "free"):
        draw.line(points, fill="#ff5265", width=3, joint="curve")
    else:
        xs, ys = zip(*points)
        outline = draw.rectangle if kind == "rect" else draw.ellipse
        outline((min(xs), min(ys), max(xs), max(ys)), outline="#ff5265", width=3)
image.save(output, format="PNG")
output.with_suffix(".json").write_text(json.dumps(report, indent=2))
print(json.dumps({k: v for k, v in report.items() if k != "shapes"}, indent=2))
