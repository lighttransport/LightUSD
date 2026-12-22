// SPDX-License-Identifier: Apache-2.0
// lusdview --subd-direct, rasterized views: the limit surface as a small
// per-patch triangle grid.
//
// The ray tracers intersect DrawSubdCPU's Bezier patches directly and report
// hits on the control cage. Raster passes need triangles, so each patch is
// evaluated on an (n+1) x (n+1) grid (2 n^2 triangles). Every grid vertex is
// mapped to the cage triangle holding its face parameter, exactly as a ray hit
// is (raytrace.comp subdCageHit), and takes that triangle's interpolated
// attributes (uv, display color/opacity, geomprops, tangents); position and
// normal come from the patch. Triangles are grouped by the base face's
// submesh, so materials and GeomSubsets are unchanged.
#pragma once

#include <cstddef>
#include <string>

#include "render-material/gpu_scene.hh"

namespace lusdview {

// Grid cells per patch side: LUSDVIEW_SUBD_RASTER_GRID (1..8, default 2).
int SubdRasterGrid();

// Builds the raster mesh of `cage` (which must carry subd patches and
// triFace/triSlots for its triangles). Scalar fields (names, transforms,
// flags) are copied; deformation data (morphs, skinning) and LODs are not,
// matching --subd-direct's static-mesh scope. Returns false with a reason.
bool BuildSubdRasterMesh(const DrawMeshCPU& cage, int grid, DrawMeshCPU* out,
                         std::string* why);

}  // namespace lusdview
