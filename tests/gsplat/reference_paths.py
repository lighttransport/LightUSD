#!/usr/bin/env python3
"""Locate the optional full Gaussian-splat reference set."""
import os
from pathlib import Path


def reference_root():
    explicit = os.environ.get("LIGHTUSD_GSPLAT_REFS")
    if explicit:
        root = Path(explicit).expanduser()
    else:
        assets = os.environ.get("LIGHTUSD_ASSETS_ROOT")
        if not assets:
            return Path(__file__).resolve().parent / "refs"
        root = Path(assets).expanduser() / "lightusd/gsplat/refs"
    if not root.is_dir():
        raise FileNotFoundError(f"Gaussian reference directory does not exist: {root}")
    return root
