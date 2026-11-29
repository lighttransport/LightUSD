// SPDX-License-Identifier: Apache-2.0
// UsdTransform2d must survive RenderStream's output material bridge and be
// applied per texture binding without modifying another use of the image.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import * as THREE from 'three';
import create from '../src/lightusd/lightusd.js';
import {TextureLoadingManager} from '../src/lightusd/RenderSceneUtils.js';
const native = await create(); const stream = new native.RenderStream();
try {
  const input = fs.readFileSync(new URL('../../../tests/usda/shader-network-001.usda',import.meta.url),'utf8')
    .replace('rel material:binding = </ShaderNetworkTests/PBRMaterial>', 'rel material:binding = </ShaderNetworkTests/TransformedUVMaterial>');
  const result = stream.begin(new TextEncoder().encode(input)); assert.ok(result.success, result.error);
  const mesh = stream.getMesh(0); const meta = mesh.material.textureMetadata.baseColor;
  assert.ok(meta?.hasTransform2d, 'output material must retain the authored UV transform');
  assert.deepEqual(meta.uvScale,[2,2]); assert.deepEqual(meta.uvTranslation,[0.5,0.5]);
  assert.equal(meta.uvRotationDegrees,45);
  assert.equal(meta.wrapS,'repeat'); assert.equal(meta.wrapT,'repeat');
} finally { stream.delete(); }
// The extended POD must continue accepting old 52-byte callers without
// writing into their trailing memory.
const tydra = await native.loadFeature('tydra');
const raw = tydra._lightusd_wasm_create(4);
const authored = new TextEncoder().encode(fs.readFileSync(new URL('../../../tests/usda/shader-network-001.usda',import.meta.url),'utf8')
  .replace('rel material:binding = </ShaderNetworkTests/PBRMaterial>', 'rel material:binding = </ShaderNetworkTests/TransformedUVMaterial>'));
const inputPtr = tydra._lightusd_wasm_alloc(authored.length);
const metaPtr = tydra._lightusd_wasm_alloc(72);
try {
  tydra.HEAPU8.set(authored,inputPtr);
  assert.equal(tydra._lightusd_wasm_render_begin(raw,inputPtr,authored.length),1);
  tydra.HEAPU8.fill(0xa5,metaPtr,metaPtr+72);
  new DataView(tydra.HEAPU8.buffer).setUint32(metaPtr,52,true);
  assert.equal(tydra._lightusd_wasm_render_output_texture_meta_get(raw,0,0,metaPtr),0);
  assert.ok(tydra.HEAPU8.subarray(metaPtr+52,metaPtr+72).every(byte=>byte===0xa5));
  new DataView(tydra.HEAPU8.buffer).setUint32(metaPtr,51,true);
  assert.equal(tydra._lightusd_wasm_render_output_texture_meta_get(raw,0,0,metaPtr),-1);
} finally { tydra._lightusd_wasm_free(metaPtr); tydra._lightusd_wasm_free(inputPtr); tydra._lightusd_wasm_destroy(raw); }
const graph = (name, scale) => `def Material "${name}" {
 token outputs:surface.connect = </World/${name}/Surface.outputs:surface>
 def Shader "Surface" {
  uniform token info:id = "UsdPreviewSurface"
  color3f inputs:diffuseColor.connect = </World/${name}/Image.outputs:rgb>
  token outputs:surface
 }
 def Shader "Image" {
  uniform token info:id = "UsdUVTexture"
  asset inputs:file = @fiber.png@
  float2 inputs:st.connect = </World/${name}/Transform.outputs:result>
  float3 outputs:rgb
 }
 def Shader "Transform" {
  uniform token info:id = "UsdTransform2d"
  float2 inputs:scale = (${scale}, ${scale})
  float2 outputs:result
 }
}`;
const pair = new native.RenderStream();
try {
  pair.setMaterialDedup(true);
  const text = `#usda 1.0
def Xform "World" {
${graph('A',2)}
${graph('B',15)}
 def Mesh "First" {
  int[] faceVertexCounts = [3]
  int[] faceVertexIndices = [0,1,2]
  point3f[] points = [(0,0,0),(1,0,0),(0,1,0)]
  rel material:binding = </World/A>
 }
 def Mesh "Second" {
  int[] faceVertexCounts = [3]
  int[] faceVertexIndices = [0,1,2]
  point3f[] points = [(0,0,0),(1,0,0),(0,1,0)]
  rel material:binding = </World/B>
 }
}`;
  const loaded = pair.begin(new TextEncoder().encode(text)); assert.ok(loaded.success,loaded.error);
  const scales = [pair.getMesh(0),pair.getMesh(1)].map(mesh=>mesh.material.textureMetadata.baseColor.uvScale[0]).sort((a,b)=>a-b);
  assert.deepEqual(scales,[2,15], 'dedup must retain distinct transforms of the same texture');
  assert.equal(pair.numMaterials(),2);
} finally { pair.delete(); }
const manager = new TextureLoadingManager(); const a = new THREE.MeshStandardMaterial(); const b = new THREE.MeshStandardMaterial();
const texture = new THREE.Texture({width:1,height:1}); texture.wrapS = THREE.RepeatWrapping; texture.wrapT = THREE.RepeatWrapping;
const sampler = {wrapS:'repeat',wrapT:'repeat',hasTransform2d:true,uvScale:[15,15],uvTranslation:[0.25,0.5],uvRotationDegrees:45};
manager.queueTexture(a,'normalMap',{},'fiber.png','data',sampler);
manager.queueTexture(b,'normalMap',{},'fiber.png','data',{...sampler,uvScale:[2,3]});
manager.promiseCache.set(`data:${THREE.RepeatWrapping}:${THREE.RepeatWrapping}:fiber.png`,Promise.resolve(texture));
await manager.startLoading({yieldInterval:0});
assert.deepEqual(a.normalMap.repeat.toArray(),[15,15]); assert.deepEqual(a.normalMap.offset.toArray(),[0.25,0.5]);
assert.ok(Math.abs(a.normalMap.rotation-Math.PI/4)<1e-8);
const transformed = new THREE.Vector3(1,0,1).applyMatrix3(a.normalMap.matrix);
assert.ok(Math.abs(transformed.x-(0.25 + 15/Math.sqrt(2)))<1e-6);
assert.ok(Math.abs(transformed.y-(0.5 + 15/Math.sqrt(2)))<1e-6);
const nonuniform = new THREE.Vector3(0,1,1).applyMatrix3(b.normalMap.matrix);
assert.ok(Math.abs(nonuniform.x-(0.25 - 3/Math.sqrt(2)))<1e-6);
assert.ok(Math.abs(nonuniform.y-(0.5 + 3/Math.sqrt(2)))<1e-6);
assert.deepEqual(b.normalMap.repeat.toArray(),[2,3]); assert.notEqual(a.normalMap,b.normalMap);
assert.equal(a.normalMap.source,texture.source); assert.equal(b.normalMap.source,texture.source);
console.log('PASS PreviewSurface UV transforms survive the WASM bridge and texture cache');
