// SPDX-License-Identifier: Apache-2.0
// Phase 0 golden-capture tool: load USD -> RenderScene -> canonical JSON.
#include <fstream>
#include <iostream>
#include <string>

#include "load-usd.hh"
#include "tydra/render-converter.hh"
#include "tydra/render-scene-dump.hh"

int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "usage: golden_capture <usd-file>\n";
    return 2;
  }
  lightusd::Stage stage;
  std::string warn, err;
  if (!lightusd::LoadUSDComposed(argv[1], &stage, &warn, &err)) {
    std::cerr << "load failed: " << err << "\nwarn: " << warn << "\n";
    return 1;
  }
  lightusd::tydra::RenderSceneConverter converter;
  lightusd::tydra::ConvertResult result = converter.Convert(stage);
  if (!result.success) {
    std::cerr << "convert failed: " << result.error << "\n";
    return 1;
  }
  std::cout << lightusd::tydra::DumpRenderScene(result.scene) << "\n";
  return 0;
}
