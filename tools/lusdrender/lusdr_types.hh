// SPDX-License-Identifier: Apache-2.0
// lusdrender — shared scene/render data types (textures, lights/IBL, camera,
// options, direct-primitive + BVH/instance records, volumes, mesh/curve jobs).
// Includes lusdr_math.hh; the RenderContext aggregator lives in lusdr_context.hh.
#pragma once

#include "cpu/ptex-sample.hh"  // lusdview::CpuPtexSampler (lazy Ptex source)
#include "core/host-services.hh"
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "lusdr_math.hh"
#include "lightrt_c_gsplat.h"
#include "tydra/gsplat-tracer.hh"
#include "core/color-transform.hh"
#include "lusdr_value.hh"
#include "image-types.hh"
#include <iostream>
#include "tydra/render-data.hh"
#include "prim/path.hh"
#include "schema/geom-mesh.hh"
#include "reader/usdz-reader.hh"
#include "stage/stage.hh"
#include "lightusd-core.hh"
#include "types/value.hh"
#include "../../src/tydra/scene-access.hh"
#include "tydra/texture-cache.hh"
extern "C" {
#include "lightrt_c_tri.h"
}

namespace lusdview {
class MaterialXSurfaceRuntime;
}

namespace lusdr {

using lusdr::value::color3f;
using lusdr::value::float3;
using lusdr::value::matrix4d;

enum class WrapMode { Repeat, Clamp, Mirror, Black };

// Compact per-triangle Ptex reference for fan-triangulated quads: 4 bytes encode
// which authored face a triangle came from and which of its two fan triangles it
// is, so both the GPU shader and the CPU shader can rebuild the face-local (u,v)
// of its corners. bits 31..2 = face id, bit 1 = winding swapped (left-handed
// mesh), bit 0 = fan triangle (0: corners 0,1,2; 1: corners 0,2,3).
// 0xFFFFFFFF marks a triangle without Ptex data (non-quad face).
constexpr uint32_t kPtexTriInvalid = 0xFFFFFFFFu;
inline uint32_t MakePtexTriRef(uint32_t face, int fan_triangle, bool swapped) {
  return face >= (1u << 30) ? kPtexTriInvalid
                            : (face << 2) | (swapped ? 2u : 0u) |
                                  uint32_t(fan_triangle & 1);
}
inline uint32_t PtexTriFace(uint32_t ref) { return ref >> 2; }
// Intrinsic (u,v) of a quad's corner ordinal 0..3, as lusdview assigns them
// ((0,1),(1,1),(1,0),(0,0)); sampling then flips v to address top-first rows.
inline void PtexCornerUv(uint32_t ordinal, float *u, float *v) {
  static const float kU[4] = {0, 1, 1, 0}, kV[4] = {1, 1, 0, 0};
  *u = kU[ordinal & 3u];
  *v = kV[ordinal & 3u];
}
// Face-local (u,v) at barycentric (b1, b2) of the triangle (weights of vertices
// 1 and 2; vertex 0 gets 1-b1-b2).
inline void PtexTriUv(uint32_t ref, float b1, float b2, float *u, float *v) {
  const uint32_t k = (ref & 1u) + 1u;
  uint32_t i1 = k, i2 = k + 1u;
  if (ref & 2u) { const uint32_t t = i1; i1 = i2; i2 = t; }
  float u0, v0, u1, v1, u2, v2;
  PtexCornerUv(0, &u0, &v0);
  PtexCornerUv(i1, &u1, &v1);
  PtexCornerUv(i2, &u2, &v2);
  const float w0 = 1.0f - b1 - b2;
  *u = u0 * w0 + u1 * b1 + u2 * b2;
  *v = v0 * w0 + v1 * b1 + v2 * b2;
}

struct Texture {
  int width{0}, height{0}, channels{0};
  std::string asset_path;
  std::vector<uint8_t> pixels;  // mip 0: width*height*channels, top-left
  // Box-filtered mip chain (levels 1..N); level k halves the previous. Built on
  // load so ray-differential LOD can avoid texture minification aliasing.
  struct Mip {
    int w, h;
    std::vector<uint8_t> data;
  };
  struct UdimTile {
    int udim{1001};
    int width{0}, height{0}, channels{0};
    std::vector<uint8_t> pixels;
    std::vector<Mip> mips;
  };
  std::vector<Mip> mips;
  // Keep decoder budget reservations alive for retained pixels and mips.
  std::vector<std::shared_ptr<lightusd::TextureBudgetLease>>
      budget_leases;
  bool is_udim{false};
  std::vector<UdimTile> udim_tiles;
  WrapMode wrap_s{WrapMode::Repeat};
  WrapMode wrap_t{WrapMode::Repeat};
  bool srgb{true};  // sourceColorSpace: decode sRGB->linear when sampled
  // Ptex texture (.ptx): a lazy source, no pixels. `ptex` owns the container
  // reader and a bounded decoded-page cache; the chunked CPU shader samples it
  // directly (per-face mips, cross-face taps) and the Vulkan descriptor path
  // builds a face atlas from it on demand. `ptex_bytes` keeps memory-opened data
  // alive; `ptex_path` labels diagnostics.
  bool is_ptex{false};
  uint32_t ptex_faces{0};
  uint32_t ptex_max_face_edge{512};
  uint32_t ptex_mip_levels{3};
  std::shared_ptr<lusdview::CpuPtexSampler> ptex;
  std::shared_ptr<std::vector<uint8_t>> ptex_bytes;
  std::string ptex_path;
  // Full authored color transform for color textures. The destination is
  // lusdrender's display-linear Rec.709 shading space. `srgb` remains as the
  // compatibility fallback for legacy textures that do not carry a transform.
  lightusd::color::ColorTransform color_transform;
  // UsdUVTexture inputs:scale / inputs:bias (applied post-sample by the caller,
  // e.g. (2,2,2)/(-1,-1,-1) to unpack a [0,1] normal map to [-1,1]).
  Vec3 scale{1.0f, 1.0f, 1.0f};
  Vec3 bias{0.0f, 0.0f, 0.0f};

  Vec3 apply_value_transform(const Vec3& value) const {
    return {value.x * scale.x + bias.x, value.y * scale.y + bias.y,
            value.z * scale.z + bias.z};
  }

  static float ApplyWrap(float x, WrapMode m, bool* in_bounds) {
    *in_bounds = true;
    if (!std::isfinite(x)) { *in_bounds = false; return 0.0f; }
    switch (m) {
      case WrapMode::Repeat:
        return x - std::floor(x);
      case WrapMode::Clamp:
        return std::min(1.0f, std::max(0.0f, x));
      case WrapMode::Mirror: {
        float t = std::fabs(x);
        int k = int(std::floor(t));
        float f = t - float(k);
        return (k & 1) ? (1.0f - f) : f;
      }
      case WrapMode::Black:
        // Preserve the half-texel border transition for bilinear filtering;
        // limit extreme coordinates before converting them to integer texels.
        return std::min(2.0f, std::max(-1.0f, x));
    }
    return x - std::floor(x);
  }
  static float SrgbToLinear(float c) {
    return c <= 0.04045f ? c / 12.92f
                         : std::pow((c + 0.055f) / 1.055f, 2.4f);
  }

  // Box-filter mip 0 down to 1x1 in linear light for color textures. Alpha
  // and raw data channels remain linear.
  void build_mips() {
    static const std::array<float, 256> srgb_decode = [] {
      std::array<float, 256> table{};
      for (size_t i = 0; i < table.size(); ++i)
        table[i] = SrgbToLinear(float(i) / 255.0f);
      return table;
    }();
    static const std::array<uint8_t, 4097> srgb_encode = [] {
      std::array<uint8_t, 4097> table{};
      for (size_t i = 0; i < table.size(); ++i) {
        const float linear = float(i) / 4096.0f;
        const float encoded = linear <= 0.0031308f ? 12.92f * linear
            : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
        table[i] = uint8_t(std::lround(encoded * 255.0f));
      }
      return table;
    }();
    lightusd::color::ColorTransform inverse;
    // The simple sRGB path below is equivalent and uses lookup tables. Other
    // authored transforms need their transfer function and primaries applied
    // before averaging, then the inverse to store the mip in source space.
    const bool simple_srgb = srgb && color_transform.source.name == "srgb_rec709_scene" &&
                             color_transform.destination.name == "lin_rec709_scene";
    const bool managed = channels >= 1 && !color_transform.bypass && !simple_srgb &&
        lightusd::color::BuildColorTransform(color_transform.destination,
                                             color_transform.source, &inverse);
    const int managed_channels = channels < 3 ? 1 : 3;
    mips.clear();
    int sw = width, sh = height;
    const uint8_t *src = pixels.data();
    while (sw > 1 || sh > 1) {
      int dw = std::max(1, sw / 2), dh = std::max(1, sh / 2);
      Mip m;
      m.w = dw;
      m.h = dh;
      m.data.resize(size_t(dw) * size_t(dh) * size_t(channels));
      for (int y = 0; y < dh; ++y) {
        int y0 = std::min(2 * y, sh - 1), y1 = std::min(2 * y + 1, sh - 1);
        for (int x = 0; x < dw; ++x) {
          int x0 = std::min(2 * x, sw - 1), x1 = std::min(2 * x + 1, sw - 1);
          if (managed) {
            const size_t offsets[4] = {
                (size_t(y0) * sw + x0) * channels,
                (size_t(y0) * sw + x1) * channels,
                (size_t(y1) * sw + x0) * channels,
                (size_t(y1) * sw + x1) * channels};
            float mean[3] = {0.0f, 0.0f, 0.0f};
            for (size_t offset : offsets) {
              float rgb[3] = {float(src[offset]) / 255.0f,
                              float(src[offset + (channels >= 3 ? 1 : 0)]) / 255.0f,
                              float(src[offset + (channels >= 3 ? 2 : 0)]) / 255.0f};
              lightusd::color::TransformRGB(color_transform, rgb);
              for (int c = 0; c < 3; ++c) mean[c] += rgb[c] * 0.25f;
            }
            lightusd::color::TransformRGB(inverse, mean);
            for (int c = 0; c < managed_channels; ++c) {
              const float value = std::isfinite(mean[c]) ? mean[c] : 0.0f;
              m.data[(size_t(y) * dw + x) * channels + c] = uint8_t(
                  std::lround(std::max(0.0f, std::min(1.0f, value)) * 255.0f));
            }
          }
          for (int c = 0; c < channels; ++c) {
            if (managed && c < managed_channels) continue;
            const uint8_t a = src[(size_t(y0) * sw + x0) * channels + c];
            const uint8_t b = src[(size_t(y0) * sw + x1) * channels + c];
            const uint8_t d = src[(size_t(y1) * sw + x0) * channels + c];
            const uint8_t e = src[(size_t(y1) * sw + x1) * channels + c];
            const bool color_channel = srgb && c < 3 && !(channels == 2 && c == 1);
            if (color_channel) {
              const float mean = (srgb_decode[a] + srgb_decode[b] +
                                  srgb_decode[d] + srgb_decode[e]) * 0.25f;
              const size_t index = size_t(std::lround(mean * 4096.0f));
              m.data[(size_t(y) * dw + x) * channels + c] = srgb_encode[index];
            } else {
              m.data[(size_t(y) * dw + x) * channels + c] =
                  uint8_t((int(a) + int(b) + int(d) + int(e) + 2) / 4);
            }
          }
        }
      }
      mips.push_back(std::move(m));
      sw = dw;
      sh = dh;
      src = mips.back().data.data();
    }
  }

