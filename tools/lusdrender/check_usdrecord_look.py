#!/usr/bin/env python3
"""usdrecord-matching CPU options: -transparentBackground, -msaa and the reference camera light's
default constant term.

    check_usdrecord_look.py LUSDRENDER OUTDIR

- -transparentBackground: background pixels have alpha 0 and colour 0, covered pixels alpha 255.
- -msaa 4: pixels on the triangle's silhouette get partial alpha; the interior stays opaque and
  matches the single-sample render exactly (one shade per pixel, like MSAA).
- -referenceCameraLight without -ambient adds UsdAppUtilsFrameRecorder's constant 0.004, so a
  surface facing away from the light is that constant, sRGB-encoded (12 of 255), not the old 0.02.
- A normals primvar whose element count does not match its interpolation is ignored (as Hydra).
- -msaa with a transparent background shades each surface a pixel's samples see (a sample on the
  centre's mesh, or on a coincident layer of it, takes the centre's shade), so interior edges
  between surfaces are smooth.
- -msaaPerPrimitive shades every triangle a pixel's samples see; edges between meshes still blend.
- -usdrecordLook is -usdrecordSidedness -usdrecordNormals -displayTransform srgb
  -transparentBackground -msaa 4 -msaaPerPrimitive; -msaaPerMesh opts out.
- Coincident surfaces under -usdrecordSidedness: a front face beats a single-sided back face at
  the same depth, whatever the scene order (no round-off speckles); between two front faces the
  winner depends on geometry only, not on face or prim order.
- "Same depth" is round-off only: a back face 5e-5 of the distance in front of a front face is
  the nearer surface and shows, as Storm's depth test keeps it.
- GPU backends reject the CPU-only options.
"""
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_lusdrender_smoke import read_png_rgba  # noqa: E402
from check_usdrecord_sidedness import mesh, scene  # noqa: E402

BASE = ["-camera", "/Cam", "-referenceCameraLight", "-displayTransform", "srgb", "-w", "48",
        "-height", "48", "-threads", "2"]


def render(exe, usda, png, flags):
    cmd = [exe, str(usda), str(png)] + BASE + flags
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    if r.returncode != 0:
        raise RuntimeError(f"{' '.join(cmd)}: exit {r.returncode}\n{r.stderr[-1500:]}")
    return read_png_rgba(png)


