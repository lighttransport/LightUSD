#!/usr/bin/env python3
"""lusdrender -mcp: the native MCP server, over stdio and HTTP.

    check_mcp.py LUSDRENDER OUTDIR

Every render through MCP must be byte-identical to the CLI render with the same flags, camera and
time. Checks:
- initialize / tools/list (the tool set), a tool call before load is an error, unknown tools and
  bad arguments are errors (isError), not crashes;
- load with CLI flags, render to a path and inline (base64 PNG) == CLI render;
- set_time then render == CLI -timecode render (and the geometry update path is reported);
- render_frames == CLI -frames, with progress notifications;
- render_frames stops between frames on notifications/cancelled;
- set_camera / orbit / autoframe / use_camera / list_cameras;
- list_prims / inspect_prim (time-sampled values at a time);
- compare (identical and different images);
- eval (QuickJS builds only);
- the same render over HTTP (-mcpHttp PORT, POST /mcp).
"""
import base64
import json
import socket
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_frames_update import HEADER, ground, moving_cubes, skinned_tube  # noqa: E402

FLAGS = ["-camera", "/Cam", "-w", "96", "-height", "64", "-usdrecordLook",
         "-referenceCameraLight", "-threads", "4"]


class Stdio:
    def __init__(self, exe, extra=()):
        self.p = subprocess.Popen([exe, "-mcp", *extra], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        self.next_id = 0
        self.notes = []

    def send(self, msg):
        self.p.stdin.write(json.dumps(msg) + "\n")
        self.p.stdin.flush()

    def request(self, method, params=None, wait=True):
        self.next_id += 1
        msg = {"jsonrpc": "2.0", "id": self.next_id, "method": method}
        if params is not None:
            msg["params"] = params
        self.send(msg)
        return self.wait(self.next_id) if wait else self.next_id

    def wait(self, rid):
        while True:
            line = self.p.stdout.readline()
            if not line:
                raise RuntimeError("server exited")
            m = json.loads(line)
            if m.get("id") == rid:
                return m
            self.notes.append(m)

    def call(self, name, args=None, meta=None, wait=True):
        params = {"name": name, "arguments": args or {}}
        if meta:
            params["_meta"] = meta
        return self.request("tools/call", params, wait)

    def close(self):
        self.p.stdin.close()
        self.p.wait(timeout=60)


def result_json(resp):
    return json.loads(resp["result"]["content"][-1]["text"])


def is_error(resp):
    return bool(resp.get("result", {}).get("isError"))


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def main():
    exe, out = sys.argv[1], Path(sys.argv[2]) / "mcp"
    out.mkdir(parents=True, exist_ok=True)
    failures = []

    def check(name, ok, detail=""):
        print(f"{name}: {'ok' if ok else 'FAIL'} {detail}")
        if not ok:
            failures.append(name)

    usda = out / "scene.usda"
    usda.write_text(HEADER.replace("endTimeCode = 6", "endTimeCode = 12") + ground() +
                    skinned_tube() + moving_cubes())

    def cli(png, extra=()):
        r = subprocess.run([exe, str(usda), str(png), "-rtPreview", *FLAGS, *extra],
                           capture_output=True, text=True, timeout=300)
        if r.returncode != 0:
            raise RuntimeError(r.stderr[-1500:])
        return Path(png).read_bytes()

    s = Stdio(exe)
    init = s.request("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                    "clientInfo": {"name": "check", "version": "1"}})
    check("initialize", init["result"]["serverInfo"]["name"] == "lusdrender")
    s.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
    names = {t["name"] for t in s.request("tools/list")["result"]["tools"]}
    want = {"load", "set_time", "render", "render_frames", "set_resolution", "set_camera", "orbit",
            "autoframe", "list_cameras", "use_camera", "list_prims", "inspect_prim", "compare",
            "get_scene_info", "stats", "bounds"}
    check("tools/list", want <= names, f"missing {sorted(want - names)}")
    check("call before load is an error", is_error(s.call("render", {"path": str(out / "x.png")})))
    check("unknown tool is an error", is_error(s.call("no_such_tool")))
    check("unknown method", "error" in s.request("no/such/method"))

    r = s.call("load", {"path": str(usda), "args": FLAGS})
    check("load", not is_error(r) and result_json(r)["triangles"] > 0)
    check("bad load flags are an error", is_error(s.call("load", {"path": str(usda),
                                                                  "args": ["-noSuchFlag"]})))
    # the failed load dropped the scene; load again
    s.call("load", {"path": str(usda), "args": FLAGS})

    ref0 = cli(out / "cli-default.png")
    s.call("render", {"path": str(out / "mcp-default.png")})
    check("render == CLI", (out / "mcp-default.png").read_bytes() == ref0)
    r = s.call("render")
    img = [c for c in r["result"]["content"] if c["type"] == "image"]
    check("inline render == CLI", bool(img) and base64.b64decode(img[0]["data"]) == ref0)

    for t in (3, 7):
        r = s.call("set_time", {"time": t})
        geometry = result_json(r)["geometry"]
        s.call("render", {"path": str(out / f"mcp-t{t}.png")})
        ref = cli(out / f"cli-t{t}.png", ["-timecode", str(t)])
        check(f"set_time {t} render == CLI -timecode", (out / f"mcp-t{t}.png").read_bytes() == ref,
              f"({geometry})")

    s.notes.clear()
    r = s.call("render_frames", {"frames": "2:5", "path": str(out / "mcp-seq.####.png")},
               meta={"progressToken": "p1"})
    info = result_json(r)
    cli_seq = subprocess.run([exe, str(usda), str(out / "cli-seq.####.png"), "-rtPreview", *FLAGS,
                              "-frames", "2:5"], capture_output=True, text=True, timeout=300)
    same = cli_seq.returncode == 0 and all(
        (out / f"mcp-seq.{t:04d}.png").read_bytes() == (out / f"cli-seq.{t:04d}.png").read_bytes()
        for t in range(2, 6))
    check("render_frames == CLI -frames", same and info["rendered"] == 4,
          f"(updated {info['updated_frames']} of {info['rendered']})")
    progress = [n for n in s.notes if n.get("method") == "notifications/progress"]
    check("progress notifications", len(progress) == 4 and progress[-1]["params"]["progress"] == 4,
          f"({len(progress)})")

    s.call("set_resolution", {"width": 480, "height": 320})
    rid = s.call("render_frames", {"frames": "1:12", "path": str(out / "cancel.####.png")},
                 meta={"progressToken": "p2"}, wait=False)
    # cancel once the first frame is reported
    while not any(n.get("params", {}).get("progressToken") == "p2" for n in s.notes):
        line = s.p.stdout.readline()
        if not line:
            break
        s.notes.append(json.loads(line))
    s.send({"jsonrpc": "2.0", "method": "notifications/cancelled",
            "params": {"requestId": rid, "reason": "test"}})
    info = result_json(s.wait(rid))
    check("cancel stops render_frames", info["cancelled"] and info["rendered"] < 12,
          f"(rendered {info['rendered']} of 12)")

    s.call("set_resolution", {"width": 96, "height": 64})
    cams = result_json(s.call("list_cameras"))["cameras"]
    check("list_cameras", cams == ["/Cam"], str(cams))
    s.call("set_time", {"time": 4})
    s.call("set_camera", {"eye": [3, 2, 6], "target": [0, 0, 0], "fov": 40})
    s.call("render", {"path": str(out / "free.png")})
    s.call("set_time", {"time": 5})  # the free camera is kept across set_time
    s.call("render", {"path": str(out / "free5.png")})
    s.call("use_camera", {"path": "/Cam"})
    s.call("render", {"path": str(out / "cam5.png")})
    check("set_camera changes the view", (out / "free.png").read_bytes() != cli(out / "c4.png", ["-timecode", "4"]))
    check("use_camera returns to the prim camera",
          (out / "cam5.png").read_bytes() == cli(out / "c5.png", ["-timecode", "5"]))
    check("use_camera rejects a non-camera", is_error(s.call("use_camera", {"path": "/Ground"})))
    r = s.call("orbit", {"azimuth": 30, "elevation": 15})
    check("orbit", not is_error(r))
    check("autoframe", not is_error(s.call("autoframe")))

    prims = result_json(s.call("list_prims", {"depth": 1}))["prims"]
    paths = {p["path"] for p in prims}
    check("list_prims", {"/Cam", "/Ground", "/Char", "/Box0"} <= paths, str(sorted(paths))[:120])
    meshes = result_json(s.call("list_prims", {"depth": 9, "type": "Mesh"}))["prims"]
    check("list_prims by type", {p["path"] for p in meshes} == {"/Ground", "/Char/Tube"})
    info = result_json(s.call("inspect_prim", {"path": "/Box1", "time": 3}))
    attr = {a["name"]: a for a in info["attributes"]}
    tr = attr.get("xformOp:translate", {})
    check("inspect_prim value at time", tr.get("time_sampled") and "1.7" not in tr.get("value", "x")
          and tr.get("value", "").startswith("("), str(tr))
    info = result_json(s.call("inspect_prim", {"path": "/Char/Tube"}))
    rels = {r["name"]: r["targets"] for r in info["relationships"]}
    pts = {a["name"]: a for a in info["attributes"]}.get("points", {})
    check("inspect_prim relationships and arrays",
          rels.get("skel:skeleton") == ["/Char/Skel"] and pts.get("value", "").startswith("array of"),
          f"{rels} {pts.get('value')}")
    check("inspect_prim missing prim is an error", is_error(s.call("inspect_prim", {"path": "/Nope"})))

    same = result_json(s.call("compare", {"a": str(out / "mcp-default.png"), "b": str(out / "cli-default.png")}))
    diff = result_json(s.call("compare", {"a": str(out / "mcp-t3.png"), "b": str(out / "mcp-t7.png"),
                                          "threshold": 8}))
    check("compare identical", same["identical"] and same["changed_pixels"] == 0)
    check("compare different", diff["changed_pixels"] > 0 and "changed_bbox" in diff,
          f"({diff['changed_pixels']} px)")
    check("compare bad threshold is an error",
          is_error(s.call("compare", {"a": "a.png", "b": "b.png", "threshold": -1})))
    check("render bad size is an error", is_error(s.call("render", {"width": 0})))
    if "eval" in names:  # QuickJS builds
        tris = result_json(s.call("get_scene_info"))["triangles"]
        r = s.call("eval", {"script": "lusdrender.stats().triangles"})
        check("eval", not is_error(r) and json.loads(r["result"]["content"][0]["text"]) == tris)
        check("eval error is an error", is_error(s.call("eval", {"script": "throw new Error('x')"})))
    s.close()

    port = free_port()
    h = subprocess.Popen([exe, "-mcp", "-mcpHttp", str(port), str(usda), *FLAGS, "-rtPreview"],
                         stdin=subprocess.PIPE, stderr=subprocess.DEVNULL)

    def post(msg):
        req = urllib.request.Request(f"http://127.0.0.1:{port}/mcp", data=json.dumps(msg).encode(),
                                     headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(req, timeout=120) as resp:
            body = resp.read()
            return json.loads(body) if body else None

    ok = False
    for _ in range(200):
        try:
            post({"jsonrpc": "2.0", "id": 1, "method": "ping"})
            ok = True
            break
        except OSError:
            time.sleep(0.1)
    check("http ping", ok)
    if ok:
        r = post({"jsonrpc": "2.0", "id": 2, "method": "tools/call",
                  "params": {"name": "render", "arguments": {"path": str(out / "http.png")}}})
        check("http render == CLI", not is_error(r) and (out / "http.png").read_bytes() == ref0)
        check("http notification accepted",
              post({"jsonrpc": "2.0", "method": "notifications/initialized"}) is None)
    h.stdin.close()
    h.wait(timeout=60)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
