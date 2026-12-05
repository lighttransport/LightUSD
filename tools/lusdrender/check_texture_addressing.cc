// SPDX-License-Identifier: Apache-2.0
// Focused CPU bilinear edge-addressing regression.
#include "lusdr_types.hh"

#include <cmath>
#include <cstdio>

int main() {
  using lusdr::Texture;
  using lusdr::WrapMode;
  // One row: red on the left and blue on the right.
  const uint8_t pixels[] = {255, 0, 0, 0, 0, 255};
  const auto check = [&](WrapMode mode, float u, float red, float blue, float alpha) {
    bool valid = true;
    const float wu = Texture::ApplyWrap(u, mode, &valid);
    if (!valid) return false;
    const auto rgb = Texture::bilinear_level_data(pixels, 2, 1, 3, wu, 0.5f,
                                                   mode, WrapMode::Clamp);
    const float a = Texture::bilinear_channel_data(pixels, 2, 1, 3, wu, 0.5f, 3,
                                                    mode, WrapMode::Clamp);
    return std::fabs(rgb.x - red) < 1e-6f && std::fabs(rgb.z - blue) < 1e-6f &&
           std::fabs(a - alpha) < 1e-6f;
  };
  if (!check(WrapMode::Repeat, 0.0f, 0.5f, 0.5f, 1.0f) ||
      !check(WrapMode::Clamp, 0.0f, 1.0f, 0.0f, 1.0f) ||
      !check(WrapMode::Mirror, 0.0f, 1.0f, 0.0f, 1.0f) ||
      !check(WrapMode::Black, 0.0f, 0.5f, 0.0f, 0.5f) ||
      !check(WrapMode::Black, -0.125f, 0.25f, 0.0f, 0.25f) ||
      !check(WrapMode::Black, -2.0f, 0.0f, 0.0f, 0.0f)) {
    std::fprintf(stderr, "texture edge addressing failed\n");
    return 1;
  }
  Texture gray_alpha;
  gray_alpha.width = 1; gray_alpha.height = 1; gray_alpha.channels = 2;
  gray_alpha.pixels = {64, 128};
  gray_alpha.srgb = false;
  const auto gray = gray_alpha.sample(0.5f, 0.5f);
  const float gray_value = 64.0f / 255.0f;
  if (std::fabs(gray.x - gray_value) > 1e-6f ||
      std::fabs(gray.y - gray_value) > 1e-6f ||
      std::fabs(gray.z - gray_value) > 1e-6f ||
      std::fabs(gray_alpha.sample_channel(0.5f, 0.5f, 0.0f, 1) - gray_value) > 1e-6f ||
      std::fabs(gray_alpha.sample_channel(0.5f, 0.5f, 0.0f, 3) - 128.0f / 255.0f) > 1e-6f) {
    std::fprintf(stderr, "grayscale-alpha channel mapping failed\n");
    return 1;
  }
  // Filtering a black/white sRGB texture halfway between its texels must
  // produce linear 0.5, not sRGB-decode(0.5) ~= 0.214. Alpha stays linear.
  Texture texture;
  texture.width = 2; texture.height = 1; texture.channels = 4;
  texture.pixels = {0, 0, 0, 0, 255, 255, 255, 255};
  texture.wrap_s = WrapMode::Clamp;
  texture.wrap_t = WrapMode::Clamp;
  texture.srgb = true;
  texture.build_mips();
  const auto approx = [](float a, float b) { return std::fabs(a - b) < 0.003f; };
  if (!approx(texture.sample(0.5f, 0.5f).x, 0.5f) ||
      !approx(texture.sample(0.5f, 0.5f, 0.5f).x, 0.5f) ||
      !approx(texture.sample_channel(0.5f, 0.5f, 0.0f, 0), 0.5f) ||
      !approx(texture.sample_channel(0.5f, 0.5f, 0.0f, 3), 0.5f)) {
    std::fprintf(stderr, "sRGB texture filtering failed\n");
    return 1;
  }
  Texture managed;
  managed.width = 2; managed.height = 1; managed.channels = 4;
  managed.pixels = {0, 0, 0, 0, 255, 255, 255, 255};
  managed.srgb = false;
  lightusd::color::ColorSpaceDesc ap1, rec709;
  if (!lightusd::color::GetBuiltinColorSpace("g22_ap1_scene", &ap1) ||
      !lightusd::color::GetBuiltinColorSpace("lin_rec709_scene", &rec709) ||
      !lightusd::color::BuildColorTransform(ap1, rec709, &managed.color_transform)) {
    std::fprintf(stderr, "color transform setup failed\n");
    return 1;
  }
  managed.build_mips();
  const auto full = managed.sample(0.5f, 0.5f, 0.0f);
  const auto mip = managed.sample(0.5f, 0.5f, 1.0f);
  if (std::fabs(mip.x - full.x) > 0.008f ||
      std::fabs(mip.y - full.y) > 0.008f ||
      std::fabs(mip.z - full.z) > 0.008f ||
      !approx(managed.sample_channel(0.5f, 0.5f, 1.0f, 3), 128.0f / 255.0f)) {
    std::fprintf(stderr, "wide-gamut mip filtering failed\n");
    return 1;
  }
  managed.pixels = {255, 0, 0, 255, 0, 255, 0, 255};
  managed.build_mips();
  const auto mixed_full = managed.sample(0.5f, 0.5f, 0.0f);
  const auto mixed_mip = managed.sample(0.5f, 0.5f, 1.0f);
  if (std::fabs(mixed_mip.x - mixed_full.x) > 0.012f ||
      std::fabs(mixed_mip.y - mixed_full.y) > 0.012f ||
      std::fabs(mixed_mip.z - mixed_full.z) > 0.012f) {
    std::fprintf(stderr, "wide-gamut colored mip filtering failed\n");
    return 1;
  }
  lightusd::color::ColorSpaceDesc source, destination;
  if (!lightusd::color::GetBuiltinColorSpace("srgb_rec709_scene", &source) ||
      !lightusd::color::GetBuiltinColorSpace("lin_rec709_scene", &destination) ||
      !lightusd::color::BuildColorTransform(source, destination, &texture.color_transform) ||
      texture.color_transform.bypass || !approx(texture.sample(0.5f, 0.5f).x, 0.5f)) {
    std::fprintf(stderr, "authored color-transform filtering failed\n");
    return 1;
  }
  texture.wrap_s = WrapMode::Black;
  if (!approx(texture.sample(0.0f, 0.5f).x, 0.0f) ||
      !approx(texture.sample(1.0f, 0.5f).x, 0.5f)) {
    std::fprintf(stderr, "sRGB black-border filtering failed\n");
    return 1;
  }
  Texture::UdimTile tile;
  tile.width = texture.width; tile.height = texture.height; tile.channels = texture.channels;
  tile.pixels = texture.pixels; tile.mips = texture.mips;
  texture.udim_tiles.push_back(tile);
  texture.is_udim = true;
  texture.wrap_s = WrapMode::Clamp;
  if (!approx(texture.sample(0.5f, 0.5f).x, 0.5f) ||
      !approx(texture.sample(0.5f, 0.5f, 0.5f).x, 0.5f)) {
    std::fprintf(stderr, "UDIM sRGB texture filtering failed\n");
    return 1;
  }
  std::puts("PASS: CPU texture edge addressing");
  return 0;
}
