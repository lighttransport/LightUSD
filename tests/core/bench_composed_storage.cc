// SPDX-License-Identifier: Apache-2.0
#include "load-usd.hh"
#include "pcp/prim-index.hh"
#include <chrono>
#include <cstdio>
#include <string>
#ifdef __EMSCRIPTEN__
#include <emscripten/heap.h>
#endif

int main(int argc, char** argv) {
  if (argc < 2 || argc > 4 ||
      (argc > 2 && std::string(argv[2]) != "serial" &&
       std::string(argv[2]) != "auto")) {
    std::fprintf(stderr, "usage: bench_composed_storage input.usd [serial|auto] [flattened.usda]\n");
    return 2;
  }
  lightusd::Stage stage;
  std::string warn, err;
  using Clock = std::chrono::steady_clock;
  lightusd::pcp::CompositionOptions options;
  options.num_threads = 1;
  options.load_payloads = true;
  const bool serial = argc > 2 && std::string(argv[2]) == "serial";
  lightusd::LoadUSDOptions load;
#ifdef __EMSCRIPTEN__
  // The Node benchmark mounts a local dataset through NODERAWFS. The
  // browser resolver normally expects its host to supply asset identifiers.
  using Resolver = lightusd::AssetResolver;
  Resolver resolver;
  resolver.SetCustomResolver([](const std::string& asset, const std::string& anchor) {
    if (anchor.empty() || Resolver::IsAbsolutePath(asset)) return asset;
    return Resolver::JoinPath(Resolver::GetDirectory(anchor), asset);
  });
  load.resolver = &resolver;
#endif
  const auto start = Clock::now();
  if (!lightusd::LoadUSDComposed(argv[1], &stage, load, &warn, &err,
                                 serial ? &options : nullptr)) {
    std::fprintf(stderr, "%s\n", err.c_str());
    return 1;
  }
  const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  const auto stats = stage.GetStats();
  std::printf("prims=%zu properties=%zu stage_bytes=%zu ms=%.3f warning_bytes=%zu\n",
              stats.prim_count, stats.total_properties, stage.GetMemoryUsage(), ms, warn.size());
#ifdef __EMSCRIPTEN__
  std::printf("linear_bytes=%zu\n", emscripten_get_heap_size());
#endif
  if (!warn.empty()) std::fprintf(stderr, "%.500s\n", warn.c_str());
  if (argc == 4 && !lightusd::WriteUSDA(stage, argv[3], &err)) {
    std::fprintf(stderr, "%s\n", err.c_str());
    return 1;
  }
  return 0;
}
