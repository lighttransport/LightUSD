// SPDX-License-Identifier: Apache-2.0
import assert from 'node:assert/strict';
import * as THREE from 'three';
import {createMaterial, TextureLoadingManager} from '../src/lightusd/RenderSceneUtils.js';
import {installTextureColorTransform} from '../src/lightusd/ColorSpaceUtils.js';
import {OpenPBRMaterial} from '../src/lightusd/LightUSDOpenPBRSimple.js';
const materialRecord = {shaderType: 'OpenPBR', roughness: .7,
  materialXJson: JSON.stringify({openPBR: {
    baseDiffuseRoughness: {value: [.1, 0, 0, 0]}, specularRoughness: {value: [.7, 0, 0, 0]},
    thinFilmThickness: {value: [.45, 0, 0, 0]}, specularColor: {value: [.2, .3, .4, 1], textureId: 4},
    emissionLuminance: {value: [2, 0, 0, 0]}, emissionColor: {value: [.25, .5, 1, 1]}
  }})};
const physical = createMaterial({material: materialRecord, texturePaths: {specularColor: 'highlight.png'}},
  {}, {queueTexture() {}}, false);
assert.equal(physical.userData.rawData.openPBR.base_diffuse_roughness.value[0], .1);
assert.equal(physical.userData.rawData.openPBR.specular_roughness.value[0], .7);
assert.equal(physical.userData.rawData.openPBR.specular_color.textureId, 4);
assert.deepEqual(physical.specularColor.toArray(), [1, 1, 1]);
assert.deepEqual(physical.iridescenceThicknessRange, [450, 450]);
assert.equal(physical.emissiveIntensity, 2);
assert.deepEqual(physical.emissive.toArray(), [.25, .5, 1]);
const manager=new TextureLoadingManager();
let finish;
manager.loadTexture=()=>new Promise(resolve=>{finish=resolve;});
const source=new THREE.MeshPhysicalMaterial();
manager.queueTexture(source,'specularColorMap',{},'highlight.png','color');
const colored=source.clone();
manager.cloneMaterialBindings(source,colored);
manager.cloneMaterialBindings(source,colored);
assert.equal(manager.tasks[0].bindings.length,2);
const loading=manager.startLoading();
const replacement=new OpenPBRMaterial();
replacement.normalScale=new THREE.Vector2(0.2,0.3);
assert.deepEqual(replacement.uniforms.normalScale.value.toArray(),[0.2,0.3]);
manager.replaceMaterials(new Map([[colored,replacement]]));
const texture=new THREE.Texture();
finish(texture);
await loading;
assert.equal(source.specularColorMap,texture);
assert.equal(replacement.uniforms.specularColorMap.value,texture);
assert.equal(replacement.uniforms.specularColorMapTransform.value,texture.matrix);
assert.equal(colored.specularColorMap,null);
const transform={sourceColorSpace:'lin_ap1_scene',targetColorSpace:'lin_rec709_scene',
  matrix:[1,0,0,0,1,0,0,0,1]};
installTextureColorTransform(replacement,'map',transform);
installTextureColorTransform(replacement,'emissiveMap',transform);
const shader={fragmentShader:replacement.fragmentShader};
replacement.onBeforeCompile(shader,{});
assert.notEqual(shader.fragmentShader,replacement.fragmentShader);
assert.match(shader.fragmentShader,/texelColor.rgb =/);
assert.ok(!shader.fragmentShader.includes('emission *= texture2D(emissiveMap, vUv).rgb;'));
manager.reset();
let releaseCount = 0, finishOld;
const archive = {releaseArchiveTextureBytes() { releaseCount++; }};
const oldMaterial = new THREE.MeshPhysicalMaterial();
manager.loadTexture = () => new Promise(resolve => { finishOld = resolve; });
manager.queueTexture(oldMaterial, 'map', archive, 'old.png', 'color');
const oldLoading = manager.startLoading();
manager.reset();
assert.equal(releaseCount, 0, 'archive must remain alive while decoding');
finishOld(new THREE.Texture());
await oldLoading;
assert.equal(releaseCount, 1, 'reset archive released after decode completes');
assert.equal(oldMaterial.map, null, 'reset does not bind stale textures');
assert.equal(manager.isLoading, false);
// Exceptions from progress reporting must drain in-flight workers before
// releasing their shared archive bytes.
let releaseAfterFailure = 0;
const busyArchive = {releaseArchiveTextureBytes() { releaseAfterFailure++; }};
const pending = [];
manager.loadTexture = () => new Promise(resolve => pending.push(resolve));
manager.queueTexture(new THREE.MeshPhysicalMaterial(), 'map', busyArchive, 'a.png', 'color');
manager.queueTexture(new THREE.MeshPhysicalMaterial(), 'map', busyArchive, 'b.png', 'color');
const failedLoad = manager.startLoading({concurrency:2, onProgress: info => {
  if (!info.isStart) throw new Error('progress failed');
}}).then(() => null, error => error);
assert.equal(pending.length, 2);
pending[0](new THREE.Texture());
await new Promise(resolve => setTimeout(resolve, 0));
manager.reset();
assert.equal(releaseAfterFailure, 0);
pending[1](new THREE.Texture());
assert.match((await failedLoad).message, /progress failed/);
assert.equal(releaseAfterFailure, 1);
assert.equal(manager.isLoading, false);
const initialFailure = manager.startLoading({onProgress: () => { throw new Error('initial progress failed'); }})
  .then(() => null, error => error);
assert.match((await initialFailure).message, /initial progress failed/);
assert.equal(manager.isLoading, false);
console.log('PASS: pending textures follow material clones and replacements');
