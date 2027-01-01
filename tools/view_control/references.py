#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Attach to lusdview MCP. Drive isolated reference viewers from its paused frame."""

import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import secrets
import signal
import subprocess
import sys
import time

from control import ViewerClient
from comparison_utils import blender
from session import equivalent, frame_matches, states_equal, time_equivalent
from report import write_report

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT))
from tools.ousddiff.images import compare, validate

SOURCES = ("usdview", "usdrecord", "Blender viewport", "Blender Cycles")


def viewer_client(port):
    token_file = os.getenv("LUSDVIEW_MCP_TOKEN_FILE")
    return ViewerClient(
        "http://127.0.0.1:%d/mcp" % port,
        Path(token_file).read_text().strip() if token_file else None,
    )


def save(path, data):
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(data, allow_nan=False, indent=2))
    tmp.replace(path)


def wait_for(check, child=None, timeout=90):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = check()
        if result:
            return result
        if child is not None and child.poll() is not None:
            raise RuntimeError("Reference process exited before capture")
        time.sleep(0.08)
    raise TimeoutError("Timed out waiting for a completed reference frame")


@contextmanager
def process(command, log, env=None):
    with log.open("w") as f:
        child = subprocess.Popen(command, env=env, stdout=f, stderr=subprocess.STDOUT)
        try:
            yield child
        finally:
            if child.poll() is None:
                child.terminate()
                try:
                    child.wait(5)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()


def snapshot(client, target):
    initial = client.call("view_state")
    if (
        initial["timeline"]["playing"]
        or initial["scene"]["loading"]
        or not initial["scene"]["loaded"]
    ):
        raise ValueError("Wait for loading to finish and pause playback first")
    token = secrets.token_hex(16)

    def barrier():
        value = client.call("view_state")["barrier"]
        return value if value and value["token"] == token else None

    client.call("frame_barrier", {"token": token})
    try:
        frame = wait_for(barrier)
        if not frame["ready"]:
            raise RuntimeError(frame.get("error", "Frame readback failed"))
        state = frame["state"]
        if not frame_matches(state, initial) or state.get("material_edits") != initial.get(
            "material_edits"
        ):
            raise RuntimeError("View changed during capture. Pause and retry.")
        client.call(
            "screenshot",
            {"path": str(target), "barrier": token, "after_frame": initial["frame_serial"]},
        )
        validate(target, state["size"])
        return state
    finally:
        client.call("frame_barrier", {"token": token, "cancel": True})


def usdview(directory, state, sdk, env):
    token = secrets.token_hex(32)
    key = directory / "remote.token"
    endpoint = directory / "endpoint.json"
    key.write_text(token)
    cmd = [
        sdk / "bin/usdview",
        "--defaultsettings",
        "--remote-control",
        "--remote-token-file",
        key,
        "--remote-info-file",
        endpoint,
        directory / "scene.usda",
    ]
    try:
        with process(cmd, directory / "usdview.log", env) as child:
            wait_for(endpoint.exists, child)
            client = ViewerClient(json.loads(endpoint.read_text())["endpoint"], token, 60)
            wait_for(lambda: client.call("view_state").get("rendered_camera"), child)
            w, h = state["size"]
            client.call("viewport", dict(op="resize", width=w, height=h))
            settings = {k: state["display"][k] for k in ("guide", "proxy", "render", "mode")}
            settings.update(hud=False, bboxes=False, skeleton=False)
            if state["display"]["background"] in ("black", "white"):
                settings["background"] = state["display"]["background"]
            client.call("render_settings", settings)
            client.call("timeline", dict(op="seek", time=state["timeline"]["time"]))
            client.call("viewport", dict(op="set_camera", camera=state["camera"]))
            peer = snapshot(client, directory / "reference.png")
            save(directory / "usdview.json", peer)
            if not states_equal(peer, state, "camera") or not time_equivalent(
                peer["timeline"]["time"], state["timeline"]["time"]
            ):
                raise ValueError("usdview did not acknowledge requested camera/time")
    finally:
        key.unlink(missing_ok=True)


def prepare(args, directory, state):
    save(directory / "state.json", state)
    sdk = args.sdk.resolve()
    env = dict(os.environ, QT_QPA_PLATFORM="xcb", PYOPENGL_PLATFORM="glx")
    candidates = [sdk / "lib/python", *sorted((sdk / "lib").glob("python*/site-packages"))]
    bindings = next((path for path in candidates if (path / "pxr").is_dir()), None)
    if not bindings:
        raise ValueError(f"Cannot find pxr Python bindings under {sdk}/lib. Check --sdk")
    env["PYTHONPATH"] = str(bindings)
    libraries = [str(sdk / "lib"), str(sdk.parent / "deps/inst/lib")]
    if env.get("LD_LIBRARY_PATH"):
        libraries.append(env["LD_LIBRARY_PATH"])
    env["LD_LIBRARY_PATH"] = os.pathsep.join(libraries)
    with (directory / "stage.log").open("w") as log:
        subprocess.run(
            [args.python, HERE / "reference_stage.py", directory],
            env=env,
            check=True,
            stdout=log,
            stderr=subprocess.STDOUT,
            timeout=180,
        )
    info = json.loads((directory / "prepared.json").read_text())
    return sdk, env, info


