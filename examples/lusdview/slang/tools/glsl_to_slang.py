#!/usr/bin/env python3
"""One-time port helper (Slang migration M2): convert a glslang -E preprocessed
raytrace_swbvh.comp variant into native Slang source.

The output is the starting point for hand maintenance, not a build step: after
conversion the .slang file is the source of truth. Usage:

  glslangValidator -E -DLUSDVIEW_SW_PATH_ONLY=1 -DLUSDVIEW_SW_DISABLE_MTLX=1 \
      vk/shaders/raytrace_swbvh.comp > path_pre.glsl
  python3 glsl_to_slang.py path_pre.glsl > rt/vk/swbvh_path.slang
"""
import re
import sys


def match_paren(s, i):
    depth = 0
    for j in range(i, len(s)):
        if s[j] == '(':
            depth += 1
        elif s[j] == ')':
            depth -= 1
            if depth == 0:
                return j
    raise ValueError('unbalanced paren at %d' % i)


def split_args(s):
    out, depth, cur = [], 0, ''
    for c in s:
        if c in '([{':
            depth += 1
        elif c in ')]}':
            depth -= 1
        if c == ',' and depth == 0:
            out.append(cur)
            cur = ''
        else:
            cur += c
    out.append(cur)
    return out


def rewrite_calls(s, name, fn):
    """Replace every call name(args...) with fn(list_of_arg_strings)."""
    pat = re.compile(r'(?<![\w.])' + name + r'\s*\(')
    pos = 0
    while True:
        m = pat.search(s, pos)
        if not m:
            return s
        o = m.end() - 1
        c = match_paren(s, o)
        args = split_args(s[o + 1:c])
        rep = fn([a.strip() for a in args])
        s = s[:m.start()] + rep + s[c + 1:]
        pos = m.start() + len(name) + 1 if rep.startswith(name + "(") else m.start()


BINDINGS = '''
// ---- Descriptor set 0 + push block of raytrace_swbvh.comp (same numbers). ----
struct PushBlock
{
    float4 invViewProj[4];  // GLSL mat4 columns
    float4 camPos;
    float4 lightDir;
    float4 clearColor;
    uint tlasNodeCount;
    uint sampleIndex;
    uint accumEnabled;
    uint pathParams;
};
[[vk::push_constant]] ConstantBuffer<PushBlock> pc;
float4 mulColumns(float4 c[4], float4 v) { return c[0] * v.x + c[1] * v.y + c[2] * v.z + c[3] * v.w; }

[[vk::binding(0, 0)]] StructuredBuffer<Node> tlasNodes;
[[vk::binding(1, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<float4> outImg;
[[vk::binding(2, 0)]] StructuredBuffer<Node> blasNodes;
[[vk::binding(3, 0)]] StructuredBuffer<float4> matRows;
[[vk::binding(4, 0)]] StructuredBuffer<Inst> insts;
[[vk::binding(5, 0)]] [[vk::image_format("rgba32f")]] RWTexture2D<float4> accumImg;
[[vk::binding(6, 0)]] StructuredBuffer<float4> lrtRows;
[[vk::binding(7, 0)]] StructuredBuffer<float4> lightRows;
[[vk::binding(8, 0)]] SamplerCube uEnvCube;
[[vk::binding(9, 0)]] SamplerCube uPrefilteredCube;
[[vk::binding(10, 0)]] Sampler2D uBrdfLut;
[[vk::binding(11, 0)]] StructuredBuffer<uint> texelWords;
[[vk::binding(12, 0)]] StructuredBuffer<RtTexDesc> texDescs;
[[vk::binding(13, 0)]] StructuredBuffer<int> matTexIds;
[[vk::binding(14, 0)]] StructuredBuffer<float> matTexParams;
[[vk::binding(15, 0)]] StructuredBuffer<float> tris;
[[vk::binding(16, 0)]] StructuredBuffer<float> nrms;
[[vk::binding(17, 0)]] StructuredBuffer<float> cols;
[[vk::binding(18, 0)]] StructuredBuffer<float> uvs;
[[vk::binding(19, 0)]] StructuredBuffer<int> triMat;
[[vk::binding(20, 0)]] StructuredBuffer<int> faceIds;
[[vk::binding(21, 0)]] Sampler2D swPtexImages[LUSDVIEW_RT_PTEXTURE_IMAGE_CAP];
[[vk::binding(22, 0)]] StructuredBuffer<float> graphRows;
[[vk::binding(23, 0)]] StructuredBuffer<float> uvs1;
[[vk::binding(24, 0)]] StructuredBuffer<int> triBackMat;
[[vk::binding(25, 0)]] StructuredBuffer<GeomPropDesc> geomPropDescs;
[[vk::binding(26, 0)]] StructuredBuffer<float> geomPropValues;
[[vk::binding(27, 0)]] StructuredBuffer<float> gsS;
[[vk::binding(28, 0)]] StructuredBuffer<uint> gsN;
[[vk::binding(29, 0)]] StructuredBuffer<int> gsC;
[[vk::binding(30, 0)]] StructuredBuffer<float> gsF;

uint bufLen<T>(StructuredBuffer<T> b) { uint n, stride; b.GetDimensions(n, stride); return n; }
int2 imageSizeOf(RWTexture2D<float4> img) { uint w, h; img.GetDimensions(w, h); return int2(int(w), int(h)); }
float4 unpackUnorm4x8(uint w)
{
    return float4(float(w & 0xffu), float((w >> 8u) & 0xffu), float((w >> 16u) & 0xffu),
                  float(w >> 24u)) / 255.0;
}
'''


