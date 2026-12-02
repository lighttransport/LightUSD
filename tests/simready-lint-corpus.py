#!/usr/bin/env python3
"""Sim-readiness lint over converted MuJoCo Menagerie scenes (regression for the importer and the linter).

Converts each scene with `urdf-to-usd` and runs `simready-lint --json`. A scene fails when the lint reports an
error (an importer defect: dangling joint bodies, impossible inertia, two articulation roots, a missing scene) or
scores below --min-score. Exit 77 (ctest skip) when the dataset is missing.

  simready-lint-corpus.py MENAGERIE_DIR URDF_TO_USD SIMREADY_LINT [--include REGEX] [--min-score N] [--jobs N]
"""
import argparse, json, os, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path


def scenes(root, include):
    out = []
    for d in sorted(p for p in Path(root).iterdir() if p.is_dir()):
        xml = sorted(d.glob("scene*.xml")) or sorted(d.glob("*.xml"))
        if xml and (not include or re.search(include, "/" + d.name + "/")):
            out.append((d.name, xml[0]))
    return out


def run(item, args, tmp):
    name, xml = item
    usd = Path(tmp) / (name + ".usda")
    p = subprocess.run([args.urdf_to_usd, str(xml), "--input-format", "mjcf", "--format", "usda", "-o", str(usd),
                        "--profile", args.profile], capture_output=True, text=True, timeout=600, stdin=subprocess.DEVNULL)
    if p.returncode != 0 or not usd.exists():
        return name, None, "conversion failed: " + p.stderr.strip()[-200:]
    p = subprocess.run([args.simready_lint, str(usd), "--json"], capture_output=True, text=True, timeout=600,
                       stdin=subprocess.DEVNULL)
    try:
        return name, json.loads(p.stdout), ""
    except ValueError:
        return name, None, "lint output is not JSON: " + (p.stdout + p.stderr)[-200:]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("menagerie")
    ap.add_argument("urdf_to_usd")
    ap.add_argument("simready_lint")
    ap.add_argument("--include", default="")
    ap.add_argument("--min-score", type=int, default=60)
    ap.add_argument("--profile", default="newton")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--list", action="store_true", help="print every finding")
    args = ap.parse_args()
    if not os.path.isdir(args.menagerie):
        print("SKIP: no Menagerie checkout at", args.menagerie)
        return 77
    items = scenes(args.menagerie, args.include)
    if not items:
        print("SKIP: no scenes matched")
        return 77
    failures, scores = [], []
    with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(args.jobs) as pool:
        for name, report, err in pool.map(lambda it: run(it, args, tmp), items):
            if report is None:
                failures.append(f"{name}: {err}")
                continue
            scores.append(report["score"])
            errors = [i for i in report["issues"] if i["severity"] == "error"]
            if errors or report["score"] < args.min_score:
                failures.append(f"{name}: score {report['score']}, " +
                                "; ".join(f"{i['rule']} {i['path']}: {i['message']}" for i in errors[:3]))
            if args.list:
                for i in report["issues"]:
                    print(f"{name}: {i['severity']:7} {i['rule']} {i['path']}")
    print(f"{len(scores)} scenes linted, mean score {sum(scores) / max(1, len(scores)):.1f}, {len(failures)} failing")
    for f in failures:
        print("FAIL", f)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
