// SPDX-License-Identifier: Apache-2.0
// A USD skeleton's rest pose can differ from its bind pose. Binding the mesh
// must preserve the authored inverse binds instead of recomputing them.
import assert from 'node:assert/strict';
import * as THREE from 'three';
import {buildSkeletonDataFromUSD} from '../src/lightusd/USDSkeletonData.js';
import {applyUSDSceneSkinningPipeline} from '../src/lightusd/USDSceneSkinningPipeline.js';
import {TextureLoadingManager} from '../src/lightusd/RenderSceneUtils.js';
const matrix = x => new THREE.Matrix4().makeTranslation(x, 0, 0).toArray();
const scene = {numSkeletons:()=>1, getSkeleton:()=>({primPath:'/Root/Skel', joints:[{index:0,name:'Joint',path:'Joint',parentId:-1,bindMatrix:matrix(1),restMatrix:matrix(2)}]})};
const logger = {log(){},warn(){},error(){}};
const skel = buildSkeletonDataFromUSD(scene,{logger,hasSkinnedMeshData:true,useAuthoredRestPose:true});
const world = new THREE.Group(); world.position.x = 10;
const root = new THREE.Group(); root.name = 'Root'; root.userData['primMeta.absPath'] = '/Root'; world.add(root);
const skeletonNode = new THREE.Group(); skeletonNode.name = 'Skel'; skeletonNode.userData['primMeta.absPath'] = '/Root/Skel'; root.add(skeletonNode);
const geometry = new THREE.BufferGeometry(); geometry.setAttribute('position',new THREE.Float32BufferAttribute([0,0,0],3));
const mesh = new THREE.Mesh(geometry,new THREE.MeshBasicMaterial()); mesh.name='Cable'; mesh.visible=false; mesh.userData['primMeta.absPath']='/Root/Cable'; root.add(mesh); world.updateMatrixWorld(true);
const skin = new Map([['/Root/Cable',{skel_id:0,jointIndices:new Int32Array([0,0,0,0]),jointWeights:new Float32Array([1,0,0,0]),elementSize:4}]]);
applyUSDSceneSkinningPipeline({threeNode:root,characterGroup:world,helperScene:new THREE.Scene(),skeletonDataArray:skel.skeletonDataArray,allSkinnedMeshUSDData:skin,usdScene:scene,logger});
world.updateMatrixWorld(true);
let cable; root.traverse(object=>{if(object.isSkinnedMesh)cable=object;});
assert.ok(cable); assert.equal(cable.visible, false, 'skinning must preserve authored mesh visibility'); cable.skeleton.update();
const position = new THREE.Vector3().fromBufferAttribute(cable.geometry.attributes.position,0);
cable.applyBoneTransform(0,position).applyMatrix4(cable.matrixWorld);
assert.ok(Math.abs(position.x-11)<1e-6,`expected world x=11, got ${position.x}`);

// A pending texture must reach all extended-skinning clones when several
// meshes share the original material, including any unconverted users.
const textureManager = new TextureLoadingManager();
let finishTexture;
textureManager.loadTexture = () => new Promise(resolve => { finishTexture = resolve; });
const shared = new THREE.MeshPhysicalMaterial();
textureManager.queueTexture(shared, 'map', {}, 'fixture.png', 'color');
const pending = textureManager.startLoading();
const cloneRoot = new THREE.Group(); cloneRoot.name = 'Root';
const skelNode = new THREE.Group(); skelNode.name = 'Skel'; skelNode.userData['primMeta.absPath'] = '/Root/Skel'; cloneRoot.add(skelNode);
const cloneSkin = new Map();
for (const name of ['One', 'Two']) {
  const item = new THREE.Mesh(geometry.clone(), shared); item.name = name;
  item.userData['primMeta.absPath'] = `/Root/${name}`; cloneRoot.add(item);
  cloneSkin.set(`/Root/${name}`, {skel_id:0, jointIndices:new Int32Array(8),
    jointWeights:new Float32Array([1,0,0,0,0,0,0,0]), elementSize:8});
}
const cloneWorld = new THREE.Group(); cloneWorld.add(cloneRoot);
cloneWorld.updateMatrixWorld(true);
applyUSDSceneSkinningPipeline({threeNode:cloneRoot, characterGroup:cloneWorld, helperScene:new THREE.Scene(),
  skeletonDataArray:skel.skeletonDataArray, allSkinnedMeshUSDData:cloneSkin, usdScene:scene,
  textureLoadingManager:textureManager, logger});
const converted = []; cloneRoot.traverse(object => { if (object.isSkinnedMesh) converted.push(object); });
assert.equal(converted.length, 2);
const loadedTexture = new THREE.Texture(); finishTexture(loadedTexture); await pending;
assert.equal(shared.map, loadedTexture);
for (const item of converted) assert.equal(item.material.map, loadedTexture);
console.log('PASS authored rest pose preserves inverse bind matrices');
