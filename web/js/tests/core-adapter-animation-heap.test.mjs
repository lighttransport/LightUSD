// SPDX-License-Identifier: Apache-2.0
// RenderStream is delegated to a separate WASM heap. Animation array views
// must be copied from that heap, including when another scene is still alive.
import assert from 'node:assert/strict';
import {RenderSceneAdapter} from '../src/lightusd/LightUSDLoader.js';
import create from '../src/lightusd/lightusd.js';
const core = await create();
const tydra = await core.loadFeature('tydra');
assert.notEqual(core.HEAPU8.buffer, tydra.HEAPU8.buffer);
const bytes = text => new TextEncoder().encode(text);
const base = bytes('#usda 1.0\ndef Cube "First" {}\n');
const animated = bytes(`#usda 1.0
( defaultPrim = "World" )
def Xform "World" {
 def SkelAnimation "Anim" {
  uniform token[] joints = ["root", "root/child"]
  float3[] translations.timeSamples = {
   0: [(0, 0, 0), (1, 0, 0)],
   1: [(0, 1, 0), (1, 1, 0)]
  }
 }
 def Skeleton "Skel" {
  uniform token[] joints = ["root", "root/child"]
  rel skel:animationSource = </World/Anim>
 }
}
`);
const first = await RenderSceneAdapter.create(core, base, 'first.usda');
try {
  for (let i = 0; i < 2; ++i) {
    const scene = await RenderSceneAdapter.create(core, animated, 'animated.usda');
    try {
      const sampler = scene.getAllAnimations().flatMap(a => a.samplers || []).find(s => s.arrayValues?.length);
      assert.ok(sampler, 'skeletal array animation is present');
      assert.deepEqual([...sampler.arrayValues], [0,0,0,1,0,0,0,1,0,1,1,0]);
    } finally { scene.delete(); }
  }
} finally { first.delete(); }
console.log('PASS animation views use the render stream heap across scene loads');
