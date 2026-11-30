import assert from 'node:assert/strict';
import * as THREE from 'three';
import {computeViewerBounds, createViewerBoundsSampler} from '../src/viewer-bounds.js';

const root = new THREE.Group(); root.updateMatrix(); root.matrixAutoUpdate = false;
const fixed = new THREE.Mesh(new THREE.BoxGeometry(), new THREE.MeshBasicMaterial());
fixed.position.x = -5; fixed.updateMatrix(); fixed.matrixAutoUpdate = false; root.add(fixed);
const parent = new THREE.Group(); parent.name = 'animated'; root.add(parent);
const moving = new THREE.Mesh(new THREE.BoxGeometry(), fixed.material);
moving.updateMatrix(); moving.matrixAutoUpdate = false; parent.add(moving);
const morphGeometry = new THREE.BoxGeometry();
const morphPositions = morphGeometry.attributes.position.clone();
for (let i = 0; i < morphPositions.count; i++) morphPositions.setX(i, morphPositions.getX(i) + 10);
morphGeometry.morphAttributes.position = [morphPositions];
const morph = new THREE.Mesh(morphGeometry, fixed.material);
morph.updateMatrix(); morph.matrixAutoUpdate = false; root.add(morph);
let fixedVertexReads = 0;
const getVertex = fixed.getVertexPosition;
fixed.getVertexPosition = function (...args) { fixedVertexReads++; return getVertex.apply(this, args); };
const otherClipTarget = new THREE.Group(); root.add(otherClipTarget);
const otherMesh = new THREE.Mesh(new THREE.BoxGeometry(), fixed.material); otherClipTarget.add(otherMesh);
const sample = createViewerBoundsSampler(root, {targets:new Set(['animated'])});
const initialReads = fixedVertexReads;
for (const x of [0, 3, -2]) {
  parent.position.x = x;
  morph.morphTargetInfluences[0] = (x + 2) / 5;
  const actual = sample(), expected = computeViewerBounds(root);
  assert.ok(actual.min.distanceTo(expected.min) < 1e-8 && actual.max.distanceTo(expected.max) < 1e-8);
}
assert.equal(fixedVertexReads, initialReads * 4, 'sampling must not reread fixed vertices');
console.log('PASS: sampled animation bounds reuse static geometry and follow moving parents');
