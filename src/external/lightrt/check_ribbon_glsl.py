#!/usr/bin/env python3
"""Compare the numeric constants of vk/shaders/ribbon_kernel.glsl with those of
lightrt_ribbon_kernel.h, function by function. The device test
(test_lightrt_ribbon_vk.c) cannot see a tolerance that only decides
rounding-level cases; this can. 0, 1 and array sizes are not compared: the two
languages write vectors and loops differently.
Also checks that ribbon_vk_test.spv.h was compiled from the current sources:
without a glslang the device test runs that file. --stamp marks it as current
(compile_shaders.sh does so).
usage: check_ribbon_glsl.py [--stamp] [header glsl]"""
import hashlib, os, re, sys
from collections import Counter

PAIRS = {'ribTmin': 'lrt_ribbon_tmin', 'ribPoly3': 'lrt_rib_poly3', 'ribTrim': 'lrt_rib_trim',
         'ribRoots2': 'lrt_rib_roots2', 'ribRoots3': 'lrt_rib_roots3', 'ribNoRoot': 'lrt_rib_no_root',
         'ribTubeHit': 'lrt_ribbon_tube_hit', 'ribTubeNormal': 'lrt_ribbon_tube_normal',
         'ribStripHit': 'lrt_ribbon_strip_hit', 'ribStripNormal': 'lrt_ribbon_strip_normal'}


def body(src, name):
    m = re.search(r'\b%s\s*\([^;{]*\)\s*\{' % name, src)
    if not m:
        sys.exit('FAIL: no function ' + name)
    i, depth = m.end(), 1
    while depth:
        depth += {'{': 1, '}': -1}.get(src[i], 0)
        i += 1
    return src[m.end():i]


def constants(text):
    text = re.sub(r'for \(int \w = 0; \w < [34]; \+\+\w\)|\[[^\]]*\]|\w == \d', ' ', text)
    out = Counter()
    for t in re.findall(r'(?<![\w.])(\d+\.?\d*(?:e-?\d+)?)f?(?![\w.])', text):
        if float(t) not in (0, 1):
            out[float(t)] += 1
    return out


def stamp(glsl, write):
    here = os.path.dirname(os.path.abspath(__file__))
    spv = os.path.join(here, 'ribbon_vk_test.spv.h')
    src = b''.join(open(p, 'rb').read().replace(b'\r\n', b'\n')
                   for p in (glsl, os.path.join(here, 'ribbon_vk_test.comp')))
    line = '// sources ' + hashlib.sha256(src).hexdigest()
    text = open(spv).read()
    if write:
        text = re.sub(r'// sources \w+\n', '', text)
        open(spv, 'w').write(text.rstrip('\n') + '\n' + line + '\n')
        return 0
    if line in text:
        return 0
    print('FAIL: ribbon_vk_test.spv.h is older than its sources; run compile_shaders.sh')
    return 1


def main():
    args = [a for a in sys.argv[1:] if a != '--stamp']
    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
    paths = args[:2] if len(args) > 1 else [
        os.path.join(root, 'lightrt_ribbon_kernel.h'), os.path.join(root, 'vk/shaders/ribbon_kernel.glsl')]
    if '--stamp' in sys.argv:
        return stamp(paths[1], True)
    c, g = (re.sub(r'/\*.*?\*/|//[^\n]*', ' ', open(p).read(), flags=re.S) for p in paths)
    bad = stamp(paths[1], False)
    for gn, cn in PAIRS.items():
        a, b = constants(body(c, cn)), constants(body(g, gn))
        if a != b:
            bad = 1
            print('FAIL: %s / %s: only in C %s, only in GLSL %s' % (cn, gn, dict(a - b), dict(b - a)))
    if not bad:
        print('SPIR-V is current; ribbon constants: %d functions agree' % len(PAIRS))
    return bad


sys.exit(main())
