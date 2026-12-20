#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Generate the usdMaya test fixtures (tests/maya/*.ma, *.mb).

Maya itself is not needed: the .ma files are written as Maya writes them
(createNode / setAttr / connectAttr), and cube.mb uses the IFF "FOR8" layout
of Maya 2015+ binary files (see src/reader/maya/maya-binary.c), with only
chunk kinds verified against real Maya-written .mb files.

    python3 tests/maya/gen_fixtures.py   # rewrites the fixtures in place
"""
import os
import struct

HERE = os.path.dirname(os.path.abspath(__file__))

# A unit cube centered at the origin: faces as vertex loops (CCW outside).
CUBE_P = [(-.5, -.5, .5), (.5, -.5, .5), (-.5, .5, .5), (.5, .5, .5),
          (-.5, .5, -.5), (.5, .5, -.5), (-.5, -.5, -.5), (.5, -.5, -.5)]
CUBE_F = [(0, 1, 3, 2), (2, 3, 5, 4), (4, 5, 7, 6), (6, 7, 1, 0), (1, 7, 5, 3), (6, 0, 2, 4)]
CUBE_UV = [(0, 0), (1, 0), (1, 1), (0, 1)]


def topology(faces):
    """Maya edge table (v0, v1) and per-face signed edge loops (~e reversed)."""
    edges, index, loops = [], {}, []
    for f in faces:
        loop = []
        for i, a in enumerate(f):
            b = f[(i + 1) % len(f)]
            if (a, b) in index:
                loop.append(index[(a, b)])
            elif (b, a) in index:
                loop.append(~index[(b, a)])
            else:
                index[(a, b)] = len(edges)
                edges.append((a, b))
                loop.append(index[(a, b)])
        loops.append(loop)
    return edges, loops


EDGES, LOOPS = topology(CUBE_F)
# top face (face 1) edges creased; vertex 0 cornered
TOP_EDGES = [abs(e) if e >= 0 else ~e for e in LOOPS[1]]


def ma_mesh(name, parent, smooth=True, groups=None):
    out = [f'createNode mesh -n "{name}" -p "{parent}";',
           '\tsetAttr -k off ".v";',
           '\tsetAttr ".uvst[0].uvsn" -type "string" "map1";',
           '\tsetAttr -s 4 ".uvst[0].uvsp[0:3]" -type "float2" ' +
           ' '.join(f'{u} {v}' for u, v in CUBE_UV) + ';',
           '\tsetAttr ".uvst[1].uvsn" -type "string" "lightmap";',
           '\tsetAttr -s 1 ".uvst[1].uvsp[0]" -type "float2" 0.5 0.5;',
           '\tsetAttr ".cuvs" -type "string" "map1";',
           f'\tsetAttr -s 8 ".vt[0:7]" ' + ' '.join(f'{x} {y} {z}' for x, y, z in CUBE_P) + ';',
           f'\tsetAttr -s 12 ".ed[0:11]" ' + ' '.join(f'{a} {b} 0' for a, b in EDGES) + ';',
           '\tsetAttr -s 6 -ch 24 ".fc[0:3]" -type "polyFaces" ']
    for i, loop in enumerate(LOOPS):
        if i == 4:  # continuation chunk without -type, as Maya writes it
            out[-1] += ';'
            out.append('\tsetAttr ".fc[4:5]"')
        out.append('\t\tf 4 ' + ' '.join(str(e) for e in loop))
        out.append('\t\tmu 0 4 0 1 2 3' + ('' if i != 0 else '\n\t\tmu 1 4 0 0 0 0'))
    out[-1] += ';'
    out.append('\tsetAttr ".pt[0]" -type "float3" 0 0 0.25;')  # vertex tweak
    out.append('\tsetAttr ".cd" -type "dataPolyComponent" Index_Data Edge 4 ' +
               ' '.join(f'{e} 2.5' for e in TOP_EDGES) + ' ;')
    out.append('\tsetAttr ".cvd" -type "dataPolyComponent" Index_Data Vertex 1 0 5 ;')
    if smooth:
        out.append('\tsetAttr ".dsm" 2;')
    if groups:
        out.append(f'\tsetAttr -s {len(groups)} ".iog[0].og";')
        for k, comps in enumerate(groups):
            out.append(f'\tsetAttr ".iog[0].og[{k}].gcl" -type "componentList" {len(comps)} ' +
                       ' '.join(f'"{c}"' for c in comps) + ';')
    return out


def write_ma():
    # cube.ma: one transform + mesh, lambert with a file texture.
    lines = ['//Maya ASCII 2018ff07 scene', '//Name: cube.ma',
             'requires maya "2018ff07";',
             'currentUnit -l centimeter -a degree -t film;',
             'fileInfo "application" "maya";',
             'createNode transform -s -n "persp";',
             '\tsetAttr ".t" -type "double3" 28 21 28 ;',
             'createNode camera -s -n "perspShape" -p "persp";',
             '\tsetAttr ".fl" 34.999999999999993;',
             'createNode transform -n "Box";',
             '\tsetAttr ".t" -type "double3" 1 2 3 ;',
             '\tsetAttr ".r" -type "double3" 0 90 0 ;',
             '\tsetAttr ".rp" -type "double3" 0 0.5 0 ;',
             '\tsetAttr ".sp" -type "double3" 0 0.5 0 ;']
    lines += ma_mesh('BoxShape', 'Box')
    lines += ['createNode transform -n "Child" -p "Box";',
              '\tsetAttr ".t" -type "double3" 0 1 0 ;',
              'createNode lambert -n "Red";',
              '\tsetAttr ".c" -type "float3" 1 0 0 ;',
              'createNode shadingEngine -n "RedSG";',
              '\tsetAttr ".ihi" 0;',
              '\tsetAttr ".ro" yes;',
              'createNode file -n "file1";',
              '\tsetAttr ".ftn" -type "string" "sourceimages/missing_red.png";',
              'connectAttr "file1.oc" "Red.c";',
              'connectAttr "Red.oc" "RedSG.ss";',
              'connectAttr "BoxShape.iog" "RedSG.dsm" -na;',
              '// End of cube.ma', '']
    open(os.path.join(HERE, 'cube.ma'), 'w').write('\n'.join(lines))

    # scene.ma: camera, the five light types, per-face materials, an
    # instanced shape, millimeters + radians.
    lines = ['//Maya ASCII 2018ff07 scene', '//Name: scene.ma',
             'requires maya "2018ff07";',
             'requires -nodeType "aiStandardSurface" "mtoa" "2.0.1";',
             'currentUnit -l millimeter -a radian -t film;',
             'createNode transform -n "Cam";',
             '\tsetAttr ".t" -type "double3" 0 0 100 ;',
             'createNode camera -n "CamShape" -p "Cam";',
             '\tsetAttr -k off ".v";',
             '\tsetAttr ".fl" 50;',
             '\tsetAttr ".cap" -type "double2" 1.41732 0.94488 ;',
             '\tsetAttr ".ncp" 1;',
             '\tsetAttr ".fcp" 1000;',
             'createNode transform -n "Ortho";',
             'createNode camera -n "OrthoShape" -p "Ortho";',
             '\tsetAttr ".o" yes;',
             '\tsetAttr ".ow" 20;']
    for typ, nm, extra in [('directionalLight', 'Sun', ['\tsetAttr ".in" 3;']),
                           ('pointLight', 'Bulb', ['\tsetAttr ".cl" -type "float3" 1 0.5 0.25 ;']),
                           ('spotLight', 'Spot', ['\tsetAttr ".ca" 0.6981317;',  # 40 deg
                                                  '\tsetAttr ".pa" 0.0872665;']),  # 5 deg
                           ('areaLight', 'Panel', []),
                           ('ambientLight', 'Ambient', ['\tsetAttr ".in" 0.5;'])]:
        lines += [f'createNode transform -n "{nm}";',
                  '\tsetAttr ".r" -type "double3" -1.5707963 0 0 ;',
                  f'createNode {typ} -n "{nm}Shape" -p "{nm}";'] + extra
    lines += ['createNode transform -n "Multi";',
              '\tsetAttr ".v" no;']
    lines += ma_mesh('MultiShape', 'Multi', smooth=False,
                     groups=[['f[0:2]'], ['f[3]', 'f[4:5]']])
    lines += ['createNode transform -n "InstA";',
              '\tsetAttr ".t" -type "double3" 10 0 0 ;',
              'createNode transform -n "InstB";',
              '\tsetAttr ".t" -type "double3" -10 0 0 ;']
    lines += ma_mesh('InstShape', 'InstA')
    lines += ['parent -s -nc -r -add "|InstA|InstShape" "InstB";',
              'createNode blinn -n "Glossy";',
              '\tsetAttr ".c" -type "float3" 0 0 1 ;',
              '\tsetAttr ".ec" 0.2;',
              'createNode shadingEngine -n "GlossySG";',
              'createNode aiStandardSurface -n "Metal";',
              '\tsetAttr ".base_color" -type "float3" 0.9 0.8 0.1 ;',
              '\tsetAttr ".metalness" 1;',
              '\tsetAttr ".specular_roughness" 0.3;',
              'createNode shadingEngine -n "MetalSG";',
              'createNode groupId -n "groupId1";',
              'createNode groupId -n "groupId2";',
              'connectAttr "Glossy.oc" "GlossySG.ss";',
              'connectAttr "Metal.out" "MetalSG.ss";',
              'connectAttr "groupId1.id" "MultiShape.iog.og[0].gid";',
              'connectAttr "groupId2.id" "MultiShape.iog.og[1].gid";',
              'connectAttr "MultiShape.iog.og[0]" "GlossySG.dsm" -na;',
              'connectAttr "MultiShape.iog.og[1]" "MetalSG.dsm" -na;',
              'connectAttr "|InstA|InstShape.iog" "MetalSG.dsm" -na;',
              '']
    open(os.path.join(HERE, 'scene.ma'), 'w').write('\n'.join(lines))


# ---- Maya Binary (FOR8) ------------------------------------------------------

def chunk(tag, data):
    pad = (8 - len(data) % 8) % 8
    return tag + b'\0' * 4 + struct.pack('>Q', len(data)) + data + b'\0' * pad


def form(kind, typ, children):
    body = typ + b''.join(children)
    pad = (4 - len(body) % 4) % 4
    return kind + b'\0' * 4 + struct.pack('>Q', len(body)) + body + b'\0' * pad


def attr(tag, name, payload, flag=b' '):
    return chunk(tag, name.encode() + b'\0' + flag + payload)


def dbl(*v):
    return struct.pack('>%dd' % len(v), *v)


def mesh_blob():
    b = b''
    pts = [c for p in CUBE_P for c in p]
    b += struct.pack('>I', len(pts)) + struct.pack('>%df' % len(pts), *pts)
    ed = []
    for a, c in EDGES:
        ed += [a | 0x80000000, c]  # hard edges
    b += struct.pack('>I', len(ed)) + struct.pack('>%dI' % len(ed), *ed)
    fe = []
    for loop in LOOPS:
        for i, e in enumerate(loop):
            v = (e if e >= 0 else ~e) | (0x80000000 if e < 0 else 0)
            if i == len(loop) - 1:
                v |= 0x60000000
            fe.append(v)
    b += struct.pack('>I', len(fe)) + struct.pack('>%dI' % len(fe), *fe)
    uv = [c for p in CUBE_UV for c in p]
    b += struct.pack('>III', 0, 1, 0) + b'map1\0'
    b += struct.pack('>I', len(uv)) + struct.pack('>%df' % len(uv), *uv)
    idx = [0, 1, 2, 3] * len(LOOPS)
    b += struct.pack('>I', len(idx)) + struct.pack('>%dI' % len(idx), *idx)
    cr = TOP_EDGES
    b += struct.pack('>IIII', 0, 1, 1, 2) + struct.pack('>I', len(cr)) + struct.pack('>%dI' % len(cr), *cr)
    b += struct.pack('>I', len(cr)) + struct.pack('>%df' % len(cr), *([2.5] * len(cr)))
    b += struct.pack('>II', 0, 0)
    return b


def write_mb():
    head = form(b'FOR8', b'HEAD', [chunk(b'VERS', b'2015ff05'), chunk(b'LUNI', b'cm'),
                                   chunk(b'AUNI', b'deg')])
    xf = form(b'FOR8', b'XFRM', [chunk(b'CREA', b'\x0cBox\0'),
                                 attr(b'DBL3', 't', dbl(1, 2, 3)),
                                 attr(b'DBL3', 'r', dbl(0, 1.5707963267948966, 0)),
                                 attr(b'DBL3', 'rp', dbl(0, 0.5, 0)),
                                 attr(b'DBL3', 'sp', dbl(0, 0.5, 0))])
    sh = form(b'FOR8', b'DMSH', [chunk(b'CREA', b'\x04BoxShape\0Box\0'),
                                 chunk(b'FLGS', b'v\0 '),
                                 chunk(b'STR ', b'uvst[0].uvsn\0$map1\0'),
                                 attr(b'MESH', 'o', mesh_blob()),
                                 attr(b'DBLE', 'dsm', dbl(2.0), flag=b'\0')])
    sg = form(b'FOR8', b'SHAD', [chunk(b'CREA', b'\x00BoxSG\0'), attr(b'DBLE', 'ro', dbl(1.0))])
    mia = form(b'FOR8', struct.pack('>I', 0x0010A85E),
               [chunk(b'CREA', b'\x00Paint\0'),
                attr(b'FLT3', 'S01', struct.pack('>3f', 0.2, 0.4, 0.6), flag=b'$'),
                attr(b'DBLE', 'S05', dbl(0.75), flag=b'$')])
    conns = [(b'Paint.msg', b'BoxSG.mims'), (b'BoxShape.iog', b'BoxSG.dsm')]
    cons = form(b'LIS8', b'CONS', [form(b'FOR8', b'CONN', [
        chunk(b'CWFL', b'\x00' + s + b'\0' + d + b'\0') for s, d in conns])])
    body = b'Maya' + head + xf + sh + sg + mia + cons
    data = b'FOR8' + b'\0' * 4 + struct.pack('>Q', len(body)) + body
    open(os.path.join(HERE, 'cube.mb'), 'wb').write(data)


if __name__ == '__main__':
    write_ma()
    write_mb()
