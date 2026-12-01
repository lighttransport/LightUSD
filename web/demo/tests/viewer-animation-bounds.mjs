import assert from 'node:assert/strict';
import * as THREE from 'three';
import {sampleAnimationBounds} from '../src/viewer-animation-bounds.js';
import {computeViewerBounds} from '../src/viewer-bounds.js';
const root = new THREE.Group(), moving = new THREE.Group(); moving.name = 'moving'; root.add(moving);
const mesh = new THREE.Mesh(new THREE.BoxGeometry(), new THREE.MeshBasicMaterial()); moving.add(mesh);
const clip = new THREE.AnimationClip('move', 2, [new THREE.VectorKeyframeTrack('moving.position', [0,2], [0,0,0,4,0,0])]);
const mixer = new THREE.AnimationMixer(root), action = mixer.clipAction(clip); action.play(); action.time = 0.5; mixer.update(0);
const before = action.time, expected = new THREE.Box3();
for (const t of [0,1,2]) { action.time = t; mixer.update(0); expected.union(computeViewerBounds(root)); }
action.time = before; mixer.update(0);
let yields = 0;
const result = await sampleAnimationBounds({root, mixer, actions:[action], sliceMs:-1, yieldControl:async () => { yields++; }});
assert.ok(yields >= 3, 'long work must yield to the event loop');
assert.ok(result.min.distanceTo(expected.min) < 1e-8 && result.max.distanceTo(expected.max) < 1e-8, 'yielding must preserve sampled bounds');
assert.equal(action.time, before); assert.equal(action.isRunning(), true);
let checks = 0;
await assert.rejects(sampleAnimationBounds({root, mixer, actions:[action], sliceMs:-1,
  yieldControl:async () => {}, isCancelled:() => ++checks > 1}), {name:'AbortError'});
assert.equal(action.time, before, 'cancellation must restore the previous pose');
assert.equal(action.isRunning(), true);
console.log('PASS: animation bounds yield and restore poses after completion or cancellation');
