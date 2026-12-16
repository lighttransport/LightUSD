# SPDX-License-Identifier: Apache-2.0
"""Domain randomization batches as NumPy arrays.

Runs the ``usd-randomize`` tool (see ``doc/domain-randomize.md``), which owns the
sampling so that Python and C++ callers get identical draws, and returns the
parameter matrix as a ``(count, parameters)`` float64 array next to the override
layers. The tool is found from ``exe``, ``$LIGHTUSD_USD_RANDOMIZE`` or ``PATH``.
"""
from __future__ import annotations

import csv
import os
import shutil
import subprocess
from dataclasses import dataclass
from pathlib import Path
from typing import Mapping, Optional, Sequence, Tuple

__all__ = ["RandomizationBatch", "sample"]

_PARAMETERS = ("mass", "friction", "restitution", "damping", "stiffness", "force", "gravity", "light", "color")


@dataclass(frozen=True)
class RandomizationBatch:
    paths: Tuple[str, ...]       #: prim path of each column
    attributes: Tuple[str, ...]  #: attribute of each column (color channels end in .r/.g/.b)
    base: "object"               #: np.ndarray (parameters,): authored values
    values: "object"             #: np.ndarray (count, parameters): sampled absolute values
    layers: Tuple[Path, ...]     #: one override layer per sample

    def column(self, path: str, attribute: str):
        """Values of one parameter over all samples."""
        for i, (p, a) in enumerate(zip(self.paths, self.attributes)):
            if p == path and a == attribute:
                return self.values[:, i]
        raise KeyError((path, attribute))


def sample(stage_path, out_prefix, ranges: Mapping[str, Sequence[float]], *, count: int = 1, seed: int = 0,
           log_uniform: bool = False, textures: Sequence = (), exe: Optional[str] = None) -> RandomizationBatch:
    """Draw ``count`` samples. ``ranges`` maps a parameter name to a ``(lo, hi)`` multiplier range.

    ``textures`` lists image files; each sample picks one for every base-color texture, and the matching column holds
    its index in ``textures`` (``base`` is -1, the authored file).
    """
    import numpy as np

    tool = exe or os.environ.get("LIGHTUSD_USD_RANDOMIZE") or shutil.which("usd-randomize")
    if not tool:
        raise FileNotFoundError("usd-randomize not found; pass exe= or set LIGHTUSD_USD_RANDOMIZE")
    unknown = sorted(set(ranges) - set(_PARAMETERS))
    if unknown:
        raise ValueError("unknown randomization parameters: %s" % ", ".join(unknown))
    if count < 1:
        raise ValueError("count must be at least 1")
    prefix = str(out_prefix)
    cmd = [tool, str(stage_path), "-o", prefix, "--seed", str(int(seed)), "--count", str(int(count))]
    for name, (lo, hi) in ranges.items():
        cmd += ["--" + name, "%r:%r" % (float(lo), float(hi))]
    for texture in textures:
        cmd += ["--texture", str(texture)]
    if log_uniform:
        cmd.append("--log")
    run = subprocess.run(cmd, capture_output=True, text=True)
    if run.returncode:
        raise RuntimeError("usd-randomize failed: " + run.stderr.strip())
    with open(prefix + ".csv", newline="") as f:
        rows = list(csv.reader(f))
    paths, attributes, base = rows[0][1:], rows[1][1:], rows[2][1:]
    values = np.array([[float(v) for v in r[1:]] for r in rows[3:]], dtype=np.float64).reshape(count, len(paths))
    layers = tuple(Path("%s_%04d.usda" % (prefix, i)) for i in range(count))
    return RandomizationBatch(tuple(paths), tuple(attributes), np.array([float(v) for v in base]), values, layers)
