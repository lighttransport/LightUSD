#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure the paired OpenPBR chart and publish a visual CPU transport report."""

import argparse
import json
from pathlib import Path
import shutil
import subprocess

try:
    import numpy as np
    from PIL import Image
except ImportError as error:
    print(f"Skipping CPU subsurface verification: {error}")
    raise SystemExit(77) from error

from furnace_metrics import load_rgb, srgb_to_linear
from generate_subsurface import SUITE

HERE = Path(__file__).resolve().parent
CASES = {
    "rear": "01-Rear light/01-Thickness",
    "rgb": "01-Rear light/02-RGB radius",
    "short": "02-Shadow stripe/01-Short radius",
    "long": "02-Shadow stripe/02-Long radius",
}
WIDTH, HEIGHT = 392, 168
LUMA = np.array([0.2126, 0.7152, 0.0722])


def render(binary, case, output, samples, seed, mode=None):
    scene = case if isinstance(case, Path) else HERE / SUITE / (CASES[case] + ".usda")
    flags = ["--cpu-subsurface", mode] if mode else []
    result = subprocess.run(
        [str(binary.resolve()), str(scene), str(output), "-camera", "/World/Camera",
         "-width", str(WIDTH), "-height", str(HEIGHT), "-ambient", "0",
         "--displayTransform", "srgb", "-materialShading", "lightrt-bsdf",
         "-samples", str(samples), "--pt-seed", str(seed), *flags],
        check=True, capture_output=True, text=True, timeout=120)
    if "unsupported material or boundary" in result.stderr:
        raise RuntimeError(f"CPU fell back to surface shading for {scene.name}")


def data(path):
    return srgb_to_linear(load_rgb(path))


def bounds(cx, cy, half_width, half_height):
    def px(x):
        return round(WIDTH / 2 + x * WIDTH / 4.9)

    def py(y):
        return round(HEIGHT / 2 - y * HEIGHT / 2.1)

    return px(cx - half_width), py(cy + half_height), px(cx + half_width), py(cy - half_height)


def region(image, cx, cy, half_width, half_height):
    x0, y0, x1, y1 = bounds(cx, cy, half_width, half_height)
    return image[y0:y1, x0:x1]


def stripe_profile(image, y):
    # Average the three identical front-face silhouettes and both stripe edges.
    strips = [region(image, x, y, 0.17, 0.23) @ LUMA for x in (-1.8, -0.9, 0)]
    profile = np.mean(strips, axis=(0, 2))
    distance = ((np.arange(profile.size) + 0.5) - profile.size / 2) / (HEIGHT / 2.1)
    return distance, 0.5 * (profile + profile[::-1])


def measure(paths, control):
    rear = data(paths["rear"])
    face = lambda x, y: region(rear, x, y, 0.085, 0.10).mean(axis=(0, 1))
    discs = [float(face(x, -0.46) @ LUMA) for x in (-1.8, -0.9, 0)]
    steps = [float(face(x, -0.46) @ LUMA) for x in (1.62, 1.98)]
    rgb = region(data(paths["rgb"]), 0, -0.46, 0.13, 0.17).mean(axis=(0, 1))
    dark = max(face(x, 0.46) @ LUMA for x in (-1.8, -0.9, 0, 0.9, 1.8))
    x, top = stripe_profile(control, 0.46)
    # Locate the light/shadow boundary in the diffuse control, then integrate
    # the normalized subsurface profile on the shadow side of that boundary.
    edge = x[x > 0][np.argmax(np.diff(top[x > 0]))]
    shadow = (x > 0) & (x < edge - 0.0125)
    lit = (x > edge + 0.0375) & (x < edge + 0.0875)
    stripe = {}
    for case in ("short", "long"):
        _, values = stripe_profile(data(paths[case]), -0.46)
        stripe[case] = float(values[shadow].mean() / values[lit].mean())
    gap = float(region(rear, -1.35, -0.46, 0.045, 0.17).max())
    return {"disc_luminance": discs, "step_luminance": steps, "thick_rgb": rgb.tolist(),
            "control_floor": float(dark), "stripe_edge": float(edge),
            "stripe_leak": stripe, "between_specimens": gap}


