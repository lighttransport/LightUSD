import { weldMeshCorners } from './mjcf-mesh-weld.js';

// Dense OBJ exports commonly contain only triangle faces with authored
// normals. Keep their indexed representation throughout import. Files using
// other OBJ features go through the regular loader.
export function parseIndexedMujocoOBJ(text) {
  let vertices = 0, normals = 0, texcoords = 0, corners = 0;

  function skipSpace(start, end) {
    while (start < end && text.charCodeAt(start) <= 32) start++;
    return start;
  }

  function scan(visit) {
    for (let start = 0; start < text.length;) {
      const newline = text.indexOf('\n', start);
      const end = newline < 0 ? text.length : newline;
      let offset = skipSpace(start, end);
      start = end + 1;
      if (offset === end || text[offset] === '#') continue;
      let tagEnd = offset;
      while (tagEnd < end && text.charCodeAt(tagEnd) > 32) tagEnd++;
      if (!visit(text.slice(offset, tagEnd), tagEnd, end)) return false;
    }
    return true;
  }

  if (!scan(tag => {
    switch (tag) {
      case 'v': vertices++; break;
      case 'vn': normals++; break;
      case 'vt': texcoords++; break;
      case 'f': corners += 3; break;
      case 'o': case 'g': case 's': case 'usemtl': case 'mtllib': break;
      default: return false;
    }
    return true;
  }) || !vertices || !normals || !corners) return null;

  const positions = new Float32Array(vertices * 3);
  const directions = new Float32Array(normals * 3);
  const uv = new Float32Array(texcoords * 2);
  const positionRefs = new Uint32Array(corners);
  const normalRefs = new Uint32Array(corners);
  const uvRefs = texcoords ? new Uint32Array(corners) : null;
  let vp = 0, vn = 0, vt = 0, corner = 0;
  let hasUVs;

  // Match fields against the original text. Avoid allocating a substring and
  // a token array for every line of a multi-million-line OBJ.
  const faceRef = /[ \t]+([1-9]\d*)\/([1-9]\d*|)\/([1-9]\d*)/y;
  const scalar = String.raw`[ \t]+([+-]?(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?)`;
  const pair = new RegExp(scalar.repeat(2), 'y');
  const triple = new RegExp(scalar.repeat(3), 'y');

  if (!scan((tag, start, end) => {
    if (tag === 'o' || tag === 'g' || tag === 's' || tag === 'usemtl' || tag === 'mtllib') return true;
    if (tag === 'f') {
      faceRef.lastIndex = start;
      for (let i = 0; i < 3; i++) {
        const match = faceRef.exec(text);
        if (!match || faceRef.lastIndex > end) return false;
        const p = Number(match[1]) - 1;
        const n = Number(match[3]) - 1;
        if (p >= vp || n >= vn) return false;
        const withUV = match[2] !== '';
        hasUVs ??= withUV;
        if (withUV !== hasUVs) return false;
        positionRefs[corner] = p * 3;
        normalRefs[corner] = n * 3;
        if (hasUVs) {
          const t = Number(match[2]) - 1;
          if (t >= vt) return false;
          uvRefs[corner] = t * 2;
        }
        corner++;
      }
      return skipSpace(faceRef.lastIndex, end) === end;
    }

    const pattern = tag === 'vt' ? pair : triple;
    pattern.lastIndex = start;
    const match = pattern.exec(text);
    if (!match || pattern.lastIndex > end || skipSpace(pattern.lastIndex, end) !== end) return false;
    const x = Math.fround(Number(match[1]));
    const y = Math.fround(Number(match[2]));
    if (!Number.isFinite(x) || !Number.isFinite(y)) return false;
    if (tag === 'vt') {
      uv[vt * 2] = x;
      uv[vt * 2 + 1] = y;
      vt++;
      return true;
    }

    const z = Math.fround(Number(match[3]));
    if (!Number.isFinite(z)) return false;
    if (tag === 'v') {
      const offset = vp++ * 3;
      positions[offset] = x;
      positions[offset + 1] = y;
      positions[offset + 2] = z;
    } else {
      // OBJLoader rounds to Float32 before the MJCF path normalizes vectors.
      const nx = x + 0 * y + 0 * z;
      const ny = 0 * x + y + 0 * z;
      const nz = 0 * x + 0 * y + z;
      const invLength = 1 / (Math.sqrt(nx * nx + ny * ny + nz * nz) || 1);
      const offset = vn++ * 3;
      directions[offset] = nx * invLength;
      directions[offset + 1] = ny * invLength;
      directions[offset + 2] = nz * invLength;
    }
    return true;
  })) return null;

  return weldMeshCorners(corners, corners, true, hasUVs, (index, vertex) => {
    const p = positionRefs[index], n = normalRefs[index];
    // The regular identity Three.js transform adds zero to positions.
    vertex[0] = positions[p] + 0;
    vertex[1] = positions[p + 1] + 0;
    vertex[2] = positions[p + 2] + 0;
    vertex[3] = directions[n];
    vertex[4] = directions[n + 1];
    vertex[5] = directions[n + 2];
    if (hasUVs) {
      const t = uvRefs[index];
      vertex[6] = uv[t];
      vertex[7] = uv[t + 1];
    }
  });
}
