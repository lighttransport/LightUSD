// SPDX-License-Identifier: Apache-2.0
import assert from 'node:assert/strict';
import * as THREE from 'three';
import {disposeSceneResources} from '../../demo/src/scene-disposal.js';

const root = new THREE.Group();
const geometry = new THREE.BufferGeometry();
const texture = new THREE.Texture();
const uniformTexture = new THREE.Texture();
const environment = new THREE.Texture(); let environmentDisposals = 0;
environment.addEventListener('dispose', () => environmentDisposals++);
const material = new THREE.MeshStandardMaterial({map:texture, roughnessMap:texture, envMap:environment});
const shader = new THREE.ShaderMaterial({uniforms:{map:{value:texture}, maps:{value:[uniformTexture, texture]}}});
const skeleton = new THREE.Skeleton([new THREE.Bone()]);
skeleton.boneTexture = new THREE.DataTexture();
const first = new THREE.Mesh(geometry, material);
const second = new THREE.SkinnedMesh(geometry, [material, shader]);
second.skeleton = skeleton;
const instanced = new THREE.InstancedMesh(geometry, material, 2);
root.add(first, second, instanced);
const counts = new Map();
for (const [name, resource] of Object.entries({geometry, texture, uniformTexture, material, shader, boneTexture:skeleton.boneTexture, instanced})) {
  counts.set(name, 0);
  resource.addEventListener('dispose', () => counts.set(name, counts.get(name) + 1));
}
disposeSceneResources(root, {preserveTextures:[environment]});
assert.equal(environmentDisposals, 0, 'shared environment must not be disposed');
for (const [name, count] of counts) assert.equal(count, 1, `${name} must be disposed exactly once`);
console.log('PASS shared scene textures, materials, geometry and skeleton resources are disposed');
