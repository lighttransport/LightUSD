// SPDX-License-Identifier: Apache-2.0
//
// Shared helpers for tydra passes that read authored physics values and
// transforms from a composed Stage (usd-to-mjcf, simready-lint). Header-only.
#pragma once

#include <cmath>
#include <string>
#include <vector>

#include "eval/xform-eval.hh"
#include "layer/prim-spec.hh"
#include "layer/layer.hh"
#include "stage/stage.hh"
#include "types/value.hh"

namespace lightusd {
namespace tydra {
namespace phys {

// ---------------------------------------------------------------- value access
inline bool Num(const Value* v, double* out) {
  if (!v) return false;
  if (const double* p = v->as_double()) return *out = *p, true;
  if (const float* p = v->as_float()) return *out = *p, true;
  if (const int32_t* p = v->as_int()) return *out = *p, true;
  return false;
}

// A face vertex count or index read as double: a negative (malformed) value
// becomes 0 for a count, so the face is skipped, and out of range for an index.
inline size_t FaceCount(double v) { return v > 0 ? static_cast<size_t>(v) : 0; }
inline size_t FaceIndex(double v) {
  return v >= 0 ? static_cast<size_t>(v) : static_cast<size_t>(-1);
}

// 2..4 component vectors, quaternions (w, x, y, z) included.
inline bool Vec(const Value* v, size_t n, double* out) {
  if (!v) return false;
  const double* d = nullptr;
  const float* f = nullptr;
  switch (n) {
    case 2: d = v->as_double2(); f = v->as_float2(); break;
    case 3: d = v->as_double3(); f = v->as_float3(); break;
    case 4: d = v->as_double4(); f = v->as_float4(); break;
    default: return false;
  }
  if (d) { for (size_t i = 0; i < n; ++i) out[i] = d[i]; return true; }
  if (f) { for (size_t i = 0; i < n; ++i) out[i] = f[i]; return true; }
  return false;
}

inline std::vector<double> Arr(const Value* v) {
  std::vector<double> r;
  if (!v) return r;
  if (auto a = v->as_double_array()) { r.assign(a.begin(), a.end()); return r; }
  if (auto a = v->as_float_array()) { r.assign(a.begin(), a.end()); return r; }
  if (auto a = v->as_int_array()) { r.assign(a.begin(), a.end()); return r; }
  return r;
}

inline const Value* Prop(const UsdPrim& p, const char* name) { return p.GetPropertyValue(name); }

inline bool GetNum(const UsdPrim& p, const char* name, double* out) { return Num(Prop(p, name), out); }

/// The number authored on `p`; false for a schema fallback.
inline bool GetAuthoredNum(const UsdPrim& p, const char* name, double* out) {
  return p.HasAuthoredProperty(name) && GetNum(p, name, out);
}

inline std::string GetTok(const UsdPrim& p, const char* name) {
  const Value* v = Prop(p, name);
  if (!v) return {};
  if (auto t = v->as_token()) return std::string(*t);
  if (auto s = v->as_string()) return std::string(*s);
  return {};
}

inline bool GetBool(const UsdPrim& p, const char* name, bool* out) {
  const Value* v = Prop(p, name);
  if (!v) return false;
  if (const bool* b = v->as_bool()) return *out = *b, true;
  return false;
}

/// `si` (kg/m^3) in the units of the stage.
inline double DefaultDensity(const Stage& stage, double si) {
  const StageMeta& meta = stage.GetMeta();
  const double meters = meta.metersPerUnit, kilograms = meta.kilogramsPerUnit;
  if (!(meters > 0) || !(kilograms > 0) || !std::isfinite(meters) || !std::isfinite(kilograms)) return si;
  if (meters == 1 && kilograms == 1) return si;
  return si * meters * meters * meters / kilograms;
}

/// True when `path` lies below a native instance. Such a prim is visited by Stage::TraverseInstanceProxies, but
/// OpenUSD ignores opinions authored there, so tools must not write overrides for it.
inline bool BelowInstance(const Stage& stage, const std::string& path) {
  const Layer* layer = stage.GetRootLayer();
  if (!layer) return false;
  for (size_t slash = path.rfind('/'); slash != std::string::npos && slash > 0; slash = path.rfind('/', slash - 1)) {
    const PrimSpec* spec = layer->prim_at_path(path.substr(0, slash));
    if (spec && spec->meta().instanceable) return true;
  }
  return false;
}

inline std::vector<std::string> Targets(const UsdPrim& p, const char* rel) {
  std::vector<std::string> out;
  if (const std::vector<Path>* t = p.GetRelationship(rel))
    for (const Path& x : *t) out.push_back(x.str());
  return out;
}


// --------------------------------------------------------------------- matrix
// USD matrices are row-major with row vectors: p' = p * M, translation in row 3.
struct Mat { double m[16]; };

inline Mat Identity() { Mat r{}; r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1; return r; }

inline Mat Mul(const Mat& a, const Mat& b) {
  Mat r{};
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) {
      double s = 0;
      for (int k = 0; k < 4; ++k) s += a.m[i * 4 + k] * b.m[k * 4 + j];
      r.m[i * 4 + j] = s;
    }
  return r;
}

inline bool Invert(const Mat& a, Mat* out) {
  double inv[16];
  const double* m = a.m;
  inv[0] = m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
  inv[4] = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
  inv[8] = m[4]*m[9]*m[15] - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
  inv[12] = -m[4]*m[9]*m[14] + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
  inv[1] = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
  inv[5] = m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
  inv[9] = -m[0]*m[9]*m[15] + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
  inv[13] = m[0]*m[9]*m[14] - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
  inv[2] = m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
  inv[6] = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
  inv[10] = m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
  inv[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];
  inv[3] = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
  inv[7] = m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
  inv[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9] + m[4]*m[1]*m[11] - m[4]*m[3]*m[9] - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
  inv[15] = m[0]*m[5]*m[10] - m[0]*m[6]*m[9] - m[4]*m[1]*m[10] + m[4]*m[2]*m[9] + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];
  const double det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
  if (std::fabs(det) < 1e-300) return false;
  for (int i = 0; i < 16; ++i) out->m[i] = inv[i] / det;
  return true;
}


}  // namespace phys
}  // namespace tydra
}  // namespace lightusd
