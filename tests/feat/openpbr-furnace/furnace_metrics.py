#!/usr/bin/env python3
"""Shared metrics for the OpenPBR white-furnace sphere scenes.

The sphere, camera and dome are fixed by matrix.json, so the foreground mask
can be derived analytically from the perspective projection instead of from
any renderer's background (usdrecord hides the dome, usdview can show it, and
lusdrender CPU shows it unless -hideDome is passed).
"""

from __future__ import annotations

import json
import math
import pathlib

import numpy as np
from PIL import Image


def load_expectations(path: pathlib.Path) -> dict:
    return json.loads(pathlib.Path(path).read_text(encoding="utf-8"))


def load_rgb(path: pathlib.Path) -> np.ndarray:
    with Image.open(path) as image:
        return np.asarray(image.convert("RGB"), dtype=np.float64)


def srgb_to_linear(value: np.ndarray) -> np.ndarray:
    v = value / 255.0
    return np.where(v <= 0.04045, v / 12.92, ((v + 0.055) / 1.055) ** 2.4)


def linear_to_srgb(value: np.ndarray) -> np.ndarray:
    v = np.clip(value, 0.0, 1.0)
    return np.where(v <= 0.0031308, v * 12.92, 1.055 * v ** (1.0 / 2.4) - 0.055)


def silhouette_radius(expectations: dict, width: int, height: int) -> float:
    """Radius in pixels of the projected sphere silhouette (tangent cone)."""
    camera = expectations["camera"]
    sphere = expectations["sphere"]
    # The camera looks down -Z from translate[2] at a sphere at the origin.
    distance = abs(float(camera["translate"][2]))
    radius = float(sphere["radius"])
    if distance <= radius:
        raise ValueError("camera is inside the furnace sphere")
    fx = float(camera["focal_length"]) / float(camera["horizontal_aperture"]) * width
    fy = float(camera["focal_length"]) / float(camera["vertical_aperture"]) * height
    focal_px = 0.5 * (fx + fy)
    return focal_px * radius / math.sqrt(distance * distance - radius * radius)


def radial_masks(expectations: dict, width: int, height: int) -> dict[str, np.ndarray]:
    radius = silhouette_radius(expectations, width, height)
    yy, xx = np.mgrid[0:height, 0:width]
    cx, cy = width / 2.0, height / 2.0
    r = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2) / radius
    disk = r <= 1.0 - 2.0 / radius  # drop the anti-aliased rim
    return {
        "radius": np.array(radius),
        "inner": r <= 0.45,
        "mid": (r >= 0.45) & (r <= 0.70),
        "limb": (r >= 0.85) & (r <= 0.95),
        "disk": disk,
        "background": r >= 1.0 + 10.0 / radius,
    }


def image_metrics(rgb: np.ndarray, masks: dict[str, np.ndarray]) -> dict:
    linear = srgb_to_linear(rgb)
    result = {
        "mean_srgb": [float(v) for v in rgb[masks["disk"]].mean(axis=0)],
        "mean_linear": [float(v) for v in linear[masks["disk"]].mean(axis=0)],
        "inner_linear": [float(v) for v in linear[masks["inner"]].mean(axis=0)],
        "mid_linear": [float(v) for v in linear[masks["mid"]].mean(axis=0)],
        "limb_linear": [float(v) for v in linear[masks["limb"]].mean(axis=0)],
        "background_srgb": [float(v) for v in rgb[masks["background"]].mean(axis=0)],
        "background_max": float(rgb[masks["background"]].max()) if masks["background"].any() else 0.0,
        "saturated_fraction": float(np.mean(np.max(rgb[masks["disk"]], axis=1) >= 254.0)),
    }
    inner = max(1.0e-6, sum(result["inner_linear"]) / 3.0)
    limb = sum(result["limb_linear"]) / 3.0
    result["limb_ratio"] = float(limb / inner)
    result["luminance"] = float(
        0.2126 * result["mean_linear"][0] +
        0.7152 * result["mean_linear"][1] +
        0.0722 * result["mean_linear"][2])
    return result


def masked_mae(a: np.ndarray, b: np.ndarray, mask: np.ndarray) -> float:
    if a.shape != b.shape:
        raise ValueError(f"image size mismatch: {a.shape} vs {b.shape}")
    if not mask.any():
        return 0.0
    return float(np.abs(a[mask] - b[mask]).mean())


def luminance(rgb: np.ndarray) -> np.ndarray:
    return 0.2126 * rgb[..., 0] + 0.7152 * rgb[..., 1] + 0.0722 * rgb[..., 2]
