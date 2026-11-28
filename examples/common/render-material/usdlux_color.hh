// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace lusdview {

inline std::array<float, 3> UsdLuxBlackbodyRgb(float kelvin) {
  if (!std::isfinite(kelvin)) return {1.0f, 1.0f, 1.0f};
  const auto linearRgb = [](float temperature) {
    const float t = std::clamp(temperature, 1000.0f, 10000.0f) / 100.0f;
    const float red = t <= 66.0f ? 1.0f
        : 329.698727446f * std::pow(t - 60.0f, -0.1332047592f) / 255.0f;
    const float green = t <= 66.0f
        ? (99.4708025861f * std::log(t) - 161.1195681661f) / 255.0f
        : 288.1221695283f * std::pow(t - 60.0f, -0.0755148492f) / 255.0f;
    float blue = 1.0f;
    if (t <= 19.0f) blue = 0.0f;
    else if (t < 66.0f)
      blue = (138.5177312231f * std::log(t - 10.0f) - 305.0447927307f) / 255.0f;

    // The blackbody approximation produces display RGB. Light color is linear.
    std::array<float, 3> rgb{red, green, blue};
    for (float& value : rgb) {
      value = std::clamp(value, 0.0f, 1.0f);
      value = value <= 0.04045f ? value / 12.92f
                                : std::pow((value + 0.055f) / 1.055f, 2.4f);
    }
    return rgb;
  };
  auto rgb = linearRgb(kelvin);
  static const auto white = linearRgb(6500.0f);
  for (std::size_t channel = 0; channel < rgb.size(); ++channel)
    rgb[channel] /= white[channel];
  const float luminance = 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
  for (float& value : rgb) value /= luminance;
  return rgb;
}

}  // namespace lusdview
