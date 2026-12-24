// SPDX-License-Identifier: Apache-2.0
// See ribbon_curves.hh. Mirrors ExtractBasisCurveSpans / SplitSpanToQuadratics
// in tools/lusdrender/lusdr_core.cc (ray-facing kind, and the oriented kind
// when normals are authored).

#include "ribbon_curves.hh"

#include <algorithm>
#include <cmath>

namespace lusdview {

namespace {

enum : uint8_t { kLinear = 0, kCubic = 1 };
enum : uint8_t { kBezier = 0, kBSpline = 1, kCatmullRom = 2 };
enum : uint8_t { kNonperiodic = 0, kPeriodic = 1, kPinned = 2 };
// tydra Interpolation
enum : uint8_t { kConstant = 0, kUniform = 1, kVertex = 2, kFaceVarying = 3, kVarying = 4 };

struct Span {
  float p[4][3];
  float w0, w1;  // world-space widths at the span ends
  float t0{0.0f}, t1{1.0f};  // the piece's range of the source span's parameter
  float b0[3]{}, b1[3]{};    // oriented: half-width bitangents at the ends
};

void BasisWeights(uint8_t basis, float t, float w[4]) {
  const float t2 = t * t, t3 = t2 * t;
  if (basis == kBSpline) {
    w[0] = (1 - 3 * t + 3 * t2 - t3) / 6;
    w[1] = (3 * t3 - 6 * t2 + 4) / 6;
    w[2] = (-3 * t3 + 3 * t2 + 3 * t + 1) / 6;
    w[3] = t3 / 6;
  } else if (basis == kCatmullRom) {
    w[0] = 0.5f * (-t3 + 2 * t2 - t);
    w[1] = 0.5f * (3 * t3 - 5 * t2 + 2);
    w[2] = 0.5f * (-3 * t3 + 4 * t2 + t);
    w[3] = 0.5f * (t3 - t2);
  } else {
    const float s = 1 - t;
    w[0] = s * s * s;
    w[1] = 3 * t * s * s;
    w[2] = 3 * t2 * s;
    w[3] = t3;
  }
}

size_t PointIndex(uint8_t basis, uint8_t wrap, size_t n, size_t i) {
  if (wrap == kPeriodic) return n ? i % n : 0;
  if (wrap == kPinned && basis != kBezier) {
    const size_t dup = basis == kBSpline ? 2u : 1u;
    if (i < dup) return 0;
    if (i >= n + dup) return n ? n - 1 : 0;
    return i - dup;
  }
  return std::min(i, n ? n - 1 : 0);
}

size_t SpanCount(uint8_t type, uint8_t basis, uint8_t wrap, size_t n) {
  if (type == kLinear) {
    if (wrap == kPeriodic && n >= 3) return n;
    return n >= 2 ? n - 1 : 0;
  }
  const bool bezier = basis == kBezier;
  if (wrap == kPeriodic)
    return n >= 3 && (!bezier || n % 3 == 0) ? (bezier ? n / 3 : n) : 0;
  if (wrap == kPinned && !bezier) {
    const size_t dup = basis == kBSpline ? 2u : 1u;
    return n >= 2 ? (n + 2 * dup) - 3 : 0;
  }
  if (n < 4 || (bezier && (n - 4) % 3 != 0)) return 0;
  return bezier ? (n - 4) / 3 + 1 : n - 3;
}

size_t VaryingCount(uint8_t type, uint8_t wrap, size_t n, size_t spans) {
  if (type == kLinear) return n;
  if (wrap == kPeriodic) return spans;
  return spans + 1;
}

// Cubic span -> quadratic segments (depth <= 4). The tolerance is the larger
// of 5% of the radius (silhouette wobble on thick tubes) and 0.2% of the span
// chord (sub-pixel unless one span fills hundreds of pixels): a radius-only
// bound splits thin hair strands far below pixel size.
void SplitToQuadratics(const Span& s, int depth, std::vector<Span>* out) {
  const float* p0 = s.p[0];
  const float* p1 = s.p[1];
  const float* p2 = s.p[2];
  const float* p3 = s.p[3];
  float third2 = 0.0f, chord2 = 0.0f;
  for (int a = 0; a < 3; ++a) {
    const float d = p3[a] - 3 * p2[a] + 3 * p1[a] - p0[a];
    third2 += d * d;
    chord2 += (p3[a] - p0[a]) * (p3[a] - p0[a]);
  }
  // Largest distance, at equal parameters, between the cubic and the two
  // quadratics below: |third difference| / 54 (LightRT formal/LightRT/Ribbon/
  // Split.lean split_error).
  const float err = std::sqrt(third2) / 54.0f;
  const float rAvg = 0.25f * (s.w0 + s.w1);
  const float tol = std::max(0.05f * std::max(rAvg, 1.0e-5f),
                             2.0e-3f * std::sqrt(chord2));
  const bool accept = err <= tol || depth >= 4 ||
                      chord2 <= 1.0e-24f;
  if (accept) {
    // Two quadratics that keep the cubic's end tangents (a = p0 + 3/4
    // (p1 - p0), b = p3 + 3/4 (p2 - p3)) and meet at m = (a + b) / 2 on the
    // segment between their inner controls: tangent-continuous at m and, for
    // a C1 source spline, across spans -- one quadratic through
    // (3 (p1 + p2) - (p0 + p3)) / 4 creases at every joint.
    Span l = s, r = s;
    for (int a = 0; a < 3; ++a) {
      const float qa = p0[a] + 0.75f * (p1[a] - p0[a]);
      const float qb = p3[a] + 0.75f * (p2[a] - p3[a]);
      const float m = 0.5f * (qa + qb);
      l.p[0][a] = p0[a]; l.p[1][a] = qa; l.p[2][a] = m;
      r.p[0][a] = m; r.p[1][a] = qb; r.p[2][a] = p3[a];
    }
    const float wm = 0.5f * (s.w0 + s.w1);
    l.w1 = wm;
    r.w0 = wm;
    l.t1 = r.t0 = 0.5f * (s.t0 + s.t1);
    out->push_back(l);
    out->push_back(r);
    return;
  }
  Span l = s, r = s;
  for (int a = 0; a < 3; ++a) {
    const float b0 = 0.5f * (p0[a] + p1[a]), b1 = 0.5f * (p1[a] + p2[a]),
                b2 = 0.5f * (p2[a] + p3[a]);
    const float c0 = 0.5f * (b0 + b1), c1 = 0.5f * (b1 + b2);
    const float d0 = 0.5f * (c0 + c1);
    l.p[1][a] = b0; l.p[2][a] = c0; l.p[3][a] = d0;
    r.p[0][a] = d0; r.p[1][a] = c1; r.p[2][a] = b2;
  }
  const float wm = 0.5f * (s.w0 + s.w1);
  l.w1 = wm;
  r.w0 = wm;
  l.t1 = r.t0 = 0.5f * (s.t0 + s.t1);
  SplitToQuadratics(l, depth + 1, out);
  SplitToQuadratics(r, depth + 1, out);
}

}  // namespace

bool BuildRibbonSegments(const DrawCurvesCPU& c, RibbonSegments* out) {
  if (!out || !c.hasControl()) return false;
  const std::vector<float>& P = c.ctrlPoints;
  const size_t npts = P.size() / 3;
  const float* m = c.world;
  // World scale of widths: the cube root of the linear part's |det|.
  const float det =
      m[0] * (m[5] * m[10] - m[6] * m[9]) - m[4] * (m[1] * m[10] - m[2] * m[9]) +
      m[8] * (m[1] * m[6] - m[2] * m[5]);
  const float scale = std::cbrt(std::fabs(det)) > 0.0f ? std::cbrt(std::fabs(det)) : 1.0f;
  const std::vector<float>& W = c.ctrlWidths;
  const std::vector<float>& N = c.ctrlNormals;
  const uint8_t type = c.ctrlType, basis = c.ctrlBasis, wrap = c.ctrlWrap;
  // Normals transform by the inverse transpose; the cofactor matrix is
  // proportional to it, and only the direction matters.
  const float nm[9] = {m[5] * m[10] - m[6] * m[9], m[6] * m[8] - m[4] * m[10],
                       m[4] * m[9] - m[5] * m[8],  m[2] * m[9] - m[1] * m[10],
                       m[0] * m[10] - m[2] * m[8], m[1] * m[8] - m[0] * m[9],
                       m[1] * m[6] - m[2] * m[5],  m[2] * m[4] - m[0] * m[6],
                       m[0] * m[5] - m[1] * m[4]};
  const bool oriented = N.size() >= 3;
  out->oriented = oriented;
  size_t cursor = 0, varyingCursor = 0;
  std::vector<Span> quads;
  for (size_t ci = 0; ci < c.ctrlCounts.size(); ++ci) {
    const size_t n = c.ctrlCounts[ci];
    if (cursor + n > npts) break;
    const size_t spans = SpanCount(type, basis, wrap, n);
    for (size_t sp = 0; sp < spans; ++sp) {
      Span span;
      size_t idx[4];
      if (type == kLinear) {
        const size_t i0 = cursor + sp;
        const size_t i1 = wrap == kPeriodic && n >= 3 ? cursor + (sp + 1) % n : cursor + sp + 1;
        for (int a = 0; a < 3; ++a) {
          const float q0 = P[i0 * 3 + a], q3 = P[i1 * 3 + a];
          span.p[0][a] = q0;
          span.p[1][a] = (2 * q0 + q3) / 3;
          span.p[2][a] = (q0 + 2 * q3) / 3;
          span.p[3][a] = q3;
        }
        idx[0] = idx[1] = i0 - cursor;
        idx[2] = idx[3] = i1 - cursor;
      } else {
        const size_t step = basis == kBezier ? 3u : 1u;
        float q[4][3];
        for (int j = 0; j < 4; ++j) {
          idx[j] = PointIndex(basis, wrap, n, sp * step + size_t(j));
          for (int a = 0; a < 3; ++a) q[j][a] = P[(cursor + idx[j]) * 3 + a];
        }
        for (int a = 0; a < 3; ++a) {
          if (basis == kBSpline) {
            span.p[0][a] = (q[0][a] + 4 * q[1][a] + q[2][a]) / 6;
            span.p[1][a] = (2 * q[1][a] + q[2][a]) / 3;
            span.p[2][a] = (q[1][a] + 2 * q[2][a]) / 3;
            span.p[3][a] = (q[1][a] + 4 * q[2][a] + q[3][a]) / 6;
          } else if (basis == kCatmullRom) {
            span.p[0][a] = q[1][a];
            span.p[1][a] = q[1][a] + (q[2][a] - q[0][a]) / 6;
            span.p[2][a] = q[2][a] - (q[3][a] - q[1][a]) / 6;
            span.p[3][a] = q[2][a];
          } else {
            for (int j = 0; j < 4; ++j) span.p[j][a] = q[j][a];
          }
        }
      }
      for (int j = 0; j < 4; ++j) {
        float w[3];
        for (int a = 0; a < 3; ++a)
          w[a] = m[a] * span.p[j][0] + m[4 + a] * span.p[j][1] + m[8 + a] * span.p[j][2] + m[12 + a];
        for (int a = 0; a < 3; ++a) span.p[j][a] = w[a];
      }
      // Primvar V (dim floats per element, `interp` elements) at the span
      // parameter t. False when V is empty.
      auto evalAt = [&](const std::vector<float>& V, uint8_t interp, size_t dim, float t,
                        float* o) -> bool {
        const size_t count = V.size() / dim;
        for (size_t a = 0; a < dim; ++a) o[a] = 0.0f;
        if (count == 0) return false;
        auto tuple = [&](size_t i, float wgt) {
          const size_t k = std::min(i, count - 1);
          for (size_t a = 0; a < dim; ++a) o[a] += wgt * V[k * dim + a];
        };
        if (interp == kConstant || count == 1) {
          tuple(0, 1.0f);
        } else if (interp == kUniform) {
          tuple(ci, 1.0f);
        } else if (interp == kVarying || interp == kFaceVarying) {
          const size_t nv = VaryingCount(type, wrap, n, spans);
          tuple(varyingCursor + sp, 1.0f - t);
          tuple(varyingCursor + (wrap == kPeriodic ? (sp + 1) % nv : sp + 1), t);
        } else if (type == kLinear) {
          tuple(cursor + idx[0], 1.0f - t);
          tuple(cursor + idx[3], t);
        } else {
          float wv[4];
          BasisWeights(basis, t, wv);
          for (int k = 0; k < 4; ++k) tuple(cursor + idx[k], wv[k]);
        }
        return true;
      };
      auto widthAt = [&](float t) -> float {
        float w;
        return evalAt(W, c.ctrlWidthsInterp, 1, t, &w) ? w : 0.02f;
      };
      span.w0 = widthAt(0.0f) * scale;
      span.w1 = widthAt(1.0f) * scale;
      const size_t first = quads.size();
      SplitToQuadratics(span, 0, &quads);
      for (size_t q = first; q < quads.size(); ++q) {
        for (int e = 0; e < 2; ++e) {
          const float t = e ? quads[q].t1 : quads[q].t0;
          float col[3], op;
          if (!evalAt(c.ctrlColors, c.ctrlColorsInterp, 3, t, col))
            col[0] = col[1] = col[2] = 0.5f;
          if (!evalAt(c.ctrlOpacities, c.ctrlOpacitiesInterp, 1, t, &op)) op = 1.0f;
          for (int a = 0; a < 3; ++a) out->color.push_back(std::max(0.0f, col[a]));
          out->opacity.push_back(std::min(std::max(op, 0.0f), 1.0f));
        }
      }
      if (!oriented) continue;
      // World-space authored normal at the span parameter t (same element
      // classes as the widths; normalized, 0 when degenerate).
      auto normalAt = [&](float t, float o[3]) {
        float acc[3];
        evalAt(N, c.ctrlNormalsInterp, 3, t, acc);
        for (int a = 0; a < 3; ++a)
          o[a] = nm[a] * acc[0] + nm[3 + a] * acc[1] + nm[6 + a] * acc[2];
        const float l = std::sqrt(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
        for (int a = 0; a < 3; ++a) o[a] = l > 1e-20f ? o[a] / l : 0.0f;
      };
      // Each quadratic's half-width bitangents at its ends: r normalize(N x T)
      // (the quadratic's end tangents are continuous across pieces, so the
      // strip is too).
      for (size_t q = first; q < quads.size(); ++q) {
        Span& s = quads[q];
        for (int e = 0; e < 2; ++e) {
          float nrm[3], tan[3];
          normalAt(e ? s.t1 : s.t0, nrm);
          for (int a = 0; a < 3; ++a)
            tan[a] = e ? s.p[2][a] - s.p[1][a] : s.p[1][a] - s.p[0][a];
          float b[3] = {nrm[1] * tan[2] - nrm[2] * tan[1], nrm[2] * tan[0] - nrm[0] * tan[2],
                        nrm[0] * tan[1] - nrm[1] * tan[0]};
          const float l = std::sqrt(b[0] * b[0] + b[1] * b[1] + b[2] * b[2]);
          const float r = std::max(1.0e-5f, 0.5f * (e ? s.w1 : s.w0));
          float* dst = e ? s.b1 : s.b0;
          for (int a = 0; a < 3; ++a) dst[a] = l > 1e-20f ? b[a] / l * r : 0.0f;
        }
      }
    }
    for (const Span& q : quads) {
      for (int j = 0; j < 3; ++j)
        for (int a = 0; a < 3; ++a) out->seg.push_back(q.p[j][a]);
      if (oriented) {
        out->seg.insert(out->seg.end(), q.b0, q.b0 + 3);
        out->seg.insert(out->seg.end(), q.b1, q.b1 + 3);
      } else {
        out->seg.push_back(std::max(1.0e-5f, 0.5f * q.w0));
        out->seg.push_back(std::max(1.0e-5f, 0.5f * q.w1));
      }
    }
    quads.clear();
    cursor += n;
    varyingCursor += VaryingCount(type, wrap, n, spans);
  }
  return !out->seg.empty();
}

}  // namespace lusdview
