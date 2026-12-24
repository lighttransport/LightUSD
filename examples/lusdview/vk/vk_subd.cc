// SPDX-License-Identifier: Apache-2.0
// lusdview --subd-direct on the Vulkan ray-query path: per-mesh limit-surface
// patches (DrawSubdCPU) traced through a procedural-AABB BLAS, one AABB per
// patch sub-rectangle. The word buffer (MeshDesc.subdAddr) and the boxes come
// from BuildSubdWords (subd_words.hh, which documents the layout);
// raytrace.comp crops the patch to the rectangle on the fly
// (src/external/lightrt/vk/shaders/subd_kernel.glsl) and reports the hit as a
// hit on the cage triangle holding the hit's face parameter.

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "log.hh"
#include "rt_scene_build.hh"
#include "subd_words.hh"
#include "vk_renderer.hh"

namespace lusdview {

bool VulkanRenderer::createSubdBuffers(VkMeshGPU& m, const DrawSubdCPU& sd) {
  destroySubdBuffers(m);
  const size_t npatch = sd.patches.size();
  const size_t ntri = m.indexCount / 3;
  SubdWordsBuild sw;
  std::string why;
  if (!BuildSubdWords(sd, ntri, &sw, &why)) {
    LOGW("vk: --subd-direct: %s; tracing the control cage", why.c_str());
    return false;
  }
  const std::vector<uint32_t>& w = sw.words;
  const std::vector<float>& aabbs = sw.aabbs;
  if (!createHostBuffer(w.size() * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, w.data(),
                        &m.subdBuf, &m.subdMem, /*deviceAddress=*/true) ||
      !createHostBuffer(aabbs.size() * 4,
                        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                        aabbs.data(), &m.subdAabbBuf, &m.subdAabbMem,
                        /*deviceAddress=*/true)) {
    destroySubdBuffers(m);
    LOGW("vk: --subd-direct: buffer allocation failed; tracing the control cage");
    return false;
  }
  m.subdAddr = bufferDeviceAddress(m.subdBuf);
  m.subdAabbAddr = bufferDeviceAddress(m.subdAabbBuf);
  m.subdLeafCount = sw.boxCount;
  m.subdPatchCount = static_cast<uint32_t>(npatch);
  LOGI("vk: --subd-direct: %zu patches, %u boxes, %.1f KiB", npatch,
       m.subdLeafCount, double(w.size() * 4 + aabbs.size() * 4) / 1024.0);
  return true;
}

// --ribbon-curves: the same word-buffer + AABB layout (BuildRibbonWords).
bool VulkanRenderer::createRibbonBuffers(VkMeshGPU& m, const DrawRibbonCPU& rb) {
  destroySubdBuffers(m);
  SubdWordsBuild sw;
  std::string why;
  if (!BuildRibbonWords(rb, m.indexCount / 3, &sw, &why)) {
    LOGW("vk: --ribbon-curves: %s", why.c_str());
    return false;
  }
  if (!createHostBuffer(sw.words.size() * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                        sw.words.data(), &m.subdBuf, &m.subdMem, /*deviceAddress=*/true) ||
      !createHostBuffer(sw.aabbs.size() * 4,
                        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                        sw.aabbs.data(), &m.subdAabbBuf, &m.subdAabbMem,
                        /*deviceAddress=*/true)) {
    destroySubdBuffers(m);
    LOGW("vk: --ribbon-curves: buffer allocation failed");
    return false;
  }
  m.subdAddr = bufferDeviceAddress(m.subdBuf);
  m.subdAabbAddr = bufferDeviceAddress(m.subdAabbBuf);
  m.subdLeafCount = sw.boxCount;
  return true;
}

// One RT-only proxy mesh per curve prim with control data (built from the
// local-space control points and world matrix, so before BakeCurveWorld).
void VulkanRenderer::appendRibbonProxy(const DrawCurvesCPU& curves) {
  DrawScene one;
  one.curves.push_back(curves);
  std::vector<DrawMeshCPU> proxies = BuildRibbonProxyMeshes(one);
  for (DrawMeshCPU& p : proxies) {
    const size_t before = meshes_.size();
    appendMesh(p);  // uploads into meshes_.back()
    if (meshes_.size() != before + 1) continue;
    VkMeshGPU gm = meshes_.back();
    meshes_.pop_back();
    if (gm.indexCount < 3 || !createRibbonBuffers(gm, p.ribbon)) {
      destroyMeshResources(gm);
      continue;
    }
    LOGI("vk: --ribbon-curves: '%s' %zu %ssegments", curves.absPath.c_str(),
         p.ribbon.segments(), p.ribbon.oriented ? "oriented " : "");
    ribbonMeshes_.push_back(gm);
    tlasDirty_ = true;
  }
}

// Without --ribbon-curves the RT path still needs the curves: the raster
// carrier overlay is not drawn into ray-traced frames. Same triangle tubes as
// the HIP path (BuildNonMeshRtProxyMeshes, full quality, world space).
bool VulkanRenderer::appendCurveTubeProxy(const DrawCurvesCPU& curves) {
  DrawScene one;
  one.curves.push_back(curves);
  std::vector<DrawMeshCPU> proxies = BuildNonMeshRtProxyMeshes(one);
  bool any = false;
  for (DrawMeshCPU& p : proxies) {
    const size_t before = meshes_.size();
    appendMesh(p);  // uploads into meshes_.back()
    if (meshes_.size() != before + 1) continue;
    VkMeshGPU gm = meshes_.back();
    meshes_.pop_back();
    if (gm.indexCount < 3) {
      destroyMeshResources(gm);
      continue;
    }
    ribbonMeshes_.push_back(gm);
    tlasDirty_ = true;
    any = true;
  }
  return any;
}

void VulkanRenderer::destroySubdBuffers(VkMeshGPU& m) {
  if (m.subdBuf) vkDestroyBuffer(device_, m.subdBuf, nullptr);
  if (m.subdMem) vkFreeMemory(device_, m.subdMem, nullptr);
  if (m.subdAabbBuf) vkDestroyBuffer(device_, m.subdAabbBuf, nullptr);
  if (m.subdAabbMem) vkFreeMemory(device_, m.subdAabbMem, nullptr);
  m.subdBuf = VK_NULL_HANDLE;
  m.subdMem = VK_NULL_HANDLE;
  m.subdAabbBuf = VK_NULL_HANDLE;
  m.subdAabbMem = VK_NULL_HANDLE;
  m.subdAddr = 0;
  m.subdAabbAddr = 0;
  m.subdLeafCount = 0;
  m.subdPatchCount = 0;
}

// Same as buildBlas, with one procedural AABB per patch-BVH leaf. Never
// opaque: the shader must see every candidate to run the patch test.
void VulkanRenderer::buildSubdBlas(VkMeshGPU& m) {
  if (m.blas != VK_NULL_HANDLE || m.subdLeafCount == 0 || !pfnCreateAS_) return;
  VkAccelerationStructureGeometryKHR geom{};
  geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
  geom.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
  geom.flags = 0;
  auto& ab = geom.geometry.aabbs;
  ab.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
  ab.data.deviceAddress = m.subdAabbAddr;
  ab.stride = sizeof(VkAabbPositionsKHR);
  const uint32_t primCount = m.subdLeafCount;

  VkAccelerationStructureBuildGeometryInfoKHR bgi{};
  bgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
  bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
  bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
  bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
  bgi.geometryCount = 1;
  bgi.pGeometries = &geom;

  VkAccelerationStructureBuildSizesInfoKHR sizes{};
  sizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
  pfnGetASBuildSizes_(device_, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bgi,
                      &primCount, &sizes);
  if (!createDeviceBuffer(sizes.accelerationStructureSize,
                          VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
                          &m.blasBuf, &m.blasMem)) {
    return;
  }
  VkAccelerationStructureCreateInfoKHR aci{};
  aci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
  aci.buffer = m.blasBuf;
  aci.size = sizes.accelerationStructureSize;
  aci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
  if (pfnCreateAS_(device_, &aci, nullptr, &m.blas) != VK_SUCCESS) return;

  VkBuffer scratch = VK_NULL_HANDLE;
  VkDeviceMemory scratchMem = VK_NULL_HANDLE;
  if (!createDeviceBuffer(sizes.buildScratchSize + scratchAlign_,
                          VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &scratch, &scratchMem)) {
    return;
  }
  VkDeviceAddress sa = bufferDeviceAddress(scratch);
  sa = (sa + scratchAlign_ - 1) & ~(static_cast<VkDeviceAddress>(scratchAlign_) - 1);
  bgi.dstAccelerationStructure = m.blas;
  bgi.scratchData.deviceAddress = sa;
  VkAccelerationStructureBuildRangeInfoKHR range{};
  range.primitiveCount = primCount;
  const VkAccelerationStructureBuildRangeInfoKHR* pRange = &range;

  VkCommandBuffer cb = beginOneShot();
  pfnCmdBuildAS_(cb, 1, &bgi, &pRange);
  VkMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
  barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
  barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                       VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       0, 1, &barrier, 0, nullptr, 0, nullptr);
  endOneShot(cb);
  vkDestroyBuffer(device_, scratch, nullptr);
  vkFreeMemory(device_, scratchMem, nullptr);

  VkAccelerationStructureDeviceAddressInfoKHR dai{};
  dai.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
  dai.accelerationStructure = m.blas;
  m.blasAddr = pfnGetASDeviceAddress_(device_, &dai);
  blasBytes_ += sizes.accelerationStructureSize;
  blasBytesUncompacted_ += sizes.accelerationStructureSize;
}

}  // namespace lusdview
