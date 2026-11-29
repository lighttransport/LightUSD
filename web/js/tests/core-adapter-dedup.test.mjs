// SPDX-License-Identifier: Apache-2.0
import assert from 'node:assert/strict';
import {RenderSceneAdapter} from '../src/lightusd/LightUSDLoader.js';
import create from '../src/lightusd/lightusd.js';
const native = await create();
const scene = new TextEncoder().encode(`#usda 1.0
def Xform "World" {
 def Material "Mat" {
  token outputs:surface.connect = </World/Mat/Surface.outputs:surface>
  def Shader "Surface" {
   uniform token info:id = "UsdPreviewSurface"
   color3f inputs:diffuseColor = (0.2, 0.4, 0.6)
   token outputs:surface
  }
 }
 def Mesh "A" {
  int[] faceVertexCounts = [3]
  int[] faceVertexIndices = [0,1,2]
  point3f[] points = [(0,0,0),(1,0,0),(0,1,0)]
  rel material:binding = </World/Mat>
 }
 def Mesh "B" {
  int[] faceVertexCounts = [3]
  int[] faceVertexIndices = [0,1,2]
  point3f[] points = [(0,0,0),(1,0,0),(0,1,0)]
  rel material:binding = </World/Mat>
 }
 def Mesh "C" {
  int[] faceVertexCounts = [3]
  int[] faceVertexIndices = [0,1,2]
  point3f[] points = [(0,0,0),(2,0,0),(0,1,0)]
  rel material:binding = </World/Mat>
 }
}`);
const plain = await RenderSceneAdapter.create(native, scene, 'same.usda');
const optimized = await RenderSceneAdapter.create(native, scene, 'same.usda', {materialDedup:true,cacheMaterials:true,dedupGeometry:true,batchNodes:true,scopeMeshCopies:true});
const safe = await RenderSceneAdapter.create(native, scene, 'same.usda', {cacheMaterials:true,batchNodes:true,scopeMeshCopies:true});
try {
  assert.equal(plain.numMeshes(), 3); assert.equal(optimized.numMeshes(), 3);
  for (let i=0;i<3;i++) {
    assert.deepEqual([...optimized.meshes[i].points], [...plain.meshes[i].points]);
    assert.deepEqual([...optimized.meshes[i].indices], [...plain.meshes[i].indices]);
    const {key: optimizedKey, ...optimizedMaterial} = optimized.meshes[i].material;
    const {key: plainKey, ...plainMaterial} = plain.meshes[i].material;
    assert.ok(optimizedKey && plainKey);
    assert.deepEqual(optimizedMaterial, plainMaterial);
    assert.equal(optimized.meshes[i].primPath, plain.meshes[i].primPath);
  }
  assert.equal(optimized.meshes[0].points, optimized.meshes[1].points);
  assert.notEqual(optimized.meshes[0].points, optimized.meshes[2].points);
  assert.notEqual(optimized.meshes[0].material, optimized.meshes[1].material);
  assert.equal(optimized.getStats().geometryDeduplicated, 1);
  assert.equal(optimized.getStats().materialCacheEntries, 1);
  assert.notEqual(safe.meshes[0].points, safe.meshes[1].points);
  const original = safe.meshes[1].points[0];
  safe.meshes[0].points[0] += 1;
  assert.equal(safe.meshes[1].points[0], original, 'independent meshes must not share writable geometry');
} finally { plain.delete(); optimized.delete(); safe.delete(); }
console.log('PASS mesh geometry deduplication and cached material parity');
