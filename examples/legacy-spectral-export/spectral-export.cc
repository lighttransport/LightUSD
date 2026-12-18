// SPDX-License-Identifier: Apache-2.0
// Stage -> Tydra RenderScene -> one `.spdtex` file per material that carries spectral reflectance.
//
// `.spdtex` (little endian): "SPDT", int32 version = 1, int32 width, int32 height, then
// width * height * 8 float32 cosine coefficients (the layout of SpectralTexture::coefficients).
// A material with only `wavelength:reflectance` samples is written as a 1 x 1 texture. The LightRT
// tool examples/mtlxrender/spectral_checker reads these files.
//
// usage: lusd-spectral-export <stage.usd[a|c|z]> <output prefix>   (writes <prefix><N>.spdtex and
//        <prefix>light.txt for the first light with a spectral preset)
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "lightusd.hh"
#include "tydra/render-data.hh"

extern "C" {
#include "../../src/spectral/lte_spectral.h"
}

namespace {
bool WriteSpdtex(const std::string &path, int32_t w, int32_t h, const std::vector<float> &c) {
  FILE *f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  const int32_t hdr[3] = {1, w, h};
  bool ok = std::fwrite("SPDT", 1, 4, f) == 4 && std::fwrite(hdr, sizeof hdr[0], 3, f) == 3 &&
            std::fwrite(c.data(), sizeof(float), c.size(), f) == c.size();
  return std::fclose(f) == 0 && ok;
}
}  // namespace

int main(int argc, char **argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s <stage> <output prefix>\n", argv[0]);
    return 2;
  }
  lightusd::legacy::Stage stage;
  std::string warn, err;
  if (!lightusd::legacy::LoadUSDFromFile(argv[1], &stage, &warn, &err)) {
    std::fprintf(stderr, "load failed: %s\n", err.c_str());
    return 1;
  }
  lightusd::legacy::tydra::RenderSceneConverterEnv env(stage);
  lightusd::legacy::tydra::RenderScene scene;
  lightusd::legacy::tydra::RenderSceneConverter converter;
  if (!converter.ConvertToRenderScene(env, &scene)) {
    std::fprintf(stderr, "convert failed: %s\n", converter.GetError().c_str());
    return 1;
  }
  int written = 0;
  for (size_t i = 0; i < scene.materials.size(); ++i) {
    const auto &m = scene.materials[i];
    if (!m.surfaceShader.has_value()) continue;
    const auto &sh = m.surfaceShader.value();
    int32_t w = 0, h = 0;
    std::vector<float> coeffs;
    if (sh.spd_reflectance_texture.has_value() && sh.spd_reflectance_texture->has_data()) {
      w = sh.spd_reflectance_texture->width;
      h = sh.spd_reflectance_texture->height;
      coeffs = sh.spd_reflectance_texture->coefficients;
    } else if (sh.spd_reflectance.has_value() && sh.spd_reflectance->has_data()) {
      std::vector<float> pairs;
      for (const auto &s : sh.spd_reflectance->samples) {
        pairs.push_back(sh.spd_reflectance->to_nanometers(s[0]));
        pairs.push_back(s[1]);
      }
      coeffs.resize(8);
      lte_spectrum8_from_sampled(reinterpret_cast<const float(*)[2]>(pairs.data()),
                                 static_cast<int>(sh.spd_reflectance->samples.size()),
                                 LTE_INTERP_LINEAR, coeffs.data());
      w = h = 1;
    } else {
      continue;
    }
    const std::string path = std::string(argv[2]) + std::to_string(written) + ".spdtex";
    if (!WriteSpdtex(path, w, h, coeffs)) {
      std::fprintf(stderr, "cannot write %s\n", path.c_str());
      return 1;
    }
    std::printf("%s: material %zu (%s) %d x %d\n", path.c_str(), i, m.name.c_str(), w, h);
    ++written;
  }
  // The first light with a spectral emission preset: <prefix>light.txt holds the argument that
  // spectral_checker --light takes ("D65", "F11", "blackbody:3200", ...).
  for (const auto &l : scene.lights) {
    if (!l.spd_emission.has_value()) continue;
    using lightusd::legacy::tydra::IlluminantPreset;
    const auto &e = *l.spd_emission;
    std::string spec;
    switch (e.preset) {
      case IlluminantPreset::A: spec = "A"; break;
      case IlluminantPreset::D50: spec = "D50"; break;
      case IlluminantPreset::D65: spec = "D65"; break;
      case IlluminantPreset::E: spec = "E"; break;
      case IlluminantPreset::F1: spec = "F1"; break;
      case IlluminantPreset::F2: spec = "F2"; break;
      case IlluminantPreset::F7: spec = "F7"; break;
      case IlluminantPreset::F11: spec = "F11"; break;
      case IlluminantPreset::Blackbody: spec = "blackbody:" + std::to_string(static_cast<int>(e.color_temperature + 0.5f)); break;
      default: break;
    }
    if (spec.empty()) continue;
    const std::string path = std::string(argv[2]) + "light.txt";
    FILE *f = std::fopen(path.c_str(), "w");
    if (!f) { std::fprintf(stderr, "cannot write %s\n", path.c_str()); return 1; }
    std::fprintf(f, "%s\n", spec.c_str());
    std::fclose(f);
    std::printf("%s: light %s -> %s\n", path.c_str(), l.name.c_str(), spec.c_str());
    break;
  }
  if (!written) std::fprintf(stderr, "no material with spectral reflectance\n");
  return written ? 0 : 1;
}
