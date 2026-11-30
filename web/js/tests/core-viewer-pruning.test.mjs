import assert from 'node:assert/strict';
import {buildThreeNode} from '../src/lightusd/RenderSceneUtils.js';
const node = (index, absPath, children = []) => ({index, absPath, primPath:absPath, primName:absPath.split('/').pop(), children});
const prototype = node(3, '/World/Prototypes/Prototype');
const prototypes = node(2, '/World/Prototypes', [prototype]);
const instancer = node(4, '/World/Instances');
const animated = node(5, '/World/Animated');
const empty = node(6, '/World/Unused');
const root = node(1, '/World', [prototypes, instancer, animated, empty]);
const adapter = {
  filename:'fixture', meshes:[], points:[], curves:[], skeletons:[],
  nodes:[root,prototypes,prototype,instancer,animated,empty],
  pointInstancers:[{primPath:'/World/Instances', prototypePaths:['/World/Prototypes/Prototype'], drawStart:0, drawCount:0}],
  pointInstanceDraws:[], animations:[{channels:[{target_node:5}]}],
  numRootNodes:() => 1, getRootNode:() => root,
};
const built = buildThreeNode(adapter, {pruneEmptyNodes:true, releaseBuildData:false});
assert.equal(built.node.getObjectByName('Unused'), undefined, 'unused empty nodes should be pruned');
assert.ok(built.node.getObjectByName('Animated'), 'animation target must survive');
assert.equal(built.node.getObjectByName('Prototype')?.visible, false, 'prototype must survive and remain hidden');
const instanceNode = built.node.getObjectByName('Instances');
assert.ok(instanceNode?.children.some(child => child.name.endsWith(':instances')), 'instance draw group must remain attached under the instancer');
console.log('PASS: pruning retains animated and point-instancer hierarchy');
