import assert from 'node:assert/strict';
import * as THREE from 'three';
import {classifyShadowAnimations} from '../src/viewer-shadow-animation.js';
const root = new THREE.Group(), camera = new THREE.Object3D(), parent = new THREE.Group(), bone = new THREE.Bone();
camera.name = 'camera'; parent.name = 'parent'; bone.name = 'bone'; root.add(camera, parent, bone);
const mesh = new THREE.Mesh(); mesh.castShadow = true; parent.add(mesh);
const clip = target => new THREE.AnimationClip(target, 1, [new THREE.VectorKeyframeTrack(`${target}.position`, [0,1], [0,0,0,1,0,0])]);
assert.deepEqual(classifyShadowAnimations(root, [clip('camera'),clip('parent'),clip('bone'),clip('missing')]), [false,true,true,true]);
console.log('PASS: animation shadow updates skip only known non-caster subtrees');