  static int UdimFromUv(float u, float v, float *local_u, float *local_v) {
    const int tu = int(std::floor(u));
    const int tv = int(std::floor(v));
    if (local_u) *local_u = u - float(tu);
    if (local_v) *local_v = v - float(tv);
    return 1001 + tu + tv * 10;
  }

  const UdimTile *find_udim_tile(int udim) const {
    for (const UdimTile &tile : udim_tiles) {
      if (tile.udim == udim) return &tile;
    }
    return nullptr;
  }

  static bool AddressTexel(int* index, int size, WrapMode mode) {
    if (mode == WrapMode::Repeat) {
      *index = ((*index % size) + size) % size;
    } else if (mode == WrapMode::Black) {
      if (*index < 0 || *index >= size) return false;
    } else {
      // Mirror coordinates are already folded by ApplyWrap; their edge taps
      // repeat the edge texel, just like clamp-to-edge.
      *index = std::max(0, std::min(size - 1, *index));
    }
    return true;
  }

  static Vec3 bilinear_level_data(const uint8_t *d, int w, int h, int ch,
                                  float wu, float wv, WrapMode ws, WrapMode wt,
                                  bool srgb = false,
                                  const lightusd::color::ColorTransform *color_transform = nullptr) {
    float fu = wu * float(w) - 0.5f, fv = wv * float(h) - 0.5f;
    int x0 = int(std::floor(fu)), y0 = int(std::floor(fv));
    float tx = fu - float(x0), ty = fv - float(y0);
    auto texel = [&](int x, int y) -> Vec3 {
      if (!AddressTexel(&x, w, ws) || !AddressTexel(&y, h, wt))
        return Vec3{0.0f, 0.0f, 0.0f};
      const uint8_t *p = &d[(size_t(y) * w + x) * size_t(ch)];
      const uint8_t r = p[0], g = ch >= 3 ? p[1] : p[0], b = ch >= 3 ? p[2] : p[0];
      if (srgb && (!color_transform || color_transform->bypass)) {
        static const std::array<float, 256> decoded = [] {
          std::array<float, 256> values{};
          for (size_t i = 0; i < values.size(); ++i)
            values[i] = SrgbToLinear(float(i) / 255.0f);
          return values;
        }();
        return Vec3{decoded[r], decoded[g], decoded[b]};
      }
      return ApplyColorTransform(Vec3{float(r) / 255.0f, float(g) / 255.0f,
                                      float(b) / 255.0f}, srgb, color_transform);
    };
    auto lerp = [](const Vec3 &a, const Vec3 &b, float t) {
      return Vec3{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
                  a.z + (b.z - a.z) * t};
    };
    Vec3 c00 = texel(x0, y0), c10 = texel(x0 + 1, y0);
    Vec3 c01 = texel(x0, y0 + 1), c11 = texel(x0 + 1, y0 + 1);
    return lerp(lerp(c00, c10, tx), lerp(c01, c11, tx), ty);
  }

  static float bilinear_channel_data(const uint8_t *d, int w, int h, int ch,
                                     float wu, float wv, int chan,
                                     WrapMode ws, WrapMode wt) {
    if (chan < 0) return 0.0f;
    float fu = wu * float(w) - 0.5f, fv = wv * float(h) - 0.5f;
    int x0 = int(std::floor(fu)), y0 = int(std::floor(fv));
    float tx = fu - float(x0), ty = fv - float(y0);
    auto texel = [&](int x, int y) -> float {
      if (!AddressTexel(&x, w, ws) || !AddressTexel(&y, h, wt)) return 0.0f;
      const uint8_t *p = &d[(size_t(y) * w + x) * size_t(ch)];
      if (chan < 3) return float(p[ch >= 3 ? chan : 0]) / 255.0f;
      if (chan == 3) return ch == 2 || ch == 4 ? float(p[ch - 1]) / 255.0f : 1.0f;
      return 0.0f;
    };
    float c00 = texel(x0, y0), c10 = texel(x0 + 1, y0);
    float c01 = texel(x0, y0 + 1), c11 = texel(x0 + 1, y0 + 1);
    float a = c00 + (c10 - c00) * tx;
    float b = c01 + (c11 - c01) * tx;
    return a + (b - a) * ty;
  }

  static Vec3 ApplyColorTransform(
      Vec3 c, bool srgb,
      const lightusd::color::ColorTransform *color_transform) {
    if (color_transform && !color_transform->bypass) {
      float rgb[3] = {c.x, c.y, c.z};
      lightusd::color::TransformRGB(*color_transform, rgb);
      return Vec3{rgb[0], rgb[1], rgb[2]};
    }
    if (srgb) {
      return Vec3{SrgbToLinear(c.x), SrgbToLinear(c.y), SrgbToLinear(c.z)};
    }
    return c;
  }

  static Vec3 sample_data(const uint8_t *pixels, int width, int height,
                          int channels, const std::vector<Mip> &mips,
                          WrapMode wrap_s, WrapMode wrap_t, bool srgb,
                          const lightusd::color::ColorTransform *color_transform,
                          float u, float v, float lod) {
    if (width <= 0 || height <= 0 || !pixels) return Vec3{0.5f, 0.5f, 0.5f};
    bool su = true, sv = true;
    float wu = ApplyWrap(u, wrap_s, &su);
    float wv = ApplyWrap(1.0f - v, wrap_t, &sv);
    if (!su || !sv) return Vec3{0.0f, 0.0f, 0.0f};
    const float maxlvl = float(mips.size());
    const float L = std::max(0.0f, std::min(lod, maxlvl));
    const int l0 = int(std::floor(L));
    const float f = L - float(l0);
    auto level = [&](int lvl) -> Vec3 {
      if (lvl <= 0 || mips.empty()) {
        return bilinear_level_data(pixels, width, height, channels, wu, wv, wrap_s, wrap_t, srgb, color_transform);
      }
      const Mip &m = mips[std::min(size_t(lvl) - 1, mips.size() - 1)];
      return bilinear_level_data(m.data.data(), m.w, m.h, channels, wu, wv, wrap_s, wrap_t, srgb, color_transform);
    };
    Vec3 c = level(l0);
    if (f > 0.0f && float(l0) < maxlvl) {
      Vec3 c1 = level(l0 + 1);
      c = Vec3{c.x + (c1.x - c.x) * f, c.y + (c1.y - c.y) * f,
               c.z + (c1.z - c.z) * f};
    }
    return c;
  }

  static float sample_channel_data(const uint8_t *pixels, int width, int height,
                                   int channels, const std::vector<Mip> &mips,
                                   WrapMode wrap_s, WrapMode wrap_t, float u,
                                   float v, float lod, int chan) {
    if (width <= 0 || height <= 0 || !pixels) return 0.5f;
    bool su = true, sv = true;
    float wu = ApplyWrap(u, wrap_s, &su);
    float wv = ApplyWrap(1.0f - v, wrap_t, &sv);
    if (!su || !sv) return 0.0f;
    const float maxlvl = float(mips.size());
    const float L = std::max(0.0f, std::min(lod, maxlvl));
    const int l0 = int(std::floor(L));
    const float f = L - float(l0);
    auto level = [&](int lvl) -> float {
      if (lvl <= 0 || mips.empty()) {
        return bilinear_channel_data(pixels, width, height, channels, wu, wv, chan, wrap_s, wrap_t);
      }
      const Mip &m = mips[std::min(size_t(lvl) - 1, mips.size() - 1)];
      return bilinear_channel_data(m.data.data(), m.w, m.h, channels, wu, wv, chan, wrap_s, wrap_t);
    };
    float c = level(l0);
    if (f > 0.0f && float(l0) < maxlvl) {
      c = c + (level(l0 + 1) - c) * f;
    }
    return c;
  }

  // Bilinear lookup in linear shading space at pre-wrapped (wu,wv).
  Vec3 bilinear_level(int lvl, float wu, float wv) const {
    int w, h;
    const uint8_t *d;
    if (lvl <= 0 || mips.empty()) {
      w = width;
      h = height;
      d = pixels.data();
    } else {
      const Mip &m = mips[std::min(size_t(lvl) - 1, mips.size() - 1)];
      w = m.w;
      h = m.h;
      d = m.data.data();
    }
    return bilinear_level_data(d, w, h, channels, wu, wv, wrap_s, wrap_t,
                               srgb, &color_transform);
  }

  // Trilinear sample at mip level `lod` (lod<=0 = full res); wrap + sRGB applied.
  // (USD UV origin is bottom-left, so v is flipped.)
  Vec3 sample(float u, float v, float lod = 0.0f) const {
    if (is_udim) {
      float lu = 0.0f, lv = 0.0f;
      const UdimTile *tile = find_udim_tile(UdimFromUv(u, v, &lu, &lv));
      if (!tile || tile->width <= 0 || tile->height <= 0 || tile->pixels.empty()) {
        return Vec3{0.5f, 0.5f, 0.5f};
      }
      return sample_data(tile->pixels.data(), tile->width, tile->height,
                         tile->channels, tile->mips, wrap_s, wrap_t, srgb,
                         &color_transform, lu, lv, lod);
    }
    if (width <= 0 || height <= 0 || pixels.empty()) {
      return Vec3{0.5f, 0.5f, 0.5f};
    }
    bool su = true, sv = true;
    float wu = ApplyWrap(u, wrap_s, &su);
    float wv = ApplyWrap(1.0f - v, wrap_t, &sv);
    if (!su || !sv) return Vec3{0.0f, 0.0f, 0.0f};  // Non-finite UV.
    const float maxlvl = float(mips.size());
    const float L = std::max(0.0f, std::min(lod, maxlvl));
    const int l0 = int(std::floor(L));
    const float f = L - float(l0);
    Vec3 c = bilinear_level(l0, wu, wv);
    if (f > 0.0f && float(l0) < maxlvl) {
      Vec3 c1 = bilinear_level(l0 + 1, wu, wv);
      c = Vec3{c.x + (c1.x - c.x) * f, c.y + (c1.y - c.y) * f,
               c.z + (c1.z - c.z) * f};
    }
    return c;
  }

