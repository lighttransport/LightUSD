#!/usr/bin/env python3
"""Probe USD-WG files with Blender and write a resumable coverage report."""
import argparse
import concurrent.futures
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--assets-root", type=Path, required=True)
    parser.add_argument("--blender", type=Path, required=True)
    parser.add_argument("--report", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--timeout", type=int, default=120)
    args = parser.parse_args()
    root = args.assets_root.resolve(strict=True)
    script = Path(__file__).with_name("repro_usd_wg_cycles.py")
    scenes = sorted(p for folder in (root / "test_assets", root / "full_assets")
                    for p in folder.rglob("*") if p.is_file() and
                    p.suffix.lower() in (".usd", ".usda", ".usdc", ".usdz"))
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    previous = json.loads(args.report.read_text()) if args.report.exists() else {}
    records = previous.get("scenes", {})

    def excluded(scene):
        parts = scene.relative_to(root).parts
        return ("McUsd" in parts or "BrainStem" in parts or
                ("ColorSpaceTests" in parts and
                 ("MaterialX" in parts or "UsdPreviewSurface" in parts)))

    def probe(scene):
        if excluded(scene):
            return {"status": "excluded", "detail": "McUsd, unclear permissions, or no-derivatives license"}
        with tempfile.TemporaryDirectory(prefix="lightusd-blender-probe-") as temp:
            blend = Path(temp) / "repro.blend"
            env = dict(os.environ, LIGHTUSD_BLENDER_PROBE="1")
            command = [str(args.blender), "--background", "--factory-startup",
                       "--python-exit-code", "1", "--python", str(script), "--",
                       str(scene), str(blend), "1"]
            try:
                proc = subprocess.run(command, env=env, stdout=subprocess.PIPE,
                                      stderr=subprocess.STDOUT, text=True,
                                      errors="replace", timeout=args.timeout)
            except subprocess.TimeoutExpired:
                return {"status": "timeout", "detail": f"exceeded {args.timeout} seconds"}
            report = blend.with_suffix(".json")
            if proc.returncode == 0 and report.exists():
                return {"status": "imported", "setup": json.loads(report.read_text())}
            return {"status": "failed", "returncode": proc.returncode,
                    "detail": proc.stdout[-4000:]}

    args.report.parent.mkdir(parents=True, exist_ok=True)
    for scene in scenes:
        if excluded(scene):
            records[str(scene.relative_to(root))] = {
                "status": "excluded", "detail": "McUsd, unclear permissions, or no-derivatives license"}
    pending = [p for p in scenes if str(p.relative_to(root)) not in records]
    def save():
        output = {"assets_root": str(root), "updated": time.time(), "scenes": records}
        tmp = args.report.with_suffix(args.report.suffix + ".tmp")
        tmp.write_text(json.dumps(output, indent=2) + "\n")
        tmp.replace(args.report)
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as executor:
        futures = {executor.submit(probe, p): p for p in pending}
        for future in concurrent.futures.as_completed(futures):
            key = str(futures[future].relative_to(root))
            records[key] = future.result()
            save()
            print(f"{records[key]['status']} {key}", flush=True)
    save()


if __name__ == "__main__":
    main()
