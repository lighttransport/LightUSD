#!/usr/bin/env python3
"""Make a StandardShaderBall variant that overrides OpenPBR inputs of one material.

  variants.py --assets ~/work/lightusd-assets --material bubblegum \
      --set subsurface_radius_scale=0,0,0.068 --set specular_weight=0 --out DIR

Writes, under DIR:
  asset/                 symlink tree of the StandardShaderBall asset with the
                         material's example_materials/<m>_openpbr.mtlx replaced
                         by an edited copy (USD renderers: lusdview, lusdrender)
  scene.usda             wrapper selecting the example_material variant
  conv/                  copy of the lightrt OBJ/MTL conversion with the same
                         inputs edited in the MaterialX-in-MTL (Cycles, lightrt)

Inputs absent from the mtlx are added. Values are written verbatim
("0,0,0.068" -> "0, 0, 0.068"; type taken from an existing input or guessed:
3 components -> color3, else float).
"""
import argparse, os, re, shutil, sys

SSB = "usd-wg/assets/full_assets/StandardShaderBall"


def symlink_tree(src, dst):
    os.makedirs(dst, exist_ok=True)
    for name in os.listdir(src):
        s, d = os.path.join(src, name), os.path.join(dst, name)
        if os.path.lexists(d):
            continue
        if os.path.isdir(s) and not os.path.islink(s):
            symlink_tree(s, d)
        else:
            os.symlink(os.path.abspath(s), d)


def write_wrapper(path, sublayer, material):
    sublayer = sublayer.replace("\\", "/")   # Windows: USD asset paths use forward slashes
    with open(path, "w") as f:
        f.write('#usda 1.0\n(\n    defaultPrim = "standard_shader_ball_scene"\n'
                '    metersPerUnit = 0.01\n    upAxis = "Y"\n    startTimeCode = 3\n'
                '    endTimeCode = 3\n    subLayers = [@%s@]\n)\n'
                'over "standard_shader_ball_scene" (variants = { string example_material = "mtlx_%s" }) {}\n'
                % (sublayer, material))


def parse_sets(items):
    out = []
    for it in items:
        k, _, v = it.partition("=")
        if not k or not v:
            sys.exit("bad --set %r (want input=value)" % it)
        vals = [x.strip() for x in v.split(",")]
        out.append((k.strip(), vals))
    return out


def edit_mtlx(path, sets):
    text = open(path).read()
    for name, vals in sets:
        pat = re.compile(r'(<input\s+name="%s"\s+type="([^"]+)"\s+value=")[^"]*(")' % re.escape(name))
        m = pat.search(text)
        if m:
            text = pat.sub(lambda mm: mm.group(1) + ", ".join(vals) + mm.group(3), text, count=1)
        else:
            typ = "color3" if len(vals) == 3 else "float"
            # insert after the open_pbr_surface node's opening tag
            node = re.search(r'<open_pbr_surface[^>]*>', text)
            if not node:
                sys.exit("no <open_pbr_surface> in %s" % path)
            ins = '\n    <input name="%s" type="%s" value="%s" />' % (name, typ, ", ".join(vals))
            text = text[:node.end()] + ins + text[node.end():]
    return text


def edit_mtl(path, material, sets):
    lines = open(path).read().split("\n")
    out, cur, seen = [], None, set()
    block_end = {}
    for ln in lines:
        if ln.startswith("newmtl "):
            if cur == "example_" + material:
                block_end[cur] = len(out)
            cur = ln.split(None, 1)[1].strip()
        if cur == "example_" + material and ln.startswith("mtlx_input open_pbr_surface."):
            parts = ln.split()
            nm = parts[1].split(".", 1)[1]
            for name, vals in sets:
                if nm == name:
                    ln = " ".join(parts[:3] + vals)
                    seen.add(name)
        out.append(ln)
    if cur == "example_" + material:
        block_end[cur] = len(out)
    at = block_end.get("example_" + material)
    if at is None:
        sys.exit("material example_%s not in %s" % (material, path))
    extra = ["mtlx_input open_pbr_surface.%s %s %s" % (n, "color3" if len(v) == 3 else "float", " ".join(v))
             for n, v in sets if n not in seen]
    while at > 0 and out[at - 1].strip() == "":
        at -= 1
    out[at:at] = extra
    return "\n".join(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--assets", required=True)
    ap.add_argument("--material", required=True, help="gold|plastic|glass|bubblegum")
    ap.add_argument("--set", action="append", default=[], help="input=value[,value,value]")
    ap.add_argument("--out", help="variant dir (required unless --base-wrapper)")
    ap.add_argument("--base-wrapper", action="store_true",
                    help="only write <assets>/lightrt/standard_shader_ball_<m>/usd/scene.usda for the base scene")
    a = ap.parse_args()
    assets = os.path.expanduser(a.assets)
    sets = parse_sets(a.set)
    src = os.path.join(assets, SSB)
    if a.base_wrapper:
        d = os.path.join(assets, "lightrt", "standard_shader_ball_" + a.material, "usd")
        os.makedirs(d, exist_ok=True)
        write_wrapper(os.path.join(d, "scene.usda"), os.path.join(src, "standard_shader_ball_scene.usda"), a.material)
        print(d)
        return
    if not a.out:
        sys.exit("--out required")
    conv_src = os.path.join(assets, "lightrt", "standard_shader_ball_" + a.material)
    out = os.path.abspath(os.path.expanduser(a.out))
    if os.path.exists(out):
        shutil.rmtree(out)
    asset = os.path.join(out, "asset")
    symlink_tree(src, asset)
    mt = os.path.join(asset, "example_materials", a.material + "_openpbr.mtlx")
    text = edit_mtlx(os.path.realpath(mt), sets)
    os.unlink(mt)
    open(mt, "w").write(text)
    write_wrapper(os.path.join(out, "scene.usda"), os.path.join(asset, "standard_shader_ball_scene.usda"),
                  a.material)
    if os.path.isdir(conv_src):
        conv = os.path.join(out, "conv")
        symlink_tree(conv_src, conv)
        mtl = os.path.join(conv, "standard_shader_ball_scene.mtl")
        text = edit_mtl(os.path.realpath(mtl), a.material, sets)
        os.unlink(mtl)
        open(mtl, "w").write(text)
    else:
        print("note: %s missing; Cycles/lightrt variant not written (run render_parity.py prepare)"
              % conv_src, file=sys.stderr)
    print(out)


if __name__ == "__main__":
    main()