def convert(src):
    lines = []
    skip_block = False
    for line in src.split('\n'):
        st = line.strip()
        if st.startswith('#version') or st.startswith('#extension') or st.startswith('#line') or \
           st.startswith('#pragma'):
            continue
        if skip_block:
            if '}' in st and st.endswith(';'):
                skip_block = False
            continue
        if st.startswith('layout('):
            if '{' in st and not st.endswith(';'):
                skip_block = True  # multi-line block (push constants)
            continue
        lines.append(line)
    s = '\n'.join(lines)

    # mat3x4 instance transforms -> float4 rows (same 48-byte layout).
    s = re.sub(r'\bmat3x4\s+(\w+);', r'float4 \1[3];', s)
    s = re.sub(r'\bmat3x4\s+(\w+)\s*([,)])', r'float4 \1[3]\2', s)
    # GLSL mat3(cols) * v == mul(v, float3x3(rows = those cols)).
    s = re.sub(r'mat3\(((?:[^()]|\n)*?)\)\s*\*\s*(\w+)', r'mul(\2, float3x3(\1))', s)

    words = {
        r'\bvec([234])\b': r'float\1', r'\bivec([234])\b': r'int\1', r'\buvec([234])\b': r'uint\1',
        r'\bbvec([234])\b': r'bool\1', r'\bmix\b': 'lerp', r'\bfract\b': 'frac',
        r'\binversesqrt\b': 'rsqrt', r'\bfloatBitsToUint\b': 'asuint', r'\buintBitsToFloat\b': 'asfloat',
        r'\bfloatBitsToInt\b': 'asint', r'\bintBitsToFloat\b': 'asfloat',
        r'\bnonuniformEXT\b': 'NonUniformResourceIndex', r'\bsamplerCube\b': 'SamplerCube',
        r'\bsampler2D\b': 'Sampler2D',
    }
    s = s.replace('[[dont_unroll]]', '[loop]')
    # mix(x, y, bvec) is a per-lane select in GLSL, not a lerp (NaN/inf-safe).
    cmp = {'equal': '==', 'notEqual': '!=', 'greaterThan': '>', 'lessThan': '<',
           'greaterThanEqual': '>=', 'lessThanEqual': '<='}
    def mixsel(a):
        m = re.match(r'(\w+)\s*\((.*)\)$', a[2], re.S) if len(a) == 3 else None
        if m and m.group(1) in cmp:
            c = split_args(m.group(2))
            return 'select((%s %s %s), %s, %s)' % (c[0].strip(), cmp[m.group(1)], c[1].strip(), a[1], a[0])
        return 'mix(%s)' % ', '.join(a)
    s = rewrite_calls(s, 'mix', mixsel)
    for k, v in words.items():
        s = re.sub(k, v, s)

    s = rewrite_calls(s, 'atan', lambda a: ('atan2(%s, %s)' % (a[0], a[1])) if len(a) == 2
                      else 'atan(%s)' % a[0])
    s = rewrite_calls(s, 'greaterThan', lambda a: '(%s > %s)' % (a[0], a[1]))
    for k, op in (('greaterThanEqual', '>='), ('lessThanEqual', '<='), ('notEqual', '!='), ('equal', '==')):
        s = rewrite_calls(s, k, lambda a, op=op: '(%s %s %s)' % (a[0], op, a[1]))
    s = rewrite_calls(s, 'lessThan', lambda a: '(%s < %s)' % (a[0], a[1]))
    s = rewrite_calls(s, 'textureLod', lambda a: '%s.SampleLevel(%s, %s)' % (a[0], a[1], a[2]))
    # Compute shaders have no derivatives: GLSL texture() samples LOD 0 there.
    s = rewrite_calls(s, 'texture', lambda a: '%s.SampleLevel(%s, 0.0)' % (a[0], a[1]))
    s = rewrite_calls(s, 'imageLoad', lambda a: '%s[%s]' % (a[0], a[1]))
    s = rewrite_calls(s, 'imageStore', lambda a: '%s[%s] = %s' % (a[0], a[1], a[2]))
    s = rewrite_calls(s, 'imageSize', lambda a: 'imageSizeOf(%s)' % a[0])
    s = re.sub(r'\b(\w+)\.length\(\)', r'bufLen(\1)', s)
    s = re.sub(r'pc\.invViewProj\s*\*\s*([^;]+);', r'mulColumns(pc.invViewProj, \1);', s)

    # Mutable / const globals at file scope need `static` in Slang.
    out, depth = [], 0
    for line in s.split('\n'):
        if depth == 0 and re.match(r'^(const\s+)?(float|int|uint|bool|float[234]|int[234]|uint[234])\s+\w+'
                                   r'(\s*\[\s*\d*\s*\])?\s*(=|;)', line):
            line = 'static ' + line
        depth += line.count('{') - line.count('}')
        out.append(line)
    s = '\n'.join(out)

    # Entry point.
    s = s.replace('void main() {',
                  '[shader("compute")]\n[numthreads(8, 8, 1)]\n'
                  'void main(uint3 gl_GlobalInvocationID : SV_DispatchThreadID) {')
    s = re.sub(r'int2\(gl_GlobalInvocationID\.xy\)', 'int2(gl_GlobalInvocationID.xy)', s)

    # Bindings after the struct definitions they reference (before first use).
    anchor = s.find('\nstatic ')
    first_fn = re.search(r'^(float[234]?|int|uint|bool|void)\s+\w+\s*\(', s, re.M)
    at = min(x for x in (anchor, first_fn.start() if first_fn else len(s)) if x >= 0)
    header = ('// GENERATED once from raytrace_swbvh.comp (path variant) by\n'
              '// slang/tools/glsl_to_slang.py, then maintained as native Slang.\n'
              '#define LUSDVIEW_RT_PTEXTURE_IMAGE_CAP 256\n')
    return header + s[:at] + BINDINGS + s[at:]


if __name__ == '__main__':
    sys.stdout.write(convert(open(sys.argv[1]).read()))
