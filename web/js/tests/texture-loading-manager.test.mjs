// SPDX-License-Identifier: Apache-2.0
// Both texture paths must share one canonical manager implementation; only
// their queue/load hooks may differ.
import assert from 'node:assert/strict';
import {TextureLoadingManager as Base} from '../src/lightusd/TextureLoadingManager.js';
import {TextureLoadingManager as SceneManager} from '../src/lightusd/RenderSceneUtils.js';
import {TextureLoadingManager as LoaderManager} from '../src/lightusd/LightUSDLoaderUtils.js';
import * as THREE from 'three';

for (const Manager of [SceneManager, LoaderManager]) {
  const manager = new Manager();
  // Both paths return instances of the very same class, not subclasses.
  assert.ok(manager instanceof Base, `${Manager.name} uses the canonical class`);
  assert.ok(Array.isArray(manager.tasks));
  assert.equal(manager.queue, manager.tasks, 'one task array under both historical names');
  assert.ok(manager.taskMap instanceof Map);
  assert.ok(manager.promiseCache instanceof Map);
  for (const method of ['getStatus', 'abort', 'reset', 'cloneMaterialBindings',
    'rebindMaterial', 'replaceMaterials', 'startLoading', 'loadTexture']) {
    assert.equal(typeof manager[method], 'function', `${Manager.name}.${method}`);
  }
  // Shared status accounting: queued tasks are reflected without loading.
  assert.deepEqual(manager.getStatus(), {
    ...manager.getStatus(), total: 0, loaded: 0, failed: 0
  });
}

// A reset followed by a new load must not let the old worker consume the new
// queue, bind stale textures, or finish the new session prematurely.
globalThis.requestAnimationFrame = callback => setTimeout(callback, 0);
const manager = new LoaderManager();
const usdScene = {getTexture: id => ({textureImageId: id})};
const oldMaterial = {}, firstMaterial = {}, secondMaterial = {};
let finishOld, finishNew;
const oldGate = new Promise(resolve => { finishOld = resolve; });
const newGate = new Promise(resolve => { finishNew = resolve; });
const started = [];
const loadTexture = async id => {
  started.push(id);
  if (id === 1) await oldGate;
  if (id === 3) await newGate;
  return new THREE.Texture();
};
manager.queueTexture(oldMaterial, 'map', 1, usdScene);
manager.queueTexture({}, 'map', 2, usdScene);
const oldLoad = manager.startLoading({loadTexture, concurrency:1, yieldInterval:0});
while (!started.includes(1)) await new Promise(resolve => setTimeout(resolve, 0));
manager.reset();
manager.queueTexture(firstMaterial, 'map', 3, usdScene);
manager.queueTexture(secondMaterial, 'map', 4, usdScene);
const newLoad = manager.startLoading({loadTexture, concurrency:1, yieldInterval:0});
while (!started.includes(3)) await new Promise(resolve => setTimeout(resolve, 0));
finishOld();
await oldLoad;
assert.deepEqual(started, [1, 3]);
assert.equal(oldMaterial.map, undefined);
assert.equal(manager.getStatus().isLoading, true);
assert.equal(manager.getStatus().loaded, 0);
finishNew();
await newLoad;
assert.deepEqual(started, [1, 3, 4]);
assert.ok(firstMaterial.map && secondMaterial.map);
assert.equal(manager.getStatus().loaded, 2);
assert.equal(manager.getStatus().pending, 0);
assert.equal(manager.getStatus().percentage, 100);

console.log('ok - one canonical TextureLoadingManager shared by both texture paths');