def capture(args, client, source, animated_extents=False):
    if source not in SOURCES:
        raise ValueError("Unknown reference")
    directory = args.out / ("capture-" + str(time.time_ns()))
    directory.mkdir(mode=0o700)
    state = snapshot(client, directory / "candidate.png")
    state["reference"] = source
    state["animated_extents"] = animated_extents and source in ("usdview", "usdrecord")
    sdk, env, info = prepare(args, directory, state)
    if source == "usdview":
        usdview(directory, state, sdk, env)
    elif source == "usdrecord":
        purposes = ",".join(k for k in ("guide", "render", "proxy") if state["display"][k])
        cmd = [
            sdk / "bin/usdrecord",
            directory / "scene.usda",
            directory / "frame.####.######.png",
            "--egl",
            "--ignoreRenderSettings",
            "--skeletonDisplay",
            "0",
            "--camera",
            info["camera"],
            "--frames=" + str(state["timeline"]["time"]),
            "--imageWidth",
            str(state["size"][0]),
            "--purposes",
            purposes,
            "--complexity",
            "low",
            "--diagnostics",
            directory / "record.json",
        ]
        with (directory / "usdrecord.log").open("w") as log:
            subprocess.run(
                cmd,
                env=dict(env, PYOPENGL_PLATFORM="egl"),
                check=True,
                stdout=log,
                stderr=subprocess.STDOUT,
                timeout=180,
            )
        (frame,) = json.loads((directory / "record.json").read_text())["frames"]
        if not time_equivalent(frame["time"], state["timeline"]["time"]):
            raise ValueError("usdrecord time mismatch")
        for key in ("transform", "projection", "aspect"):
            if not equivalent(frame["camera"][key], state["camera"][key]):
                raise ValueError("usdrecord camera mismatch: " + key)
        (image,) = directory.glob("frame.*.png")
        image.rename(directory / "reference.png")
    else:
        cmd = [
            args.blender,
            "--factory-startup",
            "--disable-autoexec",
            "--python-exit-code",
            "1",
            "--python",
            HERE / "reference_blender.py",
            "--",
            directory,
        ]
        if source == "Blender Cycles":
            cmd.insert(1, "--background")
        with process(cmd, directory / "blender.log") as child:
            wait_for((directory / "blender.json").exists, child, 300)
        actual = json.loads((directory / "blender.json").read_text())
        if abs(actual["time"] - state["timeline"]["time"]) > 1e-3:
            raise ValueError("Blender time mismatch")
    image = directory / "reference.png"
    validate(image, state["size"])
    metrics = compare(image, directory / "candidate.png", directory)
    write_report(directory, image, directory / "candidate.png", metrics, source, "lusdview")
    result = dict(
        directory=directory.name,
        reference=source,
        time=state["timeline"]["time"],
        edits=len(info["materials"]),
        metrics=metrics,
        animated_extents=state["animated_extents"],
        corrected_extents=info.get("corrected_extents", 0),
    )
    save(directory / "capture.json", result)
    print(directory, source, result["time"], flush=True)
    return result


