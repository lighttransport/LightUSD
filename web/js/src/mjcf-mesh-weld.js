// SPDX-License-Identifier: Apache-2.0
// Mesh welding for MJCF mesh assets, matching the native urdf-to-usd example.
//
// STL files are triangle soups (every corner repeats its position), and
// three.js loaders return non-indexed geometry for both STL and OBJ. MuJoCo
// removes repeated STL vertices and computes one normal per vertex, so the
// welded, indexed mesh is both ~6x smaller and closer to MuJoCo's shading.
import * as THREE from 'three';

// MuJoCo vertex normals: face normals weighted by area; unless smoothnormal,
// a face whose normal deviates from the vertex average by more than
// acos(0.8) is left out so sharp edges stay sharp.
export function mujocoVertexNormals(positions, indices, smoothnormal = false) {
  const nv = positions.length / 3;
  const nf = indices.length / 3;
  const acc = new Float64Array(nv * 3);
  const face = new Float64Array(nf * 3);
  for (let f = 0; f < nf; ++f) {
    const a = indices[f * 3] * 3, b = indices[f * 3 + 1] * 3, c = indices[f * 3 + 2] * 3;
    const e1x = positions[b] - positions[a], e1y = positions[b + 1] - positions[a + 1], e1z = positions[b + 2] - positions[a + 2];
    const e2x = positions[c] - positions[a], e2y = positions[c + 1] - positions[a + 1], e2z = positions[c + 2] - positions[a + 2];
    const nx = e1y * e2z - e1z * e2y, ny = e1z * e2x - e1x * e2z, nz = e1x * e2y - e1y * e2x;
    face[f * 3] = nx; face[f * 3 + 1] = ny; face[f * 3 + 2] = nz;
    for (const v of [a, b, c]) { acc[v] += nx; acc[v + 1] += ny; acc[v + 2] += nz; }
  }
  const sum = Float64Array.from(acc);
  if (!smoothnormal) {
    for (let f = 0; f < nf; ++f) {
      const fl = Math.hypot(face[f * 3], face[f * 3 + 1], face[f * 3 + 2]);
      if (!(fl > 0)) continue;
      for (let j = 0; j < 3; ++j) {
        const v = indices[f * 3 + j] * 3;
        const al = Math.hypot(acc[v], acc[v + 1], acc[v + 2]);
        if (!(al > 0)) continue;
        const dot = (acc[v] * face[f * 3] + acc[v + 1] * face[f * 3 + 1] + acc[v + 2] * face[f * 3 + 2]) / (al * fl);
        if (dot < 0.8) {
          sum[v] -= face[f * 3]; sum[v + 1] -= face[f * 3 + 1]; sum[v + 2] -= face[f * 3 + 2];
        }
      }
    }
  }
  const normals = new Float32Array(nv * 3);
  for (let v = 0; v < nv * 3; v += 3) {
    let src = sum;
    let l = Math.hypot(sum[v], sum[v + 1], sum[v + 2]);
    if (!(l > 0)) { src = acc; l = Math.hypot(acc[v], acc[v + 1], acc[v + 2]); }
    if (l > 0) { normals[v] = src[v] / l; normals[v + 1] = src[v + 1] / l; normals[v + 2] = src[v + 2] / l; }
  }
  return normals;
}

// Weld a (possibly non-indexed) geometry. mode 'stl': merge bit-identical
// positions and recompute MuJoCo normals. mode 'keep': merge corners that
// agree on position, normal and uv, keeping the authored attributes.
export function weldMeshGeometry(geometry, { mode = 'keep', smoothnormal = false } = {}) {
  const pos = geometry.getAttribute('position');
  if (!pos || pos.count < 3) return geometry;
  const nrm = mode === 'stl' ? null : geometry.getAttribute('normal');
  const uv = mode === 'stl' ? null : geometry.getAttribute('uv');
  const index = geometry.getIndex();
  const corners = index ? index.count : pos.count;
  const capacity = Math.min(pos.count, corners);
  const welded = weldMeshCorners(corners, capacity, !!nrm, !!uv, (c, vertex) => {
    const i = index ? index.getX(c) : c;
    vertex[0] = pos.getX(i);
    vertex[1] = pos.getY(i);
    vertex[2] = pos.getZ(i);
    let next = 3;
    if (nrm) {
      vertex[next++] = nrm.getX(i);
      vertex[next++] = nrm.getY(i);
      vertex[next++] = nrm.getZ(i);
    }
    if (uv) {
      vertex[next++] = uv.getX(i);
      vertex[next] = uv.getY(i);
    }
  });
  if (mode === 'stl') {
    welded.setAttribute('normal', new THREE.BufferAttribute(mujocoVertexNormals(
      welded.getAttribute('position').array, welded.getIndex().array, smoothnormal), 3));
  }
  return welded;
}

export function weldMeshCorners(corners, capacity, hasNormals, hasUVs, readCorner) {
  const stride = 3 + (hasNormals ? 3 : 0) + (hasUVs ? 2 : 0);
  // Hash the Float32 bits and confirm collisions by comparing the stored
  // vertex. This preserves seams and first-use ordering without per-corner
  // string keys or boxed output coordinates.
  let slots = 1;
  while (slots < capacity * 1.5) slots *= 2;
  const mask = slots - 1;
  const table = new Uint32Array(slots);
  const vertices = new Float32Array(capacity * stride);
  const bits = new Uint32Array(vertices.buffer);
  const vertex = new Float32Array(stride);
  const key = new Uint32Array(vertex.buffer);
  const outIdx = new Uint32Array(corners);
  let unique = 0;
  for (let c = 0; c < corners; ++c) {
    readCorner(c, vertex);
    let hash = 2166136261;
    for (let k = 0; k < stride; ++k) hash = Math.imul(hash ^ key[k], 16777619);
    hash ^= hash >>> 16;
    let slot = hash & mask;
    while (table[slot]) {
      const offset = (table[slot] - 1) * stride;
      let k = 0;
      while (k < stride && bits[offset + k] === key[k]) ++k;
      if (k === stride) break;
      slot = (slot + 1) & mask;
    }
    if (!table[slot]) {
      vertices.set(vertex, unique * stride);
      table[slot] = ++unique;
    }
    outIdx[c] = table[slot] - 1;
  }
  function unpack(offset, size) {
    const result = new Float32Array(unique * size);
    for (let i = 0; i < unique; ++i) {
      for (let k = 0; k < size; ++k) result[i * size + k] = vertices[i * stride + offset + k];
    }
    return new THREE.BufferAttribute(result, size);
  }

  const welded = new THREE.BufferGeometry();
  const positions = unpack(0, 3);
  welded.setAttribute('position', positions);
  if (hasNormals) welded.setAttribute('normal', unpack(3, 3));
  if (hasUVs) welded.setAttribute('uv', unpack(stride - 2, 2));
  welded.setIndex(new THREE.BufferAttribute(outIdx, 1));
  return welded;
}