  // Anisotropic sample: the UV footprint is a parallelogram whose axes are the
  // per-screen-axis UV derivatives. Pick the mip from the MINOR axis (so the
  // result stays sharp across the narrow direction) and average up to
  // `max_aniso` trilinear taps stepped along the MAJOR axis (anti-aliasing the
  // long direction). Reduces to plain trilinear when the footprint is isotropic.
  Vec3 sample_aniso(float u, float v, float dudx, float dvdx, float dudy,
                    float dvdy, int max_aniso) const {
    const float W = float(width), H = float(height);
    const float lx = std::sqrt(dudx * dudx * W * W + dvdx * dvdx * H * H);
    const float ly = std::sqrt(dudy * dudy * W * W + dvdy * dvdy * H * H);
    float Pmax, Pmin, mdu, mdv;  // major-axis length (texels) + UV step
    if (lx >= ly) {
      Pmax = lx; Pmin = ly; mdu = dudx; mdv = dvdx;
    } else {
      Pmax = ly; Pmin = lx; mdu = dudy; mdv = dvdy;
    }
    if (Pmax < 1.0e-8f) return sample(u, v, 0.0f);
    int n = int(std::ceil(Pmax / std::max(Pmin, 1.0e-8f)));
    n = std::min(std::max(n, 1), std::max(1, max_aniso));
    const float lod = std::log2(std::max(Pmax / float(n), 1.0e-8f));
    if (n <= 1) return sample(u, v, lod);
    Vec3 acc{0.0f, 0.0f, 0.0f};
    for (int i = 0; i < n; ++i) {
      const float t = (float(i) + 0.5f) / float(n) - 0.5f;  // [-0.5, 0.5)
      Vec3 s = sample(u + t * mdu, v + t * mdv, lod);
      acc.x += s.x;
      acc.y += s.y;
      acc.z += s.z;
    }
    const float inv = 1.0f / float(n);
    return Vec3{acc.x * inv, acc.y * inv, acc.z * inv};
  }

  // Bilinear lookup of a SINGLE channel `ch` (0=r,1=g,2=b,3=a) in one level, raw.
  // Unlike bilinear_level (which packs only RGB into a Vec3), this reaches the
  // alpha channel -- needed for scalar inputs connected to a UsdUVTexture's
  // outputs:a (e.g. opacity from a diffuse map's alpha). A channel beyond the
  // image's component count returns the UsdUVTexture fallback (1 for alpha, else
  // 0). Same lerp order as bilinear_level, so r/g/b stay bit-identical.
  float bilinear_channel(int lvl, float wu, float wv, int ch) const {
    int w, h;
    const uint8_t *d;
    if (lvl <= 0 || mips.empty()) {
      w = width; h = height; d = pixels.data();
    } else {
      const Mip &m = mips[std::min(size_t(lvl) - 1, mips.size() - 1)];
      w = m.w; h = m.h; d = m.data.data();
    }
    return bilinear_channel_data(d, w, h, channels, wu, wv, ch, wrap_s, wrap_t);
  }

  // RGB outputs retain the texture's authored source color transform even when
  // connected to a scalar input. Alpha is always linear and bypasses that
  // transform. Raw data textures keep the single-channel sampling fast path.
  float sample_channel(float u, float v, float lod, int ch) const {
    if (ch >= 0 && ch < 3 && (srgb || !color_transform.bypass)) {
      const Vec3 value = sample(u, v, lod);
      return ch == 0 ? value.x : ch == 1 ? value.y : value.z;
    }
    if (is_udim) {
      float lu = 0.0f, lv = 0.0f;
      const UdimTile *tile = find_udim_tile(UdimFromUv(u, v, &lu, &lv));
      if (!tile || tile->width <= 0 || tile->height <= 0 || tile->pixels.empty()) {
        return 0.5f;
      }
      return sample_channel_data(tile->pixels.data(), tile->width, tile->height,
                                 tile->channels, tile->mips, wrap_s, wrap_t,
                                 lu, lv, lod, ch);
    }
    if (width <= 0 || height <= 0 || pixels.empty()) return 0.5f;
    bool su = true, sv = true;
    float wu = ApplyWrap(u, wrap_s, &su);
    float wv = ApplyWrap(1.0f - v, wrap_t, &sv);
    if (!su || !sv) return 0.0f;  // Non-finite UV.
    const float maxlvl = float(mips.size());
    const float L = std::max(0.0f, std::min(lod, maxlvl));
    const int l0 = int(std::floor(L));
    const float f = L - float(l0);
    float c = bilinear_channel(l0, wu, wv, ch);
    if (f > 0.0f && float(l0) < maxlvl) {
      float c1 = bilinear_channel(l0 + 1, wu, wv, ch);
      c = c + (c1 - c) * f;
    }
    return c;
  }

  // Anisotropic single-channel sample: mirrors sample_aniso's footprint/tap logic
  // exactly (so r/g/b match ChannelOf(sample_aniso(...)) bit-for-bit) on one
  // channel, including alpha.
  float sample_channel_aniso(float u, float v, float dudx, float dvdx, float dudy,
                             float dvdy, int max_aniso, int ch) const {
    const float W = float(width), H = float(height);
    const float lx = std::sqrt(dudx * dudx * W * W + dvdx * dvdx * H * H);
    const float ly = std::sqrt(dudy * dudy * W * W + dvdy * dvdy * H * H);
    float Pmax, Pmin, mdu, mdv;
    if (lx >= ly) {
      Pmax = lx; Pmin = ly; mdu = dudx; mdv = dvdx;
    } else {
      Pmax = ly; Pmin = lx; mdu = dudy; mdv = dvdy;
    }
    if (Pmax < 1.0e-8f) return sample_channel(u, v, 0.0f, ch);
    int n = int(std::ceil(Pmax / std::max(Pmin, 1.0e-8f)));
    n = std::min(std::max(n, 1), std::max(1, max_aniso));
    const float lod = std::log2(std::max(Pmax / float(n), 1.0e-8f));
    if (n <= 1) return sample_channel(u, v, lod, ch);
    float acc = 0.0f;
    for (int i = 0; i < n; ++i) {
      const float t = (float(i) + 0.5f) / float(n) - 0.5f;
      acc += sample_channel(u + t * mdu, v + t * mdv, lod, ch);
    }
    return acc / float(n);
  }
};

struct PreviewLight {
  enum class Kind { Point, Distant, Sphere, Rect, Disk, Cylinder, Mesh, Dome };
  Kind kind{Kind::Point};
  Vec3 position{0.0f, 0.0f, 0.0f};
  Vec3 direction{0.0f, -1.0f, 0.0f};
  Vec3 radiance{1.0f, 1.0f, 1.0f};
  Vec3 normal{0.0f, 1.0f, 0.0f};
  float radius{0.0f};
  float width{1.0f};
  float height{1.0f};
  float length{1.0f};   // CylinderLight: extent along its axis (UsdLux: local +X)
  float area{0.0f};
  // World-space local axes, needed to sample the SURFACE of a shaped light
  // rather than collapsing it to its center. UsdLux puts a RectLight/DiskLight in
  // the local XY plane emitting along -Z (so `normal` is local +Z... times -1 of
  // `direction`), and runs a CylinderLight's axis along local +X.
  // Mesh lights use these as world-space triangle edges p1-p0 and p2-p0;
  // position is their centroid. Other shapes use normalized local axes.
  Vec3 axis_u{1.0f, 0.0f, 0.0f};
  Vec3 axis_v{0.0f, 1.0f, 0.0f};
  float power{0.0f};
  float cdf{0.0f};
  bool shadow_enable{true};
  // UsdAppUtilsFrameRecorder's camera light uses GlfSimpleLight attenuation
  // (1,0,0): constant, no inverse-square falloff. Only the reference camera
  // light mode sets this.
  bool constant_attenuation{false};
  // Storm rect/disk point stand-in (-usdrecordLook): GlfSimpleLight spot with
  // cutoff = ShapingAPI cone angle (default 90: the front hemisphere) and
  // falloff exponent = shaping:focus, measured from `normal`.
  bool storm_spot{false};
  float storm_spot_cos{0.0f};
  float storm_spot_focus{0.0f};
  int tri_id{-1};
  std::string texture_file;
  // Dome only: lights the scene but is not painted on primary-ray misses.
  bool camera_hidden{false};
  // Distant only: the full angular diameter in degrees.
  float distant_angle{0.0f};
  // Distant only: UsdLux solid-angle factor (1 when normalized); applied only
  // under -distantSolidAngle.
  float solid_angle_scale{1.0f};
};

struct EnvImage {
  int width{0};
  int height{0};
  std::vector<Vec3> pixels;
  // The same pixels as stored in a half-float file: RGB and the scale already
  // applied to `pixels`. DropFloatPixels leaves only these, packed: per 8x8 tile
  // and channel, the smallest value and each pixel's offset from it in as many
  // bits as the tile needs. Lossless; Pixel() returns the same values either way.
  std::vector<uint16_t> half;
  Vec3 half_scale{1.0f, 1.0f, 1.0f};
  struct HalfTile {
    uint32_t first;  // in packed_bits
    uint16_t low[3];
    uint8_t bits[3];
  };
  std::vector<HalfTile> packed_tiles;
  std::vector<uint64_t> packed_bits;
  size_t PixelCount() const {
    return packed_tiles.empty() ? pixels.size() : size_t(width) * size_t(height);
  }
  Vec3 Pixel(size_t i) const;
  void DropFloatPixels();
  // Fill the packed form from width * height half-float pixels.
  void PackHalf(const uint8_t *data, size_t channels);
  // Storm-matched dome maps (-usdrecordLook): bilinear lookups, and on the
  // first prefiltered level the GL lod scale (lod = roughness * levels).
  bool bilinear{false};
  float lod_scale{0.0f};
};

struct LightCache {
  std::vector<PreviewLight> finite;
  std::vector<PreviewLight> mesh;
  std::vector<float> finite_cdf;
  std::vector<float> mesh_cdf;
  std::vector<float> env_cdf;
  bool has_dome{false};
  PreviewLight dome;
  EnvImage dome_image;
  // Dome orientation (local axes in world, normalized rows of the dome's world
  // rotation); copied into IblCache::rx/ry/rz so authored dome rotations
  // orient the environment. Identity + !rotated when untransformed.
  bool dome_rotated{false};
  Vec3 dome_rx{1.0f, 0.0f, 0.0f};
  Vec3 dome_ry{0.0f, 1.0f, 0.0f};
  Vec3 dome_rz{0.0f, 0.0f, 1.0f};
  Vec3 env_color{0.0f, 0.0f, 0.0f};
  // UsdLux texture:format of the dome's envmap, as
  // RenderLight::DomeTextureFormat (0 Automatic, 1 Latlong, 2 MirroredBall,
  // 3 Angular). Automatic/Latlong sample the image as-is; the probe formats
  // are resampled to latlong before the IBL bake (RemapProbeToLatlong).
  int dome_texture_format{0};
};

struct BackPlateImage {
  int width{0};
  int height{0};
  std::vector<Vec3> color;
  std::vector<float> alpha;
  std::vector<float> depth;
  Vec3 gain{1.0f, 1.0f, 1.0f};
  Vec3 lift{0.0f, 0.0f, 0.0f};
  Vec3 gamma{1.0f, 1.0f, 1.0f};
  float scale_x{1.0f}, scale_y{1.0f};
  float translate_x{0.0f}, translate_y{0.0f};
  float rotate_degrees{0.0f};
  float depth_min_offset{0.0f};
  float depth_normalizing_factor{1.0f};
  float depth_camera_space_offset{0.0f};