def main():
    exe, out = sys.argv[1], Path(sys.argv[2]) / "usdrecord-look"
    out.mkdir(parents=True, exist_ok=True)
    failures = []

    def check(name, ok, detail):
        print(f"{name}: {'ok' if ok else 'FAIL'} ({detail})")
        if not ok:
            failures.append(name)

    tri = out / "tri.usda"
    scene(tri, [mesh("Tri", "[0, 1, 2]", "(0, 0, 1)")])
    w, h, single = render(exe, tri, out / "single.png", ["-transparentBackground"])
    _, _, msaa = render(exe, tri, out / "msaa.png", ["-transparentBackground", "-msaa", "4"])
    alpha = lambda px, i: px[i * 4 + 3]  # noqa: E731
    corner = 0
    center = (h // 2) * w + w // 2
    check("transparent corner", single[corner * 4:corner * 4 + 4] == bytes(4),
          f"rgba {tuple(single[0:4])}")
    check("opaque centre", alpha(single, center) == 255, f"alpha {alpha(single, center)}")
    single_alpha = {alpha(single, i) for i in range(w * h)}
    msaa_partial = sum(1 for i in range(w * h) if 0 < alpha(msaa, i) < 255)
    check("single sample has no partial alpha", single_alpha <= {0, 255}, f"{sorted(single_alpha)[:4]}")
    check("msaa edge coverage", msaa_partial > 0, f"{msaa_partial} partial pixels")
    same_interior = all(single[i * 4:i * 4 + 4] == msaa[i * 4:i * 4 + 4]
                        for i in range(w * h) if alpha(msaa, i) == 255 and alpha(single, i) == 255)
    check("msaa interior equals single sample", same_interior, "one shade per pixel")

    away = out / "away.usda"
    scene(away, [mesh("Away", "[0, 1, 2]", "(0, 0, -1)")])
    _, _, px = render(exe, away, out / "away.png", ["-usdrecordSidedness"])
    value = px[center * 4]
    # sRGB(0.004) = 13 (rounded); the earlier constant 0.4 * 0.05 = 0.02 encoded to 39.
    check("FrameRecorder constant term", 11 <= value <= 15, f"red {value}")
    _, _, px = render(exe, away, out / "away-ambient.png", ["-usdrecordSidedness", "-ambient", "0.05"])
    check("explicit -ambient keeps its scale", 36 <= px[center * 4] <= 42, f"red {px[center * 4]}")

    # A normals primvar whose count does not match its interpolation is invalid and ignored, as
    # Hydra does: the mesh renders as if it had none (here two vertex normals for three points).
    plain = mesh("Tri", "[0, 1, 2]", "(0, 0, 1)").replace(
        "  normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = \"vertex\")\n", "")
    short = mesh("Tri", "[0, 1, 2]", "(0, 0, -1)").replace(
        "[(0, 0, -1), (0, 0, -1), (0, 0, -1)]", "[(0, 0, -1), (0, 0, -1)]")
    scene(out / "plain.usda", [plain])
    scene(out / "short.usda", [short])
    _, _, a = render(exe, out / "plain.usda", out / "plain.png", ["-usdrecordSidedness"])
    _, _, b = render(exe, out / "short.usda", out / "short.png", ["-usdrecordSidedness"])
    check("mismatched normals ignored", a == b, f"centre {a[center * 4]} vs {b[center * 4]}")

    # -usdrecordLook is the sum of the individual options.
    _, _, a = render(exe, tri, out / "look.png", ["-usdrecordLook"])
    _, _, b = render(exe, tri, out / "flags.png", ["-usdrecordSidedness", "-usdrecordNormals",
                                                   "-transparentBackground", "-msaa", "4", "-msaaPerPrimitive"])
    check("-usdrecordLook equals its flags", a == b, "byte compare")

    # Coincident triangles, one facing the camera and one facing away (single-sided): the front
    # face must win on every pixel in either scene order, as Storm shows it.
    front = mesh("Front", "[0, 1, 2]", "(0, 0, 1)")
    back = mesh("Back", "[0, 2, 1]", "(0, 0, -1)")
    scene(out / "front.usda", [front])
    scene(out / "back-first.usda", [back, front])
    scene(out / "front-first.usda", [front, back])
    _, _, ref = render(exe, out / "front.usda", out / "front.png", ["-usdrecordLook"])
    for name in ("back-first", "front-first"):
        _, _, px = render(exe, out / f"{name}.usda", out / f"{name}.png", ["-usdrecordLook"])
        bad = sum(1 for i in range(w * h) if px[i * 4:i * 4 + 4] != ref[i * 4:i * 4 + 4])
        check(f"coincident front face wins ({name})", bad == 0, f"{bad} pixels differ")

    # A single-sided back face a little in front of the front face (5e-5 of the camera distance:
    # a thin folded card, not round-off) is the nearer surface, so it shows (dark), as Storm's
    # depth test keeps it.
    thin_back = back.replace("[(-1.0, -1, 0), (1.0, -1, 0), (0.0, 1, 0)]",
                             "[(-1.0, -1, 0.00025), (1.0, -1, 0.00025), (0.0, 1, 0.00025)]")
    assert thin_back != back
    scene(out / "thin-back.usda", [front, thin_back])
    _, _, px = render(exe, out / "thin-back.usda", out / "thin-back.png", ["-usdrecordLook"])
    c = ((h // 2) * w + w // 2) * 4
    check("a back face just in front of a front face is seen", px[c] < ref[c] // 2,
          f"centre {px[c]} vs front-only {ref[c]}")

    # Two overlapping coplanar front faces of different colours: the winner depends on geometry
    # only, so swapping their order in the scene (as a round trip that reorders faces does) changes
    # nothing.
    red = mesh("Red", "[0, 1, 2]", "(0, 0, 1)").replace("(0.6, 0.6, 0.6)", "(0.9, 0.1, 0.1)")
    blue = mesh("Blue", "[1, 2, 0]", "(0, 0, 1)", x=0.25).replace("(0.6, 0.6, 0.6)", "(0.1, 0.1, 0.9)")
    scene(out / "red-blue.usda", [red, blue])
    scene(out / "blue-red.usda", [blue, red])
    _, _, a = render(exe, out / "red-blue.usda", out / "red-blue.png", ["-usdrecordLook"])
    _, _, b = render(exe, out / "blue-red.usda", out / "blue-red.png", ["-usdrecordLook"])
    bad = sum(1 for i in range(w * h) if a[i * 4:i * 4 + 4] != b[i * 4:i * 4 + 4])
    check("coincident winner independent of scene order", bad == 0, f"{bad} pixels differ")

    # Two meshes with the same face but different normals (a hard-edged duplicate, e.g. an "up"
    # and a "down" variant of one part): which copy is shown must not depend on float round-off,
    # which a round trip moves by an ulp. Nudge one copy's vertex by an ulp in one scene and the
    # other copy's in the other (scene order swapped too): equal geometry, to round-off, falls back
    # to the authored normals, so both images match.
    def nudged(m):
        out_m = m.replace("(1.0, -1, 0)", "(1.0, -0.99999994, 0)")
        assert out_m != m
        return out_m
    up = mesh("Up", "[0, 1, 2]", "(0.6, 0, 0.8)")
    dn = mesh("Dn", "[0, 1, 2]", "(-0.6, 0, 0.8)")
    scene(out / "up-ulp.usda", [nudged(up), dn])
    scene(out / "dn-ulp.usda", [nudged(dn), up])
    _, _, a = render(exe, out / "up-ulp.usda", out / "up-ulp.png", ["-usdrecordLook"])
    _, _, b = render(exe, out / "dn-ulp.usda", out / "dn-ulp.png", ["-usdrecordLook"])
    bad = sum(1 for i in range(w * h) if a[i * 4:i * 4 + 4] != b[i * 4:i * 4 + 4])
    check("coincident duplicate with other normals: stable under round-off", bad == 0,
          f"{bad} pixels differ")

    # A red triangle in front of a larger blue one: on the red edge the pixel is fully covered by
    # two surfaces, and -msaa shades each surface its samples see (as Storm's per-primitive
    # shading), so some opaque edge pixels mix red and blue instead of taking the centre's colour.
    front_red = mesh("Red", "[0, 1, 2]", "(0, 0, 1)").replace("(0.6, 0.6, 0.6)", "(0.9, 0.1, 0.1)")
    behind_blue = mesh("Blue", "[0, 1, 2]", "(0, 0, 1)").replace("(0.6, 0.6, 0.6)", "(0.1, 0.1, 0.9)")
    behind_blue = behind_blue.replace("[(-1.0, -1, 0), (1.0, -1, 0), (0.0, 1, 0)]",
                                      "[(-3, -3, -0.5), (3, -3, -0.5), (0, 3, -0.5)]")
    scene(out / "edge.usda", [front_red, behind_blue])
    _, _, px = render(exe, out / "edge.usda", out / "edge.png", ["-usdrecordLook", "-msaaPerMesh"])
    # Pure red or blue pixels have min(r, b) / max(r, b) of about 0.5 (the 0.1 channel, sRGB);
    # a pixel mixing the two surfaces is close to 1.
    mixed = sum(1 for i in range(w * h)
                if px[i * 4 + 3] == 255 and min(px[i * 4], px[i * 4 + 2]) >
                0.65 * max(px[i * 4], px[i * 4 + 2]))
    check("-msaa shades each surface on an edge", mixed > 0, f"{mixed} mixed opaque pixels")
    _, _, pp = render(exe, out / "edge.usda", out / "edge-perprim.png", ["-usdrecordLook"])
    mixed = sum(1 for i in range(w * h)
                if pp[i * 4 + 3] == 255 and min(pp[i * 4], pp[i * 4 + 2]) >
                0.65 * max(pp[i * 4], pp[i * 4 + 2]))
    check("-usdrecordLook (per primitive) shades each surface on an edge", mixed > 0, f"{mixed} mixed opaque pixels")

    # Two layers of different meshes that cross at a shallow angle (a decal or blend layer on
    # skin): the blue copy of the red triangle is tilted (depth 0.002 x + 0.0015 y + 0.0003), so
    # it crosses the red one along a slanted line, within the coincident-layer window (1e-3 of
    # the depth, 5e-3 here) everywhere. Near such a line the layer a sample sees is round-off, so
    # -msaaPerMesh gives the pixel the centre's shade (no mixed pixels); per primitive mixes them.
    tilted = mesh("Blue", "[0, 1, 2]", "(0, 0, 1)").replace("(0.6, 0.6, 0.6)", "(0.1, 0.1, 0.9)")
    tilted = tilted.replace("[(-1.0, -1, 0), (1.0, -1, 0), (0.0, 1, 0)]",
                            "[(-1.0, -1, -0.0032), (1.0, -1, 0.0008), (0.0, 1, 0.0018)]")
    scene(out / "layers.usda", [front_red, tilted])

    def mixed_opaque(px):
        return sum(1 for i in range(w * h)
                   if px[i * 4 + 3] == 255 and min(px[i * 4], px[i * 4 + 2]) >
                   0.65 * max(px[i * 4], px[i * 4 + 2]))

    _, _, px = render(exe, out / "layers.usda", out / "layers.png", ["-usdrecordLook", "-msaaPerMesh"])
    both = sum(1 for i in range(w * h) if px[i * 4 + 3] == 255 and px[i * 4] > px[i * 4 + 2]) > 0 and \
        sum(1 for i in range(w * h) if px[i * 4 + 3] == 255 and px[i * 4 + 2] > px[i * 4]) > 0
    check("-msaaPerMesh takes the centre's shade where coincident layers cross",
          both and mixed_opaque(px) == 0, f"both layers visible {both}, {mixed_opaque(px)} mixed opaque pixels")
    _, _, pp = render(exe, out / "layers.usda", out / "layers-perprim.png", ["-usdrecordLook"])
    check("-usdrecordLook (per primitive) mixes coincident layers where they cross", mixed_opaque(pp) > 0,
          f"{mixed_opaque(pp)} mixed opaque pixels")

    for flag in (["-transparentBackground"], ["-msaa", "4"], ["-usdrecordNormals"]):
        r = subprocess.run([exe, str(tri), str(out / "gpu.png"), "-vk"] + flag,
                           capture_output=True, text=True, timeout=120)
        check(f"GPU rejects {flag[0]}", r.returncode != 0 and "CPU" in r.stderr,
              r.stderr.strip().splitlines()[-1] if r.stderr.strip() else f"exit {r.returncode}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
