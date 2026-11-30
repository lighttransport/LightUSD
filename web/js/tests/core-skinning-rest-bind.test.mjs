// SPDX-License-Identifier: Apache-2.0
// A USD skeleton's rest pose can differ from its bind pose. Binding the mesh
// must preserve the authored inverse binds instead of recomputing them.
import assert from 'node:assert/strict';
import * as THREE from 'three';
import {buildSkeletonDataFromUSD} from '../src/lightusd/USDSkeletonData.js';
import {applyUSDSceneSkinningPipeline} from '../src/lightusd/USDSceneSkinningPipeline.js';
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
console.log('PASS authored rest pose preserves inverse bind matrices');
