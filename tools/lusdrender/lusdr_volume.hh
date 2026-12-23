// SPDX-License-Identifier: Apache-2.0
//
// UsdVol volumes on sparse brick trees for the volume path tracer
// (--volume-render path): LightRT's light_volume.h kernel, shared by the CPU
// renderer and the CUDA path tracer, and its .vdb and MaterialX loader.
// Level sets stay with the dense/sparse surface marcher.
#pragma once

#include <cstddef>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "external/lightrt/mtlxrender/light_volume.h"
#include "external/lightrt/mtlxrender/vdb_volume.h"
#include "lusdr_context.hh"

namespace lusdr {

struct TracedVolumes {
  VdbVolumes volumes{};
  LvLanes lanes[LV_MAX]{};             // what R, G and B see of each volume
  std::set<std::string> prims;         // the Volume prims in `volumes`
  int max_events = 64;                 // scattering events per path

  TracedVolumes() = default;
  TracedVolumes(const TracedVolumes&) = delete;
  TracedVolumes& operator=(const TracedVolumes&) = delete;
#ifndef LUSDR_NO_VOLUME_PATH
  ~TracedVolumes() { vdb_volumes_free(&volumes); }
#endif
};

// Loads the stage's visible fog volumes. `*out` stays empty when there are
// none. False after a message when one cannot be traced as authored.
bool LoadTracedVolumes(const lightusd::Stage& stage, double time, const std::string& base_dir,
                       const Options& opt, std::shared_ptr<const TracedVolumes>* out);

// The kernel's text for NVRTC.
const char* LightVolumeKernelSource();

void ExpandBoundsByTracedVolumes(const TracedVolumes& volumes, Bounds* bounds);

// The MaterialX document of a UsdShade volume shader network: the shader (or
// its nodes) keep their names; "" with *err when a node has no definition.
std::string VolumeNetworkToMaterialX(const lightusd::Stage& stage, const lightusd::UsdPrim& shader,
                                     double time, std::string* err);

}  // namespace lusdr
