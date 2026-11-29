import * as THREE from 'three';
import { createThreeSkeletonFromUSD } from './USDSkeletalHelper.js';

function normalizeSkeletonForThree(usdSkeleton) {
  if (!usdSkeleton || usdSkeleton.root_node) {
    return usdSkeleton;
  }

  const joints = Array.isArray(usdSkeleton.joints) ? usdSkeleton.joints : [];
  if (joints.length === 0) {
    return usdSkeleton;
  }

  const nodes = joints.map((joint, index) => ({
    joint_id: Number.isFinite(joint.index) ? joint.index : index,
    joint_name: joint.name || joint.path || `joint_${index}`,
    joint_path: joint.path || joint.name || `joint_${index}`,
    bind_transform: Array.isArray(joint.bindMatrix) ? joint.bindMatrix : null,
    rest_transform: Array.isArray(joint.restMatrix) ? joint.restMatrix : null,
    children: []
  }));

  const roots = [];
  for (let i = 0; i < joints.length; ++i) {
    const parentId = Number.isFinite(joints[i].parentId) ? joints[i].parentId : -1;
    if (parentId >= 0 && parentId < nodes.length) {
      nodes[parentId].children.push(nodes[i]);
    } else {
      roots.push(nodes[i]);
    }
  }

  return {
    ...usdSkeleton,
    abs_path: usdSkeleton.abs_path || usdSkeleton.primPath || '',
    root_node: roots[0] || nodes[0] || null
  };
}

/**
 * Build skeleton/bone maps from a LightUSD scene.
 *
 * Includes fallback flat-skeleton creation when skinned meshes exist but no
 * Skeleton prims are present.
 */
export function buildSkeletonDataFromUSD(usdScene, options = {}) {
  const logger = options.logger || console;
  const hasSkinnedMeshData = !!options.hasSkinnedMeshData;
  const onSkeletonInfo = options.onSkeletonInfo || null;

  const numSkeletons = usdScene.numSkeletons ? usdScene.numSkeletons() : 0;
  logger.log(`Found ${numSkeletons} skeletons in USD file`);

  const skeletonDataArray = [];
  const allBoneMaps = new Map();
  let firstBones = [];
  let firstBoneMap = new Map();
  let firstRootBone = null;
  let firstSkeletonAbsPath = null;
  let totalJointCount = 0;
  let fallbackSkeletonCreated = false;

  if (numSkeletons > 0) {
    for (let skelId = 0; skelId < numSkeletons; skelId++) {
      const usdSkeleton = normalizeSkeletonForThree(usdScene.getSkeleton(skelId));
      const skelAbsPath = usdSkeleton.abs_path || usdSkeleton.primPath || null;
      logger.log(`USD Skeleton ${skelId}: ${skelAbsPath || '(no path)'}`, usdSkeleton);

      const useAuthoredRestPose = !!options.useAuthoredRestPose && Array.isArray(usdSkeleton.joints) && usdSkeleton.joints.length > 0 && usdSkeleton.joints.every(j => j.bindMatrix?.length === 16 && j.restMatrix?.length === 16);
      const skeletonData = createThreeSkeletonFromUSD(usdSkeleton, { skelId, useBindTransforms: !useAuthoredRestPose, logger });
      const skelBones = skeletonData.bones;
      const skelBoneMap = skeletonData.boneMap;
      const skelRootBone = skeletonData.rootBone;
      logger.log(`Built skeleton ${skelId} with ${skelBones.length} bones`);

      skeletonDataArray.push({
        skelId,
        bones: skelBones,
        boneInverses: skeletonData.boneInverses,
        useAuthoredRestPose,
        rootBone: skelRootBone,
        skeletonAbsPath: skelAbsPath,
        boneMap: skelBoneMap
      });

      allBoneMaps.set(skelId, skelBoneMap);
      totalJointCount += skelBones.length;

      if (skelId === 0) {
        firstBones = skelBones;
        firstBoneMap = skelBoneMap;
        firstRootBone = skelRootBone;
        firstSkeletonAbsPath = skelAbsPath;
      }
    }

    if (onSkeletonInfo) {
      onSkeletonInfo(numSkeletons, totalJointCount);
    }
  } else {
    logger.warn('No skeletons found in USD file');

    if (hasSkinnedMeshData) {
      logger.log(
        'Mesh has skinning data but no skeleton hierarchy - attempting fallback skeleton creation'
      );

      const numAnimations = usdScene.numAnimations ? usdScene.numAnimations() : 0;
      if (numAnimations > 0) {
        const anim = usdScene.getAnimation(0);
        if (anim && anim.channels) {
          let maxJointId = -1;
          for (const channel of anim.channels) {
            if (
              channel.target_type === 'SkeletonJoint' &&
              channel.joint_id !== undefined
            ) {
              maxJointId = Math.max(maxJointId, channel.joint_id);
            }
          }

          if (maxJointId >= 0) {
            logger.log(
              `Building fallback skeleton from animation: ${maxJointId + 1} joints (max id: ${maxJointId})`
            );

            const rootBoneContainer = new THREE.Bone();
            rootBoneContainer.name = 'skeleton_root';
            const fallbackBones = [];
            const fallbackBoneMap = new Map();

            for (let i = 0; i <= maxJointId; i++) {
              const bone = new THREE.Bone();
              bone.name = `joint_${i}`;
              bone.userData.joint_id = i;
              fallbackBoneMap.set(i, bone);
              fallbackBones.push(bone);
              rootBoneContainer.add(bone);
            }

            const fallbackSkelId = 0;
            skeletonDataArray.push({
              skelId: fallbackSkelId,
              bones: fallbackBones,
              rootBone: rootBoneContainer,
              skeletonAbsPath: null,
              boneMap: fallbackBoneMap
            });

            allBoneMaps.set(fallbackSkelId, fallbackBoneMap);
            firstBones = fallbackBones;
            firstBoneMap = fallbackBoneMap;
            firstRootBone = rootBoneContainer;
            firstSkeletonAbsPath = null;
            totalJointCount = fallbackBones.length;
            fallbackSkeletonCreated = true;

            logger.log(
              `[Fallback] Built skeleton with ${fallbackBones.length} bones (flat hierarchy)`
            );
          }
        }
      }
    }

    if (onSkeletonInfo) {
      onSkeletonInfo(fallbackSkeletonCreated ? 1 : 0, totalJointCount);
    }
  }

  return {
    numSkeletons,
    totalJointCount,
    skeletonDataArray,
    boneMaps: allBoneMaps,
    firstBones,
    firstBoneMap,
    firstRootBone,
    firstSkeletonAbsPath,
    fallbackSkeletonCreated
  };
}
