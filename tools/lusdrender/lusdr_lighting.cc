// SPDX-License-Identifier: Apache-2.0
// lusdrender — environment / IBL precompute (diffuse irradiance, prefiltered
// specular, BRDF LUT, lat-long sampling) and legacy light collection.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <atomic>
#include <functional>
#include <thread>
#include <vector>

#if defined(LUSDR_WITH_TEXTOOLS)
#include "envmap.h"
#endif

#include "c/lightusd-core-c.h"
#include "image-loader.hh"
#include "lusdr_context.hh"

namespace lusdr {

void AppendPowerCdf(std::vector<PreviewLight> *lights, std::vector<float> *cdf) {
  if (!lights || !cdf) return;
  cdf->clear();
  float sum = 0.0f;
  for (PreviewLight &light : *lights) {
    sum += std::max(0.0f, light.power);
    light.cdf = sum;
    cdf->push_back(sum);
  }
  if (sum > 0.0f) {
    for (float &v : *cdf) {
      v /= sum;
    }
    for (PreviewLight &light : *lights) {
      light.cdf /= sum;
    }
  }
}

Vec3 DirectionFromLatlong(float u, float v) {
  constexpr float kPi = 3.14159265358979323846f;
  float phi = (0.5f - u) * 2.0f * kPi;
  float theta = v * kPi;
  float st = std::sin(theta);
  return Normalize(Vec3{st * std::sin(phi), std::cos(theta), st * std::cos(phi)});
}

void LatlongUV(const Vec3 &dir, float *u, float *v) {
  constexpr float kPi = 3.14159265358979323846f;
  Vec3 d = Normalize(dir);
  float phi = std::atan2(d.x, d.z);
  float theta = std::acos(ClampFloat(d.y, -1.0f, 1.0f));
  if (u) *u = 0.5f - phi / (2.0f * kPi);
  if (v) *v = theta / kPi;
}

Vec3 EnvImage::Pixel(size_t i) const {
  if (!pixels.empty()) return pixels[i];
  const size_t x = i % size_t(width), y = i / size_t(width);
  const HalfTile &tile = packed_tiles[(y / 8) * ((size_t(width) + 7) / 8) + x / 8];
  const size_t at = (y % 8) * 8 + x % 8;
  const uint64_t *words = packed_bits.data() + tile.first;
  uint16_t h[3];
  for (int c = 0; c < 3; ++c) {
    const size_t bits = tile.bits[c], bit = at * bits;
    uint64_t v = 0;
    if (bits) {
      v = words[bit / 64] >> (bit % 64);
      if (bit % 64 + bits > 64) v |= words[bit / 64 + 1] << (64 - bit % 64);
      v &= (uint64_t(1) << bits) - 1;
      words += bits;  // 64 pixels: one word per bit
    }
    h[c] = uint16_t(tile.low[c] + v);
  }
  return Vec3{lu_half_to_float(h[0]) * half_scale.x, lu_half_to_float(h[1]) * half_scale.y,
              lu_half_to_float(h[2]) * half_scale.z};
}

// Tile rows are packed on several threads, then joined in order.
void EnvImage::PackHalf(const uint8_t *data, size_t channels) {
  const size_t w = size_t(width), h = size_t(height), rows = (h + 7) / 8;
  struct Row {
    std::vector<HalfTile> tiles;
    std::vector<uint64_t> bits;
  };
  std::vector<Row> packed(rows);
  auto pack_row = [&](size_t row) {
    Row &out = packed[row];
    out.tiles.reserve((w + 7) / 8);
    const size_t y0 = row * 8, y1 = std::min(h, y0 + 8);
    for (size_t x0 = 0; x0 < w; x0 += 8) {
      const size_t x1 = std::min(w, x0 + 8);
      HalfTile tile;
      tile.first = uint32_t(out.bits.size());
      for (size_t c = 0; c < 3; ++c) {
        uint16_t v[64];
        uint16_t lo = 0xffff, hi = 0;
        for (size_t y = y0; y < y1; ++y)
          for (size_t x = x0; x < x1; ++x) {
            uint16_t &code = v[(y - y0) * 8 + (x - x0)];
            std::memcpy(&code, data + ((y * w + x) * channels + (channels >= 3 ? c : 0)) * 2, 2);
            lo = std::min(lo, code);
            hi = std::max(hi, code);
          }
        size_t bits = 0;
        while ((unsigned(hi - lo) >> bits) != 0) ++bits;
        tile.low[c] = lo;
        tile.bits[c] = uint8_t(bits);
        const size_t base = out.bits.size();
        out.bits.resize(base + bits);
        for (size_t y = y0; bits && y < y1; ++y)
          for (size_t x = x0; x < x1; ++x) {
            const size_t at = (y - y0) * 8 + (x - x0), bit = at * bits;
            const uint64_t d = uint64_t(v[at] - lo);
            out.bits[base + bit / 64] |= d << (bit % 64);
            if (bit % 64 + bits > 64) out.bits[base + bit / 64 + 1] |= d >> (64 - bit % 64);
          }
      }
      out.tiles.push_back(tile);
    }
  };
  std::atomic<size_t> next{0};
  auto worker = [&]() {
    for (size_t row; (row = next.fetch_add(1)) < rows;) pack_row(row);
  };
  std::vector<std::thread> pool;
  const size_t threads = w * h < (size_t(1) << 20) ? 1 : std::min<size_t>(8, std::max(1u, std::thread::hardware_concurrency()));
  for (size_t t = 1; t < threads; ++t) pool.emplace_back(worker);
  worker();
  for (std::thread &t : pool) t.join();

  size_t words = 0;
  for (const Row &row : packed) words += row.bits.size();
  packed_tiles.clear();
  packed_bits.clear();
  packed_tiles.reserve(rows * ((w + 7) / 8));
  packed_bits.reserve(words);
  for (Row &row : packed) {
    const uint32_t base = uint32_t(packed_bits.size());
    for (HalfTile &tile : row.tiles) {
      tile.first += base;
      packed_tiles.push_back(tile);
    }
    packed_bits.insert(packed_bits.end(), row.bits.begin(), row.bits.end());
    row = Row();
  }
}

void EnvImage::DropFloatPixels() {
  if (half.empty() || half.size() != pixels.size() * 3 ||
      pixels.size() != size_t(width) * size_t(height))
    return;
  std::vector<Vec3>().swap(pixels);
  PackHalf(reinterpret_cast<const uint8_t *>(half.data()), 3);
  std::vector<uint16_t>().swap(half);
}

Vec3 SampleEnvNearest(const EnvImage &img, float u, float v) {
  if (img.width <= 0 || img.height <= 0 || img.PixelCount() == 0) {
    return Vec3{0.0f, 0.0f, 0.0f};
  }
  if (!std::isfinite(u) || !std::isfinite(v)) return Vec3{0, 0, 0};
  u = u - std::floor(u);
  v = ClampFloat(v, 0.0f, 1.0f);
  int x = int(std::floor(u * float(img.width))) % img.width;
  int y = std::min(img.height - 1, int(std::floor(v * float(img.height))));
  const size_t index = size_t(y) * size_t(img.width) + size_t(x);
  return index < img.PixelCount() ? img.Pixel(index) : Vec3{0, 0, 0};
}

// GL_LINEAR on a lat-long: wraps in u, clamps in v.
static Vec3 SampleEnvBilinear(const EnvImage &img, float u, float v) {
  if (img.width <= 0 || img.height <= 0 || img.PixelCount() == 0) {
    return Vec3{0.0f, 0.0f, 0.0f};
  }
  if (!std::isfinite(u) || !std::isfinite(v)) return Vec3{0, 0, 0};
  const float fx = (u - std::floor(u)) * float(img.width) - 0.5f;
  const float fy = ClampFloat(v, 0.0f, 1.0f) * float(img.height) - 0.5f;
  const int x0 = int(std::floor(fx)), y0 = int(std::floor(fy));
  const float tx = fx - float(x0), ty = fy - float(y0);
  auto at = [&](int x, int y) {
    x = ((x % img.width) + img.width) % img.width;
    y = std::min(img.height - 1, std::max(0, y));
    return img.Pixel(size_t(y) * size_t(img.width) + size_t(x));
  };
  return Lerp(Lerp(at(x0, y0), at(x0 + 1, y0), tx),
              Lerp(at(x0, y0 + 1), at(x0 + 1, y0 + 1), tx), ty);
}

Vec3 SampleEnv(const EnvImage &img, const Vec3 &dir) {
  float u = 0.0f;
  float v = 0.0f;
  LatlongUV(dir, &u, &v);
  return img.bilinear ? SampleEnvBilinear(img, u, v)
                      : SampleEnvNearest(img, u, v);
}

// Resample a light-probe image (mirroredBall = 2 / angular = 3) into latlong.
// For every latlong texel's direction, invert the probe projection -- both are
// expressed in the dome's local frame, photographed along -Z with +Y up, the
// same formulas lusdview's TexToolsProbeToEquirect uses -- and bilinearly
// sample the probe there. Any other format value passes through untouched.
EnvImage RemapProbeToLatlong(EnvImage &&env, int format) {
  if ((format != 2 && format != 3) || env.width <= 0 || env.height <= 0 ||
      env.pixels.empty()) {
    return std::move(env);
  }
  constexpr float kPi = 3.14159265358979323846f;
  const EnvImage src = std::move(env);
  auto bilinear = [&src](float u, float v) -> Vec3 {
    const float fx = u * float(src.width) - 0.5f;
    const float fy = v * float(src.height) - 0.5f;
    const int x0 = int(std::floor(fx));
    const int y0 = int(std::floor(fy));
    const float tx = fx - float(x0);
    const float ty = fy - float(y0);
    auto at = [&src](int x, int y) -> const Vec3 & {
      x = x < 0 ? 0 : (x >= src.width ? src.width - 1 : x);
      y = y < 0 ? 0 : (y >= src.height ? src.height - 1 : y);
      return src.pixels[size_t(y) * size_t(src.width) + size_t(x)];
    };
    const Vec3 a = Lerp(at(x0, y0), at(x0 + 1, y0), tx);
    const Vec3 b = Lerp(at(x0, y0 + 1), at(x0 + 1, y0 + 1), tx);
    return Lerp(a, b, ty);
  };
  EnvImage out;
  out.width = std::min(2048, std::max(256, 2 * src.width));
  out.height = out.width / 2;
  out.pixels.resize(size_t(out.width) * size_t(out.height));
  for (int y = 0; y < out.height; y++) {
    for (int x = 0; x < out.width; x++) {
      const Vec3 d = DirectionFromLatlong((float(x) + 0.5f) / float(out.width),
                                          (float(y) + 0.5f) / float(out.height));
      float u = 0.5f, v = 0.5f;
      if (format == 2) {
        // Mirrored ball: the ball normal reflecting `d` back to the camera is
        // normalize(d + (0,0,1)); its xy IS the position in the unit disc.
        const Vec3 n{d.x, d.y, d.z + 1.0f};
        const float len = Length(n);
        if (len > 1.0e-8f) {
          u = 0.5f + 0.5f * (n.x / len);
          v = 0.5f - 0.5f * (n.y / len);
        }
      } else {
        // Angular / light-probe (Debevec): image radius = angle from the
        // forward axis (-Z) / pi, the full sphere at the disc edge.
        const float z = ClampFloat(d.z, -1.0f, 1.0f);
        const float theta = std::acos(-z);
        const float lxy = std::sqrt(d.x * d.x + d.y * d.y);
        if (lxy > 1.0e-8f) {
          const float r = theta / kPi;
          u = 0.5f + 0.5f * r * (d.x / lxy);
          v = 0.5f - 0.5f * r * (d.y / lxy);
        }
      }
      out.pixels[size_t(y) * size_t(out.width) + size_t(x)] = bilinear(u, v);
    }
  }
  return out;
}


EnvImage ConvolveDiffuseEnv(const EnvImage &env, int width, int height) {
  constexpr float kPi = 3.14159265358979323846f;
  EnvImage out;
  out.width = width;
  out.height = height;
  out.pixels.resize(size_t(width) * size_t(height));
  const int theta_steps = 8;
  const int phi_steps = 16;
  for (int y = 0; y < height; y++) {
    for (int x = 0; x < width; x++) {
      Vec3 n = DirectionFromLatlong((float(x) + 0.5f) / float(width),
                                    (float(y) + 0.5f) / float(height));
      Vec3 up = (std::abs(n.y) < 0.999f) ? Vec3{0.0f, 1.0f, 0.0f}
                                         : Vec3{1.0f, 0.0f, 0.0f};
      Vec3 tangent = Normalize(Cross(up, n));
      Vec3 bitangent = Cross(n, tangent);
      Vec3 sum{0.0f, 0.0f, 0.0f};
      float weight_sum = 0.0f;
      for (int ti = 0; ti < theta_steps; ti++) {
        float theta = (float(ti) + 0.5f) / float(theta_steps) * 0.5f * kPi;
        float st = std::sin(theta);
        float ct = std::cos(theta);
        for (int pi = 0; pi < phi_steps; pi++) {
          float phi = (float(pi) + 0.5f) / float(phi_steps) * 2.0f * kPi;
          Vec3 h = Add(Add(Mul(tangent, std::cos(phi) * st),
                           Mul(bitangent, std::sin(phi) * st)),
                       Mul(n, ct));
          float w = ct * st;
          sum = Add(sum, Mul(SampleEnv(env, h), w));
          weight_sum += w;
        }
      }
      out.pixels[size_t(y) * size_t(width) + size_t(x)] = Div(sum, weight_sum);
    }
  }
  return out;
}

EnvImage PrefilterEnvMip(const EnvImage &env, int width, int height,
                         float roughness) {
  EnvImage out;
  out.width = width;
  out.height = height;
  out.pixels.resize(size_t(width) * size_t(height));
  int radius = std::max(0, int(std::round(roughness * 8.0f)));
  for (int y = 0; y < height; y++) {
    for (int x = 0; x < width; x++) {
      float u = (float(x) + 0.5f) / float(width);
      float v = (float(y) + 0.5f) / float(height);
      Vec3 sum{0.0f, 0.0f, 0.0f};
      float weight_sum = 0.0f;
      for (int yy = -radius; yy <= radius; yy++) {
        for (int xx = -radius; xx <= radius; xx++) {
          float du = float(xx) / float(std::max(1, width));
          float dv = float(yy) / float(std::max(1, height));
          float d2 = float(xx * xx + yy * yy);
          float sigma = std::max(1.0f, float(radius) * 0.5f);
          float w = radius == 0 ? 1.0f : std::exp(-d2 / (2.0f * sigma * sigma));
          sum = Add(sum, Mul(SampleEnvNearest(env, u + du, v + dv), w));
          weight_sum += w;
        }
      }
      out.pixels[size_t(y) * size_t(width) + size_t(x)] = Div(sum, weight_sum);
    }
  }
  return out;
}

float RadicalInverseVdc(uint32_t bits) {
  bits = (bits << 16u) | (bits >> 16u);
  bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
  bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
  bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
  bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
  return float(bits) * 2.3283064365386963e-10f;
}

Vec3 ImportanceSampleGGX(float xi0, float xi1, float roughness, const Vec3 &n) {
  constexpr float kPi = 3.14159265358979323846f;
  float a = roughness * roughness;
  float phi = 2.0f * kPi * xi0;
  float cos_theta = std::sqrt((1.0f - xi1) / (1.0f + (a * a - 1.0f) * xi1));
  float sin_theta = std::sqrt(std::max(0.0f, 1.0f - cos_theta * cos_theta));
  Vec3 h{std::cos(phi) * sin_theta, std::sin(phi) * sin_theta, cos_theta};
  Vec3 up = (std::abs(n.z) < 0.999f) ? Vec3{0.0f, 0.0f, 1.0f}
                                     : Vec3{1.0f, 0.0f, 0.0f};
  Vec3 tangent = Normalize(Cross(up, n));
  Vec3 bitangent = Cross(n, tangent);
  return Normalize(Add(Add(Mul(tangent, h.x), Mul(bitangent, h.y)), Mul(n, h.z)));
}

float GeometrySchlickGGX(float ndotv, float roughness) {
  float a = roughness;
  float k = (a * a) / 2.0f;
  return ndotv / std::max(1.0e-6f, ndotv * (1.0f - k) + k);
}

float GeometrySmith(float ndotv, float ndotl, float roughness) {
  return GeometrySchlickGGX(ndotv, roughness) *
         GeometrySchlickGGX(ndotl, roughness);
}

void BuildBrdfLut(int size, IblCache *ibl) {
  if (!ibl || size <= 0) return;
  ibl->brdf_size = size;
  ibl->brdf_lut.assign(size_t(size) * size_t(size) * 2, 0.0f);
  const uint32_t sample_count = 64;
  for (int y = 0; y < size; y++) {
    float roughness = (float(y) + 0.5f) / float(size);
    for (int x = 0; x < size; x++) {
      float ndotv = (float(x) + 0.5f) / float(size);
      Vec3 v{std::sqrt(std::max(0.0f, 1.0f - ndotv * ndotv)), 0.0f, ndotv};
      float a = 0.0f;
      float b = 0.0f;
      Vec3 n{0.0f, 0.0f, 1.0f};
      for (uint32_t i = 0; i < sample_count; i++) {
        Vec3 h = ImportanceSampleGGX(float(i) / float(sample_count),
                                     RadicalInverseVdc(i), roughness, n);
        Vec3 l = Normalize(Sub(Mul(h, 2.0f * Dot(v, h)), v));
        float ndotl = std::max(0.0f, l.z);
        float ndoth = std::max(0.0f, h.z);
        float vdoth = std::max(0.0f, Dot(v, h));
        if (ndotl > 0.0f) {
          float g = GeometrySmith(ndotv, ndotl, roughness);
          float g_vis = (g * vdoth) / std::max(1.0e-6f, ndoth * ndotv);
          float fc = std::pow(1.0f - vdoth, 5.0f);
          a += (1.0f - fc) * g_vis;
          b += fc * g_vis;
        }
      }
      size_t ofs = (size_t(y) * size_t(size) + size_t(x)) * 2;
      ibl->brdf_lut[ofs + 0] = a / float(sample_count);
      ibl->brdf_lut[ofs + 1] = b / float(sample_count);
    }
  }
}

// Build the IBL pyramids (diffuse irradiance + prefiltered specular mips + BRDF
// LUT) from a ready environment map. Shared by the legacy (tydra texture) and
// next (file / dome light) paths.
namespace {
bool g_ibl_envmap_backend = false;
}  // namespace

void SetIblBackendEnvmap(bool enabled) { g_ibl_envmap_backend = enabled; }

#if defined(LUSDR_WITH_TEXTOOLS)
// Vendored envmap-library IBL precompute (-ibl envmap): GGX prefilter,
// irradiance and BRDF LUT computed on cubes, resampled back to the lat-long
// EnvImages the integrator consumes. Same chain shape as the built-in path.
static bool BuildIblFromEnvTextools(EnvImage &&env, IblCache *ibl) {
  em_image src{};
  src.proj = EM_PROJ_EQUIRECT;
  src.width = env.width;
  src.height = env.height;
  src.channels = 3;
  src.faces = 1;
  src.data = &env.pixels[0].x;  // Vec3 = 3 contiguous floats

  auto cube_to_latlong = [](const em_image &cube, int dstW, EnvImage *out) {
    em_image eq{};
    if (!EM_OK(em_convert(nullptr, &cube, EM_PROJ_EQUIRECT, dstW, &eq))) {
      return false;
    }
    out->width = eq.width;
    out->height = eq.height;
    out->pixels.resize(size_t(eq.width) * size_t(eq.height));
    std::memcpy(&out->pixels[0].x, eq.data,
                out->pixels.size() * 3 * sizeof(float));
    em_image_free(nullptr, &eq);
    return true;
  };

  const int levels = 5;
  em_image spec[5];
  for (auto &l : spec) l = em_image{};
  bool ok = EM_OK(em_prefilter_specular(nullptr, &src, 64, levels, 64, spec));
  em_image irr{};
  if (ok) ok = EM_OK(em_irradiance_cube(nullptr, &src, 16, 256, &irr));
  if (ok) {
    ibl->prefiltered.assign(size_t(levels), EnvImage{});
    for (int l = 0; ok && l < levels; ++l) {
      ok = cube_to_latlong(spec[l], std::max(4, 64 >> l),
                           &ibl->prefiltered[size_t(l)]);
    }
  }
  if (ok) ok = cube_to_latlong(irr, 32, &ibl->diffuse);
  for (auto &l : spec) em_image_free(nullptr, &l);
  em_image_free(nullptr, &irr);
  if (!ok) return false;
  // Same [roughness][NdotV] row-major (scale, bias) layout as BuildBrdfLut.
  ibl->brdf_size = 64;
  ibl->brdf_lut.assign(size_t(64) * 64 * 2, 0.0f);
  em_brdf_lut(64, 1024, ibl->brdf_lut.data());
  ibl->env = std::move(env);
  ibl->valid = true;
  return true;
}
#endif  // LUSDR_WITH_TEXTOOLS

// ---------------------------------------------------------------------------
// Storm's dome-light maps (hdSt/shaders/domeLight.glslfx), for -usdrecordLook.
// Storm converts the lat-long to a cubemap of width/4 per face with a full mip
// chain; the irradiance map integrates a 180 x 64 (phi, theta) grid over a
// blurred mip; the prefilter has one level less than the cubemap, level m
// GGX-filtered at roughness m / (levels - 1) with 1024 Hammersley samples and
// filtered importance sampling (each sample reads the mip whose texel solid
// angle matches the sample's). The cubemap levels are kept here as lat-longs
// with the same texel density (width 4 * face size); lookups are bilinear and
// trilinear across levels, as Storm's GL samplers.
namespace {
bool g_ibl_storm = false;

void ParallelRows(int rows, const std::function<void(int)> &row_fn) {
  const int n = std::max(1, std::min<int>(16, int(std::thread::hardware_concurrency())));
  std::atomic<int> next{0};
  std::vector<std::thread> pool;
  for (int t = 0; t < n; ++t)
    pool.emplace_back([&]() {
      for (int y; (y = next.fetch_add(1)) < rows;) row_fn(y);
    });
  for (auto &t : pool) t.join();
}

Vec3 LatlongDir(float u, float v) {
  constexpr float kPi = 3.14159265358979323846f;
  // Inverse of LatlongUV (Storm: u = (atan2(z, x) + pi/2) / 2pi, v = acos(y)/pi).
  const float a = 2.0f * kPi * u - 0.5f * kPi;
  const float st = std::sin(v * kPi);
  return Vec3{std::cos(a) * st, std::cos(v * kPi), std::sin(a) * st};
}

// Storm's environment cubemap (DomeLight.Cubemap): six n x n faces, packed
// side by side (width 6n) in GL face order +X -X +Y -Y +Z -Z, texel (x, y)
// at GetCubemapVec's direction. Mips are GenerateMipmaps' 2x2 box.
Vec3 CubeFaceDir(int face, float u, float v) {
  const float a = 2.0f * u - 1.0f, b = 2.0f * v - 1.0f;
  switch (face) {
    case 0: return Normalize(Vec3{1.0f, -b, -a});
    case 1: return Normalize(Vec3{-1.0f, -b, a});
    case 2: return Normalize(Vec3{a, 1.0f, b});
    case 3: return Normalize(Vec3{a, -1.0f, -b});
    case 4: return Normalize(Vec3{a, -b, 1.0f});
    default: return Normalize(Vec3{-a, -b, -1.0f});
  }
}

EnvImage CubeFromLatlong(const EnvImage &env, int n) {
  EnvImage cube;
  cube.width = 6 * n;
  cube.height = n;
  cube.pixels.resize(size_t(cube.width) * size_t(n));
  ParallelRows(n, [&](int y) {
    for (int f = 0; f < 6; ++f)
      for (int x = 0; x < n; ++x)
        cube.pixels[size_t(y) * size_t(cube.width) + size_t(f * n + x)] =
            SampleEnv(env, CubeFaceDir(f, (float(x) + 0.5f) / float(n),
                                       (float(y) + 0.5f) / float(n)));
  });
  return cube;
}

EnvImage CubeDownsample2(const EnvImage &src) {
  const int n = src.height, m = std::max(1, n / 2);
  EnvImage out;
  out.width = 6 * m;
  out.height = m;
  out.pixels.resize(size_t(out.width) * size_t(m));
  for (int f = 0; f < 6; ++f)
    for (int y = 0; y < m; ++y)
      for (int x = 0; x < m; ++x) {
        Vec3 sum{0, 0, 0};
        for (int dy = 0; dy < 2; ++dy)
          for (int dx = 0; dx < 2; ++dx) {
            const int sx = std::min(n - 1, x * 2 + dx), sy = std::min(n - 1, y * 2 + dy);
            sum = Add(sum, src.pixels[size_t(sy) * size_t(src.width) + size_t(f * n + sx)]);
          }
        out.pixels[size_t(y) * size_t(out.width) + size_t(f * m + x)] = Mul(sum, 0.25f);
      }
  return out;
}

// GL cube lookup (major axis, then sc/tc), bilinear, clamped to the face.
Vec3 SampleCube(const EnvImage &cube, const Vec3 &d) {
  const float ax = std::fabs(d.x), ay = std::fabs(d.y), az = std::fabs(d.z);
  int face;
  float sc, tc, ma;
  if (ax >= ay && ax >= az) {
    face = d.x > 0 ? 0 : 1; ma = ax; sc = d.x > 0 ? -d.z : d.z; tc = -d.y;
  } else if (ay >= az) {
    face = d.y > 0 ? 2 : 3; ma = ay; sc = d.x; tc = d.y > 0 ? d.z : -d.z;
  } else {
    face = d.z > 0 ? 4 : 5; ma = az; sc = d.z > 0 ? d.x : -d.x; tc = -d.y;
  }
  const int n = cube.height;
  const float fx = ClampFloat((0.5f * (sc / ma + 1.0f)) * float(n) - 0.5f, 0.0f, float(n - 1));
  const float fy = ClampFloat((0.5f * (tc / ma + 1.0f)) * float(n) - 0.5f, 0.0f, float(n - 1));
  const int x0 = int(fx), y0 = int(fy);
  const int x1 = std::min(n - 1, x0 + 1), y1 = std::min(n - 1, y0 + 1);
  const float tx = fx - float(x0), ty = fy - float(y0);
  auto at = [&](int x, int y) {
    return cube.pixels[size_t(y) * size_t(cube.width) + size_t(face * n + x)];
  };
  return Lerp(Lerp(at(x0, y0), at(x1, y0), tx), Lerp(at(x0, y1), at(x1, y1), tx), ty);
}

Vec3 SampleCubeChain(const std::vector<EnvImage> &chain, const Vec3 &dir, float lod) {
  lod = ClampFloat(lod, 0.0f, float(chain.size() - 1));
  const size_t l0 = size_t(std::floor(lod));
  const size_t l1 = std::min(chain.size() - 1, l0 + 1);
  const Vec3 a = SampleCube(chain[l0], dir);
  if (l1 == l0) return a;
  return Lerp(a, SampleCube(chain[l1], dir), lod - float(l0));
}

Vec3 StormGgxSample(float xi0, float xi1, float roughness, const Vec3 &n) {
  constexpr float kPi = 3.14159265358979323846f;
  const float alpha = roughness * roughness;
  const float phi = 2.0f * kPi * xi0;
  const float cos_t = std::min(
      1.0f, std::sqrt((1.0f - xi1) / (1.0f + (alpha * alpha - 1.0f) * xi1)));
  const float sin_t = std::sqrt(std::max(0.0f, 1.0f - cos_t * cos_t));
  const Vec3 up = std::fabs(n.z) < 0.999f ? Vec3{0, 0, 1} : Vec3{1, 0, 0};
  const Vec3 tx = Normalize(Cross(up, n));
  const Vec3 ty = Normalize(Cross(n, tx));
  return Normalize(Add(Add(Mul(tx, sin_t * std::cos(phi)),
                           Mul(ty, sin_t * std::sin(phi))), Mul(n, cos_t)));
}
}  // namespace

void SetIblStorm(bool enabled) { g_ibl_storm = enabled; }

static bool BuildIblStorm(EnvImage &&env, IblCache *ibl) {
  constexpr float kPi = 3.14159265358979323846f;
  env.bilinear = true;
  const int cube = std::max(1, env.width / 4);
  const int cube_levels = int(std::floor(std::log2(float(cube)))) + 1;
  std::vector<EnvImage> chain;
  chain.push_back(CubeFromLatlong(env, cube));
  while (int(chain.size()) < cube_levels && chain.back().height > 1)
    chain.push_back(CubeDownsample2(chain.back()));

  // Irradiance (DomeLight.Irradiance), stored as a 64 x 32 lat-long.
  {
    const float delta_phi = 2.0f * kPi / 180.0f;
    const float delta_theta = 0.5f * kPi / 64.0f;
    const float mip = std::ceil(std::log2(4.0f * float(cube) * delta_phi /
                                          (2.0f * kPi)) + 2.0f);
    EnvImage irr;
    irr.width = 64;
    irr.height = 32;
    irr.bilinear = true;
    irr.pixels.resize(size_t(irr.width) * size_t(irr.height));
    ParallelRows(irr.height, [&](int y) {
      for (int x = 0; x < irr.width; ++x) {
        const Vec3 n = LatlongDir((float(x) + 0.5f) / float(irr.width),
                                  (float(y) + 0.5f) / float(irr.height));
        // Storm picks the up vector per cube face: +Z on the +-Y faces.
        const bool y_face = std::fabs(n.y) >= std::fabs(n.x) &&
                            std::fabs(n.y) >= std::fabs(n.z);
        Vec3 up = y_face ? Vec3{0, 0, 1} : Vec3{0, 1, 0};
        const Vec3 right = Normalize(Cross(up, n));
        up = Cross(n, right);
        Vec3 sum{0, 0, 0};
        int count = 0;
        for (int i = 0; i < 180; ++i) {
          const float phi = float(i) * delta_phi;
          const Vec3 t = Add(Mul(right, std::cos(phi)), Mul(up, std::sin(phi)));
          for (int j = 0; j < 64; ++j) {
            const float theta = float(j) * delta_theta;
            const Vec3 d = Add(Mul(n, std::cos(theta)), Mul(t, std::sin(theta)));
            sum = Add(sum, Mul(SampleCubeChain(chain, d, mip),
                               std::cos(theta) * std::sin(theta)));
            ++count;
          }
        }
        irr.pixels[size_t(y) * size_t(irr.width) + size_t(x)] =
            Mul(sum, kPi / float(count));
      }
    });
    ibl->diffuse = std::move(irr);
  }

  // Prefiltered specular (DomeLight.Prefilter).
  const int levels = std::max(cube_levels - 1, 1);
  const int face = std::max(1, cube / 2);
  constexpr uint32_t kSamples = 1024;
  const float omega_p = 4.0f * kPi / (6.0f * float(cube) * float(cube));
  ibl->prefiltered.assign(size_t(levels), EnvImage{});
  for (int m = 0; m < levels; ++m) {
    const float roughness = levels == 1 ? 0.0f : float(m) / float(levels - 1);
    const int dim = std::max(1, face >> m);
    EnvImage &out = ibl->prefiltered[size_t(m)];
    out.width = 4 * dim;
    out.height = 2 * dim;
    out.bilinear = true;
    out.pixels.resize(size_t(out.width) * size_t(out.height));
    ParallelRows(out.height, [&](int y) {
      for (int x = 0; x < out.width; ++x) {
        const Vec3 r = LatlongDir((float(x) + 0.5f) / float(out.width),
                                  (float(y) + 0.5f) / float(out.height));
        Vec3 color{0, 0, 0};
        if (roughness == 0.0f) {
          color = SampleCubeChain(chain, r, 0.0f);
        } else {
          float total = 0.0f;
          for (uint32_t i = 0; i < kSamples; ++i) {
            const Vec3 h = StormGgxSample(float(i) / float(kSamples),
                                          RadicalInverseVdc(i), roughness, r);
            const Vec3 l = Sub(Mul(h, 2.0f * Dot(r, h)), r);
            const float ndotl = ClampFloat(Dot(r, l), 0.0f, 1.0f);
            if (ndotl <= 0.0f) continue;
            const float ndoth = ClampFloat(Dot(r, h), 0.0f, 1.0f);
            const float vdoth = ClampFloat(Dot(r, h), 0.0f, 1.0f);
            const float a2 = roughness * roughness * roughness * roughness;
            const float den = ndoth * ndoth * (a2 - 1.0f) + 1.0f;
            const float d = a2 / (kPi * den * den);
            const float pdf = d * ndoth / (4.0f * vdoth) + 0.0001f;
            const float omega_s = 1.0f / (float(kSamples) * pdf);
            const float mip = std::max(0.5f * std::log2(omega_s / omega_p) + 1.0f, 0.0f);
            color = Add(color, Mul(SampleCubeChain(chain, l, mip), ndotl));
            total += ndotl;
          }
          if (total > 0.0f) color = Mul(color, 1.0f / total);
        }
        out.pixels[size_t(y) * size_t(out.width) + size_t(x)] = color;
      }
    });
  }
  ibl->prefiltered[0].lod_scale = float(levels);

  // BRDF LUT (DomeLight.BRDF): the same integrand as BuildBrdfLut with
  // Storm's 1024 samples, read bilinearly.
  {
    const int n = 128;
    ibl->brdf_size = n;
    ibl->brdf_bilinear = true;
    ibl->brdf_lut.assign(size_t(n) * size_t(n) * 2, 0.0f);
    ParallelRows(n, [&](int y) {
      const float roughness = (float(y) + 0.5f) / float(n);
      for (int x = 0; x < n; ++x) {
        const float nov = std::max((float(x) + 0.5f) / float(n), 0.001f);
        const Vec3 v{std::sqrt(1.0f - nov * nov), 0.0f, nov};
        float a = 0.0f, b = 0.0f;
        for (uint32_t i = 0; i < kSamples; ++i) {
          const Vec3 h = StormGgxSample(float(i) / float(kSamples),
                                        RadicalInverseVdc(i), roughness,
                                        Vec3{0, 0, 1});
          const Vec3 l = Sub(Mul(h, 2.0f * Dot(v, h)), v);
          const float ndotl = std::max(l.z, 0.0f);
          const float vdoth = std::max(Dot(v, h), 0.0f);
          const float ndoth = std::max(h.z, 0.0f);
          if (ndotl > 0.0f) {
            const float k = roughness * roughness / 2.0f;
            const float g = (ndotl / (ndotl * (1.0f - k) + k)) *
                            (nov / (nov * (1.0f - k) + k));
            const float g_vis = g * vdoth / (ndoth * nov);
            const float fc = std::pow(1.0f - vdoth, 5.0f);
            a += (1.0f - fc) * g_vis;
            b += fc * g_vis;
          }
        }
        const size_t ofs = (size_t(y) * size_t(n) + size_t(x)) * 2;
        ibl->brdf_lut[ofs] = a / float(kSamples);
        ibl->brdf_lut[ofs + 1] = b / float(kSamples);
      }
    });
  }
  ibl->env = std::move(env);
  ibl->valid = true;
  return true;
}

bool BuildIblFromEnv(EnvImage &&env, IblCache *ibl) {
  if (!ibl || env.width <= 0 || env.height <= 0 || env.PixelCount() == 0) {
    return false;
  }
  if (g_ibl_storm) return BuildIblStorm(std::move(env), ibl);
#if defined(LUSDR_WITH_TEXTOOLS)
  if (g_ibl_envmap_backend) {
    return BuildIblFromEnvTextools(std::move(env), ibl);
  }
#else
  (void)g_ibl_envmap_backend;
#endif
  ibl->env = std::move(env);
  ibl->diffuse = ConvolveDiffuseEnv(ibl->env, 32, 16);
  ibl->prefiltered.clear();
  const int levels = 5;
  for (int level = 0; level < levels; level++) {
    int w = std::max(4, 64 >> level);
    int h = std::max(2, 32 >> level);
    float roughness = float(level) / float(levels - 1);
    ibl->prefiltered.push_back(PrefilterEnvMip(ibl->env, w, h, roughness));
  }
  BuildBrdfLut(64, ibl);
  ibl->valid = true;
  return true;
}


// Decode a latlong map to scene-linear RGB, scaled by the dome's emission.
bool LoadEnvImageFromFile(const std::string &path, const Vec3 &scale,
                          EnvImage *out, bool lookup_only) {
  auto res = lightusd::image::LoadImageFromFile(path);
  if (!res) {
    std::cerr << "WARN: failed to load environment map: " << path << "\n";
    return false;
  }
  const lightusd::Image &img = res.value().image;
  if (img.width <= 0 || img.height <= 0 || img.channels <= 0 ||
      img.data.empty()) {
    return false;
  }
  const size_t n = size_t(img.width) * size_t(img.height);
  const size_t ch = size_t(img.channels);
  const bool floating = img.format == lightusd::Image::PixelFormat::Float;
  if ((floating && img.bpp != 16 && img.bpp != 32) ||
      (!floating && img.bpp != 8 && img.bpp != 16)) {
    std::cerr << "WARN: unsupported environment-map format: " << path << "\n";
    return false;
  }
  const size_t stride = size_t(img.bpp) / 8u;
  if (img.data.size() / stride / ch < n) return false;

  const auto read_channel = [&img, floating, stride](size_t index) {
    const uint8_t *p = img.data.data() + index * stride;
    if (stride == 4) {
      float value;
      std::memcpy(&value, p, sizeof(value));
      return value;
    }
    float encoded = float(p[0]) / 255.0f;
    if (stride == 2) {
      uint16_t value;
      std::memcpy(&value, p, sizeof(value));
      if (floating) return lu_half_to_float(value);
      encoded = float(value) / 65535.0f;
    }
    return encoded <= 0.04045f ? encoded / 12.92f
                                : std::pow((encoded + 0.055f) / 1.055f, 2.4f);
  };
  EnvImage e;
  e.width = img.width;
  e.height = img.height;
  if (lookup_only && floating && stride == 2 && !g_ibl_envmap_backend && !g_ibl_storm) {
    e.half_scale = scale;
    e.PackHalf(img.data.data(), ch);
    *out = std::move(e);
    return true;
  }
  e.pixels.resize(n);
  if (floating && stride == 2) {
    e.half.resize(n * 3);
    e.half_scale = scale;
    for (size_t i = 0; i < n; ++i)
      for (size_t c = 0; c < 3; ++c)
        std::memcpy(&e.half[i * 3 + c], img.data.data() + (i * ch + (ch >= 3 ? c : 0)) * 2, 2);
  }
  for (size_t i = 0; i < n; ++i) {
    const size_t index = i * ch;
    const float r = read_channel(index);
    const float g = ch >= 3 ? read_channel(index + 1) : r;
    const float b = ch >= 3 ? read_channel(index + 2) : r;
    e.pixels[i] = Vec3{r * scale.x, g * scale.y, b * scale.z};
  }
  *out = std::move(e);
  return true;
}

bool LoadBackPlateImage(const std::string &color_path,
                        const std::string &alpha_path,
                        const std::string &depth_path,
                        BackPlateImage *out) {
  if (!out || color_path.empty()) return false;
  auto load = [](const std::string &path, lightusd::Image *image) {
    if (path.empty()) return false;
    auto result = lightusd::image::LoadImageFromFile(path);
    if (!result) return false;
    *image = std::move(result.value().image);
    return image->width > 0 && image->height > 0 && image->channels > 0;
  };
  auto channel = [](const lightusd::Image &image, size_t pixel,
                    size_t component) {
    const size_t ch = size_t(image.channels);
    component = std::min(component, ch - 1);
    if (image.format == lightusd::Image::PixelFormat::Float &&
        image.bpp == 32) {
      const float *data = reinterpret_cast<const float *>(image.data.data());
      return data[pixel * ch + component];
    }
    return float(image.data[pixel * ch + component]) / 255.0f;
  };
  lightusd::Image color;
  if (!load(color_path, &color) ||
      !((color.format == lightusd::Image::PixelFormat::Float &&
         color.bpp == 32) || color.bpp == 8)) {
    std::cerr << "WARN: failed to load BackPlate image: " << color_path << "\n";
    return false;
  }
  BackPlateImage plate;
  plate.width = color.width;
  plate.height = color.height;
  const size_t count = size_t(plate.width) * size_t(plate.height);
  const size_t color_stride = size_t(color.channels) *
      ((color.format == lightusd::Image::PixelFormat::Float &&
        color.bpp == 32) ? sizeof(float) : sizeof(uint8_t));
  if (count > color.data.size() / color_stride) return false;
  plate.color.resize(count);
  const bool srgb = color.format != lightusd::Image::PixelFormat::Float;
  auto linear = [srgb](float value) {
    if (!srgb) return value;
    return value <= 0.04045f ? value / 12.92f
                            : std::pow((value + 0.055f) / 1.055f, 2.4f);
  };
  for (size_t i = 0; i < count; ++i) {
    plate.color[i] = {linear(channel(color, i, 0)),
                      linear(channel(color, i, 1)),
                      linear(channel(color, i, 2))};
    if (color.channels >= 4) {
      if (plate.alpha.empty()) plate.alpha.resize(count);
      plate.alpha[i] = channel(color, i, 3);
    }
  }
  auto load_scalar = [&](const std::string &path, std::vector<float> *dst) {
    if (path.empty()) return true;
    lightusd::Image image;
    if (!load(path, &image) || image.width != plate.width ||
        image.height != plate.height ||
        !((image.format == lightusd::Image::PixelFormat::Float &&
           image.bpp == 32) || image.bpp == 8)) {
      std::cerr << "WARN: BackPlate auxiliary image is invalid or has a "
                   "different resolution: " << path << "\n";
      return false;
    }
    const size_t stride = size_t(image.channels) *
        ((image.format == lightusd::Image::PixelFormat::Float &&
          image.bpp == 32) ? sizeof(float) : sizeof(uint8_t));
    if (count > image.data.size() / stride) return false;
    dst->resize(count);
    for (size_t i = 0; i < count; ++i) (*dst)[i] = channel(image, i, 0);
    return true;
  };
  if (!alpha_path.empty() && !load_scalar(alpha_path, &plate.alpha)) return false;
  if (!load_scalar(depth_path, &plate.depth)) return false;
  *out = std::move(plate);
  return true;
}

// Bilinear latlong lookup: longitude wraps, latitude clamps. The prefiltered
// mips are small (64x32 and below), so a nearest lookup showed every texel row
// as a ring in glossy reflections; Storm filters its prefiltered maps linearly.
Vec3 SampleEnvBilinear(const EnvImage &img, const Vec3 &dir) {
  if (img.width <= 0 || img.height <= 0 || img.PixelCount() == 0)
    return Vec3{0.0f, 0.0f, 0.0f};
  float u = 0.0f, v = 0.0f;
  LatlongUV(dir, &u, &v);
  if (!std::isfinite(u) || !std::isfinite(v)) return Vec3{0, 0, 0};
  const float fx = (u - std::floor(u)) * float(img.width) - 0.5f;
  const float fy = ClampFloat(v, 0.0f, 1.0f) * float(img.height) - 0.5f;
  const int x0 = int(std::floor(fx)), y0 = int(std::floor(fy));
  const float tx = fx - float(x0), ty = fy - float(y0);
  auto at = [&img](int x, int y) -> Vec3 {
    x %= img.width;
    if (x < 0) x += img.width;
    y = y < 0 ? 0 : (y >= img.height ? img.height - 1 : y);
    const size_t i = size_t(y) * size_t(img.width) + size_t(x);
    return i < img.PixelCount() ? img.Pixel(i) : Vec3{0, 0, 0};
  };
  return Lerp(Lerp(at(x0, y0), at(x0 + 1, y0), tx),
              Lerp(at(x0, y0 + 1), at(x0 + 1, y0 + 1), tx), ty);
}

Vec3 SampleIblMip(const std::vector<EnvImage> &mips, const Vec3 &dir,
                  float roughness) {
  if (mips.empty()) return Vec3{0.0f, 0.0f, 0.0f};
  float f = ClampFloat(roughness, 0.0f, 1.0f) * float(mips.size() - 1);
  // Storm: textureLod(prefilter, R, roughness * textureQueryLevels), so the
  // last level is reached before roughness 1.
  if (mips[0].lod_scale > 0.0f)
    f = std::min(ClampFloat(roughness, 0.0f, 1.0f) * mips[0].lod_scale,
                 float(mips.size() - 1));
  size_t l0 = size_t(std::floor(f));
  size_t l1 = std::min(mips.size() - 1, l0 + 1);
  float t = f - float(l0);
  return Lerp(SampleEnvBilinear(mips[l0], dir), SampleEnvBilinear(mips[l1], dir), t);
}

void SampleBrdfLut(const IblCache &ibl, float ndotv, float roughness, float *a,
                   float *b) {
  if (!a || !b || ibl.brdf_size <= 0 || ibl.brdf_lut.empty()) {
    if (a) *a = 1.0f;
    if (b) *b = 0.0f;
    return;
  }
  if (ibl.brdf_bilinear) {
    // HdGet_domeLightBRDF(vec2(NdotE, roughness)): GL_LINEAR, clamp to edge.
    const int n = ibl.brdf_size;
    const float fx = ClampFloat(ndotv, 0.0f, 1.0f) * float(n) - 0.5f;
    const float fy = ClampFloat(roughness, 0.0f, 1.0f) * float(n) - 0.5f;
    const int x0 = int(std::floor(fx)), y0 = int(std::floor(fy));
    const float tx = fx - float(x0), ty = fy - float(y0);
    auto lut = [&](int x, int y, int c) {
      x = std::min(n - 1, std::max(0, x));
      y = std::min(n - 1, std::max(0, y));
      return ibl.brdf_lut[(size_t(y) * size_t(n) + size_t(x)) * 2 + size_t(c)];
    };
    for (int c = 0; c < 2; ++c) {
      const float top = lut(x0, y0, c) + (lut(x0 + 1, y0, c) - lut(x0, y0, c)) * tx;
      const float bot = lut(x0, y0 + 1, c) + (lut(x0 + 1, y0 + 1, c) - lut(x0, y0 + 1, c)) * tx;
      (c ? *b : *a) = top + (bot - top) * ty;
    }
    return;
  }
  int x = std::min(ibl.brdf_size - 1,
                   std::max(0, int(ClampFloat(ndotv, 0.0f, 1.0f) *
                                   float(ibl.brdf_size))));
  int y = std::min(ibl.brdf_size - 1,
                   std::max(0, int(ClampFloat(roughness, 0.0f, 1.0f) *
                                   float(ibl.brdf_size))));
  size_t ofs = (size_t(y) * size_t(ibl.brdf_size) + size_t(x)) * 2;
  *a = ibl.brdf_lut[ofs + 0];
  *b = ibl.brdf_lut[ofs + 1];
}








}  // namespace lusdr
