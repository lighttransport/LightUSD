// SPDX-License-Identifier: Apache-2.0
// libFuzzer harness for the usdFBX reader (parser, scene model, geometry,
// deformers, animation stacks and layers, cameras, lights) and its USD
// authoring (instances, take variants, materials). Build with
// -fsanitize=fuzzer,address and seed it with tests/fbx/*.fbx and
// tests/obj-skel/*.fbx.
#include <cstddef>
#include <cstdint>
#include <string>

#include "reader/fbx-reader.hh"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  lightusd::FBXScene scene;
  std::string warn, err;
  lightusd::ReadFBXScene(data, size, "", true, &scene, &warn, &err, 200, 64u << 20, 64, true);
  lightusd::tydra::import_asset::Options options;
  options.max_memory = 64u << 20;
  options.max_input = 64u << 20;
  lightusd::LoadFBXLayerFromMemory("", data, size, options, &warn, &err);
  return 0;
}