  bool valid() const {
    return width > 0 && height > 0 &&
           color.size() == size_t(width) * size_t(height);
  }
};

struct IblCache {
  bool valid{false};
  // Built from a dome texture (false: a constant-colour dome). Storm gives an
  // untextured DomeLight no irradiance map, so UsdPreviewSurface gets no
  // indirect light from it (-usdrecordLook).
  bool textured{false};
  EnvImage env;
  EnvImage diffuse;
  std::vector<EnvImage> prefiltered;
  int brdf_size{0};
  std::vector<float> brdf_lut;
  bool brdf_bilinear{false};  // Storm-matched maps (-usdrecordLook)
  // DomeLight orientation: when the dome prim carries a non-identity world
  // rotation, these are its local axes in world space (the rows of the world
  // rotation). A world direction is mapped into the dome's local frame by
  // projecting onto them (d_local = {d.rx, d.ry, d.rz}) before the lat-long
  // lookup, so the environment rotates with the dome. Identity when !rotated
  // (--env override and untransformed domes stay byte-identical).
  bool rotated{false};
  Vec3 rx{1.0f, 0.0f, 0.0f};
  Vec3 ry{0.0f, 1.0f, 0.0f};
  Vec3 rz{0.0f, 0.0f, 1.0f};
};

struct CameraFrame {
  Vec3 origin;
  Vec3 right{1.0f, 0.0f, 0.0f};
  Vec3 up{0.0f, 1.0f, 0.0f};
  Vec3 forward{0.0f, 0.0f, -1.0f};
  float yfov{45.0f * 3.14159265358979323846f / 180.0f};
  float shift_x{0.0f}, shift_y{0.0f};  // normalized filmback offsets
  float xmag{1.0f};
  float ymag{1.0f};
  float znear{0.001f};
  float zfar{1.0e30f};
  bool ortho{false};
  // UsdGeomCamera shutter:open/close, in frames relative to the render time
  // (open < close enables motion blur where supported).
  float shutter_open{0.0f}, shutter_close{0.0f};
};

enum class CaptureAov {
  Color,
  Depth,
  WorldNormal,
  GeometricNormal,
  ShadingNormal,
  EyeNormal,  // shading normal in GL eye space (+z toward the viewer), Storm Neye
  PrimId,
  MaterialId,  // bound material path id (ids.json maps it back)
  MaterialXNode,
  MaterialXDiffuseWeight,
  MaterialXSpecularWeight,
  MaterialXCoatWeight,
  MaterialXTransmissionWeight
};

inline bool IsMaterialXAov(CaptureAov aov) {
  return aov == CaptureAov::MaterialXNode ||
         aov == CaptureAov::MaterialXDiffuseWeight ||
         aov == CaptureAov::MaterialXSpecularWeight ||
         aov == CaptureAov::MaterialXCoatWeight ||
         aov == CaptureAov::MaterialXTransmissionWeight;
}
enum class MaterialDiagnostic { None, Roughness, Metallic };

struct TracedVolumes;  // lusdr_volume.hh

// Analytic ribbon kernel selection for BasisCurves: quadratic split + oriented
// quadratic kernel (the default), the oriented cubic kernel (no split), or the
// legacy flat/ray-facing linear path.
enum class RibbonMode { Quad, Cubic, Flat };

struct Options {
  std::shared_ptr<const lightusd::HostServices> host_services;
  // Per-render controls. Zero selects the documented automatic limit.
  size_t gpu_triangle_chunk{262144};
  bool gpu_triangle_chunk_explicit{false};
  // Bound the whole-scene MaterialX path before using chunked shading.
  size_t gpu_material_path_triangles{1000000};
  size_t triangle_chunk{262144};
  size_t curve_chunk{0};
  // -memProfile: what curve data is kept and what is made again per ray.
  // Auto becomes one of the others once the curves are counted.
  enum class MemProfile { Speed, Balanced, Compact, Auto };
  MemProfile mem_profile{MemProfile::Compact};
  RibbonMode ribbon_mode{RibbonMode::Quad};
  bool curve_filter{false};  // -curveFilter
  size_t gaussian_max{0};
  size_t gaussian_chunk{262144};
  unsigned hermite_segments{8};
  uint32_t inst_chunk_tris{8u * 1024u * 1024u};
  size_t inst_budget{0};
  uint32_t inst_batch_tris{16000000};
  bool force_vkr_fallback{false};
  bool force_wide{false};
  bool gpu_no_dome{false};
  // -hideDome: keep the DomeLight lighting the scene but render the camera
  // background as `bg`, matching UsdAppUtilsFrameRecorder (usdrecord). The CPU
  // shows the dome unless this is set; the GPU backends hide it unless
  // dome_light_visible is set.
  bool hide_dome{false};
  bool no_ptex{false};
  // Per-face minification levels packed into the descriptor Ptex atlas. 1
  // reproduces the historical single-level atlas; 3 is the default.
  uint32_t ptex_mip_levels{3};
  bool coherent_colors{false};
  bool light_double_count{false};
  bool light_nee{true};
  uint32_t rt_debug_aov{0};
  std::string vk_dump_f32;
  std::string ptex_probe;
  std::string temp_directory;