class BlenderFollow:
    """Sample the latest state instead of queuing obsolete playback frames."""

    def __init__(self, args):
        self.args = args
        self.owner = secrets.token_hex(16)
        self.active = False
        self.previous = None

    def call(self, action, state=None, directory=None):
        # Only the local controller selects the script. Scene data is JSON.
        module = str(HERE / "blender_follow.py")
        payload = json.dumps(state, allow_nan=False)
        code = (
            f"import runpy, json\n"
            f"print(json.dumps(runpy.run_path({module!r})['dispatch']("
            f"{self.owner!r},{action!r},json.loads({payload!r}),{str(directory)!r})))"
        )
        result = json.loads(blender(code, self.args.blender_mcp).splitlines()[-1])
        save(self.args.out / "blender-follow.json", result)
        return result

    def stop(self):
        if self.active:
            try:
                self.call("stop")
            except Exception as exc:
                print(f"Blender unlink failed: {exc}", file=sys.stderr, flush=True)
            finally:
                self.active = False
                self.previous = None

    def update(self, client):
        state = client.call("view_state")
        scene = state["scene"]
        if not scene["loaded"] or scene["loading"]:
            if self.active:
                return
            raise ValueError("Wait for the scene to finish loading")
        identity = (
            scene["filepath"],
            scene["stage_revision"],
            scene["scene_generation"],
            state.get("material_edits"),
            [state["display"][k] for k in ("guide", "proxy", "render")],
        )
        pose = (state["camera"], state["size"], state["timeline"]["time"])
        if self.active and identity != self.identity:
            # Rebuild only for stable scene/material changes, never for navigation.
            if getattr(self, "pending", None) != identity:
                self.pending = identity
                self.changed = time.monotonic()
                return
            if time.monotonic() - self.changed < 0.6:
                return
            self.stop()
        self.pending = None
        if not self.active:
            state.update(reference="Blender viewport", live_blender=True)
            directory = self.args.out / ("follow-" + str(time.time_ns()))
            directory.mkdir(mode=0o700)
            prepare(self.args, directory, state)
            self.active = True
            self.call("start", state, directory)
            self.identity = identity
        elif pose != self.previous:
            self.call("update", {key: state[key] for key in ("camera", "timeline", "size")})
        self.previous = pose


def serve(args, client):
    requests = args.out / "control-requests"
    requests.mkdir(exist_ok=True)
    follow = BlenderFollow(args) if args.blender_mcp else None
    status = dict(reference_controller=True, blender_mcp=bool(follow), following=False)
    saved = {}
    for path in sorted(args.out.glob("capture-*/capture.json")):
        item = json.loads(path.read_text())
        saved[item["reference"], item.get("animated_extents", False)] = item
        status["capture"] = item
    save(args.out / "control-state.json", status)
    refresh = []
    try:
        while True:
            if status["following"]:
                try:
                    follow.update(client)
                except Exception as exc:
                    status.update(following=False, follow_error=str(exc)[:300])
                    save(args.out / "control-state.json", status)
                    refresh = [time.monotonic() + 0.7]
                    follow.stop()
            for request in sorted(requests.glob("*.request.json")):
                try:
                    msg = json.loads(request.read_text())
                    params = msg["arguments"]
                    if msg["tool"] == "follow" and follow:
                        status.pop("follow_error", None)
                        if params["enabled"]:
                            follow.update(client)
                        else:
                            follow.stop()
                        status["following"] = follow.active
                        result = dict(ok=True, following=follow.active)
                    else:
                        source = params["source"]
                        correct = params.get("animated_extents", False) and source in (
                            "usdview",
                            "usdrecord",
                        )
                        key = source, correct
                        if msg["tool"] == "capture":
                            saved[key] = capture(args, client, source, correct)
                        elif msg["tool"] != "show":
                            raise ValueError("Unsupported command")
                        if key not in saved:
                            raise ValueError("Capture this reference and bounds setting first")
                        status["capture"] = saved[key]
                        result = dict(ok=True, **status["capture"])
                    save(args.out / "control-state.json", status)
                except Exception as exc:
                    print(str(exc), flush=True)
                    result = dict(ok=False, error=str(exc)[:400])
                    if follow and follow.active and not status["following"]:
                        follow.stop()
                save(request.with_name(request.name.replace(".request.", ".response.")), result)
                request.unlink()
                # Do not block camera following while the native panel decodes.
                refresh = [time.monotonic() + delay for delay in (0.6, 1.2, 2.2)]
            if refresh and time.monotonic() >= refresh[0]:
                refresh.pop(0)
                client.call("compare_panel", dict(op="refresh"))
            time.sleep(0.1 if status["following"] else 0.15)
    finally:
        if follow:
            follow.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=8082)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--sdk", type=Path, default=ROOT.parent / "OpenUSD/dist-v26.11")
    parser.add_argument("--python", type=Path, default=ROOT.parent / "OpenUSD/.venv/bin/python3")
    parser.add_argument("--blender", default="blender")
    parser.add_argument("--once", choices=SOURCES)
    parser.add_argument(
        "--animated-extents",
        action="store_true",
        help="Correct OpenUSD skinned mesh bounds for --once",
    )
    parser.add_argument(
        "--blender-mcp",
        type=int,
        metavar="PORT",
        help="Enable optional live Blender follow via local MCP",
    )
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.out.mkdir(mode=0o700, parents=True, exist_ok=True)
    client = viewer_client(args.port)
    if args.once:
        capture(args, client, args.once, args.animated_extents)
    else:
        directory = client.call("compare_panel", dict(op="status"))["control_directory"]
        if Path(directory).resolve() != args.out:
            sys.exit("Control directory mismatch with running lusdview")

        def shutdown(*_):
            raise SystemExit(0)

        signal.signal(signal.SIGTERM, shutdown)
        serve(args, client)
