#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise an attached reference controller and its native preview modes."""

import argparse
import json
from pathlib import Path
import shutil
import time

from references import viewer_client, SOURCES, save, wait_for


def run(port, reuse, animated_extents):
    client = viewer_client(port)

    def panel(op, **kw):
        return client.call("compare_panel", dict(op=op, **kw))

    root = Path(panel("status")["control_directory"])
    assert json.loads((root / "control-state.json").read_text())["reference_controller"]
    previews = root / ("test-" + str(time.time_ns()))
    previews.mkdir()
    print(previews, flush=True)
    for source in reversed(SOURCES):
        name = str(time.time_ns())
        base = root / "control-requests"
        request = base / (name + ".request.json")
        response = base / (name + ".response.json")
        save(
            request,
            dict(
                tool="show" if reuse else "capture",
                arguments={"source": source, "animated_extents": animated_extents},
            ),
        )
        wait_for(response.exists, timeout=600)
        result = json.loads(response.read_text())
        response.unlink()
        assert result["ok"] and result["reference"] == source, result
        print(source, result["directory"], flush=True)
        time.sleep(1.2)
        for mode in (1, 0):
            panel("open", mode=mode)
            time.sleep(0.4)
            panel("window_capture")

            def ready():
                r = panel("status")["window_capture"]
                return r if r and not r["pending"] else None

            receipt = wait_for(ready)
            assert receipt["written"], receipt
            shutil.copyfile(receipt["path"], previews / (source + "-" + str(mode) + ".png"))


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--port", type=int, default=8082)
    cli.add_argument("--reuse", action="store_true")
    cli.add_argument("--animated-extents", action="store_true")
    args = cli.parse_args()
    run(args.port, args.reuse, args.animated_extents)
