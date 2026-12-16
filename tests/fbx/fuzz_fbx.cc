// SPDX-License-Identifier: Apache-2.0
// libFuzzer harness for the usdFBX reader (parser, scene model, geometry,
// deformers, animation sampling). Build with -fsanitize=fuzzer,address and
// seed it with tests/fbx/*.fbx and tests/obj-skel/*.fbx.
#include <cstddef>
#include <cstdint>
#include <string>

#include "reader/fbx-reader.hh"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  lightusd::FBXScene scene;
  std::string warn, err;
  lightusd::ReadFBXScene(data, size, "", true, &scene, &warn, &err, 200, 64u << 20, 64);
  return 0;
}
