import { getUSDSceneMetadata } from 'lightusd/USDSceneMetadata.js';
import { extractUSDSceneAnimations } from 'lightusd/USDSceneAnimationPipeline.js';
import { extractSkinnedMeshData } from 'lightusd/USDSceneSkinningData.js';
import { buildSkeletonDataFromUSD } from 'lightusd/USDSkeletonData.js';
import { applyUSDSceneSkinningPipeline } from 'lightusd/USDSceneSkinningPipeline.js';
import { buildNodeIndexMap } from 'lightusd/USDAnimationConverter.js';

/** Apply USD skinning and optionally extract animation clips for a built scene. */
export function setupUSDSceneAnimation(usd, threeNode, {
  characterGroup = threeNode,
  helperScene = characterGroup,
  logger = console,
  showMesh = true,
  showSkeleton = false,
  useAuthoredRestPose = false,
  useWASMBoneTexture = false,
  textureLoadingManager = null,
  enableAnimation = true,
  timeCodesPerSecond = null,
  nodeIndexMap: suppliedNodeIndexMap = null,
} = {}) {
  const metadata = getUSDSceneMetadata(usd);
  const skinningData = extractSkinnedMeshData(usd, { logger, verbose: false });
  const skeletonData = buildSkeletonDataFromUSD(usd, {
    logger,
    hasSkinnedMeshData: skinningData.hasSkinnedMeshData,
    useAuthoredRestPose,
  });
  const nodeIndexMap = suppliedNodeIndexMap || buildNodeIndexMap(threeNode);
  const skinningResult = applyUSDSceneSkinningPipeline({
    threeNode,
    characterGroup,
    helperScene,
    skeletonDataArray: skeletonData.skeletonDataArray,
    allSkinnedMeshUSDData: skinningData.allSkinnedMeshUSDData,
    skinnedMeshDataByName: skinningData.skinnedMeshDataByName,
    usdScene: usd,
    showMesh,
    showSkeleton,
    useWASMBoneTexture,
    textureLoadingManager,
    logger,
  });
  let clips = [];
  if (enableAnimation) {
    const animation = extractUSDSceneAnimations(usd, {
      boneMaps: skeletonData.boneMaps,
      nodeIndexMap,
      timeCodesPerSecond: timeCodesPerSecond ?? metadata.timeCodesPerSecond,
      threeRoot: threeNode,
      logger,
      verbose: false,
    });
    clips = [...animation.usdAnimations, ...animation.usdNodeAnimations];
  }
  return { metadata, skinningData, skeletonData, skinningResult, nodeIndexMap, clips };
}
