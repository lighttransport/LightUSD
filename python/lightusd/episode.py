# SPDX-License-Identifier: Apache-2.0
"""Write a rollout held in NumPy arrays as USD time samples.

Runs the ``usd-episode`` tool (see ``doc/episode.md``), which owns the mapping
from channel names to joints, drives and bodies. Load parquet, HDF5 or npz
data with the library of your choice and pass the arrays here. The tool is found
from ``exe``, ``$LIGHTUSD_USD_EPISODE`` or ``PATH``.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
from pathlib import Path
from typing import Mapping, Optional

__all__ = ["write"]

_POSE = (".tx", ".ty", ".tz", ".qw", ".qx", ".qy", ".qz")


def write(robot, output, time, channels: Optional[Mapping] = None, *, poses: Optional[Mapping] = None,
          fps: float = 30.0, degrees: bool = False, exe: Optional[str] = None) -> Path:
    """Write the episode layer ``output`` for the stage ``robot`` and return its path.

    ``time`` is ``(frames,)`` in seconds. ``channels`` maps a CSV column name (a
    joint name, ``target:NAME``, ...) to ``(frames,)`` values. ``poses`` maps a
    rigid body to ``(frames, 7)`` values ``x y z qw qx qy qz``, the layout of a
    MuJoCo free joint's ``qpos``. Warnings of the tool are raised as ``UserWarning``.
    """
    import warnings

    import numpy as np

    tool = exe or os.environ.get("LIGHTUSD_USD_EPISODE") or shutil.which("usd-episode")
    if not tool:
        raise FileNotFoundError("usd-episode not found; pass exe= or set LIGHTUSD_USD_EPISODE")
    t = np.asarray(time, dtype=np.float64)
    if t.ndim != 1 or t.size == 0:
        raise ValueError("time must be a non-empty 1-D array")
    names, columns = ["time"], [t]

    def add(name, values):
        if name in names or any(c in name for c in ",\r\n") or name != name.strip():
            raise ValueError("duplicate or invalid channel name: %r" % name)
        values = np.asarray(values, dtype=np.float64)
        if values.shape != t.shape:
            raise ValueError("channel %r has shape %s, expected %s" % (name, values.shape, t.shape))
        names.append(name)
        columns.append(values)

    for name, values in (channels or {}).items():
        add(name, values)
    for body, values in (poses or {}).items():
        values = np.asarray(values, dtype=np.float64)
        if values.shape != (t.size, 7):
            raise ValueError("pose %r has shape %s, expected (%d, 7)" % (body, values.shape, t.size))
        for i, suffix in enumerate(_POSE):
            add(body + suffix, values[:, i])
    if len(names) == 1:
        raise ValueError("no channels or poses given")
    if not all(np.all(np.isfinite(c)) for c in columns):
        raise ValueError("values must be finite")

    with tempfile.TemporaryDirectory() as work:
        table = os.path.join(work, "episode.csv")
        np.savetxt(table, np.column_stack(columns), delimiter=",", header=",".join(names), comments="", fmt="%.17g")
        cmd = [tool, str(robot), table, "-o", str(output), "--fps", repr(float(fps))]
        if degrees:
            cmd.append("--degrees")
        run = subprocess.run(cmd, capture_output=True, text=True)
    if run.returncode:
        raise RuntimeError("usd-episode failed: " + run.stderr.strip())
    for line in run.stderr.splitlines():
        if line.startswith("warning: "):
            warnings.warn(line[len("warning: "):], UserWarning, stacklevel=2)
    return Path(output)
