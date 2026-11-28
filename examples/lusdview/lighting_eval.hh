// SPDX-License-Identifier: Apache-2.0
// Backend-neutral light derivation shared by the legacy and `--core` loaders.
#pragma once

#include <algorithm>
#include <cmath>

#include "gpu_scene.hh"
#include "usdlux_color.hh"

namespace lusdview {

inline float LightShapeArea(const DrawLightCPU& light) {
  constexpr float kPi = 3.14159265358979323846f;
  switch (light.type) {
    case DrawLightCPU::Type::Sphere:
      return 4.0f * kPi * std::max(light.radius, 0.0f) *
             std::max(light.radius, 0.0f);
    case DrawLightCPU::Type::Disk:
      return kPi * std::max(light.radius, 0.0f) *
             std::max(light.radius, 0.0f);
    case DrawLightCPU::Type::Rect:
    case DrawLightCPU::Type::Portal:
      return std::max(light.width, 0.0f) * std::max(light.height, 0.0f);
    case DrawLightCPU::Type::Cylinder:
      return 2.0f * kPi * std::max(light.radius, 0.0f) *
             std::max(light.length, 0.0f);
    default:
      return 0.0f;
  }
}

inline void ApplyDerivedLightParams(DrawLightCPU* light) {
  if (!light) return;
  const auto temperature = light->enableColorTemperature
      ? UsdLuxBlackbodyRgb(light->colorTemperature)
      : std::array<float, 3>{1.0f, 1.0f, 1.0f};
  light->effectiveIntensity =
      light->intensity * std::pow(2.0f, light->exposure);
  for (int c = 0; c < 3; ++c) {
    light->effectiveColor[c] = light->color[c] * temperature[c] *
                               light->effectiveIntensity;
  }
  light->area = std::max(0.0f, LightShapeArea(*light));
  light->invArea = light->area > 0.0f ? 1.0f / light->area : 0.0f;
  for (int c = 0; c < 3; ++c) {
    light->normalizedColor[c] = light->effectiveColor[c] *
        (light->normalize && light->invArea > 0.0f ? light->invArea : 1.0f);
  }
  light->hasShaping = light->shapingConeAngle < 90.0f ||
                      !light->shapingIesFile.empty() ||
                      light->shapingFocus != 0.0f ||
                      light->shapingFocusTint[0] != 0.0f ||
                      light->shapingFocusTint[1] != 0.0f ||
                      light->shapingFocusTint[2] != 0.0f;
}

}  // namespace lusdview