  CaptureAov aov{CaptureAov::Color};
  // Depth AOV encoding: Distance = ray hit distance (historical default);
  // EyeZ = planar distance along the view axis; Window = OpenGL window depth
  // in [0,1] from the camera clipping range, background 1 (Storm/usdrecord).
  enum class AovDepthMode { Distance, EyeZ, Window };
  AovDepthMode aov_depth_mode{AovDepthMode::Distance};
  bool aov_depth_mode_explicit{false};
  // -usdrecordLook colour-only parts (implicit -msaa 4, transparent clear) are
  // dropped for data AOVs, which are single-sample raw floats.
  bool msaa_from_usdrecord_look{false};
  bool usdrecord_look{false};
  // usdrecord's --disableCameraLight / --enableDomeLightVisibility.
  bool disable_camera_light{false};
  bool dome_light_visible{false};
  // Display transform for the beauty path: false = filmic curve (default),
  // true = plain sRGB encode, matching usdrecord's colorCorrectionMode=sRGB.
  bool srgb_display_transform{false};
  // Exposure applied before the filmic curve (exp2). 1.0 is the historical
  // default; lower values bring the preview closer to a plain sRGB encode.
  float exposure{1.0f};
  bool exposure_explicit{false};
  bool aov_explicit{false};
  bool ambient_explicit{false};
  bool material_shading_explicit{false};
  bool all_render_products{false};
  std::string input;
  std::string output;
  // Optional root for relative assets when `input` is a temporary wrapper layer
  // (for example, a comparison camera sublayer around the real scene).
  std::string asset_base_dir;
  std::string camera;
  // -lookAt eye target up / -fov: an explicit free camera (vertical field of
  // view in degrees), used instead of a scene camera or auto-fit.
  bool look_at{false};
  Vec3 look_eye{0.0f, 0.0f, 0.0f};
  Vec3 look_target{0.0f, 0.0f, -1.0f};
  Vec3 look_up{0.0f, 1.0f, 0.0f};
  float look_fov_deg{0.0f};  // 0 = the auto-fit field of view
  // -orthoHeight H: the -lookAt camera is orthographic, H scene units tall
  // (width from the image aspect). 0 = perspective.
  float look_ortho_height{0.0f};
  // -lensShift SX,SY: normalized filmback offsets of the -lookAt camera.
  float look_shift_x{0.0f}, look_shift_y{0.0f};
  int width{960};
  int height{0};
  float fit_scale{1.8f};
  Vec3 view_dir{0.0f, 0.0f, 0.0f};
  bool has_view_dir{false};
  uint32_t purpose_mask{kPurposeDefaultMask};
  double timecode{lusdr::value::TimeCode::Default()};
  int samples{1};
  Vec3 bg{0.0f, 0.0f, 0.0f};
  float ambient{0.05f};
  bool shadows{true};
  bool no_assetresolver{false};
  bool stats{false};
  bool direct_prims{true};
  enum class LargeSceneProfile { Off, Auto, Caldera, Island, ALab };
  LargeSceneProfile large_scene_profile{LargeSceneProfile::Off};
  bool backend_explicit{false};  // -rtPreview/-vk/-vkr/-vkInstanced/-d3d/-hip/-cuda
  bool camera_explicit{false};
  bool width_explicit{false};
  bool height_explicit{false};
  bool purpose_explicit{false};
  std::string render_settings;
  std::string render_product;
  std::string render_pass;
  bool max_mem_explicit{false};
  bool max_vram_explicit{false};
  bool lod_stream_explicit{false};
  bool rt_lod_explicit{false};
  bool rt_lod_full_px_explicit{false};
  bool rt_lod_cull_px_explicit{false};
  bool rt_preview{false};
  bool scene_preview_albedo{false};
  bool diagnostic_emission{false}; // unlit channel wrapper, sRGB without tone map
  MaterialDiagnostic diagnostic_material{MaterialDiagnostic::None};
  bool smooth{true};        // interpolate authored normals (smooth shading)
  bool ibl_envmap{false};   // -ibl envmap: vendored envmap-lib IBL precompute
  bool progress{false};
  enum class MaterialResolver { Legacy, Tydra, Compare };
  MaterialResolver material_resolver{MaterialResolver::Tydra};
  enum class MaterialShading { Legacy, LightRtBsdf };
  MaterialShading material_shading{MaterialShading::Legacy};
  // Level-set volumes (UsdVol fieldClass "levelSet"): shade the isosurface as
  // a matte surface, or treat the SDF as a density (clamp(-sdf)) and march it
  // as fog like any other field.
  enum class VolumeLevelSet { Surface, Fog };
  VolumeLevelSet volume_level_set{VolumeLevelSet::Surface};
  lrt_tri_quality quality{LRT_TRI_BUILD_FAST};
  int threads{0};
  int subdivision_level{0};
  // -subd direct: trace catmullClark limit surfaces (Bezier patches) on the
  // flat CPU path instead of refining; -subdIsolation sets the feature-adaptive
  // isolation depth.
  bool subd_direct{false};
  int subd_isolation{4};
  int subd_crease_isolation{0};  // 0 = subd_isolation
  // -subd direct with -hip/-cuda/-vk/-vkr: GPU for the patch primary rays
  // (0 none, 1 HIP, 2 CUDA, 3 Vulkan compute, 4 Vulkan ray query); shading
  // stays on the CPU path.
  int subd_gpu{0};
  // Icosphere subdivision level for generated USD Sphere prims (0..6).
  int sphere_subdivisions{4};
  bool openusd_sphere{false};
  bool openusd_primitive_tessellation{false};
  bool autoframe{false};  // OpenUSD usdrecord-style auto camera framing
  // Gaussian splat kernel: false = analytic disc (default), true = the
  // Blender Cycles 3D ellipsoid with stochastic opacity (CPU reference).
  bool gsplat_cycles{false};
  // Treat splat SH radiance as sRGB-encoded (Blender convention). USD
  // specifies linear radiance, so this is off by default.
  // --gsplat-motion-steps: shutter samples per splat for motion blur (Cycles
  // motion steps); 1 disables. Active when the camera shutter is open.
  int gsplat_motion_steps{3};
  bool gsplat_srgb{false};
  std::string js_script;  // -js <file>: drive rendering from a JS script
  bool mcp{false};        // -mcp: run an MCP stdio control server
  int mcp_http{0};        // -mcpHttp PORT: MCP over HTTP (127.0.0.1)
  int stream_http{0};     // -streamHttp <port>: WebSocket browser stream server
  std::string stream_codec{"jpeg"};  // -streamCodec: idle-refine codec (png|qoi)
  int stream_motion_res{1280};       // -streamMotionRes: motion-frame long-edge cap
  int stream_motion_quality{45};     // -streamMotionQuality: motion JPEG quality
  int stream_idle_ms{320};           // -streamIdleMs: quiet time before lossless refine
  std::vector<std::string> mask;  // -mask: restrict to these prim subtrees
  std::string frames;             // -frames FRAMESPEC: render an animation
  bool default_time{false};       // -defaultTime: evaluate at the default time
  double max_mem_gib{0.0};        // -maxMem <GiB>: 0 = auto min(32, 0.5*avail)
  uint64_t max_array_elements{16ull * 1024ull * 1024ull};
  std::map<std::string,std::map<std::string,std::string>> preview_variant_overrides;
  std::map<std::string, std::string> variant_overrides;  // --variant set=selection
  // -lodStream: view-dependent district LOD. A cheap proxy pass measures each
  // district's camera distance + proxy size, then promotes the nearest districts
  // to the `full` districtLod variant (via a generated wrapper layer) until the
  // host/VRAM budgets are hit; the rest stay proxy. See lusdr_lod.cc.
  bool lod_stream{false};
  double max_vram_gib{0.0};       // -maxVram <GiB>: GPU budget, 0 = auto 0.5*VRAM
  // Cost model: a flat estimated host RSS / GPU VRAM charge per promoted
  // district. Deliberately simple + conservative (proxy geometry does not
  // predict full cost, so per-district variation is not modelled). Tune up to
  // promote fewer / down to promote more. Calibrated to observed single-district
  // peaks (heavy Caldera districts compose at ~10-20 GiB host, ~2.5 GiB BLAS).
  double lod_district_mem_gib{10.0};   // -lodDistrictMem
  double lod_district_vram_gib{3.0};   // -lodDistrictVram
  // Skip container children outside this proxy-vert band: below min are tiny
  // trigger/volume/bounds prims; above max are sprawling non-district overlays
  // (e.g. a 14.6 M-vert spawn-marker set) whose vert count dwarfs real districts
  // (~<=0.5 M) and would hijack the importance ranking. Both author no `full`
  // geometry, so promoting them is a wasted, no-op budget slot.
  double lod_min_verts{1000.0};         // -lodMinVerts
  double lod_max_verts{2000000.0};      // -lodMaxVerts (0 = no upper bound)
  // Namespace component whose immediate children are the LOD districts
  // (Caldera: .../mp_wz_island_geo/<district>). -lodContainer to override.
  std::string lod_container{"mp_wz_island_geo"};
  // -rtLod: per-instance view-dependent LOD at TLAS build (parity with the
  // interactive viewer's --rt-lod). Distant prototypes collapse to a shared box
  // proxy; sub-pixel placements are dropped. OFF by default. Frustum cull is
  // separately opt-in (-rtLodFrustumCull) because a path tracer needs off-screen
  // geometry for shadows/reflections/GI. See lusdr_rt_lod.{hh,cc}.
  bool rt_lod{false};
  bool rt_lod_proxy{true};         // distant -> box proxy (false = Full-or-Cull)
  bool rt_lod_frustum_cull{false}; // GI-unsafe; opt-in speed flag
  uint32_t curve_segments{8};  // -curveSegments: per cubic span, instanced GPU tubes
  float rt_lod_full_px{64.0f};     // -rtLodFullPx
  float rt_lod_cull_px{2.0f};      // -rtLodCullPx
  bool vulkan{false};              // -vk: use Vulkan backend
  bool metal_raster{false};        // -metal: shared offscreen Metal raster
  bool vulkan_raster{false};       // -vkRaster: shared offscreen Vulkan raster
  bool raster_transmission_explicit{false};
  bool raster_storm_opacity{false};
  bool raster_weighted_transparency{false};
  bool raster_transparency_explicit{false};
  bool vulkan_rt{false};           // -vkr: use Vulkan ray tracing backend
  // -referenceCameraLight: ignore authored lights and use only the
  // UsdAppUtilsFrameRecorder camera light (constant attenuation, radiance 1).
  bool reference_camera_light{false};
  // -usdrecordSidedness: UsdImagingGL's default sidedness (usdrecord/Storm):
  // no back-face culling, and a single-sided surface is shaded with its
  // authored normal even when seen from behind (only doubleSided surfaces
  // turn the normal toward the viewer). CPU preview path only.
  bool usdrecord_sidedness{false};
  // -transparentBackground: primary-ray misses are transparent (alpha =
  // fraction of samples that hit a surface, colour premultiplied), as
  // usdrecord writes them. CPU preview path only.
  bool transparent_background{false};
  // -usdrecordNormals: polygonal meshes without valid authored normals are
  // shaded with generated smooth normals, as Storm does (default: flat).
  bool usdrecord_normals{false};
  // -msaa N: Storm-style multisampling on the CPU preview path: coverage from
  // N samples (standard 2x/4x/8x positions), shading once per pixel. 0 = off.
  int msaa{0};
  // -msaaPerPrimitive: with -msaa and a transparent background, a sample on
  // another triangle than the pixel centre's is shaded itself (as Storm's
  // per-primitive shading; closest to its image). On by default with
  // -usdrecordLook. -msaaPerMesh: samples on the centre's mesh or a coincident
  // layer of it take the centre's shade, which does not depend on which of
  // two triangles owns a sample on their shared edge.
  bool msaa_per_primitive{false};
  bool msaa_per_primitive_explicit{false};
  // -distantSolidAngle: scale unnormalized DistantLights by their cone's solid
  // angle (UsdLux/Hydra Storm semantics) instead of treating intensity as
  // irradiance.
  bool distant_solid_angle{false};
  // -distantScale: empirical extra factor on unnormalized distant lights when
  // -distantSolidAngle is set (calibration against Storm; 1 = none).
  float distant_scale{1.0f};
  // -referenceCameraLightAdd: add the reference camera light to the authored
  // lights instead of replacing them (vkr path).
  bool reference_camera_light_add{false};
  // -noLightShadows: authored distant lights cast no shadows (Storm default;
  // vkr descriptor path).
  bool no_light_shadows{false};
  int vulkan_device{-1};           // -vkDevice: physical-device index (-1 = auto)
  enum class GpuShadeMode { Auto, Cpu, Preview };
  GpuShadeMode gpu_shade{GpuShadeMode::Auto};  // -gpuShade cpu|preview
  bool path_trace{false};
  std::string linear_output;
  enum class PathTraceQuality { Interactive, Final };
  PathTraceQuality path_trace_quality{PathTraceQuality::Interactive};
  uint32_t path_trace_samples{0};
  uint32_t path_trace_max_depth{6};
  uint32_t path_trace_rr_depth{3};
  uint32_t path_trace_seed{1};
  bool cpu_subsurface_random_walk{false};
  uint32_t path_trace_max_subsurface_events{16};
  uint32_t path_trace_max_volume_events{16};
  float path_trace_variance{0.02f};
  // --pt-opacity glass: CUDA/HIP read translucent preview surfaces as glass.
  bool path_trace_preview_glass{false};
  // -vkInstanced: on -vkr, build a TRUE two-level GPU TLAS (one BLAS per
  // prototype, one instance per placement) instead of flattening instances into
  // one world-space BLAS. Stores instanced geometry ONCE on the device (memory
  // sharing). Requires ray query; falls back to the flat path when unavailable or
  // when the scene has no shareable instances. OFF by default.
  bool vulkan_instanced{false};
  bool vulkan_instanced_stream{false};  // one TLAS slice resident; retain all placements
  bool use_d3d{false};             // -d3d / -d3d12: a Direct3D compute backend
  int d3d_version{11};             // 11 (-d3d) or 12 (-d3d12)
  bool hip{false};                 // -hip: use the HIP/ROCm compute backend
  bool cuda{false};                // -cuda: shared CUDA/NVRTC RT backend
  std::string env_file;            // --env <hdr>: IBL environment map override
  bool displace{true};             // apply UsdPreviewSurface displacement (coarse)
  float displace_scale{1.0f};      // -displaceScale: global displacement multiplier
  int texture_max_size{0};         // -texMaxSize: longest edge cap, 0 = source
  int texture_budget_mb{0};        // -texBudgetMb: best-effort decoded budget
  bool texture_max_size_explicit{false};
  bool texture_budget_explicit{false};
  enum class TextureCompress { Off, BCn };
  TextureCompress texture_compress{TextureCompress::Off};  // -texCompress
  enum class UdimMode { Sparse, Atlas };
  UdimMode udim_mode{UdimMode::Sparse};  // -udim; sparse is the large-scene default
  // MaterialX validation entry point. Kept at the end to preserve offsets of
  // the existing Options fields used by other renderer translation units.
  bool verified_math{false};
  std::string mtlx_file;
  std::string mtlx_material;
  std::string volume_mtlx_file;
  std::string volume_mtlx_look;
  bool mtlx_mipmaps{false};
  std::shared_ptr<lusdview::MaterialXSurfaceRuntime> mtlx_runtime;
  std::string mtlx_aov_node;
  // --energy-mode: 0 reference (default), 1 conservative certified glass R/T scale.
  int energy_mode{0};
  bool layering_graph{false};  // --layering graph (bsdf_set_layering_graph)
  // --volume-render: usdVol fog on sparse brick trees by null-collision path
  // tracing (Path), or the dense preview march. Auto: Path for -cuda with
  // --path-trace, else Dense.
  enum class VolumeRender { Auto, Dense, Path };
  VolumeRender volume_render{VolumeRender::Auto};
  int volume_budget_mb{1024};   // --volume-budget-mb: brick trees of all volumes
  int volume_max_events{64};    // --volume-events: scattering events per path
  bool volume_lamp{true};       // --volume-lamp: sample flames as lights
  std::shared_ptr<const TracedVolumes> traced_volumes;  // set by the loader
  bool TraceVolumes() const {
    return volume_render == VolumeRender::Path ||
#ifndef LUSDR_NO_VOLUME_PATH
           (volume_render == VolumeRender::Auto && cuda && path_trace);
#else
           false;
#endif
  }
};

struct DirectShape {
  enum class Type { Cylinder, Cone, Capsule };
  Type type{Type::Cylinder};
  matrix4d world{matrix4d::identity()};
  matrix4d inv_world{matrix4d::identity()};
  double radius{1.0};
  double height{2.0};
  lusdr::Axis axis{lusdr::Axis::Z};
  Vec3 base_color{0.18f, 0.18f, 0.18f};
  Vec3 emission{0.0f, 0.0f, 0.0f};
};

struct DirectHit {
  float t{std::numeric_limits<float>::max()};
  Vec3 n{0.0f, 1.0f, 0.0f};
  Vec3 base_color{0.18f, 0.18f, 0.18f};
  Vec3 emission{0.0f, 0.0f, 0.0f};
  bool hit{false};
  bool unlit{false};  // emission only (Cycles Gaussian splats)
  uint32_t capture_prim_id{0};
  uint32_t capture_material_id{0};
};

struct TetPrim {
  Vec3 p[4];
  Vec3 base_color{0.56f, 0.36f, 0.64f};
  Vec3 emission{0.0f, 0.0f, 0.0f};
};

struct EllipseSceneChunk {
  std::unique_ptr<lrt_tri_scene, void (*)(lrt_tri_scene *)> scene{nullptr,
                                                                  lrt_tri_scene_free};
  // Deferred GPU path input. Vulkan/HIP only need one ellipse BVH resident at a
  // time; retaining these compact arrays lets those backends build and release
  // each chunk during tracing instead of retaining every CPU BVH from load.
  std::vector<float> centers;
  std::vector<float> radii;
  std::vector<float> normals;
  std::vector<float> major_axes;
  // Hit metadata is local to this scene: LightRT primitive ids are chunk-local.
  // Keeping it here avoids retaining a second scene-wide metadata stream.
  std::vector<TriInfo> info;
  size_t first{0};
  size_t count{0};
};

// Shading data of consecutive curve segments, from segment `first` up to the
// next run. All segments of one authored curve share it, so a scene with 100M
// segments stores one record per curve instead of a full TriInfo per segment.
struct CurveRun {
  uint32_t first{0};
  uint32_t capture_prim_id{0};
  uint32_t capture_material_id{0};
  Vec3 base_color;
};

struct CurveRuns {
  std::vector<CurveRun> runs;  // ascending `first`; the first run starts at 0
  size_t count{0};             // segments covered

