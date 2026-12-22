// SPDX-License-Identifier: Apache-2.0
// lusdview --ribbon-curves: BasisCurves as analytic ray-facing ribbons.
//
// The authored spans of a curve prim (DrawCurvesCPU ctrl* fields; linear, or
// cubic bezier / bspline / catmullRom; nonperiodic, periodic or pinned) are
// converted to cubic Bezier, then split into quadratic Bezier segments within
// a fraction of the ribbon radius (the same span extraction and split as
// lusdrender -ribbonMode quad, tools/lusdrender/lusdr_core.cc). Each segment is
// traced by the ray-facing ribbon test (LightRT tri_rfribbon_isect_one, ported
// to the Vulkan and HIP kernels): a flat strip that always faces the ray,
// shaded with a round-tube normal. Curves with authored normals become
// oriented flat ribbons instead (LightRT tri_ribbon_isect_one): the strip
// spans +-r along normalize(N x T), so it faces N.
#pragma once

#include <cstdint>
#include <vector>

#include "render-material/gpu_scene.hh"

namespace lusdview {

struct RibbonSegments {
  // 11 floats per segment, or 15 when oriented (DrawRibbonCPU layout), world space
  std::vector<float> seg;
  bool oriented{false};        // authored normals: flat oriented ribbons
  std::vector<float> color;    // rgb at u = 0 and 1 of each segment (displayColor, or 0.5 grey)
  std::vector<float> opacity;  // at u = 0 and 1 of each segment (displayOpacity, or 1)
};

// Appends the world-space segments of `curves` (its ctrl* data and world
// matrix). Returns false when the prim has no usable control data.
bool BuildRibbonSegments(const DrawCurvesCPU& curves, RibbonSegments* out);

}  // namespace lusdview