def plot(output, paths, control):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    fig, axes = plt.subplots(2, 2, figsize=(10, 6), layout="constrained")
    for ax, key, title in (
            (axes[0, 0], "rear", "Rear illumination • diffuse above, subsurface below"),
            (axes[0, 1], "rgb", "RGB mean free path • longer red, shorter blue"),
            (axes[1, 0], "long", "Grazing light • the dark stripe is a cast shadow")):
        with Image.open(paths[key]) as image:
            ax.imshow(image.convert("RGB"))
        ax.set_title(title, fontsize=10)
        ax.set_axis_off()
    ax = axes[1, 1]
    for name, img, y in (
            ("Diffuse control", control, 0.46),
            ("Short radius", data(paths["short"]), -0.46),
            ("Long radius", data(paths["long"]), -0.46)):
        x, values = stripe_profile(img, y)
        ax.plot(x, values, label=name)
    ax.axvspan(-0.11, 0.11, color="#777777", alpha=0.16)
    ax.set(xlabel="Distance from stripe center (stage units)", ylabel="Linear luminance",
           title="Shadow edge on the three discs")
    ax.legend(loc="best", fontsize=8)
    fig.savefig(output, dpi=130)
    plt.close(fig)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("lusdrender", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--captures", type=Path, help="attach the plot to CPU random-walk viewer captures")
    parser.add_argument("--plot", action="store_true")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    surface = args.output / "surface.png"
    explicit_surface = args.output / "surface-explicit.png"
    render(args.lusdrender, "short", surface, 64, 1)
    render(args.lusdrender, "short", explicit_surface, 64, 1, "surface")
    if surface.read_bytes() != explicit_surface.read_bytes():
        raise RuntimeError("Explicit surface mode changed the default image")
    control = data(surface)
    paired = args.output / "short-paired-control.png"
    render(args.lusdrender, "short", paired, 64, 1, "random-walk")
    if np.abs(region(data(paired) - control, -0.9, 0.46, 0.17, 0.20)).mean() > 1e-4:
        raise RuntimeError("Zero-weight control changed with random walk")
    control_stage = args.output / "zero-weight.usda"
    original = HERE / SUITE / (CASES["short"] + ".usda")
    chart = (original.parent / "../_shared/chart.usda").resolve()
    control_stage.write_text(original.read_text().replace(
        "@../_shared/chart.usda@", f"@{chart}@").replace(
        "inputs:subsurface_weight = 1", "inputs:subsurface_weight = 0"))
    isolated, isolated_walk = (args.output / name for name in (
        "zero-weight-surface.png", "zero-weight-walk.png"))
    render(args.lusdrender, control_stage, isolated, 16, 1)
    render(args.lusdrender, control_stage, isolated_walk, 16, 1, "random-walk")
    if isolated.read_bytes() != isolated_walk.read_bytes():
        raise RuntimeError("Enabling random walk changed an all-zero-weight scene")
    dome = args.output / "dome-walk.png"
    render(args.lusdrender, HERE / SUITE / "03-Dome/01-Neutral environment.usda",
           dome, 64, 1, "random-walk")
    if region(data(dome), -0.9, -0.46, 0.17, 0.14).mean() < 0.01:
        raise RuntimeError("The subsurface walk did not gather the textured dome")
    results = {}
    for samples, seed in ((256, 1), (512, 7)):
        paths = {key: args.output / f"{key}-{samples}-{seed}.png" for key in CASES}
        for key, path in paths.items():
            render(args.lusdrender, key, path, samples, seed, "random-walk")
        stats = measure(paths, control)
        results[f"{samples} spp, seed {seed}"] = stats
        thin, _, thick = stats["disc_luminance"]
        thin_step, thick_step = stats["step_luminance"]
        r, g, b = stats["thick_rgb"]
        spread = stats["stripe_leak"]["long"] - stats["stripe_leak"]["short"]
        checks = {
            "thickness": thin > thick + 0.015 and thin_step > thick_step + 0.015,
            "RGB radius": r > g + 0.005 and g > b + 0.005,
            "dark control and gap": stats["control_floor"] < 0.002 and stats["between_specimens"] == 0,
            "shadow profile": 0.08 < stats["stripe_edge"] < 0.13 and spread > 0.03,
        }
        if not all(checks.values()):
            raise RuntimeError(f"Subsurface check failed: {checks}\n{json.dumps(stats, indent=2)}")
    first, final = results.values()
    for key in ("disc_luminance", "step_luminance", "thick_rgb"):
        if not np.allclose(first[key], final[key], atol=0.012, rtol=0.08):
            raise RuntimeError(f"{key} did not converge: {first[key]} versus {final[key]}")
    for case in ("short", "long"):
        if abs(first["stripe_leak"][case] - final["stripe_leak"][case]) > 0.055:
            raise RuntimeError(f"{case} stripe profile did not converge")
    (args.output / "metrics.json").write_text(json.dumps(results, indent=2) + "\n")
    print(json.dumps(results, indent=2))
    if args.plot or args.captures:
        report = args.output / "subsurface-analysis.png"
        plot(report, paths, control)
        if args.captures:
            for manifest in args.captures.glob("*/manifest.json"):
                settings = json.loads(manifest.read_text())["settings"]
                if settings.get("cpu_subsurface") == "random-walk":
                    shutil.copyfile(report, manifest.parent / report.name)


if __name__ == "__main__":
    main()
