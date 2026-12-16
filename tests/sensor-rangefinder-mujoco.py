#!/usr/bin/env python3
"""Rangefinder parity: usd-sensors range vs MuJoCo's rangefinder sensor.

A scene of primitives (sphere, rotated box, tilted capsule and cylinder) is converted to USD with urdf-to-usd; sites
cast rays at the shapes from several poses (some miss). MuJoCo's sensordata is the oracle, to 1e-6.

usage: sensor-rangefinder-mujoco.py URDF_TO_USD USD_SENSORS   (SKIP, exit 77, when mujoco is not importable)
       sensor-rangefinder-mujoco.py --self-test
"""
import json, math, os, subprocess, sys, tempfile

MJCF = """<mujoco model="rf">
  <worldbody>
    <geom name="ball" type="sphere" size="0.5" pos="3 0 0"/>
    <geom name="crate" type="box" size="0.4 0.6 0.3" pos="0 3 0" euler="0 0 30"/>
    <geom name="pill" type="capsule" size="0.25 0.5" pos="-3 0 0.2" euler="0 20 0"/>
    <geom name="can" type="cylinder" size="0.5 0.7" pos="0 -3 0" euler="15 0 0"/>
    <geom name="ball2" type="sphere" size="0.3" pos="3 3 1"/>
    <body name="rig" pos="0 0 0.1">
      %s
    </body>
  </worldbody>
  <sensor>
    %s
  </sensor>
</mujoco>
"""

SITES = [
    ("s_px", "0 0 0", "1 0 0"), ("s_py", "0.1 0 0", "0 1 0.1"), ("s_nx", "0 0.2 0", "-1 0 0.1"),
    ("s_ny", "0.1 0.1 0.1", "0 -1 0"), ("s_up", "0 0 0", "0 0 1"), ("s_diag", "0 0 0", "1 1 0"),
    ("s_ball2", "0 0 0.9", "1 1 0"), ("s_miss", "0 0 0", "1 0.3 0.9"), ("s_edge", "0 0 0", "1 0.14 0"),
]


def compare(expected, got, tol=1e-6):
    bad = []
    for k, e in expected.items():
        g = got.get(k)
        if g is None or abs(g - e) > tol:
            bad.append((k, e, g))
    return bad


def self_test():
    assert compare({"a": 1.0}, {"a": 1.0 + 1e-9}) == []
    assert compare({"a": 1.0}, {"a": 1.1}) != []
    assert compare({"a": 1.0}, {}) != []
    print("sensor-rangefinder-mujoco self-test passed")
    return 0


def main(argv):
    if argv[1:] == ["--self-test"]:
        return self_test()
    try:
        import mujoco
    except Exception as e:
        print("SKIP: mujoco not importable:", e)
        return 77
    if len(argv) != 3:
        print(__doc__)
        return 2
    urdf_to_usd, sensors = argv[1], argv[2]
    sites = "\n".join('<site name="%s" pos="%s" zaxis="%s"/>' % s for s in SITES)
    sens = "\n".join('<rangefinder name="r_%s" site="%s"/>' % (s[0], s[0]) for s in SITES)
    with tempfile.TemporaryDirectory() as d:
        xml = os.path.join(d, "rf.xml")
        open(xml, "w").write(MJCF % (sites, sens))
        usd = os.path.join(d, "rf.usda")
        r = subprocess.run([urdf_to_usd, xml, "-o", usd], capture_output=True, text=True)
        if r.returncode:
            print("urdf-to-usd failed:", r.stderr)
            return 1
        m = mujoco.MjModel.from_xml_path(xml)
        data = mujoco.MjData(m)
        mujoco.mj_forward(m, data)
        expected = {}
        for i, s in enumerate(SITES):
            adr = m.sensor_adr[i]
            expected["/World/Links/rig/" + s[0]] = float(data.sensordata[adr])
        r = subprocess.run([sensors, "range", usd] + list(expected), capture_output=True, text=True)
        if r.returncode:
            print("usd-sensors failed:", r.stderr)
            return 1
        got = json.loads(r.stdout)["ranges"]
    bad = compare(expected, got)
    hits = sum(1 for v in expected.values() if v >= 0)
    for k, e, g in bad:
        print("MISMATCH %s: mujoco %.9g usd %s" % (k, e, g))
    print("%d rangefinders (%d hit, %d miss): %s" % (len(expected), hits, len(expected) - hits, "FAIL" if bad else "all match to 1e-6"))
    if hits < 5 or len(expected) - hits < 1:
        print("test scene should have both hits and misses")
        return 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