  // Append `n` segments, extending the last run when nothing changes.
  void Append(const CurveRun &r, size_t n) {
    if (n == 0) return;
    if (runs.empty() || runs.back().capture_prim_id != r.capture_prim_id ||
        runs.back().capture_material_id != r.capture_material_id ||
        runs.back().base_color.x != r.base_color.x ||
        runs.back().base_color.y != r.base_color.y ||
        runs.back().base_color.z != r.base_color.z) {
      runs.push_back(r);
      runs.back().first = uint32_t(count);
    }
    count += n;
  }
  const CurveRun *Find(size_t segment) const {
    if (segment >= count) return nullptr;
    auto it = std::upper_bound(
        runs.begin(), runs.end(), segment,
        [](size_t v, const CurveRun &r) { return v < size_t(r.first); });
    return it == runs.begin() ? nullptr : &*(it - 1);
  }
  // Runs of [begin, begin + n), rebased to 0. Empty when out of range.
  CurveRuns Slice(size_t begin, size_t n) const {
    CurveRuns out;
    if (begin > count || n > count - begin || n == 0) return out;
    size_t i = size_t(Find(begin) - runs.data());
    for (size_t at = begin; at < begin + n; ++i) {
      const size_t next = i + 1 < runs.size() ? size_t(runs[i + 1].first) : count;
      const size_t end = std::min(next, begin + n);
      out.Append(runs[i], end - at);
      at = end;
    }
    out.runs.shrink_to_fit();
    return out;
  }
  void Clear() {
    std::vector<CurveRun>().swap(runs);
    count = 0;
  }
};

struct CurveSceneChunk {
  std::unique_ptr<lrt_tri_scene, void (*)(lrt_tri_scene *)> scene{nullptr,
                                                                  lrt_tri_scene_free};
  // LightRT segment ids are local to this chunk; so are the runs. Segment end
  // points come from the scene (lrt_tri_curve_segment).
  CurveRuns runs;
  size_t first{0};
  size_t count{0};
};

// A bounded flat-mesh LightRT scene. `first`/`count` address the shared
// material/UV/triangle arrays; the native BVH only owns the local range.
struct TriangleSceneChunk {
  std::unique_ptr<lrt_tri_scene, void (*)(lrt_tri_scene *)> scene{nullptr,
                                                                    lrt_tri_scene_free};
  size_t first{0};
  size_t count{0};
};

struct DirectScene {
  std::unique_ptr<lrt_tri_scene, void (*)(lrt_tri_scene *)> spheres{nullptr,
                                                                    lrt_tri_scene_free};
  std::unique_ptr<lrt_tri_scene, void (*)(lrt_tri_scene *)> round_curves{nullptr,
                                                                        lrt_tri_scene_free};
  std::unique_ptr<lrt_tri_scene, void (*)(lrt_tri_scene *)> flat_curves{nullptr,
                                                                       lrt_tri_scene_free};
  std::unique_ptr<lrt_tri_scene, void (*)(lrt_tri_scene *)> points{nullptr,
                                                                   lrt_tri_scene_free};
  // Points drawn as ray-facing discs (Storm's refined point sprites,
  // -usdrecordLook) rather than spheres; their normal faces the viewer.
  bool points_as_discs{false};
  // Curves shaded as camera-facing ribbons (Storm, -usdrecordLook).
  bool curves_face_viewer{false};
  // Native covariance-ellipse scene for Gaussian splats.  This is kept
  // separate from Points because its intersection kernel is planar and
  // anisotropic rather than spherical.
  std::unique_ptr<lrt_tri_scene, void (*)(lrt_tri_scene *)> ellipses{nullptr,
                                                                     lrt_tri_scene_free};
  std::vector<EllipseSceneChunk> ellipse_chunks;
  std::vector<CurveSceneChunk> round_curve_chunks;
  std::vector<CurveSceneChunk> flat_curve_chunks;
  // Analytic ruled ribbons: oriented (TRI_PRIM_RIBBON/RIBBON3) and ray-facing
  // (TRI_PRIM_RFRIBBON) chunks, built from BasisCurves spans.
  std::vector<CurveSceneChunk> ribbon_chunks;
  std::vector<CurveSceneChunk> rfribbon_chunks;
  // One tree over all four chunk lists (identity instances); an instance id is
  // the chunk's index in curve_chunk_refs. Null with few chunks.
  enum class CurveChunkKind : uint8_t { Segments, Ribbon, RayFacingRibbon };
  struct CurveChunkRef { const CurveSceneChunk *chunk; CurveChunkKind kind; };
  std::vector<CurveChunkRef> curve_chunk_refs;
  std::unique_ptr<lrt_tlas, void (*)(lrt_tlas *)> curve_tlas{nullptr, lrt_tlas_free};
  void ClearCurveTree() {
    curve_tlas.reset();
    curve_chunk_refs.clear();
  }
  std::unique_ptr<lrt_tri_scene, void (*)(lrt_tri_scene *)> bez_curves{nullptr,
                                                                       lrt_tri_scene_free};
  std::unique_ptr<lrt_tri_scene, void (*)(lrt_tri_scene *)> tets{nullptr,
                                                                 lrt_tri_scene_free};
  std::vector<TriInfo> sphere_info;
  std::vector<TriInfo> round_curve_info;
  std::vector<TriInfo> flat_curve_info;
  std::vector<TriInfo> bez_curve_info;
  std::vector<TriInfo> point_info;
  // Source point centres / world radii, kept for -usdrecordLook, which
  // rebuilds the disc radii from the final camera (Storm's sprite size).
  std::vector<float> point_centers_src, point_radii_src;
  float point_fit_key[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  std::vector<TetPrim> tet_prims;
  std::vector<DirectShape> shapes;
  std::unordered_set<std::string> direct_paths;

  // --gsplat-kernel cycles in mixed scenes: 3D Gaussians traced with the
  // Blender Cycles stochastic kernel (LightRT) on primary, bounce and shadow
  // rays; radiance from the SH in gsplat_tracer (indices = lrt prim ids).
  std::shared_ptr<lrt_gsplat_scene> gsplat_scene;
  std::shared_ptr<lightusd::gsplat::GSplatTracer> gsplat_tracer;
  bool gsplat_srgb{false};
  bool gsplat_motion{false};  // splat/colour/camera motion across the shutter
  uint32_t gsplat_nkeys{1};
  // Animated DC colour, key-major (nkeys * splats * 3); null = static.
  std::shared_ptr<const std::vector<float>> gsplat_dc;
  // Camera frames at the shutter keys (camera motion blur; empty = static).
  std::vector<CameraFrame> camera_keys;

  bool has_ellipses() const { return ellipses || !ellipse_chunks.empty(); }
  bool has_round_curves() const {
    return round_curves || !round_curve_chunks.empty();
  }
  bool has_flat_curves() const { return flat_curves || !flat_curve_chunks.empty(); }
  bool has_ribbons() const {
    return !ribbon_chunks.empty() || !rfribbon_chunks.empty();
  }
};

struct RTPreviewStats {
  struct MeshGeometry {
    // Generated curve/point proxies remain two-sided; USD Mesh jobs override
    // this with the Gprim's authored (default false) doubleSided value.
    bool double_sided{true};
    bool front_reversed{false};  // mirrored, and the winding was left as transformed
    std::vector<float> positions;
    std::vector<float> normals;
    std::vector<float> uvs;
    // Secondary texture-coordinate set, parallel to `uvs` when present. The
    // vkr material path uploads both sets (pos/nrm/uv/uv1 = 10 floats/vertex);
    // a graph image node selects its set through the Texcoord node flag.
    std::vector<float> uvs1;
    std::vector<uint32_t> indices;
    // Optional Ptex reference per triangle, parallel to `indices` / 3 (empty
    // unless the mesh binds a Ptex texture). See PtexTriRef below.
    std::vector<uint32_t> ptex_tri;
    uint32_t source_material_id{UINT32_MAX}; // survives bounded GPU chunking
  };
  size_t meshes{0};
  size_t meshes_with_mmap_points{0};
  size_t meshes_with_owned_points{0};
  size_t skipped_meshes{0};
  size_t degraded_materials{0};  // materials rendered through a degraded surface
  size_t unsupported_mtlx{0};  // unsupported MaterialX surface nodes
  size_t missing_textures{0};  // textures/images that failed to load or resolve
  size_t texture_mip_fallbacks{0};  // mips omitted because the budget was full
  size_t texture_count{0};
  uint64_t texture_resident_bytes{0};  // retained base pixels + generated mips
  std::vector<std::string> material_diagnostic_examples;
  size_t triangles{0};
  uint64_t mmap_deferred_bytes{0};
  uint64_t copied_point_bytes{0};
  uint64_t copied_topology_bytes{0};
  uint64_t packed_triangle_bytes{0};
  uint64_t purpose_default_triangles{0};
  uint64_t purpose_render_triangles{0};
  uint64_t purpose_proxy_triangles{0};
  uint64_t purpose_guide_triangles{0};
  size_t point_instancers{0};  // UsdGeomPointInstancer prims expanded
  size_t point_instances{0};   // visible instances they emitted (TLAS placements)
  size_t nested_instances{0};  // extra placements from flattening nested instancing
  size_t curve_strands{0};     // top-level BasisCurves/NurbsCurves prims
  size_t curve_instances{0};   // instanced curve-prototype placements (TLAS)
  size_t skipped_curves{0};    // curve prims rejected before LightRT build
  size_t invalid_curve_data{0};  // point/count validation failures
  double build_seconds{0.0};
};

template <typename T>
struct BorrowedArrayView {
  const T *data{nullptr};
  const uint8_t *bytes{nullptr};
  size_t count{0};
  bool mmap{false};
  std::vector<T> owned;
};

struct PurposeFilter {
  const std::vector<FlatTri> *tris{nullptr};
  uint32_t mask{kPurposeDefaultMask};
  size_t first{0};
  size_t count{0};
};

struct MtlxGeomPropRequest {
  std::string name;
  uint8_t type{0};  // ordinal of lusdview::MaterialXGeomPropType
  uint8_t components{1};
  bool integer{false};
};

struct Blas {
  FloatVec vertices;  // packed local-space triangle positions (soup; empty when indexed)
  // Indexed geometry (Phase 2b): when `indices` is non-empty the BLAS streamed
  // 1x unique verts (uverts, 3 floats each) + 3 indices/tri and is built via
  // lrt_tri_scene_build_indexed. `vertices` (soup) stays empty in that case.
  // Both are freed after the BVH build (positions live in the de-indexed leaf).
  FloatVec uverts;
  IdxVec indices;
  TriStoreRuns tris;   // local p0/p1/p2/n/purpose + mat_id (into mat_table)
  std::vector<TriMat> mat_table;  // one entry per source mesh-job
  std::vector<lightusd::tydra::LightRtOpenPBRParams> openpbr_table;
  FloatVec tri_uvs;   // 6 floats/tri (parallel to tris) or empty
  FloatVec tri_uvs1;  // second UV set, when a MaterialX graph requests it
  // Requested MaterialX geomprop values, packed as 3 corners x 4 lanes per
  // property per triangle. A parallel bit marks attributes absent on a mesh.
  FloatVec tri_geomprops;
  ByteVec tri_geomprops_valid;
  ByteVec tri_colors;   // 12 bytes/tri (per-corner RGBA8, prim_id order) or empty
  // Phase 5: per-corner colors reordered into BVH leaf-slot order (12 bytes/slot)
  // for cache-coherent hit reads -- adjacent leaf triangles -> adjacent entries.
  // When non-empty, tri_colors is freed and the hit indexes this by lrt_tri_get_slot.
  ByteVec tri_colors_slot;
  FloatVec tri_normals; // 9 floats/tri (per-corner authored normals) or empty
  // tri_normals and tri_colors with each distinct corner stored once
  // (PackBlasCorners, which frees them): 3 floats and, if there were colors, one
  // RGBA8 word per corner value, and 3 indices per triangle. The indices are
  // words, or 21 bits each in two words when there are few enough values.
  FloatVec corner_normals;
  IdxVec corner_colors;
  IdxVec corner_index;
  bool corner_index21{false};
  void CornerIndices(size_t tri, uint32_t v[3]) const {
    if (corner_index21) {
      const uint64_t w = uint64_t(corner_index[tri * 2]) | uint64_t(corner_index[tri * 2 + 1]) << 32;
      for (int k = 0; k < 3; ++k) v[k] = uint32_t(w >> (21 * k)) & 0x1fffffu;
    } else {
      for (int k = 0; k < 3; ++k) v[k] = corner_index[tri * 3 + size_t(k)];
    }
  }
  // Curve BLAS (is_curve): the scene is a LightRT round-hair scene. Segment end
  // points come from it (lrt_tri_curve_segment) and all segments share
  // mat_table[0].
  bool is_curve{false};
  lrt_tri_scene *scene{nullptr};

