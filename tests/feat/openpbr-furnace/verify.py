#!/usr/bin/env python3
"""Cross-renderer verification for the OpenPBR white-furnace capture set.

Reads the capture directory produced by
tools/render_compare/capture_usd_assets_test_set.py (usdrecord, usdview and
lusdrender CPU/Vulkan raster), computes furnace metrics over the analytically
projected sphere, compares every renderer against the Storm reference, and
gates the strict tier against a committed metric baseline.

No images are committed: baseline.json only stores per-capture metrics, so a
run on a new driver/OpenUSD build reports drift without storing pixels.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import sys

import numpy as np

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import furnace_metrics as metrics  # noqa: E402

DEFAULT_REFERENCE = "usdrecord:dev:gl"
# Known cross-renderer residuals (sRGB MAE over the sphere). Diagnostics remain
# visible in the report; the strict gate uses these recorded limits so the
# suite fails on a regression instead of on a documented model difference.
GROUP_MAE_LIMITS = {
    "base_diffuse_roughness": 12.0,
    "direct_diffuse_roughness": 15.0,
    "coat": 30.0,
    "fuzz": 17.0,
    "specular_color": 12.0,
    "specular_ior": 15.0,
    # Diagnostic tier: known model gaps, recorded so a regression still fails.
    "cross_check": 40.0,
    "geometry_opacity": 25.0,
    "subsurface": 22.0,
    "thin_film": 22.0,
    "transmission": 180.0,
}
BASELINE_TOLERANCE = 2.0


def capture_key(record: dict) -> str:
    return "|".join((record["scene"], record["app"], record["profile"] or "",
                     record["backend"] or ""))


def load_captures(results: pathlib.Path, suite: pathlib.Path) -> list[dict]:
    report = results / "usd-assets-test-set-results.json"
    if not report.is_file():
        raise SystemExit(f"missing capture report: {report}")
    data = json.loads(report.read_text(encoding="utf-8"))
    records = []
    for scene in data.get("scenes", []):
        for capture_id in scene.get("captures", []):
            folder = results / capture_id
            manifest_path = folder / "manifest.json"
            image = folder / "capture.png"
            if not manifest_path.is_file() or not image.is_file():
                continue
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            settings = manifest.get("settings", {})
            records.append({
                "scene": scene["scene"],
                "app": manifest.get("app", ""),
                "profile": manifest.get("profile"),
                # Use the requested backend for pairing (usdrecord reports the
                # concrete HdStorm delegate as actual_backend="storm").
                "backend": manifest.get("requested_backend") or
                           manifest.get("actual_backend"),
                "image": image,
                "manifest": manifest,
                "settings": settings,
            })
    return records


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--results", type=pathlib.Path, required=True)
    parser.add_argument("--suite", type=pathlib.Path, default=HERE)
    parser.add_argument("--reference", default=DEFAULT_REFERENCE,
                        help="app:profile:backend used as the Storm reference")
    parser.add_argument("--baseline", type=pathlib.Path,
                        help="metric baseline JSON; drift is only checked when given")
    parser.add_argument("--write-baseline", action="store_true",
                        help="replace the baseline with this run's metrics")
    parser.add_argument("--tier", choices=("strict", "all"), default="strict")
    parser.add_argument("--max-mae", type=float, default=10.0,
                        help="default maximum cross-renderer sRGB MAE")
    parser.add_argument("--profile-mae", type=float, default=3.0,
                        help="maximum sRGB MAE between OpenUSD profiles for the same app/backend")
    parser.add_argument("--json", type=pathlib.Path,
                        help="report path (default: <results>/openpbr-furnace-report.json)")
    parser.add_argument("--markdown", type=pathlib.Path,
                        help="markdown report path (default: <results>/openpbr-furnace-report.md)")
    args = parser.parse_args()

    suite = args.suite.expanduser().resolve()
    results = args.results.expanduser().resolve()
    expectations = metrics.load_expectations(suite / "expectations.json")
    scenes = expectations["scenes"]
    records = load_captures(results, suite)
    if not records:
        raise SystemExit(f"no captures with images in {results}")

    shape = metrics.load_rgb(records[0]["image"]).shape
    masks = metrics.radial_masks(expectations, shape[1], shape[0])
    disk = masks["disk"]
    by_scene: dict[str, list[dict]] = {}
    for record in records:
        record["rgb"] = metrics.load_rgb(record["image"])
        if record["rgb"].shape != shape:
            raise SystemExit(f"capture size mismatch: {record['image']}")
        record["metrics"] = metrics.image_metrics(record["rgb"], masks)
        by_scene.setdefault(record["scene"], []).append(record)

    reference_app, reference_profile, reference_backend = (
        args.reference.split(":") + ["", ""])[:3]
    index = {(record["scene"], record["app"], record["profile"],
              record["backend"]): record for record in records}
    failures: list[str] = []
    rows: list[dict] = []
    baseline = {}
    if args.baseline and not args.write_baseline:
        if not args.baseline.is_file():
            raise SystemExit(f"missing baseline: {args.baseline}")
        baseline = json.loads(args.baseline.read_text(encoding="utf-8"))
    baseline_captures = baseline.get("captures", {})

    for scene, entries in sorted(by_scene.items()):
        entry_meta = scenes.get(scene)
        if entry_meta is None:
            continue
        if args.tier == "strict" and entry_meta["tier"] != "strict":
            continue
        reference = next(
            (item for item in entries
             if item["app"] == reference_app and
             item["profile"] == reference_profile and
             item["backend"] == reference_backend), None)
        if reference is None:
            print(f"WARN: {scene}: missing reference "
                  f"{reference_app}/{reference_profile}/{reference_backend}")
        for record in entries:
            values = record["metrics"]
            label = (f"{entry_meta['group']}/{entry_meta['case']} "
                     f"[{record['app']}"
                     f"{'/' + record['profile'] if record['profile'] else ''}"
                     f"/{record['backend']}]")
            mae = None
            if reference is not None and record is not reference:
                mae = metrics.masked_mae(record["rgb"], reference["rgb"], disk)
                limit = GROUP_MAE_LIMITS.get(entry_meta["group"], args.max_mae)
                if mae > limit:
                    failures.append(f"{label}: MAE vs reference {mae:.2f} > {limit:.1f}")
            if values["background_max"] > 2.0:
                failures.append(f"{label}: dome painted the background "
                                f"(max {values['background_max']:.1f} sRGB)")
            expect = entry_meta.get("expect")
            change = None
            if expect and "mean_linear" in expect:
                got = float(np.mean(values["inner_linear"]))
                want = float(expect["mean_linear"])
                tolerance = float(expect.get("tolerance", 0.02))
                if abs(got - want) > tolerance:
                    failures.append(f"{label}: furnace {got:.4f}, expected "
                                    f"{want:.4f} +/- {tolerance:.3f}")
            if expect and expect.get("different_from"):
                different = expect["different_from"]
                other_key = (f"test_assets/openpbr-furnace/{different}.usda",
                             record["app"], record["profile"], record["backend"])
                other = index.get(other_key)
                if other is None:
                    failures.append(f"{label}: missing different_from reference "
                                    f"{different}")
                else:
                    delta = metrics.masked_mae(record["rgb"], other["rgb"], disk)
                    minimum = float(expect.get("min_mae", 1.0))
                    if delta < minimum:
                        failures.append(
                            f"{label}: no visible change vs {different} "
                            f"(MAE {delta:.2f} < {minimum:.1f})")
                    change = {"scene": different, "mae": delta}
            if expect and expect.get("relative_to"):
                relative = expect["relative_to"]
                base_key = (f"test_assets/openpbr-furnace/{relative}.usda",
                            record["app"], record["profile"], record["backend"])
                base = index.get(base_key)
                if base is None:
                    failures.append(f"{label}: missing relative reference {relative}")
                else:
                    ratio = (float(np.mean(values["inner_linear"])) /
                             max(float(np.mean(base["metrics"]["inner_linear"])),
                                 1.0e-6))
                    want = float(expect["factor"])
                    tolerance = float(expect.get("tolerance", 0.01))
                    if abs(ratio - want) > tolerance:
                        failures.append(f"{label}: dome ratio {ratio:.4f}, "
                                        f"expected {want:.3f} +/- {tolerance:.3f}")
            row = {
                "scene": scene,
                "capture": label,
                "inner_linear": float(np.mean(values["inner_linear"])),
                "limb_ratio": values["limb_ratio"],
                "background_max": values["background_max"],
                "mae_vs_reference": mae,
            }
            if change is not None:
                row["change_vs_reference"] = change
            key = capture_key(record)
            previous = baseline_captures.get(key)
            if previous is not None:
                drift = abs(row["inner_linear"] - previous["inner_linear"])
                row["baseline_drift"] = drift
                if drift > BASELINE_TOLERANCE:
                    failures.append(f"{label}: baseline drift {drift:.3f} > "
                                    f"{BASELINE_TOLERANCE:.1f}")
            rows.append(row)

    # Cross-profile parity: the same app/backend on two OpenUSD builds should
    # agree for this deterministic asset; differences point at a translation
    # regression rather than at the renderer.
    profile_rows = []
    grouped: dict[tuple[str, str, str], list[dict]] = {}
    for record in records:
        if not record["profile"]:
            continue
        grouped.setdefault((record["scene"], record["app"], record["backend"]),
                           []).append(record)
    for (scene, app, backend), entries in sorted(grouped.items()):
        if len(entries) < 2:
            continue
        entries.sort(key=lambda item: item["profile"])
        for first, second in zip(entries, entries[1:]):
            mae = metrics.masked_mae(first["rgb"], second["rgb"], disk)
            profile_rows.append({
                "scene": scene,
                "app": app,
                "backend": backend,
                "profiles": [first["profile"], second["profile"]],
                "mae": mae,
            })
            if mae > args.profile_mae:
                failures.append(
                    f"{scene} [{app}/{backend}]: profile {first['profile']} vs "
                    f"{second['profile']} MAE {mae:.2f} > {args.profile_mae:.1f}")

    report = {
        "suite": str(suite),
        "results": str(results),
        "reference": args.reference,
        "tier": args.tier,
        "captures": rows,
        "profile_parity": profile_rows,
        "failures": failures,
    }
    json_path = args.json or (results / "openpbr-furnace-report.json")
    json_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    markdown_path = args.markdown or (results / "openpbr-furnace-report.md")
    lines = [
        "# OpenPBR white-furnace report",
        "",
        f"Reference: `{args.reference}` · tier: `{args.tier}`",
        "",
        "| scene | renderer | inner linear | limb/inner | bg max | MAE vs ref |",
        "|---|---|---:|---:|---:|---:|",
    ]
    for row in rows:
        mae = "" if row["mae_vs_reference"] is None else f"{row['mae_vs_reference']:.2f}"
        scene = row["scene"].split("test_assets/openpbr-furnace/", 1)[-1]
        lines.append(
            f"| {scene} | {row['capture']} | "
            f"{row['inner_linear']:.4f} | {row['limb_ratio']:.4f} | "
            f"{row['background_max']:.1f} | {mae} |")
    if failures:
        lines += ["", "## Failures", ""] + [f"- {item}" for item in failures]
    markdown_path.write_text("\n".join(lines) + "\n", encoding="utf-8")

    if args.write_baseline:
        baseline = {
            "version": 1,
            "reference": args.reference,
            "captures": {
                capture_key(record): {
                    "scene": record["scene"],
                    "app": record["app"],
                    "profile": record["profile"],
                    "backend": record["backend"],
                    "inner_linear": float(np.mean(record["metrics"]["inner_linear"])),
                    "limb_ratio": record["metrics"]["limb_ratio"],
                    "background_max": record["metrics"]["background_max"],
                }
                for record in records
            },
        }
        (suite / "baseline.json").write_text(
            json.dumps(baseline, indent=2) + "\n", encoding="utf-8")
        print(f"wrote baseline for {len(records)} captures")

    print(f"{len(rows)} captures, {len(failures)} failure(s)")
    print(f"report: {json_path}")
    print(f"report: {markdown_path}")
    for message in failures:
        print(f"FAIL: {message}", file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