  Blas() = default;
  Blas(Blas &&o) noexcept { *this = std::move(o); }
  Blas &operator=(Blas &&o) noexcept {
    if (this != &o) {
      vertices = std::move(o.vertices);
      uverts = std::move(o.uverts);
      indices = std::move(o.indices);
      tris = std::move(o.tris);
      mat_table = std::move(o.mat_table);
      openpbr_table = std::move(o.openpbr_table);
      tri_uvs = std::move(o.tri_uvs);
      tri_uvs1 = std::move(o.tri_uvs1);
      tri_geomprops = std::move(o.tri_geomprops);
      tri_geomprops_valid = std::move(o.tri_geomprops_valid);
      tri_colors = std::move(o.tri_colors);
      tri_colors_slot = std::move(o.tri_colors_slot);
      tri_normals = std::move(o.tri_normals);
      corner_normals = std::move(o.corner_normals);
      corner_colors = std::move(o.corner_colors);
      corner_index = std::move(o.corner_index);
      corner_index21 = o.corner_index21;
      is_curve = o.is_curve;
      if (scene) lrt_tri_scene_free(scene);
      scene = o.scene;
      o.scene = nullptr;
    }
    return *this;
  }
  Blas(const Blas &) = delete;
  Blas &operator=(const Blas &) = delete;
  ~Blas() {
    if (scene) lrt_tri_scene_free(scene);
  }
};

struct InstanceRT {
  uint32_t blas_id{0};
  float o2w[12]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
};

struct RayDiff {
  Vec3 ox, dx;  // ray for pixel (x+1, y)
  Vec3 oy, dy;  // ray for pixel (x, y+1)
  bool valid{false};
};

struct VolumeScalarField {
  std::vector<float> data;
  int dim[3] = {0, 0, 0};
  Vec3 bmin{0.0f, 0.0f, 0.0f};
  Vec3 bmax{0.0f, 0.0f, 0.0f};
  float background = 0.0f;
};

// Optional CPU-side sparse level-set sampler. Implementations own their grid
// and support concurrent calls from rendering workers.
struct VolumeSparseSampler {
  virtual ~VolumeSparseSampler() = default;
  virtual float Sample(const Vec3 &p) const = 0;
};

struct VolumeData {
  lightusd::tydra::RenderVolume materialx_volume;
  std::shared_ptr<lightusd::tydra::vol::FieldCache> materialx_fields;
  matrix4d materialx_world{matrix4d::identity()};
  matrix4d materialx_inv_world{matrix4d::identity()};
  float materialx_time{0.0f}, materialx_frame{0.0f};
  std::vector<float> density;  // dense grid, x-contiguous
  std::shared_ptr<const VolumeSparseSampler> sparse_density;
  // Optional scalar fields on the same index-space lattice as `density`.
  // emission modulates the authored emission color. temperature is converted
  // to a blackbody tint (Kelvin when > 100, normalized fire heat otherwise).
  VolumeScalarField emission_field;
  VolumeScalarField temperature_field;
  int dim[3] = {0, 0, 0};
  Vec3 bmin{0.0f, 0.0f, 0.0f};  // object-space AABB
  Vec3 bmax{0.0f, 0.0f, 0.0f};
  matrix4d world{matrix4d::identity()};      // object -> world
  matrix4d inv_world{matrix4d::identity()};  // world -> object
  float voxel_size = 0.0f;  // smallest object-space cell edge
  // UsdVol fieldClass == "levelSet": `density` holds signed distances (world
  // units; negative inside per OpenVDB) rather than a density. Such a field is
  // shaded as an isosurface (sphere tracing) instead of as fog. Narrow-band
  // level sets store the positive band value inside the solid's core, so the
  // tracer keys on the first sign change along the ray rather than on an
  // "inside" hemisphere; the normal is oriented against the view ray, which
  // also makes a positive-inside file shade correctly.
  bool level_set = false;
  float density_scale = 1.0f;
  Vec3 albedo{0.6f, 0.6f, 0.65f};
  Vec3 emission{0.0f, 0.0f, 0.0f};
  float emission_scale = 1.0f;
  float background = 0.0f;
};

// Trilinear scalar sample of a dense lattice at an object-space point
// (voxel-center convention, clamped at the lattice edges).
inline float SampleVolumeField(const std::vector<float> &field, const int dim[3],
                               const Vec3 &bmin, const Vec3 &bmax, const Vec3 &p) {
  const float ex = bmax.x - bmin.x;
  const float ey = bmax.y - bmin.y;
  const float ez = bmax.z - bmin.z;
  if (ex <= 0.0f || ey <= 0.0f || ez <= 0.0f) return 0.0f;
  if (dim[0] <= 0 || dim[1] <= 0 || dim[2] <= 0) return 0.0f;
  float gx = (p.x - bmin.x) / ex * float(dim[0]) - 0.5f;
  float gy = (p.y - bmin.y) / ey * float(dim[1]) - 0.5f;
  float gz = (p.z - bmin.z) / ez * float(dim[2]) - 0.5f;
  int x0 = int(std::floor(gx)), y0 = int(std::floor(gy)), z0 = int(std::floor(gz));
  float fx = gx - float(x0), fy = gy - float(y0), fz = gz - float(z0);
  auto fetch = [&](int x, int y, int z) -> float {
    if (x < 0) x = 0; else if (x >= dim[0]) x = dim[0] - 1;
    if (y < 0) y = 0; else if (y >= dim[1]) y = dim[1] - 1;
    if (z < 0) z = 0; else if (z >= dim[2]) z = dim[2] - 1;
    return field[size_t(x) + size_t(dim[0]) *
                                  (size_t(y) + size_t(dim[1]) * size_t(z))];
  };
  float c00 = fetch(x0, y0, z0) * (1 - fx) + fetch(x0 + 1, y0, z0) * fx;
  float c10 = fetch(x0, y0 + 1, z0) * (1 - fx) + fetch(x0 + 1, y0 + 1, z0) * fx;
  float c01 = fetch(x0, y0, z0 + 1) * (1 - fx) + fetch(x0 + 1, y0, z0 + 1) * fx;
  float c11 = fetch(x0, y0 + 1, z0 + 1) * (1 - fx) + fetch(x0 + 1, y0 + 1, z0 + 1) * fx;
  float c0 = c00 * (1 - fy) + c10 * fy;
  float c1 = c01 * (1 - fy) + c11 * fy;
  return c0 * (1 - fz) + c1 * fz;
}

inline float SampleVolumeDensity(const VolumeData &vd, const Vec3 &p) {
  if (vd.sparse_density) return vd.sparse_density->Sample(p);
  return SampleVolumeField(vd.density, vd.dim, vd.bmin, vd.bmax, p);
}

struct ResolvedMat;

struct MeshJobCore {
  FallbackMaterial fallback_material{FallbackMaterial::None};
  // diffuseColor <- UsdPrimvarReader varname (per-corner colour primvar).
  std::string color_primvar;
  lightusd::UsdPrim prim;
  matrix4d world{matrix4d::identity()};
  lusdr::Purpose purpose{lusdr::Purpose::Default};
  // Face-GeomSubset split (ExpandGeomSubsetJobsCore): a mesh whose faces are
  // material-bound per GeomSubset becomes one job per bound subset + a
  // remainder job.
  // `subset_faces` (indexed by AUTHORED face id; empty = whole mesh) masks which
  // faces this job emits, and `bind_prim` (the GeomSubset prim) supplies the
  // material binding instead of the mesh -- GetInheritedBoundMaterialPath on it
  // finds the subset's own binding first, then falls back up the ancestry.
  std::vector<char> subset_faces;
  lightusd::UsdPrim bind_prim;
  Vec3 base_color{0.55f, 0.55f, 0.55f};  // resolved diffuse constant
  int32_t tex_id{-1};                    // resolved diffuse texture, or -1
  bool tex_id_is_coat_color_fallback{false};
  float roughness{0.55f};                // resolved inputs:roughness
  float metallic{0.0f};                  // resolved inputs:metallic
  int32_t normal_tex_id{-1};             // resolved tangent-space normal map
  int32_t coat_normal_tex_id{-1};        // OpenPBR coat tangent-space normal map
  ScalarTex rough_tex;                   // roughness texture + channel
  ScalarTex metal_tex;                   // metallic texture + channel
  Vec3 emission{0.0f, 0.0f, 0.0f};       // resolved inputs:emissiveColor
  int32_t emission_tex_id{-1};           // emissive color texture
  float occlusion{1.0f};                 // resolved inputs:occlusion
  ScalarTex occ_tex;                     // occlusion texture + channel
  UvXform uv_xform;                      // UsdTransform2d on the st chain
  std::array<UvXform, kRtTexUvLaneCount> uv_xforms{};
  // The UV set the bound base-color texture reads (RenderTexture::uv_primvar,
  // i.e. its UsdPrimvarReader varname). Empty = fall back to the exporter
  // preference list. Used to pick which mesh primvar feeds `st` so a texture
  // bound to a secondary set (e.g. `uvSet1`) is not silently sampled with `st`.
  std::string uv_primvar;
  // A second UV primvar referenced by another textured lane (first name that
  // differs from `uv_primvar`). Read into the geometry's secondary stream; the
  // per-lane `uv_set_bits` below say which lanes sample it.
  std::string uv_primvar1;
  // Two bits per RtTexUvLane: 0 = primary stream, 1 = secondary stream.
  uint32_t uv_set_bits{0};
  float opacity{1.0f};                   // displayOpacity / inputs:opacity constant
  ScalarTex opacity_tex;                 // UsdPreviewSurface inputs:opacity texture
  float opacity_threshold{0.0f};         // inputs:opacityThreshold (alpha cutout)
  bool opacity_presence{true}; // Emissive diagnostic: PreviewSurface presence versus transparent.
  float clearcoat{0.0f};                 // inputs:clearcoat weight
  float clearcoat_roughness{0.01f};      // inputs:clearcoatRoughness
  ScalarTex clearcoat_tex;               // clearcoat-weight texture + channel
  ScalarTex clearcoat_rough_tex;         // clearcoat-roughness texture + channel
  Vec3 specular_color{0.0f, 0.0f, 0.0f}; // inputs:specularColor
  int32_t specular_tex_id{-1};           // specularColor texture
  float ior{1.5f};                       // inputs:ior
  uint8_t use_specular_workflow{0};      // inputs:useSpecularWorkflow
  bool vertex_color{false};              // displayColor/Opacity is per-vertex
  float displacement{0.0f};              // inputs:displacement constant (scene units)
  ScalarTex displacement_tex;            // inputs:displacement texture + channel
  bool has_openpbr{false};
  // PreviewSurface roughness is the specular roughness input. MaterialX/OpenPBR
  // may use the legacy roughness lane for diffuse roughness instead.
  bool is_preview_surface{false};
  lightusd::tydra::LightRtOpenPBRParams openpbr;
  std::string material_path;
  std::string materialx_graph_json;
  // Present only for an authored material:binding:back. Shared across copies
  // made while expanding instances/subsets; no per-triangle memory cost.
  std::shared_ptr<ResolvedMat> back_material;
};

struct ConvertedMaterial;  // lusdr_core.cc

struct TextureCache {
  // Materials converted ahead of time, by path; each is taken by its first use.
  std::unordered_map<std::string, std::shared_ptr<ConvertedMaterial>> converted;
  std::vector<Texture> *textures{nullptr};
  std::unordered_map<std::string, int32_t> by_key;
  std::string base_dir;  // directory of the input file, for relative paths
  const lightusd::USDZReader *usdz{nullptr};
  const Options *options{nullptr};
  // Shared decode + size cap + byte budget (built on first use in lusdr_core).
  std::shared_ptr<lightusd::tydra::TextureDecoder> decoder;
  size_t decoded_bytes{0};
  size_t *degraded_materials{nullptr};  // -> RTPreviewStats::degraded_materials
  size_t *unsupported_mtlx{nullptr};  // -> RTPreviewStats::unsupported_mtlx
  std::vector<std::string> *material_diagnostic_examples{nullptr};
  size_t *missing_textures{nullptr};  // -> RTPreviewStats::missing_textures
  size_t *texture_mip_fallbacks{nullptr};
};

struct ResolvedMat {
  // What the GPU paths show from behind; null: the same material.
  std::shared_ptr<ResolvedMat> back_material;
  FallbackMaterial fallback_material{FallbackMaterial::None};
  std::string uv_primvar;
  std::string uv_primvar1;
  uint32_t uv_set_bits{0};
  Vec3 base_color{0.55f, 0.55f, 0.55f};
  int32_t tex_id{-1};
  bool tex_id_is_coat_color_fallback{false};
  float roughness{0.55f};
  float metallic{0.0f};
  int32_t normal_tex_id{-1};
  int32_t coat_normal_tex_id{-1};
  UvXform uv_xform;
  std::array<UvXform, kRtTexUvLaneCount> uv_xforms{};
  ScalarTex rough_tex;
  ScalarTex metal_tex;
  Vec3 emission{0.0f, 0.0f, 0.0f};
  bool area_light{false};
  int32_t emission_tex_id{-1};
  float occlusion{1.0f};
  ScalarTex occ_tex;
  float opacity{1.0f};
  ScalarTex opacity_tex;
  float opacity_threshold{0.0f};
  bool opacity_presence{true}; // Emissive diagnostic: PreviewSurface presence versus transparent.
  float clearcoat{0.0f};
  float clearcoat_roughness{0.01f};
  ScalarTex clearcoat_tex;
  ScalarTex clearcoat_rough_tex;
  Vec3 specular_color{0.0f, 0.0f, 0.0f};
  int32_t specular_tex_id{-1};
  float ior{1.5f};
  uint8_t use_specular_workflow{0};
  bool vertex_color{false};
  float displacement{0.0f};
  ScalarTex displacement_tex;
  bool has_openpbr{false};
  bool is_preview_surface{false};
  lightusd::tydra::LightRtOpenPBRParams openpbr;
  std::string material_path;
  std::string materialx_graph_json;
};

struct ProtoBuildReq {
  std::string path;
  lusdr::Purpose purpose{lusdr::Purpose::Default};
  uint32_t blas_id{0};  // index into RenderContext::blas
};

struct CurveJobCore {
  lightusd::UsdPrim prim;
  matrix4d world{matrix4d::identity()};
  lusdr::Purpose purpose{lusdr::Purpose::Default};
};

// One placement of a curve prototype's curve BLAS (deduped curve geometry stored
// once and instanced through the TLAS, like mesh prototypes).
struct CurveInstanceRT {
  uint32_t curve_proto_idx{0};  // index into CurveProtoCollect::protos
  float o2w[12]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
};

// Curve prototypes referenced by PointInstancers + their placements, so a
// heavily-instanced curve prototype stores its hair geometry once (a curve BLAS)
// instead of baking world-space copies per instance.
struct CurveProtoCollect {
  std::vector<ProtoBuildReq> protos;             // curve prototype paths
  std::unordered_map<std::string, uint32_t> ids;  // dedup key -> protos index
  std::vector<CurveInstanceRT> instances;
};

}  // namespace lusdr
