// SPDX-License-Identifier: Apache-2.0
// lusdrender — the `core` lazy-loader pipeline: streamed geometry/material/volume
// /curve collection, instancing split, parallel triangle streaming + BVH build,
// next light/IBL setup, camera resolve, and the RunRTPreviewCore driver.
#include "tydra/curve-varying.hh"
#include "lusdr_thread.hh"
#include "lusdr_host.hh"
#include <future>
#include <algorithm>
#if !defined(_WIN32)
#include <unistd.h>
#endif
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/minijson.hh"
#include "crate/crate-data-source.hh"
#include <cstdlib>
#include <memory>

#include "c/lightusd-mtlx.h"
#include "image-loader.hh"
#include "ptex_atlas.hh"   // lusdview::BuildPtexAtlas (Ptex face atlas)
#include "ptx-loader.hh"
#include "image-writer.hh"
#include "layer/asset-anchor.hh"   // AssetAnchorPath
#include "eval/value-clip.hh"
#include "eval/xform-eval.hh"
#include "schema/geom-boundable.hh"
#include "resolver/asset-resolver.hh"
#include "schema/usd-shade.hh"  // GetInheritedBoundMaterialPath
#include "schema/usd-render.hh"
#include "schema/usd-geom-camera.hh"
#include "schema/usd-skel.hh"
#include "types/value-view.hh"
#include "tsd/tinysubdiv.hh"
#include "tydra/openpbr-params-converter.hh"
#include "tydra/render-converter.hh"
#include "tydra/render-extract.hh"
#include "tydra/openpbr-params.hh"
#include "tydra/materialx.hh"
#include "tydra/texture-util.hh"
#include "tydra/vol/volume-field.hh"
#include "usdVol.hh"
#include "lusdr_gsplat_cycles.hh"
#include "build_gate.hh"
#include "lusdr_context.hh"
#include "lusdr_subd.hh"
#include "lusdr_generated.hh"
#include "lusdr_rt_lod.hh"
#include "lightrt_mtlx_bridge.hh"
#include "usdlux_color.hh"

namespace lusdr {

namespace {
// -usdrecordNormals: polygonal meshes without (valid) authored normals get
// smooth normals, as Storm generates them, instead of flat ones.
// Storm shades subdivisionScheme = "none" meshes without normals flat, and
// smooths the cage of subdivided ones.
std::atomic<bool> g_smooth_fallback_normals{false};
bool MeshSchemeIsNone(const lightusd::UsdPrim &prim) {
  const lightusd::Value *v = prim.GetPropertyValue("subdivisionScheme");
  const auto token = v ? v->as_token() : nullptr;
  return token && *token == "none";
}
}  // namespace

void SetSmoothFallbackNormals(bool smooth) {
  g_smooth_fallback_normals.store(smooth, std::memory_order_relaxed);
}

namespace {

struct MeshIntAttributeCore {
  lightusd::tydra::ValueArrayRead<int32_t> values;
  lightusd::tydra::ValueArrayRead<int32_t> indices;
  std::string interpolation;
  bool valid{false};

  bool TupleIndex(size_t point, size_t corner, size_t face,
                  size_t* index) const {
    if (!index) return false;
    size_t slot = point;
    if (interpolation == "constant") slot = 0;
    else if (interpolation == "uniform") slot = face;
    else if (interpolation == "faceVarying") slot = corner;
    else if (interpolation != "vertex" && interpolation != "varying")
      return false;
    if (!indices.empty()) {
      if (slot >= indices.size() || indices[slot] < 0) return false;
      slot = static_cast<size_t>(indices[slot]);
    }
    if (slot >= values.size()) return false;
    *index = slot;
    return true;
  }
};

MeshIntAttributeCore ReadMeshIntAttributeCore(
    const lightusd::UsdPrim& prim, const std::string& name,
    const lightusd::EvalOptions& options, size_t point_count,
    size_t corner_count, size_t face_count) {
  MeshIntAttributeCore out;
  if (!lightusd::tydra::ReadIntArray(prim, name.c_str(), options, &out.values) ||
      out.values.empty()) return out;
  (void)lightusd::tydra::ReadIntArray(prim, (name + ":indices").c_str(),
                                      options, &out.indices);
  const auto* spec = prim.GetPrimSpec();
  const auto* meta = spec ? spec->property_meta(name) : nullptr;
  if (meta && !meta->interpolation.empty()) {
    out.interpolation = meta->interpolation;
  } else {
    const size_t count = out.indices.empty() ? out.values.size()
                                             : out.indices.size();
    out.interpolation = count == point_count    ? "vertex"
                        : count == corner_count ? "faceVarying"
                        : face_count > 1 && count == face_count ? "uniform"
                        : count == 1            ? "constant"
                                                : "";
  }
  out.valid = !out.interpolation.empty();
  return out;
}

}  // namespace

bool ReadFloatArrayViewLazy(const lightusd::UsdPrim &prim,
                            const char *name, double time,
                            lightusd::tydra::ValueArrayRead<float> *out) {
  return lightusd::tydra::ReadFloatArray(prim, name, time, out);
}

GaussianDcReader::GaussianDcReader(const lightusd::UsdPrim& prim,
                                   const std::string& name, double time,
                                   size_t particles) {
  if (name.empty() || !particles) return;
  const auto* value = prim.GetPropertyValue(name);
  const bool animated = !std::isnan(time) && prim.HasTimeSamples(name);
  if (!animated && value && !lightusd::CanBorrowLazyFlat(*value) &&
      lightusd::ReadLazyFloat3Range(*value, 0, 0, nullptr)) {
    ranged_ = value;
    elements_ = value->array_size();
    stride_ = elements_ / particles;
    return;
  }
  static const uint64_t kMaxDecodedShBytes = [] {
    uint64_t cap = uint64_t(128) << 20;
#if defined(_SC_PHYS_PAGES) && defined(_SC_PAGESIZE)
    const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    if (pages > 0 && page > 0)
      cap = std::max(cap, uint64_t(pages) * uint64_t(page) / 8);
#endif
    return cap;
  }();
  auto oversized = [](const lightusd::Value* v) {
    return v && v->is_lazy() && !lightusd::CanBorrowLazyFlat(*v) &&
           v->array_size() > kMaxDecodedShBytes / (3 * sizeof(float));
  };
  bool skip = !animated && oversized(value);
  // Interpolation may materialize either neighbour. Check before evaluation.
  if (animated) {
    const auto times = prim.GetTimeSampleTimes(name);
    auto hi = std::lower_bound(times.begin(), times.end(), time);
    if (hi != times.end()) skip = oversized(prim.GetValueAtTime(name, *hi));
    if (hi != times.begin() && (hi == times.end() || *hi != time))
      skip |= oversized(prim.GetValueAtTime(name, *std::prev(hi)));
  }
  if (skip) {
    std::cerr << "Gaussian splat: skipping oversized SH payload at "
              << prim.GetPath().str() << "; using fallback color.\n";
    return;
  }
  if (ReadFloatArrayViewLazy(prim, name.c_str(), time, &full_)) {
    elements_ = full_.size() / 3;
    stride_ = elements_ / particles;
  }
}

const float* GaussianDcReader::get(size_t particle) {
  if (!stride_ || particle > (elements_ - 1) / stride_) return nullptr;
  const size_t index = particle * stride_;
  if (!ranged_) return full_.begin() + index * 3;
  if (index < first_ || index - first_ >= window_.size() / 3) {
    first_ = index;
    const size_t count = std::min(size_t(8192), elements_ - first_);
    window_.resize(count * 3);
    if (!lightusd::ReadLazyFloat3Range(*ranged_, first_, count, window_.data())) {
      stride_ = 0;
      return nullptr;
    }
  }
  return window_.data() + (index - first_) * 3;
}

bool ReadIntArrayViewLazy(const lightusd::UsdPrim &prim,
                          const char *name, double time,
                          lightusd::tydra::ValueArrayRead<int32_t> *out) {
  return lightusd::tydra::ReadIntArray(prim, name, time, out);
}

std::vector<float> ReadFloatArrayLazy(const lightusd::UsdPrim &prim,
                                      const char *name, double time) {
  return lightusd::tydra::ReadFloatArrayCopy(prim, name, time);
}

std::vector<int32_t> ReadIntArrayLazy(const lightusd::UsdPrim &prim,
                                      const char *name, double time) {
  return lightusd::tydra::ReadIntArrayCopy(prim, name, time);
}

std::vector<int64_t> ReadInt64ArrayLazy(const lightusd::UsdPrim &prim,
                                        const char *name, double time) {
  return lightusd::tydra::ReadInt64ArrayCopy(prim, name, time);
}

bool PointInstanceHidden(size_t index, size_t instance_count,
                         const std::vector<int64_t> &ids,
                         const std::unordered_set<int64_t> &hidden) {
  if (hidden.empty()) return false;
  if (ids.size() == instance_count) return hidden.count(ids[index]) != 0;
  if (index > static_cast<size_t>(std::numeric_limits<int64_t>::max())) {
    return false;
  }
  return hidden.count(static_cast<int64_t>(index)) != 0;
}

std::vector<std::string> ReadTokenArrayCore(
    const lightusd::UsdPrim &prim, const char *name) {
  const lightusd::Value *v = prim.GetPropertyValue(name);
  if (!v) return {};
  if (const auto arr = v->as_token_array()) return {arr.begin(), arr.end()};
  if (auto tok = v->as_token()) return {*tok};
  if (auto str = v->as_string()) return {*str};
  return {};
}

std::unordered_map<std::string, float> GatherBlendShapeWeightsCore(
    const lightusd::Stage &stage, double time) {
  std::unordered_map<std::string, float> weights;
  stage.Traverse([&](const lightusd::UsdPrim &prim) {
    if (!lightusd::IsSkelAnimation(prim)) return true;
    const std::vector<std::string> names =
        ReadTokenArrayCore(prim, "blendShapes");
    if (names.empty()) return true;
    lightusd::AttributeEval eval(&stage);
    eval.SetTime(time);
    lightusd::EvalResult result = eval.Eval(prim, "blendShapeWeights");
    if (!result.success || !result.value.is_array()) return true;
    const auto arr = result.value.view().as_float_array();
    if (!arr) return true;
    const size_t n = std::min(names.size(), arr->size());
    for (size_t i = 0; i < n; ++i) weights[names[i]] = (*arr)[i];
    return true;
  });
  return weights;
}

std::vector<Vec3> ComputeBlendShapeOffsetsCore(
    const lightusd::Stage *stage, const lightusd::UsdPrim &mesh,
    const std::unordered_map<std::string, float> &weights, size_t npts) {
  if (!stage || npts == 0) return {};
  const std::vector<lightusd::Path> *targets =
      mesh.GetRelationship("skel:blendShapeTargets");
  if (!targets || targets->empty()) return {};

  const std::vector<std::string> names =
      ReadTokenArrayCore(mesh, "skel:blendShapes");
  if (weights.empty()) return {};

  std::vector<Vec3> offsets(npts, Vec3{0.0f, 0.0f, 0.0f});
  bool any = false;
  for (size_t ti = 0; ti < targets->size(); ++ti) {
    lightusd::UsdPrim shape_prim = stage->GetPrimAtPath((*targets)[ti]);
    if (!shape_prim.IsValid()) continue;
    const std::string shape_name =
        (ti < names.size() && !names[ti].empty()) ? names[ti] : shape_prim.GetName();
    auto wit = weights.find(shape_name);
    if (wit == weights.end() || wit->second == 0.0f) continue;

    lightusd::BlendShapeData data;
    if (!lightusd::GetBlendShapeData(*stage, shape_prim, &data)) continue;
    const size_t n = data.offsets.size() / 3;
    if (data.hasPointIndices && !data.pointIndices.empty()) {
      const size_t m = std::min(n, data.pointIndices.size());
      for (size_t i = 0; i < m; ++i) {
        const int32_t pi = data.pointIndices[i];
        if (pi < 0 || static_cast<size_t>(pi) >= npts) continue;
        offsets[static_cast<size_t>(pi)] =
            Add(offsets[static_cast<size_t>(pi)],
                Mul(Vec3{data.offsets[i * 3 + 0], data.offsets[i * 3 + 1],
                         data.offsets[i * 3 + 2]},
                    wit->second));
        any = true;
      }
    } else {
      const size_t m = std::min(n, npts);
      for (size_t i = 0; i < m; ++i) {
        offsets[i] = Add(offsets[i],
                         Mul(Vec3{data.offsets[i * 3 + 0],
                                  data.offsets[i * 3 + 1],
                                  data.offsets[i * 3 + 2]},
                             wit->second));
        any = true;
      }
    }
  }
  return any ? offsets : std::vector<Vec3>();
}

float ReadCamFloatCore(const lightusd::UsdPrim &prim, const char *name,
                       float fallback);

// -subdiv: uniform refinement level for meshes with an authored
// subdivisionScheme other than "none" (0 = off). Set once per run.
static int g_subdivision_level = 0;
static int g_sphere_subdivisions = 4;
static bool g_openusd_sphere = false;
static bool g_openusd_primitive_tessellation = false;
void SetPreviewSubdivisionLevel(int level) { g_subdivision_level = level; }
int PreviewSubdivisionLevel() { return g_subdivision_level; }
void SetPreviewSphereSubdivisions(int level, bool openusd_sphere,
                                  bool openusd_primitive_tessellation) {
  g_openusd_sphere = openusd_sphere;
  g_openusd_primitive_tessellation = openusd_primitive_tessellation;
  g_sphere_subdivisions = std::max(0, std::min(level, 6));
}
int PreviewSphereSubdivisions() { return g_sphere_subdivisions; }

namespace {

bool ToU32(const lightusd::tydra::ValueArrayRead<int32_t> &in,
           std::vector<uint32_t> *out) {
  out->resize(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] < 0) return false;
    (*out)[i] = uint32_t(in[i]);
  }
  return true;
}

// Uniformly refine `points`/`counts`/`indices` (an authored subdivision
// surface) into `out`, carrying the primary UV set and the base-face id of
// every refined face. Returns false (mesh left unrefined) when the mesh is
// polygonal, deformed (skinned/blend-shaped meshes refine per frame
// elsewhere), or refinement fails.
bool RefineSubdivisionMeshCore(const lightusd::UsdPrim &prim,
                               const lightusd::tydra::ValueArrayRead<float> &points,
                               const lightusd::tydra::ValueArrayRead<int32_t> &counts,
                               const lightusd::tydra::ValueArrayRead<int32_t> &indices,
                               const lightusd::tydra::MeshFloatAttribute *st,
                               double time, GeneratedMeshCore *out,
                               std::vector<uint32_t> *face_source,
                               const std::vector<MtlxGeomPropRequest>* requests) {
  const int level = g_subdivision_level;
  if (level <= 0) return false;
  if (requests && !requests->empty()) {
    size_t corner_bound = indices.size();
    for (int i = 0; i < std::min(level, lightusd::tsd::kMaxLevel); ++i) {
      if (corner_bound > SIZE_MAX / 4) return false;
      corner_bound *= 4;
    }
    if (requests->size() > SIZE_MAX / 32 ||
        corner_bound > SIZE_MAX / (requests->size() * 32))
      return false;
    std::string budget_error;
    if (MemBudget::Get().WouldExceed(
            corner_bound * requests->size() * 32, &budget_error)) {
      std::cerr << "Skipping subdivision because MaterialX primvar channels "
                   "exceed the memory budget: "
                << budget_error << "\n";
      return false;
    }
  }
  const lightusd::Value *scheme_value =
      prim.GetPropertyValue("subdivisionScheme");
  const auto scheme_token = scheme_value ? scheme_value->as_token() : nullptr;
  if (!scheme_token) return false;
  const std::string scheme(scheme_token->data(), scheme_token->size());
  if (scheme == "none") return false;

  lightusd::tsd::Options options;
  options.level = std::min(level, lightusd::tsd::kMaxLevel);
  if (scheme == "loop") options.scheme = lightusd::tsd::Scheme::Loop;
  else if (scheme == "bilinear") options.scheme = lightusd::tsd::Scheme::Bilinear;
  else options.scheme = lightusd::tsd::Scheme::CatmullClark;

  std::vector<uint32_t> u_counts, u_indices;
  if (!ToU32(counts, &u_counts) || !ToU32(indices, &u_indices)) return false;
  lightusd::tsd::MeshView view;
  view.points = &points[0];
  view.num_points = uint32_t(points.size() / 3);
  view.face_vertex_counts = u_counts.data();
  view.num_faces = uint32_t(u_counts.size());
  view.face_vertex_indices = u_indices.data();
  view.num_face_vertex_indices = uint32_t(u_indices.size());

  const std::vector<int32_t> crease_indices =
      ReadIntArrayLazy(prim, "creaseIndices", time);
  const std::vector<int32_t> crease_lengths =
      ReadIntArrayLazy(prim, "creaseLengths", time);
  const std::vector<float> crease_sharpnesses =
      ReadFloatArrayLazy(prim, "creaseSharpnesses", time);
  const std::vector<int32_t> corner_indices =
      ReadIntArrayLazy(prim, "cornerIndices", time);
  const std::vector<float> corner_sharpnesses =
      ReadFloatArrayLazy(prim, "cornerSharpnesses", time);
  const std::vector<int32_t> hole_indices =
      ReadIntArrayLazy(prim, "holeIndices", time);
  if (!crease_indices.empty() && !crease_lengths.empty()) {
    view.crease_indices = crease_indices.data();
    view.num_crease_indices = uint32_t(crease_indices.size());
    view.crease_lengths = crease_lengths.data();
    view.num_crease_lengths = uint32_t(crease_lengths.size());
    view.crease_sharpnesses = crease_sharpnesses.data();
    view.num_crease_sharpnesses = uint32_t(crease_sharpnesses.size());
  }
  if (!corner_indices.empty() &&
      corner_sharpnesses.size() == corner_indices.size()) {
    view.corner_indices = corner_indices.data();
    view.num_corners = uint32_t(corner_indices.size());
    view.corner_sharpnesses = corner_sharpnesses.data();
  }
  if (!hole_indices.empty()) {
    view.hole_indices = hole_indices.data();
    view.num_holes = uint32_t(hole_indices.size());
  }

  // Primary UV set: faceVarying (optionally indexed) or per-point.
  std::vector<float> uv_values;
  std::vector<uint32_t> uv_corner_index;
  lightusd::tsd::FVarChannelView fvar;
  lightusd::tsd::VertexPrimvarView vprim;
  bool uv_fvar = false, uv_vertex = false;
  if (st && st->components == 2 && !st->values.empty()) {
    uv_values.assign(st->values.begin(), st->values.end());
    if (st->interpolation == "faceVarying") {
      uv_corner_index.resize(u_indices.size());
      bool ok = true;
      for (size_t c = 0; c < u_indices.size() && ok; ++c) {
        size_t tuple = 0;
        ok = st->TupleIndex(u_indices[c], c, 0, &tuple) &&
             tuple < uv_values.size() / 2;
        uv_corner_index[c] = uint32_t(tuple);
      }
      if (ok) {
        fvar.values = uv_values.data();
        fvar.num_values = uint32_t(uv_values.size() / 2);
        fvar.indices = uv_corner_index.data();
        fvar.stride = 2;
        uv_fvar = true;
      }
    } else if ((st->interpolation == "vertex" ||
                st->interpolation == "varying") &&
               st->indices.empty() &&
               uv_values.size() == size_t(view.num_points) * 2) {
      vprim.values = uv_values.data();
      vprim.stride = 2;
      vprim.varying = st->interpolation == "varying";
      uv_vertex = true;
    }
  }

  struct GeomPropInput {
    size_t components{1};
    bool integer{false};
    bool valid{false};
    bool constant_or_uniform{false};
    MeshIntAttributeCore ints;
    lightusd::tydra::MeshFloatAttribute floats;
    std::vector<float> vertex_values;
    std::vector<uint32_t> corner_indices;
    int fvar_channel{-1};
    int vertex_channel{-1};
  };
  std::vector<GeomPropInput> geomprop_inputs(requests ? requests->size() : 0);
  std::vector<lightusd::tsd::FVarChannelView> fvar_channels;
  std::vector<lightusd::tsd::VertexPrimvarView> vertex_channels;
  int uv_fvar_channel = -1;
  int uv_vertex_channel = -1;
  if (uv_fvar) {
    uv_fvar_channel = 0;
    fvar_channels.push_back(fvar);
  }
  if (uv_vertex) {
    uv_vertex_channel = 0;
    vertex_channels.push_back(vprim);
  }
  lightusd::EvalOptions geom_eval;
  geom_eval.time = lightusd::TimeQuery::Numeric(time);
  geom_eval.follow_connections = false;
  std::vector<size_t> face_by_corner(u_indices.size(), 0);
  size_t face_corner = 0;
  for (size_t face = 0; face < u_counts.size(); ++face) {
    for (uint32_t c = 0; c < u_counts[face] && face_corner < face_by_corner.size();
         ++c, ++face_corner)
      face_by_corner[face_corner] = face;
  }
  if (requests) {
    for (size_t request_index = 0; request_index < requests->size();
         ++request_index) {
      const MtlxGeomPropRequest& request = (*requests)[request_index];
      GeomPropInput& input = geomprop_inputs[request_index];
      input.integer = request.integer;
      switch (static_cast<lusdview::MaterialXGeomPropType>(request.type)) {
        case lusdview::MaterialXGeomPropType::Float:
        case lusdview::MaterialXGeomPropType::Integer:
        case lusdview::MaterialXGeomPropType::Boolean: input.components = 1; break;
        case lusdview::MaterialXGeomPropType::Vector2: input.components = 2; break;
        case lusdview::MaterialXGeomPropType::Color3:
        case lusdview::MaterialXGeomPropType::Vector3: input.components = 3; break;
        case lusdview::MaterialXGeomPropType::Color4:
        case lusdview::MaterialXGeomPropType::Vector4: input.components = 4; break;
      }
      const std::string name = request.name.rfind("primvars:", 0) == 0
                                   ? request.name : "primvars:" + request.name;
      if (input.integer) {
        input.ints = ReadMeshIntAttributeCore(
            prim, name, geom_eval, view.num_points, u_indices.size(),
            u_counts.size());
        input.valid = input.ints.valid;
        input.constant_or_uniform = input.ints.interpolation == "constant" ||
                                    input.ints.interpolation == "uniform";
        if (input.constant_or_uniform) {
          for (size_t face = 0; face < u_counts.size(); ++face) {
            size_t tuple = 0;
            if (!input.ints.TupleIndex(0, 0, face, &tuple)) {
              input.valid = false;
              break;
            }
          }
        }
        // Integer and boolean values are categorical. Refine only their
        // constant and per-face forms; vertex values have no defined linear
        // subdivision interpolation.
        if (!input.constant_or_uniform) input.valid = false;
      } else {
        input.valid = lightusd::tydra::ReadMeshFloatAttribute(
            prim, name, geom_eval, input.components, view.num_points,
            u_indices.size(), &input.floats, u_counts.size());
        if (input.floats.interpolation == "constant" ||
            input.floats.interpolation == "uniform") {
          input.constant_or_uniform = true;
          for (size_t face = 0; face < u_counts.size(); ++face) {
            size_t tuple = 0;
            if (!input.floats.TupleIndex(0, 0, face, &tuple)) {
              input.valid = false;
              break;
            }
          }
        } else if (input.floats.interpolation == "faceVarying") {
          input.corner_indices.resize(u_indices.size());
          for (size_t corner = 0; corner < u_indices.size(); ++corner) {
            size_t tuple = 0;
            if (!input.floats.TupleIndex(u_indices[corner], corner,
                                         face_by_corner[corner], &tuple) ||
                tuple > UINT32_MAX) {
              input.valid = false;
              break;
            }
            input.corner_indices[corner] = uint32_t(tuple);
          }
          if (input.valid) {
            input.fvar_channel = static_cast<int>(fvar_channels.size());
            fvar_channels.push_back(lightusd::tsd::FVarChannelView{
                &input.floats.values[0],
                uint32_t(input.floats.values.size() / input.components),
                input.corner_indices.data(), uint32_t(input.components)});
          }
        } else if (input.floats.interpolation == "vertex" ||
                   input.floats.interpolation == "varying") {
          input.vertex_values.resize(size_t(view.num_points) * input.components);
          for (size_t point = 0; point < view.num_points; ++point) {
            size_t tuple = 0;
            if (!input.floats.TupleIndex(point, 0, 0, &tuple)) {
              input.valid = false;
              break;
            }
            for (size_t component = 0; component < input.components; ++component)
              input.vertex_values[point * input.components + component] =
                  input.floats.values[tuple * input.components + component];
          }
          if (input.valid) {
            input.vertex_channel = static_cast<int>(vertex_channels.size());
            vertex_channels.push_back(lightusd::tsd::VertexPrimvarView{
                input.vertex_values.data(), uint32_t(input.components),
                input.floats.interpolation == "varying"});
          }
        }
      }
    }
  }

  lightusd::tsd::RefinedMesh refined;
  std::string err;
  if (lightusd::tsd::Refine(view,
                            fvar_channels.empty() ? nullptr : fvar_channels.data(),
                            uint32_t(fvar_channels.size()),
                            vertex_channels.empty() ? nullptr : vertex_channels.data(),
                            uint32_t(vertex_channels.size()),
                            options, &refined, &err) !=
      lightusd::tsd::Result::Success) {
    std::cerr << "WARN: subdivision failed for " << prim.GetPath().str()
              << ": " << err << "\n";
    return false;
  }
  out->points = std::move(refined.points);
  out->counts.assign(refined.face_vertex_counts.begin(),
                     refined.face_vertex_counts.end());
  out->indices.assign(refined.face_vertex_indices.begin(),
                      refined.face_vertex_indices.end());
  out->normals.clear();
  out->uvs.clear();
  if (uv_fvar && uv_fvar_channel >= 0 &&
      size_t(uv_fvar_channel) < refined.fvar.size()) {
    out->uvs = std::move(refined.fvar[size_t(uv_fvar_channel)]);
    out->uvs_facevarying = true;
  } else if (uv_vertex && uv_vertex_channel >= 0 &&
             size_t(uv_vertex_channel) < refined.vertex_primvars.size()) {
    out->uvs = std::move(refined.vertex_primvars[size_t(uv_vertex_channel)]);
    out->uvs_facevarying = false;
  }
  out->geomprops.resize(geomprop_inputs.size());
  out->geomprop_valid.assign(geomprop_inputs.size(), uint8_t(0));
  size_t refined_corner = 0;
  for (size_t face = 0; face < refined.face_vertex_counts.size(); ++face) {
    const size_t source_face = face < refined.face_source.size()
                                   ? refined.face_source[face] : SIZE_MAX;
    const uint32_t corner_count = refined.face_vertex_counts[face];
    for (uint32_t local_corner = 0; local_corner < corner_count;
         ++local_corner, ++refined_corner) {
      if (refined_corner >= refined.face_vertex_indices.size()) break;
      const size_t point = refined.face_vertex_indices[refined_corner];
      for (size_t property = 0; property < geomprop_inputs.size(); ++property) {
        const GeomPropInput& input = geomprop_inputs[property];
        if (!input.valid || source_face >= u_counts.size()) continue;
        float value[4] = {0, 0, 0, 0};
        if (input.integer) {
          size_t tuple = 0;
          if (!input.ints.TupleIndex(0, 0, source_face, &tuple)) continue;
          value[0] = float(input.ints.values[tuple]);
        } else if (input.constant_or_uniform) {
          size_t tuple = 0;
          if (!input.floats.TupleIndex(0, 0, source_face, &tuple)) continue;
          for (size_t component = 0; component < input.components; ++component)
            value[component] = input.floats.values[
                tuple * input.components + component];
        } else if (input.fvar_channel >= 0 &&
                   size_t(input.fvar_channel) < refined.fvar.size()) {
          const auto& values = refined.fvar[size_t(input.fvar_channel)];
          const size_t value_index = refined_corner * input.components;
          if (value_index > values.size() ||
              values.size() - value_index < input.components) continue;
          for (size_t component = 0; component < input.components; ++component)
            value[component] = values[value_index + component];
        } else if (input.vertex_channel >= 0 &&
                   size_t(input.vertex_channel) < refined.vertex_primvars.size()) {
          const auto& values =
              refined.vertex_primvars[size_t(input.vertex_channel)];
          const size_t value_index = point * input.components;
          if (value_index > values.size() ||
              values.size() - value_index < input.components) continue;
          for (size_t component = 0; component < input.components; ++component)
            value[component] = values[value_index + component];
        } else {
          continue;
        }
        std::vector<float>& property_values = out->geomprops[property];
        if (property_values.empty())
          property_values.assign(refined.face_vertex_indices.size() * 4, 0.0f);
        std::copy(value, value + 4, property_values.begin() +
                                      static_cast<ptrdiff_t>(refined_corner * 4));
        out->geomprop_valid[property] = 1;
      }
    }
  }
  *face_source = std::move(refined.face_source);
  return true;
}

}  // namespace

bool RefinePreviewMeshCore(
    const lightusd::UsdPrim &prim,
    const lightusd::tydra::ValueArrayRead<float> &points,
    const lightusd::tydra::ValueArrayRead<int32_t> &counts,
    const lightusd::tydra::ValueArrayRead<int32_t> &indices,
    const lightusd::tydra::MeshFloatAttribute *st, double time,
    GeneratedMeshCore *out, std::vector<uint32_t> *face_source) {
  return RefineSubdivisionMeshCore(prim, points, counts, indices, st, time,
                                   out, face_source, nullptr);
}

// Templated on the output buffer type so the flat path can stream into plain
// std::vector (ctx.tris) while the instanced path streams into the budget-tracked
// Blas FloatVec/TriVec (so the big instanced geometry is capped/pooled).
template <class FVec, class TVec>
void AddRTPreviewMeshCore(const lightusd::UsdPrim &prim,
                          const lightusd::Stage *stage,
                          const std::unordered_map<std::string, float> *blend_weights,
                          const matrix4d &world, lusdr::Purpose purpose,
                          uint32_t purpose_mask, double time,
                          const Vec3 &base_color, int32_t tex_id,
                          int32_t normal_tex_id, float roughness, float metallic,
                          const ScalarTex &rough_tex, const ScalarTex &metal_tex,
                          const Vec3 &emission, int32_t emission_tex_id,
                          float occlusion, const ScalarTex &occ_tex,
                          const ScalarTex &opacity_tex, float opacity_threshold,
                          float clearcoat, float clearcoat_roughness,
                          const ScalarTex &clearcoat_tex,
                          const ScalarTex &clearcoat_rough_tex,
                          const Vec3 &specular_color, int32_t specular_tex_id,
                          float ior, uint8_t use_specular_workflow,
                          const std::array<UvXform, kRtTexUvLaneCount> &uv_xforms,
                          bool want_uvs,
                          bool force_uvs,
                          FVec *vertices, TVec *tris, FVec *tri_uvs,
                          Bounds *bounds, RTPreviewStats *stats,
                          const std::string &preferred_uv = std::string(),
                          // Face whitelist by AUTHORED face id (GeomSubset job
                          // split); null/empty = emit every face.
                          const std::vector<char> *face_mask = nullptr,
                          bool purpose_cull = false,
                          TriMat *out_job_mat = nullptr, float opacity = 1.0f,
                          bool want_colors = false, ByteVec *tri_colors = nullptr,
                          bool want_normals = false, FVec *tri_normals = nullptr,
                          // Indexed geometry (Phase 2b): when out_uverts != null,
                          // emit 1x unique verts + 3 vertex indices/tri (offset by
                          // *io_vbase) instead of writing the de-indexed soup.
                          FVec *out_uverts = nullptr, IdxVec *out_indices = nullptr,
                          uint32_t *io_vbase = nullptr,
                          // Coarse displacement (UsdPreviewSurface inputs:displacement):
                          // each unique vertex is offset along its smooth normal by the
                          // sampled height (const + optional channel-aware texture from
                          // tex_pool). disp_scale == 0 disables it.
                          float displacement = 0.0f,
                          int32_t displacement_tex_id = -1,
                          uint8_t displacement_ch = 0,
                          const std::vector<Texture> *tex_pool = nullptr,
                          float disp_scale = 0.0f,
                          float displacement_tex_scale = 1.0f,
                          float displacement_tex_bias = 0.0f,
                          const lightusd::EvalOptions *evaluation = nullptr,
                          bool opacity_presence = true,
                          // Second UV set (material lanes flagged in
                          // uv_set_bits): 6 floats/tri parallel to tri_uvs.
                          FVec *tri_uvs1 = nullptr,
                          const std::string &uv_primvar1 = std::string(),
                          bool materialx_needs_texcoord1 = false,
                          const std::vector<MtlxGeomPropRequest>*
                              geomprop_requests = nullptr,
                          FVec* tri_geomprops = nullptr,
                          ByteVec* tri_geomprops_valid = nullptr,
                          bool smooth_normal_policy = true,
                          bool tex_id_is_coat_color_fallback = false,
                          Vec3 coat_color = Vec3{1.0f, 1.0f, 1.0f},
                          // diffuseColor <- UsdPrimvarReader: per-corner colour
                          // primvar read instead of displayColor.
                          const std::string &color_primvar = std::string()) {
  auto readFloatCopy = [&](const lightusd::UsdPrim& p, const char* name, double t) {
    if (!evaluation) return ReadFloatArrayLazy(p, name, t);
    lightusd::tydra::ValueArrayRead<float> values;
    lightusd::tydra::ReadFloatArray(p, name, *evaluation, &values);
    return std::vector<float>(values.begin(), values.end());
  };
  // MeshLightAPI: this mesh is an AREA LIGHT, not just emissive geometry. The next
  // loader used to ignore that entirely -- LightCache::mesh was only ever built by
  // the legacy flatten -- so an emissive mesh lit nothing and was seen only by
  // whatever a BSDF bounce happened to hit. Read the LightAPI inputs off the prim
  // (the material carries no emission for these) and mark the material;
  // CollectMeshLightsCore turns the marked triangles into analytic lights.
  Vec3 mesh_emission = emission;
  uint8_t mesh_area_light = 0;
  {
    bool mesh_light = false;
    for (const std::string &api : prim.GetMeta().apiSchemas()) {
      if (api == "MeshLightAPI") { mesh_light = true; break; }
    }
    if (mesh_light) {
      const float li = ReadCamFloatCore(prim, "inputs:intensity", 1.0f);
      const float lx = ReadCamFloatCore(prim, "inputs:exposure", 0.0f);
      Vec3 lc{1.0f, 1.0f, 1.0f};
      if (const lightusd::Value *v = prim.GetPropertyValue("inputs:color"))
        if (const float *f = v->as_float3()) lc = Vec3{f[0], f[1], f[2]};
      // Same convention as the legacy CollectAllGeometry path (MeshLightEmission):
      // the light color is TINTED by the material -- its emissive color if it has
      // one, else its base color -- rather than emitting raw intensity.
      Vec3 light_color = Mul(lc, li * std::pow(2.0f, lx));
      // inputs:normalize: the light's POWER is held fixed as its area changes, so
      // the radiance is divided by the emitting area. Without this a normalized
      // mesh light scales with its own size -- exactly backwards. The area has to
      // be the WORLD area (a scaled mesh light emits over the scaled surface), and
      // it is measured here rather than in CollectMeshLightsCore because that runs
      // on the flat triangle list, where one material may be shared by several
      // meshes and their areas would be pooled. Re-reads the topology, which is
      // why it is gated on MeshLightAPI. Blendshape offsets are not applied: a
      // morphing light would otherwise change brightness every frame.
      bool normalize = false;
      if (const lightusd::Value *v =
              prim.GetPropertyValue("inputs:normalize"))
        if (const bool *b = v->as_bool()) normalize = *b;
      if (normalize) {
        const std::vector<float> npts_f = readFloatCopy(prim, "points", time);
        const std::vector<int32_t> ncounts =
            ReadIntArrayLazy(prim, "faceVertexCounts", time);
        const std::vector<int32_t> nidx =
            ReadIntArrayLazy(prim, "faceVertexIndices", time);
        const size_t np = npts_f.size() / 3;
        auto wp = [&](int32_t i) {
          return TransformPoint(world, Vec3{npts_f[3 * size_t(i) + 0],
                                            npts_f[3 * size_t(i) + 1],
                                            npts_f[3 * size_t(i) + 2]});
        };
        float total = 0.0f;
        size_t cur = 0;
        for (int32_t c : ncounts) {
          if (c < 3 || cur + size_t(c) > nidx.size()) {
            cur += size_t(std::max<int32_t>(0, c));
            continue;
          }
          for (int32_t k = 1; k + 1 < c; k++) {
            const int32_t i0 = nidx[cur + 0], i1 = nidx[cur + size_t(k)],
                          i2 = nidx[cur + size_t(k + 1)];
            if (i0 < 0 || i1 < 0 || i2 < 0 || size_t(i0) >= np ||
                size_t(i1) >= np || size_t(i2) >= np) {
              continue;
            }
            total += TriangleArea(wp(i0), wp(i1), wp(i2));
          }
          cur += size_t(c);
        }
        if (total > 1.0e-8f) light_color = Mul(light_color, 1.0f / total);
      }
      const Vec3 tint = (Luminance(emission) > 1.0e-6f) ? emission : base_color;
      mesh_emission = Mul(light_color, tint);
      mesh_area_light = 1;
    }
  }

  // When the output is the slim TriStore (instanced BLAS), the per-mesh material
  // is emitted once into out_job_mat and each triangle stores only its mat_id.
  if (out_job_mat) {
    out_job_mat->double_sided = 0;
    if (const lightusd::Value *v = prim.GetPropertyValue("doubleSided"))
      if (const bool *b = v->as_bool()) out_job_mat->double_sided = *b ? 1 : 0;
    out_job_mat->base_color = base_color;
    out_job_mat->coat_color = coat_color;
    out_job_mat->emission = mesh_emission;
    out_job_mat->area_light = mesh_area_light;
    out_job_mat->roughness = roughness;
    out_job_mat->metallic = metallic;
    out_job_mat->tex_id = tex_id;
    out_job_mat->tex_id_is_coat_color_fallback =
        tex_id_is_coat_color_fallback ? 1 : 0;
    out_job_mat->normal_tex_id = normal_tex_id;
    out_job_mat->rough_tex_id = rough_tex.id;
    out_job_mat->metal_tex_id = metal_tex.id;
    out_job_mat->emission_tex_id = emission_tex_id;
    out_job_mat->occ_tex_id = occ_tex.id;
    out_job_mat->occlusion = occlusion;
    out_job_mat->opacity = opacity;
    out_job_mat->opacity_tex_id = opacity_tex.id;
    out_job_mat->opacity_threshold = opacity_threshold;
    out_job_mat->opacity_presence = opacity_presence;
    out_job_mat->clearcoat = clearcoat;
    out_job_mat->clearcoat_roughness = clearcoat_roughness;
    out_job_mat->clearcoat_tex_id = clearcoat_tex.id;
    out_job_mat->clearcoat_rough_tex_id = clearcoat_rough_tex.id;
    out_job_mat->rough_ch = rough_tex.ch;
    out_job_mat->metal_ch = metal_tex.ch;
    out_job_mat->occ_ch = occ_tex.ch;
    out_job_mat->opacity_ch = opacity_tex.ch;
    out_job_mat->clearcoat_ch = clearcoat_tex.ch;
    out_job_mat->clearcoat_rough_ch = clearcoat_rough_tex.ch;
    out_job_mat->rough_tex_scale = rough_tex.scale;
    out_job_mat->rough_tex_bias = rough_tex.bias;
    out_job_mat->metal_tex_scale = metal_tex.scale;
    out_job_mat->metal_tex_bias = metal_tex.bias;
    out_job_mat->occ_tex_scale = occ_tex.scale;
    out_job_mat->occ_tex_bias = occ_tex.bias;
    out_job_mat->opacity_tex_scale = opacity_tex.scale;
    out_job_mat->opacity_tex_bias = opacity_tex.bias;
    out_job_mat->clearcoat_tex_scale = clearcoat_tex.scale;
    out_job_mat->clearcoat_tex_bias = clearcoat_tex.bias;
    out_job_mat->clearcoat_rough_tex_scale = clearcoat_rough_tex.scale;
    out_job_mat->clearcoat_rough_tex_bias = clearcoat_rough_tex.bias;
    out_job_mat->specular_color = specular_color;
    out_job_mat->specular_tex_id = specular_tex_id;
    out_job_mat->uv_xforms = uv_xforms;
    out_job_mat->ior = ior;
    out_job_mat->use_specular_workflow = use_specular_workflow;
  }
  // Read core geometry without permanently materializing it into the stage.
  // Uncompressed USDC arrays are borrowed from the retained crate buffer; other
  // encodings decode into function-local scratch and are freed after this mesh.
  lightusd::tydra::ValueArrayRead<float> points;
  lightusd::tydra::ValueArrayRead<int32_t> counts;
  lightusd::tydra::ValueArrayRead<int32_t> indices;
  GeneratedMeshCore generated;
  const bool analytic_prim = lightusd::tydra::IsAnalyticGeomTypeName(
      prim.GetTypeName());
  // USD analytic geometry carries generated normals independently of the
  // optional -smooth behavior for polygon meshes. Keep Sphere shading smooth
  // by default instead of falling back to each tessellated triangle's normal.
  want_normals = want_normals || analytic_prim;
  if (analytic_prim) {
    if (!stage || !GenerateAnalyticMeshCore(*stage, prim, time, &generated,
                                             g_sphere_subdivisions, g_openusd_sphere,
                                             g_openusd_primitive_tessellation)) {
      stats->skipped_meshes++;
      return;
    }
    points.view = {generated.points.data(), generated.points.size(), false};
    counts.view = {generated.counts.data(), generated.counts.size(), false};
    indices.view = {generated.indices.data(), generated.indices.size(), false};
  } else {
    if (evaluation) lightusd::tydra::ReadFloatArray(
        prim, "points", *evaluation, &points);
    else ReadFloatArrayViewLazy(prim, "points", time, &points);
    ReadIntArrayViewLazy(prim, "faceVertexCounts", time, &counts);
    ReadIntArrayViewLazy(prim, "faceVertexIndices", time, &indices);
  }
  if (points.empty() || counts.empty() || indices.empty()) {
    stats->skipped_meshes++;
    return;
  }
  size_t npts = points.size() / 3;
  // Transform each unique vertex ONCE up front. The triangle-fan loop below would
  // otherwise re-transform a shared/fan-center vertex for every incident corner
  // (~6x on a typical triangle mesh) via the double-precision matrix. These are
  // the same world-space floats the loop produced before, just deduplicated, so
  // the emitted soup / normals are byte-identical. (Phase 2b hands this array
  // straight to the indexed build instead of re-expanding it into a soup.)
  std::vector<Vec3> wpts(npts);
  const std::vector<Vec3> blend_offsets =
      blend_weights ? ComputeBlendShapeOffsetsCore(stage, prim, *blend_weights,
                                                   npts)
                    : std::vector<Vec3>();
  std::vector<float> morphed_points;
  if (!blend_offsets.empty()) {
    morphed_points.resize(points.size());
    for (size_t i = 0; i < npts; ++i) {
      morphed_points[3*i] = points[3*i] + blend_offsets[i].x;
      morphed_points[3*i+1] = points[3*i+1] + blend_offsets[i].y;
      morphed_points[3*i+2] = points[3*i+2] + blend_offsets[i].z;
    }
    points.view = {morphed_points.data(), morphed_points.size(), false};
  }
  std::vector<float> skinned_points;
  std::vector<double> skin_normals;
  std::string skin_error;
  bool skin_ok = true;
  if (stage) {
    // Mesh jobs can share a skeleton and its lazy bind/rest arrays. Until all
    // stage-backed skinning reads are non-mutating, serialize their evaluation
    // rather than racing to materialize the same shared Value.
    static std::mutex skinning_mutex;
    const std::lock_guard<std::mutex> lock(skinning_mutex);
    skin_ok = lightusd::tydra::EvaluateSkinnedPoints(
        *stage, prim, time, points, &skinned_points, &skin_error,
        (prim.GetPropertyValue("normals") || prim.GetPropertyValue("primvars:normals")) ? &skin_normals : nullptr);
  }
  if (!skin_ok) {
    std::cerr << "Skinning failed: " << prim.GetPath().str()
              << ": " << skin_error << "\n";
    stats->skipped_meshes++;
    return;
  }
  if (!skinned_points.empty())
    points.view = {skinned_points.data(), skinned_points.size(), false};
  // -subdiv: replace the cage with its uniform refinement. The refined mesh
  // then takes the generated-geometry route (its own UVs; authored per-corner
  // primvars no longer match the topology).
  std::vector<uint32_t> subdiv_face_source;
  std::vector<char> subdiv_face_mask;
  GeneratedMeshCore subdiv_secondary;
  bool have_subdiv_secondary = false;
  bool generated_from_subdivision = false;
  bool analytic = analytic_prim;
  // -subd direct: trace the limit surface; the cage is streamed below with
  // degenerate BVH geometry (materials/primvars/subsets stay on it).
  SubdCapture *subd_cap = nullptr;
  if (!analytic && t_subd_capture && SubdDirectEnabled() &&
      !(disp_scale != 0.0f && (displacement != 0.0f || displacement_tex_id >= 0))) {
    std::vector<uint32_t> u_counts(counts.size()), u_indices(indices.size());
    bool ok = !counts.empty() && !indices.empty();
    for (size_t i = 0; ok && i < counts.size(); ++i) {
      ok = counts[i] >= 0;
      u_counts[i] = ok ? uint32_t(counts[i]) : 0u;
    }
    for (size_t i = 0; ok && i < indices.size(); ++i) {
      ok = indices[i] >= 0 && size_t(indices[i]) < npts;
      u_indices[i] = ok ? uint32_t(indices[i]) : 0u;
    }
    if (ok) {
      std::vector<float> wp(npts * 3);
      for (size_t i = 0; i < npts; ++i) {
        const Vec3 q = TransformPoint(
            world, Vec3{points[3 * i], points[3 * i + 1], points[3 * i + 2]});
        wp[3 * i + 0] = q.x;
        wp[3 * i + 1] = q.y;
        wp[3 * i + 2] = q.z;
      }
      if (BuildSubdCapture(prim, wp, u_counts, u_indices, time, face_mask,
                           t_subd_capture))
        subd_cap = t_subd_capture;
    }
  }
  if (!analytic && !subd_cap && g_subdivision_level > 0) {
    lightusd::tydra::MeshFloatAttribute cage_st;
    lightusd::EvalOptions st_eval;
    st_eval.time = lightusd::TimeQuery::Numeric(time);
    st_eval.follow_connections = false;
    bool have_cage_st = !preferred_uv.empty() && ReadMeshFloatAttribute(
        prim, "primvars:" + preferred_uv, evaluation ? *evaluation : st_eval,
        2, npts, indices.size(), &cage_st);
    if (!have_cage_st) for (const std::string &name :
         lightusd::tydra::MeshConfig{}.uv_primvar_names) {
      if (ReadMeshFloatAttribute(prim, "primvars:" + name,
                                 evaluation ? *evaluation : st_eval, 2, npts,
                                 indices.size(), &cage_st)) {
        have_cage_st = true;
        break;
      }
    }
    if (RefineSubdivisionMeshCore(prim, points, counts, indices,
                                  have_cage_st ? &cage_st : nullptr, time,
                                  &generated, &subdiv_face_source,
                                  geomprop_requests)) {
      if (tri_uvs1 && want_uvs) {
        lightusd::tydra::MeshFloatAttribute cage_st1;
        std::vector<std::string> candidates;
        if (!uv_primvar1.empty()) candidates.push_back(uv_primvar1);
        else if (materialx_needs_texcoord1) {
          candidates = {"st1", "uv1", "UVMap1", "map2"};
          for (const auto &name : lightusd::tydra::MeshConfig{}.uv_primvar_names)
            if (name != preferred_uv) candidates.push_back(name);
        }
        for (const auto &name : candidates) {
          if (name == preferred_uv || !ReadMeshFloatAttribute(
                  prim, "primvars:" + name, evaluation ? *evaluation : st_eval,
                  2, npts, indices.size(), &cage_st1)) continue;
          std::vector<uint32_t> secondary_source;
          have_subdiv_secondary = RefineSubdivisionMeshCore(
              prim, points, counts, indices, &cage_st1, time, &subdiv_secondary,
              &secondary_source, nullptr) &&
              subdiv_secondary.indices == generated.indices &&
              secondary_source == subdiv_face_source && !subdiv_secondary.uvs.empty();
          break;
        }
      }
      points.view = {generated.points.data(), generated.points.size(), false};
      counts.view = {generated.counts.data(), generated.counts.size(), false};
      indices.view = {generated.indices.data(), generated.indices.size(), false};
      npts = points.size() / 3;
      wpts.assign(npts, Vec3{});
      skin_normals.clear();
      analytic = true;
      generated_from_subdivision = true;
      if (face_mask && !face_mask->empty()) {
        subdiv_face_mask.resize(subdiv_face_source.size(), 0);
        for (size_t f = 0; f < subdiv_face_source.size(); ++f) {
          const size_t src = subdiv_face_source[f];
          subdiv_face_mask[f] =
              src < face_mask->size() ? (*face_mask)[src] : char(0);
        }
        face_mask = &subdiv_face_mask;
      }
    }
  }
  for (size_t i = 0; i < npts; i++) {
    Vec3 p{points[3 * i], points[3 * i + 1], points[3 * i + 2]};
    wpts[i] = TransformPoint(world, p);
  }

  // UV (primvars:st) for the diffuse texture. Stored flat [u0,v0,u1,v1,...].
  lightusd::EvalOptions fallback_evaluation;
  fallback_evaluation.time = lightusd::TimeQuery::Numeric(time);
  fallback_evaluation.follow_connections = false;
  const auto& attribute_evaluation = evaluation ? *evaluation : fallback_evaluation;
  using lightusd::tydra::MeshFloatAttribute;
  using lightusd::tydra::ReadMeshFloatAttribute;
  struct GeomPropAttribute {
    size_t components{1};
    bool integer{false};
    bool generated{false};
    MeshFloatAttribute floats;
    MeshIntAttributeCore ints;
    bool valid{false};
  };
  std::vector<GeomPropAttribute> geomprop_attributes;
  if (geomprop_requests && tri_geomprops && tri_geomprops_valid) {
    geomprop_attributes.resize(geomprop_requests->size());
    for (size_t i = 0; i < geomprop_requests->size(); ++i) {
      const auto& request = (*geomprop_requests)[i];
      GeomPropAttribute& attribute = geomprop_attributes[i];
      using GType = lusdview::MaterialXGeomPropType;
      switch (static_cast<GType>(request.type)) {
        case GType::Float: attribute.components = 1; break;
        case GType::Integer: attribute.components = 1; attribute.integer = true; break;
        case GType::Boolean: attribute.components = 1; attribute.integer = true; break;
        case GType::Color3:
        case GType::Vector3: attribute.components = 3; break;
        case GType::Color4:
        case GType::Vector4: attribute.components = 4; break;
        case GType::Vector2: attribute.components = 2; break;
      }
      const std::string property =
          request.name.rfind("primvars:", 0) == 0
              ? request.name : "primvars:" + request.name;
      if (generated_from_subdivision) {
        attribute.generated = true;
        attribute.valid = i < generated.geomprop_valid.size() &&
                          generated.geomprop_valid[i] &&
                          i < generated.geomprops.size();
        continue;
      }
      if (analytic && !analytic_prim) continue;
      if (attribute.integer) {
        attribute.ints = ReadMeshIntAttributeCore(
            prim, property, attribute_evaluation, npts, indices.size(),
            counts.size());
        attribute.valid = attribute.ints.valid;
        if (analytic_prim && attribute.ints.interpolation != "constant")
          attribute.valid = false;
      } else {
        attribute.valid = ReadMeshFloatAttribute(
            prim, property, attribute_evaluation, attribute.components,
            npts, indices.size(), &attribute.floats, counts.size());
        if (analytic_prim && attribute.floats.interpolation != "constant")
          attribute.valid = false;
      }
    }
  }
  MeshFloatAttribute st;
  bool have_st = false;
  if ((want_uvs || displacement_tex_id >= 0) &&
      (force_uvs || tex_id >= 0 || normal_tex_id >= 0 || rough_tex.id >= 0 ||
       metal_tex.id >= 0 || emission_tex_id >= 0 || occ_tex.id >= 0 ||
       opacity_tex.id >= 0 || clearcoat_tex.id >= 0 ||
       clearcoat_rough_tex.id >= 0 || specular_tex_id >= 0 ||
       displacement_tex_id >= 0)) {
    if (!analytic && !preferred_uv.empty()) have_st = ReadMeshFloatAttribute(
        prim, "primvars:" + preferred_uv, attribute_evaluation,
        2, npts, indices.size(), &st);
    if (!analytic && !have_st) for (const std::string& name :
        lightusd::tydra::MeshConfig{}.uv_primvar_names) {
      if (ReadMeshFloatAttribute(prim, "primvars:" + name, attribute_evaluation,
          2, npts, indices.size(), &st)) { have_st = true; break; }
    }
    if (!have_st && analytic && !generated.uvs.empty()) {
      st.components = 2;
      st.values.view = {generated.uvs.data(), generated.uvs.size(), false};
      st.interpolation = generated.uvs_facevarying ? "faceVarying" : "vertex";
      have_st = true;
    }
  }
  const bool st_facevarying = st.interpolation == "faceVarying" ||
                             st.interpolation == "uniform";
  // Uniform attributes need an authored face id. Allocate the small prefix
  // table only when one is actually used, rather than a per-corner face array.
  std::vector<size_t> face_offsets;
  auto face_for_corner = [&](size_t corner) {
    if (face_offsets.empty()) {
      face_offsets.push_back(0);
      for (int32_t count : counts)
        face_offsets.push_back(face_offsets.back() + size_t(std::max(0, count)));
    }
    const auto upper = std::upper_bound(face_offsets.begin(), face_offsets.end(), corner);
    return upper == face_offsets.begin() ? SIZE_MAX : size_t(upper - face_offsets.begin() - 1);
  };
  auto uv_at = [&](size_t fv, int32_t pi) -> std::pair<float, float> {
    if (!have_st || pi < 0) return {0.0f, 0.0f};
    size_t tuple = 0;
    const size_t face = st.interpolation == "uniform" ? face_for_corner(fv) : 0;
    if (!st.TupleIndex(size_t(pi), fv, face, &tuple)) return {0.0f, 0.0f};
    return {st.values[tuple * 2], st.values[tuple * 2 + 1]};
  };
  MeshFloatAttribute st1;
  bool have_st1 = false;
  if (generated_from_subdivision && have_subdiv_secondary) {
    st1.components = 2;
    st1.values.view = {subdiv_secondary.uvs.data(), subdiv_secondary.uvs.size(), false};
    st1.interpolation = subdiv_secondary.uvs_facevarying ? "faceVarying" : "vertex";
    have_st1 = true;
  }
  if (tri_uvs1 && want_uvs && !analytic) {
    std::vector<std::string> candidates;
    if (!uv_primvar1.empty()) {
      candidates.push_back(uv_primvar1);
    } else if (materialx_needs_texcoord1) {
      candidates = {"st1", "uv1", "UVMap1", "map2"};
      for (const std::string& name :
           lightusd::tydra::MeshConfig{}.uv_primvar_names) {
        if (name != preferred_uv) candidates.push_back(name);
      }
    }
    for (const std::string& name : candidates) {
      if (name == preferred_uv) continue;
      if (ReadMeshFloatAttribute(prim, "primvars:" + name,
                                 attribute_evaluation, 2, npts,
                                 indices.size(), &st1)) {
        have_st1 = true;
        break;
      }
    }
  }
  auto uv1_at = [&](size_t fv, int32_t pi) -> std::pair<float, float> {
    if (!have_st1 || pi < 0) return uv_at(fv, pi);
    size_t tuple = 0;
    const size_t face = st1.interpolation == "uniform" ? face_for_corner(fv) : 0;
    if (!st1.TupleIndex(size_t(pi), fv, face, &tuple)) return {0.0f, 0.0f};
    return {st1.values[tuple * 2], st1.values[tuple * 2 + 1]};
  };
  auto geomprop_at = [&](size_t attribute_index, size_t fv, int32_t pi,
                         size_t face, float value[4]) {
    std::fill(value, value + 4, 0.0f);
    if (attribute_index >= geomprop_attributes.size() || pi < 0) return false;
    const GeomPropAttribute& attribute = geomprop_attributes[attribute_index];
    if (attribute.generated) {
      if (!attribute.valid || attribute_index >= generated.geomprops.size() ||
          fv > SIZE_MAX / 4 ||
          fv * 4 > generated.geomprops[attribute_index].size() ||
          generated.geomprops[attribute_index].size() - fv * 4 < 4)
        return false;
      std::copy_n(generated.geomprops[attribute_index].data() + fv * 4, 4,
                  value);
      return true;
    }
    size_t tuple = 0;
    if (!attribute.valid) return false;
    if (attribute.integer) {
      if (!attribute.ints.TupleIndex(size_t(pi), fv, face, &tuple)) return false;
      value[0] = float(attribute.ints.values[tuple]);
      return true;
    }
    if (!attribute.floats.TupleIndex(size_t(pi), fv, face, &tuple)) return false;
    for (size_t c = 0; c < attribute.components; ++c)
      value[c] = attribute.floats.values[tuple * attribute.components + c];
    return true;
  };

  // Coarse displacement: offset each unique vertex along its smooth (area-weighted)
  // vertex normal by the sampled displacement scalar. Watertight (a shared vertex
  // moves exactly once) and memory-free (no new geometry). Geometric normals are
  // recomputed per-triangle from the displaced positions in the fan loop below, so
  // authored normals are intentionally dropped for displaced meshes (see below).
  const bool do_displace =
      disp_scale != 0.0f && (displacement_tex_id >= 0 || displacement != 0.0f);
  if (do_displace) {
    std::vector<Vec3> vn(npts, Vec3{0.0f, 0.0f, 0.0f});
    size_t cur = 0;
    for (int32_t c : counts) {
      if (c >= 3 && cur + size_t(c) <= indices.size()) {
        for (int32_t k = 1; k + 1 < c; k++) {
          int32_t a = indices[cur + 0], b = indices[cur + size_t(k)],
                  e = indices[cur + size_t(k + 1)];
          if (a < 0 || b < 0 || e < 0 || size_t(a) >= npts ||
              size_t(b) >= npts || size_t(e) >= npts)
            continue;
          // Area-weighted (un-normalized cross product) face normal accumulation.
          Vec3 fn = Cross(Sub(wpts[size_t(b)], wpts[size_t(a)]),
                          Sub(wpts[size_t(e)], wpts[size_t(a)]));
          vn[size_t(a)] = Add(vn[size_t(a)], fn);
          vn[size_t(b)] = Add(vn[size_t(b)], fn);
          vn[size_t(e)] = Add(vn[size_t(e)], fn);
        }
      }
      cur += size_t(std::max<int32_t>(0, c));
    }
    // First face-vertex slot referencing each point, for faceVarying UV lookup.
    std::vector<int64_t> first_fv;
    const bool need_fv = displacement_tex_id >= 0 && st_facevarying;
    if (need_fv) {
      first_fv.assign(npts, -1);
      cur = 0;
      for (int32_t c : counts) {
        if (c >= 0 && cur + size_t(c) <= indices.size())
          for (int32_t j = 0; j < c; j++) {
            int32_t pi = indices[cur + size_t(j)];
            if (pi >= 0 && size_t(pi) < npts && first_fv[size_t(pi)] < 0)
              first_fv[size_t(pi)] = int64_t(cur + size_t(j));
          }
        cur += size_t(std::max<int32_t>(0, c));
      }
    }
    const Texture *dtex =
        (displacement_tex_id >= 0 && tex_pool &&
         size_t(displacement_tex_id) < tex_pool->size())
            ? &(*tex_pool)[size_t(displacement_tex_id)]
            : nullptr;
    // Choose a displacement mip from the actual mesh/UV sampling density.
    // Sampling level zero at sparse vertices aliases high-frequency height maps
    // into arbitrary spikes. The longest incident edge footprint is a bounded,
    // topology-aware estimate of the texel area represented by each vertex;
    // dense meshes naturally retain level zero while coarse meshes low-pass.
    std::vector<float> displacement_lod(npts, 0.0f);
    const bool displacement_has_mips = dtex &&
        (!dtex->mips.empty() ||
         std::any_of(dtex->udim_tiles.begin(), dtex->udim_tiles.end(),
                     [](const Texture::UdimTile &tile) {
                       return !tile.mips.empty();
                     }));
    if (displacement_has_mips && have_st) {
      int texture_width = dtex->width;
      int texture_height = dtex->height;
      for (const Texture::UdimTile &tile : dtex->udim_tiles) {
        texture_width = std::max(texture_width, tile.width);
        texture_height = std::max(texture_height, tile.height);
      }
      const float tex_w = float(std::max(1, texture_width));
      const float tex_h = float(std::max(1, texture_height));
      cur = 0;
      for (int32_t c : counts) {
        if (c >= 2 && cur + size_t(c) <= indices.size()) {
          for (int32_t j = 0; j < c; ++j) {
            const size_t a_fv = cur + size_t(j);
            const size_t b_fv = cur + size_t((j + 1) % c);
            const int32_t a = indices[a_fv], b = indices[b_fv];
            if (a < 0 || b < 0 || size_t(a) >= npts || size_t(b) >= npts)
              continue;
            std::pair<float, float> auv = uv_at(a_fv, a);
            std::pair<float, float> buv = uv_at(b_fv, b);
            uv_xforms[kRtTexUvDisplacement].apply(&auv.first, &auv.second);
            uv_xforms[kRtTexUvDisplacement].apply(&buv.first, &buv.second);
            // Use authored (unwrapped) UV deltas. A triangle spanning exactly
            // one repeat period genuinely covers a full tile; folding the
            // delta to its shortest wrapped distance would incorrectly select
            // level zero for that common mapping.
            const float du = (buv.first - auv.first) * tex_w;
            const float dv = (buv.second - auv.second) * tex_h;
            const float lod = std::max(0.0f, std::log2(std::max(
                std::sqrt(du * du + dv * dv), 1.0f)));
            displacement_lod[size_t(a)] =
                std::max(displacement_lod[size_t(a)], lod);
            displacement_lod[size_t(b)] =
                std::max(displacement_lod[size_t(b)], lod);
          }
        }
        cur += size_t(std::max<int32_t>(0, c));
      }
    }
    for (size_t i = 0; i < npts; i++) {
      if (Length(vn[i]) < 1.0e-12f) continue;
      Vec3 n = Normalize(vn[i]);
      float d = displacement;
      if (dtex) {
        std::pair<float, float> uv =
            (need_fv && first_fv[i] >= 0)
                ? uv_at(size_t(first_fv[i]), int32_t(i))
                : uv_at(0, int32_t(i));
        uv_xforms[kRtTexUvDisplacement].apply(&uv.first, &uv.second);
        d = dtex->sample_channel(uv.first, uv.second, displacement_lod[i],
                                 displacement_ch) *
                displacement_tex_scale +
            displacement_tex_bias;
      }
      wpts[i] = Add(wpts[i], Mul(n, d * disp_scale));
    }
  }

  // Per-corner displayColor/displayOpacity (RGBA), when the scene has any
  // non-constant display primvar. Interpolation is inferred from array size:
  // vertex (== npoints), faceVarying (== face-vertex count), uniform (== nfaces);
  // a 1-element array (or absent) falls back to the constant base_color/opacity.
  std::vector<float> dcol, dopac;
  int dc_mode = 0, do_mode = 0;  // 0=const, 1=vertex, 2=faceVarying, 3=uniform
  if (want_colors) {
    dcol = readFloatCopy(prim,
                         color_primvar.empty()
                             ? "primvars:displayColor"
                             : ("primvars:" + color_primvar).c_str(),
                         time);
    const size_t nc = dcol.size() / 3;
    if (nc == npts) dc_mode = 1;
    else if (nc == indices.size()) dc_mode = 2;
    else if (nc == counts.size()) dc_mode = 3;
    dopac = readFloatCopy(prim, "primvars:displayOpacity", time);
    const size_t no = dopac.size();
    if (no == npts) do_mode = 1;
    else if (no == indices.size()) do_mode = 2;
    else if (no == counts.size()) do_mode = 3;
  }
  // RGBA for face-vertex slot `fv` (point index `pi`, face `face`).
  auto col_at = [&](size_t fv, int32_t pi, size_t face, float out[4]) {
    out[0] = base_color.x; out[1] = base_color.y; out[2] = base_color.z;
    out[3] = opacity;
    if (dc_mode) {
      size_t ci = dc_mode == 1 ? size_t(pi) : dc_mode == 2 ? fv : face;
      if (ci * 3 + 2 < dcol.size()) {
        out[0] = dcol[ci * 3 + 0]; out[1] = dcol[ci * 3 + 1];
        out[2] = dcol[ci * 3 + 2];
      }
    }
    if (do_mode) {
      size_t oi = do_mode == 1 ? size_t(pi) : do_mode == 2 ? fv : face;
      if (oi < dopac.size()) out[3] = std::min(1.0f, std::max(0.0f, dopac[oi]));
    }
  };

  MeshFloatAttribute normal_attribute;
  std::vector<float> generated_smooth_normals;
  bool have_normal_attribute = false;
  // Catmull-Clark and Loop define smooth surface normals even when the
  // caller leaves subdivision tessellation at level zero. Honor that schema
  // behavior independently of the optional polygon smoothing policy.
  const bool shade_smooth = smooth_normal_policy || analytic_prim ||
                            generated_from_subdivision ||
                            lightusd::tydra::MeshUsesGeneratedSmoothNormals(prim);
  if (want_normals && shade_smooth && !do_displace) {
    have_normal_attribute =
        lightusd::tydra::MeshUsesAuthoredNormals(prim) &&
        (ReadMeshFloatAttribute(prim, "primvars:normals", attribute_evaluation,
                                3, npts, indices.size(), &normal_attribute) ||
         ReadMeshFloatAttribute(prim, "normals", attribute_evaluation, 3, npts,
                                indices.size(), &normal_attribute));
    if (!have_normal_attribute && analytic && !generated.normals.empty()) {
      normal_attribute.components = 3;
      normal_attribute.values.view = {generated.normals.data(),
                                      generated.normals.size(), false};
      normal_attribute.interpolation =
          generated.normals_facevarying ? "faceVarying" : "vertex";
      have_normal_attribute = true;
    }
  }
  if (want_normals && shade_smooth && !do_displace && !have_normal_attribute &&
      (lightusd::tydra::MeshUsesGeneratedSmoothNormals(prim) ||
       (g_smooth_fallback_normals.load(std::memory_order_relaxed) &&
        !MeshSchemeIsNone(prim)))) {
    const auto* orientation = prim.GetPropertyValue("orientation");
    const bool left_handed = orientation && orientation->as_token() &&
                             *orientation->as_token() == "leftHanded";
    if (lightusd::tydra::ComputeMeshSmoothNormals(
            points, counts, indices, left_handed, &generated_smooth_normals)) {
      normal_attribute.components = 3;
      normal_attribute.interpolation = "vertex";
      normal_attribute.values.view = {generated_smooth_normals.data(),
                                      generated_smooth_normals.size(), false};
      have_normal_attribute = true;
      skin_normals.clear();  // Generated from posed points, not rest normals.
    }
  }
  matrix4d inverse_normal_world;
  const bool invertible_normal_world =
      have_normal_attribute &&
      lusdr::inverse(world, inverse_normal_world, 1.0e-12);
  auto norm_at = [&](size_t fv, int32_t pi, const Vec3& geom) -> Vec3 {
    if (!have_normal_attribute || !invertible_normal_world || pi < 0)
      return geom;
    size_t tuple = 0;
    const size_t face =
        normal_attribute.interpolation == "uniform" ? face_for_corner(fv) : 0;
    if (!normal_attribute.TupleIndex(size_t(pi), fv, face, &tuple)) return geom;
    Vec3 n{normal_attribute.values[tuple * 3],
           normal_attribute.values[tuple * 3 + 1],
           normal_attribute.values[tuple * 3 + 2]};
    if (!skin_normals.empty()) {
      const double* m = skin_normals.data() + size_t(pi) * 9;
      n = {float(n.x * m[0] + n.y * m[3] + n.z * m[6]),
           float(n.x * m[1] + n.y * m[4] + n.z * m[7]),
           float(n.x * m[2] + n.y * m[5] + n.z * m[8])};
    }
    const Vec3 wn{float(n.x * inverse_normal_world.m[0][0] +
                        n.y * inverse_normal_world.m[0][1] +
                        n.z * inverse_normal_world.m[0][2]),
                  float(n.x * inverse_normal_world.m[1][0] +
                        n.y * inverse_normal_world.m[1][1] +
                        n.z * inverse_normal_world.m[1][2]),
                  float(n.x * inverse_normal_world.m[2][0] +
                        n.y * inverse_normal_world.m[2][1] +
                        n.z * inverse_normal_world.m[2][2])};
    const float length = Length(wn);
    return length > 1.0e-12f ? Mul(wn, 1.0f / length) : geom;
  };

  // Reserve from the exact triangle-fan estimate. StreamMeshJobs gives each mesh
  // its OWN thread-local buffers (one mesh's worth), so a single up-front reserve
  // replaces the per-triangle geometric reallocations (the TriInfo realloc churn
  // perf flagged). (This is safe ONLY because the buffers are per-job now; the
  // old shared-buffer design would have reallocated multi-GB on every mesh.)
  size_t tri_estimate = 0;
  for (int32_t c : counts) {
    if (c >= 3) tri_estimate += size_t(c - 2);
  }
  if (tri_estimate) {
    if (out_uverts) {
      out_indices->reserve(out_indices->size() + tri_estimate * 3);
    } else {
      vertices->reserve(vertices->size() + tri_estimate * 9);
    }
    tris->reserve(tris->size() + tri_estimate);
    if (want_uvs) tri_uvs->reserve(tri_uvs->size() + tri_estimate * 6);
    if (want_colors) tri_colors->reserve(tri_colors->size() + tri_estimate * 12);
    if (want_normals) tri_normals->reserve(tri_normals->size() + tri_estimate * 9);
  }
  // Indexed path: append this mesh's unique world-space vertices once; triangle
  // indices below are offset by the BLAS-local base. The soup path leaves these
  // untouched. All npts are appended (index space == point ids) even if some are
  // unreferenced -- simpler base arithmetic, negligible waste.
  const uint32_t vbase = (out_uverts && io_vbase) ? *io_vbase : 0u;
  if (out_uverts) {
    out_uverts->reserve(out_uverts->size() + npts * 3);
    for (size_t i = 0; i < npts; i++) {
      out_uverts->push_back(wpts[i].x);
      out_uverts->push_back(wpts[i].y);
      out_uverts->push_back(wpts[i].z);
    }
    if (io_vbase) *io_vbase += uint32_t(npts);
  }

  // Material + purpose are constant across a mesh's triangles, so resolve them
  // ONCE here instead of rebuilding a full TriInfo per triangle. The slim TLAS
  // path (TriStore) stores the material once in mat_table and needs none of these
  // per-tri; the flat path copies this template and overwrites only the positions.
  const uint32_t purpose_bit = PurposeBit(purpose);
  const bool visible_for_fit = PurposeVisible(purpose_bit, purpose_mask);
  // USD doubleSided (schema default false = single-sided -> back-face cull).
  bool double_sided = false;
  if (const lightusd::Value *v = prim.GetPropertyValue("doubleSided"))
    if (const bool *b = v->as_bool()) double_sided = *b;
  const uint8_t ds_flag = double_sided ? 1 : 0;

  TriInfo tmpl;
  tmpl.double_sided = ds_flag;
  tmpl.base_color = base_color;
  tmpl.coat_color = coat_color;
  tmpl.tex_id = tex_id;
  tmpl.tex_id_is_coat_color_fallback =
      tex_id_is_coat_color_fallback ? 1 : 0;
  tmpl.normal_tex_id = normal_tex_id;
  tmpl.roughness = roughness;
  tmpl.metallic = metallic;
  tmpl.rough_tex_id = rough_tex.id;
  tmpl.rough_ch = rough_tex.ch;
  tmpl.rough_tex_scale = rough_tex.scale;
  tmpl.rough_tex_bias = rough_tex.bias;
  tmpl.metal_tex_id = metal_tex.id;
  tmpl.metal_ch = metal_tex.ch;
  tmpl.metal_tex_scale = metal_tex.scale;
  tmpl.metal_tex_bias = metal_tex.bias;
  tmpl.emission = mesh_emission;
  tmpl.emission_tex_id = emission_tex_id;
  tmpl.area_light = mesh_area_light;
  tmpl.occlusion = occlusion;
  tmpl.occ_tex_id = occ_tex.id;
  tmpl.occ_ch = occ_tex.ch;
  tmpl.occ_tex_scale = occ_tex.scale;
  tmpl.occ_tex_bias = occ_tex.bias;
  tmpl.opacity = opacity;
  tmpl.opacity_tex_id = opacity_tex.id;
  tmpl.opacity_ch = opacity_tex.ch;
  tmpl.opacity_tex_scale = opacity_tex.scale;
  tmpl.opacity_tex_bias = opacity_tex.bias;
  tmpl.opacity_threshold = opacity_threshold;
  tmpl.opacity_presence = opacity_presence;
  tmpl.clearcoat = clearcoat;
  tmpl.clearcoat_roughness = clearcoat_roughness;
  tmpl.clearcoat_tex_id = clearcoat_tex.id;
  tmpl.clearcoat_ch = clearcoat_tex.ch;
  tmpl.clearcoat_tex_scale = clearcoat_tex.scale;
  tmpl.clearcoat_tex_bias = clearcoat_tex.bias;
  tmpl.clearcoat_rough_tex_id = clearcoat_rough_tex.id;
  tmpl.clearcoat_rough_ch = clearcoat_rough_tex.ch;
  tmpl.clearcoat_rough_tex_scale = clearcoat_rough_tex.scale;
  tmpl.clearcoat_rough_tex_bias = clearcoat_rough_tex.bias;
  tmpl.specular_color = specular_color;
  tmpl.specular_tex_id = specular_tex_id;
  tmpl.ior = ior;
  tmpl.use_specular_workflow = use_specular_workflow;
  tmpl.uv_xforms = uv_xforms;
  tmpl.purpose_bit = purpose_bit;

  lightusd::tydra::ValueArrayRead<int32_t> hole_values;
  lightusd::tydra::ReadIntArray(prim, "holeIndices", attribute_evaluation,
                                      &hole_values);
  const std::unordered_set<int32_t> holes(hole_values.begin(),
                                          hole_values.end());
  const auto* orientation = prim.GetPropertyValue("orientation");
  // A mirroring transform (negative determinant) reverses the world-space
  // winding; flip it back so the face keeps its authored front side.
  const auto &wm = world.m;
  const double world_det =
      wm[0][0] * (wm[1][1] * wm[2][2] - wm[1][2] * wm[2][1]) -
      wm[0][1] * (wm[1][0] * wm[2][2] - wm[1][2] * wm[2][0]) +
      wm[0][2] * (wm[1][0] * wm[2][1] - wm[1][1] * wm[2][0]);
  const bool left_handed = (orientation && orientation->as_token() &&
                            *orientation->as_token() == "leftHanded") !=
                           (world_det < 0.0);
  const bool have_mask = face_mask && !face_mask->empty();
  if (subd_cap) subd_cap->left_handed = left_handed;
  size_t cursor = 0;
  size_t face_idx = 0;
  for (int32_t c : counts) {
    const size_t face = face_idx++;
    const size_t face_tri_begin = tris->size();
    struct FaceTriRecord {
      SubdCapture *cap;
      size_t face, begin;
      const TVec *tris;
      ~FaceTriRecord() {
        if (!cap || face >= cap->face_first_tri.size()) return;
        const size_t n = tris->size() - begin;
        if (n == 0) return;
        cap->face_first_tri[face] = uint32_t(begin);
        cap->face_ntri[face] = uint8_t(std::min<size_t>(n, 255));
      }
    } face_tri_record{subd_cap, face, face_tri_begin, tris};
    if (c < 3 || cursor + size_t(c) > indices.size()) {
      cursor += size_t(std::max<int32_t>(0, c));
      continue;
    }
    // GeomSubset job split: this job emits only its own faces.
    if (holes.count(static_cast<int32_t>(face)) ||
        (have_mask && (face >= face_mask->size() || !(*face_mask)[face]))) {
      cursor += size_t(c);
      continue;
    }
    for (int32_t k = 1; k + 1 < c; k++) {
      const size_t corner1 = cursor + size_t(left_handed ? k + 1 : k);
      const size_t corner2 = cursor + size_t(left_handed ? k : k + 1);
      int32_t i0 = indices[cursor + 0];
      int32_t i1 = indices[corner1];
      int32_t i2 = indices[corner2];
      if (i0 < 0 || i1 < 0 || i2 < 0 || size_t(i0) >= npts ||
          size_t(i1) >= npts || size_t(i2) >= npts) {
        continue;
      }
      const Vec3& p0 = wpts[size_t(i0)];
      const Vec3& p1 = wpts[size_t(i1)];
      const Vec3& p2 = wpts[size_t(i2)];
      Vec3 n = Normalize(Cross(Sub(p1, p0), Sub(p2, p0)));
      if (Length(n) < 1.0e-12f) continue;

      if (purpose_bit == kPurposeRenderBit) {
        stats->purpose_render_triangles++;
      } else if (purpose_bit == kPurposeProxyBit) {
        stats->purpose_proxy_triangles++;
      } else if (purpose_bit == kPurposeGuideBit) {
        stats->purpose_guide_triangles++;
      } else {
        stats->purpose_default_triangles++;
      }
      // TLAS mode culls purpose-invisible triangles at build time (closest-hit
      // can't filter per-prim like the flat multi-hit path does).
      if (purpose_cull && !visible_for_fit) continue;
      if (subd_cap) {
        // Traced as patches: degenerate in the triangle BVH (never hit).
        if (out_indices) {
          out_indices->push_back(vbase + uint32_t(i0));
          out_indices->push_back(vbase + uint32_t(i0));
          out_indices->push_back(vbase + uint32_t(i0));
        } else {
          vertices->insert(vertices->end(),
                           {p0.x, p0.y, p0.z, p0.x, p0.y, p0.z, p0.x, p0.y, p0.z});
        }
      } else if (out_indices) {
        out_indices->push_back(vbase + uint32_t(i0));
        out_indices->push_back(vbase + uint32_t(i1));
        out_indices->push_back(vbase + uint32_t(i2));
      } else {
        vertices->insert(vertices->end(),
                         {p0.x, p0.y, p0.z, p1.x, p1.y, p1.z, p2.x, p2.y, p2.z});
      }
      if constexpr (std::is_same<typename TVec::value_type, TriStore>::value) {
        // Slim store: only mat_id (positions are in `vertices` above; the global
        // mat_id is assigned by StreamMeshJobs when it concatenates jobs).
        TriStore ts;
        ts.mat_id = 0;
        tris->push_back(ts);
      } else if constexpr (std::is_same<typename TVec::value_type,
                                        FlatTri>::value) {
        // Flat slim store: per-tri geometry + purpose + a mat_id into the flat
        // material table (assigned at concat by StreamMeshJobs, like TriStore).
        FlatTri ft;
        ft.p0 = p0;
        ft.p1 = p1;
        ft.p2 = p2;
        ft.n = n;
        ft.purpose_bit = purpose_bit;
        ft.mat_id = 0;
        ft.double_sided = ds_flag;
        if (have_normal_attribute) {
          // Sum of per-corner hashes: the same key whichever corner a
          // reordered face starts from. Coarse quantization (1/256) so float
          // round-off in a round trip does not change it.
          uint32_t key = 0;
          const Vec3 cn[3] = {norm_at(cursor + 0, i0, n), norm_at(corner1, i1, n),
                              norm_at(corner2, i2, n)};
          for (const Vec3 &corner_n : cn) {
            uint32_t corner_h = 2166136261u;
            for (float comp : {corner_n.x, corner_n.y, corner_n.z}) {
              corner_h ^= uint32_t(int32_t(std::lrint(comp * 256.0f)));
              corner_h *= 16777619u;
            }
            key += corner_h ^ (corner_h >> 16);
          }
          ft.shade_key = uint16_t(key | 1u);  // nonzero when authored
        }
        tris->push_back(ft);
      } else {
        TriInfo tri = tmpl;  // per-mesh material; per-tri geometry below
        tri.p0 = p0;
        tri.p1 = p1;
        tri.p2 = p2;
        tri.n = n;
        tris->push_back(tri);
      }
      if (geomprop_requests && tri_geomprops && tri_geomprops_valid) {
        for (size_t property = 0; property < geomprop_requests->size(); ++property) {
          float gp0[4], gp1[4], gp2[4];
          const bool valid =
              geomprop_at(property, cursor + 0, i0, face, gp0) &&
              geomprop_at(property, corner1, i1, face, gp1) &&
              geomprop_at(property, corner2, i2, face, gp2);
          tri_geomprops_valid->push_back(valid ? uint8_t(1) : uint8_t(0));
          for (int comp = 0; comp < 4; ++comp) {
            tri_geomprops->push_back(valid ? gp0[comp] : 0.0f);
          }
          for (int comp = 0; comp < 4; ++comp) {
            tri_geomprops->push_back(valid ? gp1[comp] : 0.0f);
          }
          for (int comp = 0; comp < 4; ++comp) {
            tri_geomprops->push_back(valid ? gp2[comp] : 0.0f);
          }
        }
      }
      if (want_uvs) {
        // Keep tri_uvs parallel to tris (6 floats/tri). uv0=vert0, uv1=vert(k),
        // uv2=vert(k+1) in fan order, matching i0/i1/i2 above.
        auto uv0 = uv_at(cursor + 0, i0);
        auto uv1 = uv_at(corner1, i1);
        auto uv2 = uv_at(corner2, i2);
        // Keep mesh UVs in source space. Each texture slot applies its own
        // UsdTransform2d at sampling time; MaterialX graph transforms also
        // consume these unmodified coordinates.
        tri_uvs->insert(tri_uvs->end(), {uv0.first, uv0.second, uv1.first,
                                         uv1.second, uv2.first, uv2.second});
        if (tri_uvs1) {
          auto s0 = uv1_at(cursor + 0, i0);
          auto s1 = uv1_at(corner1, i1);
          auto s2 = uv1_at(corner2, i2);
          tri_uvs1->insert(tri_uvs1->end(), {s0.first, s0.second, s1.first,
                                             s1.second, s2.first, s2.second});
        }
      }
      if (want_colors) {
        // Per-corner RGBA8 parallel to tris (12 bytes/tri), fan order matching
        // i0/i1/i2. Constant meshes replicate base_color/opacity at all corners.
        float c0[4], c1[4], c2[4];
        col_at(cursor + 0, i0, face, c0);
        col_at(corner1, i1, face, c1);
        col_at(corner2, i2, face, c2);
        auto q = [](float x) -> uint8_t {
          x = x < 0.f ? 0.f : (x > 1.f ? 1.f : x);
          return uint8_t(int(x * 255.0f + 0.5f));
        };
        tri_colors->insert(tri_colors->end(),
                           {q(c0[0]), q(c0[1]), q(c0[2]), q(c0[3]), q(c1[0]),
                            q(c1[1]), q(c1[2]), q(c1[3]), q(c2[0]), q(c2[1]),
                            q(c2[2]), q(c2[3])});
      }
      if (want_normals) {
        // Per-corner normals (9 floats/tri), fan order matching i0/i1/i2.
        Vec3 n0 = norm_at(cursor + 0, i0, n);
        Vec3 n1 = norm_at(corner1, i1, n);
        Vec3 n2 = norm_at(corner2, i2, n);
        tri_normals->insert(tri_normals->end(),
                            {n0.x, n0.y, n0.z, n1.x, n1.y, n1.z, n2.x, n2.y,
                             n2.z});
      }
      stats->triangles++;
      if (visible_for_fit) {
        Expand(bounds, p0);
        Expand(bounds, p1);
        Expand(bounds, p2);
      }
    }
    cursor += size_t(c);
  }
}


// ---------------------------------------------------------------------------
// Material/texture resolution for the `core` render path.
//
// Resolves a Mesh's bound material (material:binding -> Material ->
// outputs:surface -> UsdPreviewSurface, including MaterialX's
// ND_UsdPreviewSurface_surfaceshader) into a flat diffuse base color and/or a
// diffuse (base color) texture sampled through inputs:diffuseColor ->
// UsdUVTexture(inputs:file). Done serially before the parallel triangle stream.
// ---------------------------------------------------------------------------

// Directory portion of a path (without trailing slash), or "" if none.
std::string DirName(const std::string &path) {
  size_t slash = path.find_last_of("/\\");
  if (slash == std::string::npos) return "";
  return path.substr(0, slash);
}

// Loaded RGB(A) textures + a key->index cache so each (file, wrap, colorspace)
// loads once. `usdz`, when set, is searched first so textures packed inside a
// .usdz archive resolve without touching the filesystem.

bool IsUdimPattern(const std::string &asset) {
  return asset.find("<UDIM>") != std::string::npos;
}

// Lazily build the shared decoder: asset resolution (filesystem / .usdz entry),
// 8-bit normalization, and the -texMaxSize / -texBudgetMb shrink all live in
// tydra::TextureDecoder now, shared with lusdview. `force_rgba` stays off:
// the CPU integrator samples the source channel count, so a synthetic alpha
// channel would be a third more memory for nothing.
lightusd::tydra::TextureDecoder &DecoderFor(TextureCache &tc) {
  if (!tc.decoder) {
    lightusd::tydra::TextureDecodeOptions opts;
    opts.base_dir = tc.base_dir;
    opts.usdz = tc.usdz;
    opts.force_rgba = false;
    if (tc.options) {
      opts.max_edge = tc.options->texture_max_size > 0
                          ? uint32_t(tc.options->texture_max_size)
                          : 0u;
      opts.budget_bytes = tc.options->texture_budget_mb > 0
                              ? uint64_t(tc.options->texture_budget_mb) *
                                    1024ull * 1024ull
                              : 0ull;
    }
    tc.decoder =
        std::make_shared<lightusd::tydra::TextureDecoder>(std::move(opts));
  }
  return *tc.decoder;
}

// Anchor a RAW authored asset path to the layer that authored it. The hand-rolled
// resolver below reads `inputs:file` straight off the shader prim, so it gets the
// authored string -- which in a look layer nested below the root is relative to
// THAT layer (`../../texture/foo.png`) and does not resolve against the scene
// file. Prims carry their authoring layer's directory through composition; see
// layer/asset-anchor.hh. Prims with no anchor (root layer, USDZ entries)
// return the path untouched, preserving the previous behavior.
std::string AnchorAssetCore(const lightusd::UsdPrim &prim,
                            const std::string &path) {
  const auto* spec = prim.GetPrimSpec();
  return lightusd::ResolveAssetAnchorPath(path, spec ? spec->asset_anchor_id() : 0u);
}

int32_t LoadTextureCached(TextureCache &tc, const std::string &asset_path,
                          WrapMode ws, WrapMode wt, bool srgb,
                          const Vec3 &scale = Vec3{1.0f, 1.0f, 1.0f},
                          const Vec3 &bias = Vec3{0.0f, 0.0f, 0.0f},
                          const lightusd::color::ColorTransform *color_transform =
                              nullptr, bool infer_srgb = false) {
  // Key on ALL scale/bias channels: keying only .x collided two materials
  // sharing a file with equal red-scale but different green/blue scale, so the
  // second silently reused the first's tint.
  std::string key =
      asset_path + "|" + std::to_string(int(ws)) + "," +
      std::to_string(int(wt)) + (infer_srgb ? "|auto" : "") +
      (srgb ? "|s" : "|r") + "|" +
      std::to_string(scale.x) + "," + std::to_string(scale.y) + "," +
      std::to_string(scale.z) + "|" + std::to_string(bias.x) + "," +
      std::to_string(bias.y) + "," + std::to_string(bias.z) + "|" +
      (color_transform ? color_transform->source.name : std::string()) + ">" +
      (color_transform ? color_transform->destination.name : std::string());
  if (color_transform) {
    const auto append_float_bits = [&](float value) {
      uint32_t bits = 0;
      std::memcpy(&bits, &value, sizeof(bits));
      key += "," + std::to_string(bits);
    };
    key += "|" +
           std::to_string(static_cast<int>(color_transform->source.kind)) +
           "," + (color_transform->bypass ? "1" : "0");
    append_float_bits(color_transform->source.gamma);
    append_float_bits(color_transform->source.linear_bias);
    for (float coefficient : color_transform->matrix) {
      append_float_bits(coefficient);
    }
  }
  auto it = tc.by_key.find(key);
  if (it != tc.by_key.end()) return it->second;

  // Decode + shrink through the shared decoder, then wrap it in lusdrender's
  // Texture (sampler state + mip chain).
  auto make_texture = [&](const std::string &asset, const std::string &label,
                          Texture *out) -> bool {
    if (!out) return false;
    lightusd::tydra::DecodedImage img;
    if (!DecoderFor(tc).Decode(asset, srgb, &img, infer_srgb)) return false;
    if (tc.options &&
        tc.options->texture_compress == Options::TextureCompress::BCn) {
      std::cerr << "WARN: -texCompress bc requested; " << label
                << " is currently kept as resized 8-bit texels in lusdrender\n";
    }
    Texture t;
    t.asset_path = asset_path;
    t.width = int(img.width);
    t.height = int(img.height);
    t.channels = int(img.channels);
    if (img.hdr) {
      // lusdrender's CPU sampler and mip chain store 8-bit texels. The shared
      // decoder retains EXR/HDR inputs as linear float RGB, so moving `pixels`
      // here used to leave a non-zero-sized Texture with a null mip source and
      // crash in build_mips(). Preserve the renderer's existing storage model
      // by quantizing the decoded source-space values; the authored color
      // transform is still applied later by Texture::sample_data().
      const size_t texel_count = size_t(t.width) * size_t(t.height);
      t.channels = 3;
      t.pixels.resize(texel_count * 3u);
      for (size_t i = 0; i < texel_count * 3u; ++i) {
        const float value = i < img.float_pixels.size() &&
                                    std::isfinite(img.float_pixels[i])
                                ? img.float_pixels[i]
                                : 0.0f;
        t.pixels[i] = static_cast<uint8_t>(
            std::lround(std::max(0.0f, std::min(value, 1.0f)) * 255.0f));
      }
    } else {
      t.pixels = std::move(img.pixels);
    }
    t.wrap_s = ws;
    t.wrap_t = wt;
    t.srgb = img.srgb;
    if (color_transform) t.color_transform = *color_transform;
    t.scale = scale;
    t.bias = bias;
    const std::shared_ptr<lightusd::TextureBudgetState> budget_state =
        img.budget_lease ? img.budget_lease->state : nullptr;
    t.budget_leases.push_back(std::move(img.budget_lease));
    size_t mip_bytes = 0;
    int mip_w = t.width;
    int mip_h = t.height;
    while (mip_w > 1 || mip_h > 1) {
      mip_w = std::max(1, mip_w / 2);
      mip_h = std::max(1, mip_h / 2);
      const size_t level_bytes = size_t(mip_w) * size_t(mip_h) *
                                 size_t(std::max(0, t.channels));
      if (level_bytes > (std::numeric_limits<size_t>::max)() - mip_bytes) {
        mip_bytes = (std::numeric_limits<size_t>::max)();
        break;
      }
      mip_bytes += level_bytes;
    }
    bool build_mips = true;
    if (budget_state && mip_bytes != 0) {
      build_mips = budget_state->try_add(static_cast<uint64_t>(mip_bytes));
      if (build_mips) {
        t.budget_leases.push_back(std::make_shared<
            lightusd::TextureBudgetLease>(budget_state, mip_bytes));
      } else if (tc.texture_mip_fallbacks) {
        ++(*tc.texture_mip_fallbacks);
      }
    }
    if (build_mips) t.build_mips();
    tc.decoded_bytes = size_t(DecoderFor(tc).decoded_bytes());
    *out = std::move(t);
    return true;
  };

  auto adopt = [&](const std::string &asset, const std::string &label) -> int32_t {
    Texture t;
    if (!make_texture(asset, label, &t)) return -1;
    int32_t id = int32_t(tc.textures->size());
    tc.textures->push_back(std::move(t));
    return id;
  };

  // Ptex (.ptx): a lazy source (container reader + bounded page cache), no
  // pixels. Only the Vulkan paths consume it: the chunked CPU shader samples it
  // directly and the descriptor path builds a face atlas on demand
  // (MakeDrawScene). Other backends keep treating a .ptx as an undecodable image
  // so their constant fallback is unchanged.
  const auto ends_with_ptx = [&](const std::string &path) {
    if (path.size() < 4) return false;
    std::string ext = path.substr(path.size() - 4);
    for (char &c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    return ext == ".ptx";
  };
  if (ends_with_ptx(asset_path) && tc.options && tc.options->vulkan &&
      !tc.options->no_ptex) {
    auto sampler = std::make_shared<lusdview::CpuPtexSampler>(
        size_t(64) * 1024 * 1024);
    std::shared_ptr<std::vector<uint8_t>> held;
    std::string ptx_err;
    bool opened = false;
    if (std::FILE *probe = std::fopen(asset_path.c_str(), "rb")) {
      std::fclose(probe);
      opened = sampler->OpenFile(asset_path, &ptx_err);
    } else {
      std::vector<uint8_t> bytes;
      if (DecoderFor(tc).ReadAssetBytes(asset_path, &bytes)) {
        held = std::make_shared<std::vector<uint8_t>>(std::move(bytes));
        opened = sampler->OpenMemory(held->data(), held->size(), &ptx_err);
      }
    }
    int32_t ptex_id = -1;
    if (opened) {
      Texture t;
      t.is_ptex = true;
      t.ptex_faces = sampler->info().faces;
      if (tc.options->texture_max_size > 0)
        t.ptex_max_face_edge = std::min(512u, uint32_t(tc.options->texture_max_size));
      t.ptex_mip_levels = tc.options->ptex_mip_levels;
      t.ptex = std::move(sampler);
      t.ptex_bytes = std::move(held);
      t.ptex_path = asset_path;
      t.wrap_s = WrapMode::Clamp;
      t.wrap_t = WrapMode::Clamp;
      t.srgb = srgb;
      t.scale = scale;
      t.bias = bias;
      ptex_id = int32_t(tc.textures->size());
      tc.textures->push_back(std::move(t));
    } else if (!ptx_err.empty()) {
      std::cerr << "WARN: Ptex: " << ptx_err << "\n";
    }
    tc.by_key[key] = ptex_id;
    if (ptex_id < 0) {
      if (tc.missing_textures) (*tc.missing_textures)++;
      std::cerr << "WARN: failed to load texture: " << asset_path << "\n";
    }
    return ptex_id;
  }
  int32_t id = -1;
  if (IsUdimPattern(asset_path)) {
    Texture udim;
    udim.is_udim = true;
    udim.wrap_s = ws;
    udim.wrap_t = wt;
    udim.srgb = srgb;
    if (color_transform) udim.color_transform = *color_transform;
    udim.scale = scale;
    udim.bias = bias;
    for (int tile_id = 1001; tile_id <= 1100; ++tile_id) {
      const std::string tile_path =
          lightusd::tydra::ReplaceUdimToken(asset_path, tile_id);
      Texture tile_tex;
      if (!make_texture(tile_path, tile_path, &tile_tex)) continue;
      Texture::UdimTile tile;
      tile.udim = tile_id;
      tile.width = tile_tex.width;
      tile.height = tile_tex.height;
      tile.channels = tile_tex.channels;
      tile.pixels = std::move(tile_tex.pixels);
      tile.mips = std::move(tile_tex.mips);
      udim.budget_leases.insert(
          udim.budget_leases.end(),
          std::make_move_iterator(tile_tex.budget_leases.begin()),
          std::make_move_iterator(tile_tex.budget_leases.end()));
      udim.udim_tiles.push_back(std::move(tile));
    }
    if (!udim.udim_tiles.empty()) {
      id = int32_t(tc.textures->size());
      tc.textures->push_back(std::move(udim));
    }
  } else {
    id = adopt(asset_path, asset_path);
  }
  if (id < 0) {
    if (tc.missing_textures) (*tc.missing_textures)++;
    std::cerr << "WARN: failed to load texture: " << asset_path << "\n";
  }
  tc.by_key[key] = id;
  return id;
}

size_t TextureResidentBytes(const Texture &texture) {
  size_t bytes = texture.pixels.capacity();
  for (const Texture::Mip &mip : texture.mips) bytes += mip.data.capacity();
  for (const Texture::UdimTile &tile : texture.udim_tiles) {
    bytes += tile.pixels.capacity();
    for (const Texture::Mip &mip : tile.mips)
      bytes += mip.data.capacity();
  }
  return bytes;
}

void UpdateTextureStats(const std::vector<Texture> &textures,
                        RTPreviewStats *stats) {
  if (!stats) return;
  stats->texture_count = textures.size();
  uint64_t bytes = 0;
  for (const Texture &texture : textures) {
    const uint64_t current = static_cast<uint64_t>(TextureResidentBytes(texture));
    if (current > (std::numeric_limits<uint64_t>::max)() - bytes) {
      bytes = (std::numeric_limits<uint64_t>::max)();
      break;
    }
    bytes += current;
  }
  stats->texture_resident_bytes = bytes;
}

// Follow a connection on `prim` (e.g. "outputs:surface",
// "inputs:diffuseColor") to its target prim, or an invalid prim if unconnected.
lightusd::UsdPrim ConnectedPrimCore(const lightusd::Stage &stage,
                                          const lightusd::UsdPrim &prim,
                                          const std::string &prop) {
  const lightusd::PrimSpec *spec = prim.GetPrimSpec();
  if (!spec) return lightusd::UsdPrim();
  const std::vector<lightusd::Path> *c = spec->connection(prop);
  if (!c || c->empty()) return lightusd::UsdPrim();
  return stage.GetPrimAtPath((*c)[0].prim_path());
}

bool HasConnectionCore(const lightusd::UsdPrim &prim,
                       const std::string &prop) {
  const lightusd::PrimSpec *spec = prim.GetPrimSpec();
  if (!spec) return false;
  const std::vector<lightusd::Path> *c = spec->connection(prop);
  return c && !c->empty();
}

static std::atomic<bool> g_storm_look{false};
// Time at which constant display primvars (displayColor/displayOpacity) are
// read. Set per extracted frame; NaN (default value) until then.
static std::atomic<double> g_display_primvar_time{
    std::numeric_limits<double>::quiet_NaN()};

void ResetDisplayPrimvarTime() {
  g_display_primvar_time.store(std::numeric_limits<double>::quiet_NaN(),
                               std::memory_order_relaxed);
}

void SetStormLook(bool on) {
  g_storm_look.store(on, std::memory_order_relaxed);
}
bool StormLookCore() {
  return g_storm_look.load(std::memory_order_relaxed);
}

WrapMode ParseWrapMode(const std::string &s) {
  if (s == "clamp") return WrapMode::Clamp;
  if (s == "mirror") return WrapMode::Mirror;
  if (s == "black") return WrapMode::Black;
  return WrapMode::Repeat;  // "repeat"/"useMetadata"/default
}

bool ReadVec3Value(const lightusd::Value &value, Vec3 *out) {
  if (!out) return false;
  if (const float *f = value.as_float3()) {
    *out = Vec3{f[0], f[1], f[2]};
    return true;
  }
  if (const float *f = value.as_float4()) {
    *out = Vec3{f[0], f[1], f[2]};
    return true;
  }
  if (const float *f = value.as_float()) {
    *out = Vec3{*f, *f, *f};
    return true;
  }
  return false;
}

// Shared RGB-slot loading keeps emission/specular modifiers identical to
// diffuse: decode color space first, then apply the authored scale/bias.
int32_t LoadColorTextureCore(const lightusd::UsdPrim& texture,
                             TextureCache& cache, bool default_srgb = true) {
  const auto* value = texture.GetPropertyValue("inputs:file");
  if (!value) return -1;
  auto asset = value->as_asset_path();
  if (!asset) asset = value->as_string();
  if (!asset || asset->empty()) return -1;
  // Unauthored / useMetadata: Storm (-usdrecordLook) borders in black.
  const WrapMode fallback =
      StormLookCore() ? WrapMode::Black : WrapMode::Repeat;
  WrapMode wrap_s = fallback, wrap_t = fallback;
  if (const auto* v = texture.GetPropertyValue("inputs:wrapS"))
    if (auto token = v->as_token())
      wrap_s = *token == "useMetadata" ? fallback : ParseWrapMode(*token);
  if (const auto* v = texture.GetPropertyValue("inputs:wrapT"))
    if (auto token = v->as_token())
      wrap_t = *token == "useMetadata" ? fallback : ParseWrapMode(*token);
  bool srgb = default_srgb;
  if (const auto* v = texture.GetPropertyValue("inputs:sourceColorSpace"))
    if (auto token = v->as_token()) {
      if (*token == "raw" || *token == "linear") srgb = false;
      else if (*token == "sRGB" || *token == "srgb") srgb = true;
    }
  Vec3 scale{1, 1, 1}, bias{0, 0, 0};
  if (const auto* v = texture.GetPropertyValue("inputs:scale"))
    ReadVec3Value(*v, &scale);
  if (const auto* v = texture.GetPropertyValue("inputs:bias"))
    ReadVec3Value(*v, &bias);
  return LoadTextureCached(cache, AnchorAssetCore(texture, *asset), wrap_s,
                           wrap_t, srgb, scale, bias);
}

// Resolve a scalar PBR input (inputs:roughness / inputs:metallic) that connects
// to a UsdUVTexture outputs:{r,g,b,a} (e.g. ORM packing). Defaults to raw data
// and records the source channel.
void ResolveScalarTextureCore(const lightusd::Stage& stage,
                              const lightusd::UsdPrim& surf,
                              const std::string& input, TextureCache& tc,
                              ScalarTex* out) {
  const lightusd::PrimSpec* spec = surf.GetPrimSpec();
  if (!spec) return;
  const std::vector<lightusd::Path>* c = spec->connection(input);
  if (!c || c->empty()) return;
  const lightusd::Path& target = (*c)[0];
  lightusd::UsdPrim tex = stage.GetPrimAtPath(target.prim_path());
  if (!tex.IsValid()) return;
  const lightusd::Value *fv = tex.GetPropertyValue("inputs:file");
  if (!fv) return;
  auto ap = fv->as_asset_path();
  if (!ap) ap = fv->as_string();
  if (!ap || ap->empty()) return;
  // Scalar slots default to raw, but explicit RGB source color space wins.
  // The channel sampler preserves linear alpha independently of this choice.
  int32_t id = LoadColorTextureCore(tex, tc, false);
  if (id < 0) return;
  out->id = id;
  out->uv_xform = ResolveUvXform(stage, tex);
  const std::string prop = target.property_name();  // e.g. "outputs:g"
  if (!prop.empty()) {
    switch (prop.back()) {
      case 'g': out->ch = 1; break;
      case 'b': out->ch = 2; break;
      case 'a': out->ch = 3; break;
      default: out->ch = 0; break;  // r / rgb
    }
  }
  // UsdUVTexture inputs:scale / inputs:bias for the sampled channel (float4 or
  // scalar). out = raw*scale + bias. Stored for all scalar inputs; the caller
  // applies it only for displacement.
  if (const lightusd::Value *v = tex.GetPropertyValue("inputs:scale")) {
    if (const float *f = v->as_float4()) out->scale = f[std::min<int>(out->ch, 3)];
    else if (const float *s = v->as_float()) out->scale = *s;
  }
  if (const lightusd::Value *v = tex.GetPropertyValue("inputs:bias")) {
    if (const float *f = v->as_float4()) out->bias = f[std::min<int>(out->ch, 3)];
    else if (const float *s = v->as_float()) out->bias = *s;
  }
}

// Other shading models retain their existing presence-style diagnostic.
bool ResolveOpacityPresenceCore(const lightusd::Stage& stage,
                                const std::string& material_path) {
  const auto surface = ConnectedPrimCore(stage, stage.GetPrimAtPath(material_path), "outputs:surface");
  const auto* id = surface.GetPropertyValue("info:id");
  if (!id || !id->as_token() || *id->as_token() != "UsdPreviewSurface") return true;
  const auto* value = surface.GetPropertyValue("inputs:opacityMode");
  const auto mode = value ? value->as_token() : nullptr;
  return mode && *mode == "presence";
}

// Follow a bounded texture coordinate chain to its authored primvar.
std::string ResolveUvPrimvarCore(const lightusd::Stage& stage,
                                 lightusd::UsdPrim node) {
  for (unsigned depth = 0; node.IsValid() && depth < 32; ++depth) {
    const auto* id = node.GetPropertyValue("info:id");
    const auto name = id ? id->as_token() : lightusd::StringView();
    if (name && *name == "UsdPrimvarReader_float2") {
      const auto* value = node.GetPropertyValue("inputs:varname");
      if (!value) return {};
      auto primvar = value->as_token();
      if (!primvar) primvar = value->as_string();
      return primvar ? std::string(*primvar) : std::string();
    }
    if (name && *name == "UsdUVTexture")
      node = ConnectedPrimCore(stage, node, "inputs:st");
    else if (name && *name == "UsdTransform2d")
      node = ConnectedPrimCore(stage, node, "inputs:in");
    else
      return {};
  }
  return {};
}

const lightusd::Value* ShaderInputValue(const lightusd::Stage& stage,
                                        const lightusd::UsdPrim& prim,
                                        const std::string& input) {
  if (const lightusd::PrimSpec* spec = prim.GetPrimSpec()) {
    if (const auto* connections = spec->connection(input);
        connections && !connections->empty()) {
      const lightusd::Path& target = connections->front();
      const auto source = stage.GetPrimAtPath(target.prim_path());
      if (source.IsValid() && target.has_property())
        return source.GetPropertyValue(target.property_name());
      return nullptr;
    }
  }
  return prim.GetPropertyValue(input);
}

// Resolve a complete UsdTransform2d chain. The shader output applies each
// node to its input, so transforms encountered from the texture toward the
// primvar reader compose on the right.
UvXform ResolveUvXform(const lightusd::Stage& stage,
                       const lightusd::UsdPrim& uvtex) {
  UvXform x;
  lightusd::UsdPrim node = ConnectedPrimCore(stage, uvtex, "inputs:st");
  for (unsigned depth = 0; node.IsValid() && depth < 32; ++depth) {
    const lightusd::Value* idv = node.GetPropertyValue("info:id");
    const auto id = idv ? idv->as_token() : nullptr;
    if (!id || *id != "UsdTransform2d") break;

    float rot = 0.0f, sx = 1.0f, sy = 1.0f, tx = 0.0f, ty = 0.0f;
    if (const lightusd::Value* value = ShaderInputValue(stage, node, "inputs:rotation"))
      if (const float* v = value->as_float()) rot = *v;
    if (const lightusd::Value* value = ShaderInputValue(stage, node, "inputs:scale"))
      if (const float* v = value->as_float2()) { sx = v[0]; sy = v[1]; }
    if (const lightusd::Value* value = ShaderInputValue(stage, node, "inputs:translation"))
      if (const float* v = value->as_float2()) { tx = v[0]; ty = v[1]; }

    const float rad = rot * 3.14159265358979f / 180.0f;
    const float c = std::cos(rad), s = std::sin(rad);
    const float a00 = c * sx, a01 = -s * sy;
    const float a10 = s * sx, a11 = c * sy;
    const float old00 = x.m00, old01 = x.m01;
    const float old10 = x.m10, old11 = x.m11;
    x.tx += old00 * tx + old01 * ty;
    x.ty += old10 * tx + old11 * ty;
    x.m00 = old00 * a00 + old01 * a10;
    x.m01 = old00 * a01 + old01 * a11;
    x.m10 = old10 * a00 + old11 * a10;
    x.m11 = old10 * a01 + old11 * a11;
    node = ConnectedPrimCore(stage, node, "inputs:in");
  }
  // MaterialX image nodes put the UV chain on inputs:texcoord and transform it
  // with stdlib math nodes. Fold the constant scale (multiply_vector2[FA]) and
  // offset (add_vector2[FA]) into the same affine the CPU renderers consume.
  if (!node.IsValid()) {
    node = ConnectedPrimCore(stage, uvtex, "inputs:texcoord");
    for (unsigned depth = 0; node.IsValid() && depth < 32; ++depth) {
      const lightusd::Value* idv = node.GetPropertyValue("info:id");
      const auto id = idv ? idv->as_token() : nullptr;
      if (!id) break;
      float sx = 1.0f, sy = 1.0f, tx = 0.0f, ty = 0.0f;
      bool known = false;
      if (*id == "ND_multiply_vector2FA") {
        if (const lightusd::Value* v =
                ShaderInputValue(stage, node, "inputs:in2"))
          if (const float* f = v->as_float()) sx = sy = *f;
        known = true;
      } else if (*id == "ND_multiply_vector2") {
        if (const lightusd::Value* v =
                ShaderInputValue(stage, node, "inputs:in2"))
          if (const float* f = v->as_float2()) { sx = f[0]; sy = f[1]; }
        known = true;
      } else if (*id == "ND_add_vector2FA") {
        if (const lightusd::Value* v =
                ShaderInputValue(stage, node, "inputs:in2"))
          if (const float* f = v->as_float()) tx = ty = *f;
        known = true;
      } else if (*id == "ND_add_vector2") {
        if (const lightusd::Value* v =
                ShaderInputValue(stage, node, "inputs:in2"))
          if (const float* f = v->as_float2()) { tx = f[0]; ty = f[1]; }
        known = true;
      }
      if (!known) break;
      const float old00 = x.m00, old01 = x.m01;
      const float old10 = x.m10, old11 = x.m11;
      x.tx += old00 * tx + old01 * ty;
      x.ty += old10 * tx + old11 * ty;
      x.m00 = old00 * sx;
      x.m01 = old01 * sy;
      x.m10 = old10 * sx;
      x.m11 = old11 * sy;
      node = ConnectedPrimCore(stage, node, "inputs:in1");
    }
  }
  x.identity = x.m00 == 1.0f && x.m01 == 0.0f && x.m10 == 0.0f &&
               x.m11 == 1.0f && x.tx == 0.0f && x.ty == 0.0f;
  return x;
}


// Material -> UsdPreviewSurface -> inputs:diffuseColor connected to a
// UsdPrimvarReader_float3/color3: return its inputs:varname, else "".
std::string DiffusePrimvarReaderNameCore(const lightusd::Stage &stage,
                                         const std::string &material_path) {
  const lightusd::UsdPrim mat = stage.GetPrimAtPath(material_path);
  if (!mat.IsValid()) return {};
  auto shader_id = [](const lightusd::UsdPrim &p) -> std::string {
    const lightusd::Value *id = p.GetPropertyValue("info:id");
    const auto tok = id ? id->as_token() : nullptr;
    return tok ? std::string(*tok) : std::string();
  };
  const lightusd::UsdPrim surface =
      ConnectedPrimCore(stage, mat, "outputs:surface");
  if (!surface.IsValid() || shader_id(surface) != "UsdPreviewSurface")
    return {};
  // diffuseColor -> (NodeGraph output ->)* UsdPrimvarReader. A connection to
  // a NodeGraph lands on its output, which in turn connects inward; bounded
  // so a cyclic graph cannot spin.
  const lightusd::PrimSpec *spec = surface.GetPrimSpec();
  const std::vector<lightusd::Path> *c =
      spec ? spec->connection("inputs:diffuseColor") : nullptr;
  if (!c || c->empty()) return {};
  lightusd::Path target = (*c)[0];
  lightusd::UsdPrim reader;
  for (int hop = 0; hop < 16; ++hop) {
    const lightusd::UsdPrim p = stage.GetPrimAtPath(target.prim_path().str());
    if (!p.IsValid()) return {};
    if (!shader_id(p).empty()) { reader = p; break; }
    // NodeGraph: follow the connected output's own connection.
    const lightusd::PrimSpec *ps = p.GetPrimSpec();
    const std::string prop = target.property_name();
    const std::vector<lightusd::Path> *next =
        (ps && !prop.empty()) ? ps->connection(prop) : nullptr;
    if (!next || next->empty()) return {};
    target = (*next)[0];
  }
  if (!reader.IsValid()) return {};
  const std::string rid = shader_id(reader);
  if (rid != "UsdPrimvarReader_float3" && rid != "UsdPrimvarReader_color3" &&
      rid != "UsdPrimvarReader_normal3" && rid != "UsdPrimvarReader_vector3")
    return {};
  const lightusd::Value *vn = reader.GetPropertyValue("inputs:varname");
  if (!vn) return {};
  if (const auto s = vn->as_string()) return *s;
  if (const auto t = vn->as_token()) return *t;
  return {};
}

void ResolveMeshMaterialCore(const lightusd::Stage &stage,
                             const lightusd::UsdPrim &mesh,
                             TextureCache &tc, Vec3 *base_color, int32_t *tex_id,
                             float *roughness, float *metallic,
                             int32_t *normal_tex_id, UvXform *uv_xform,
                             std::array<UvXform, kRtTexUvLaneCount> *uv_xforms,
                             ScalarTex *rough_tex, ScalarTex *metal_tex,
                             Vec3 *emission, int32_t *emission_tex_id,
                             float *occlusion, ScalarTex *occ_tex,
                             float *opacity, ScalarTex *opacity_tex,
                             float *opacity_threshold, float *clearcoat,
                             float *clearcoat_roughness, ScalarTex *clearcoat_tex,
                             ScalarTex *clearcoat_rough_tex, Vec3 *specular_color,
                             int32_t *specular_tex_id, float *ior,
                             uint8_t *use_specular_workflow,
                             bool *vertex_color, float *displacement,
                             ScalarTex *displacement_tex) {
  // Geometry display primvars: the unmaterialed base color/opacity (e.g. ALab
  // geom-only meshes). The first value seeds the constant base; a >1-element
  // array is per-vertex/faceVarying/uniform and sets *vertex_color so the stream
  // stores per-corner colors (see AddRTPreviewMeshCore). A bound material below
  // overrides the constant color.
  const double kDefaultTime = g_display_primvar_time.load(std::memory_order_relaxed);
  lightusd::tydra::ValueArrayRead<float> dc;
  if (lightusd::tydra::ReadFloatArray(
          mesh, "primvars:displayColor", kDefaultTime, &dc)) {
    if (dc.size() >= 3) *base_color = Vec3{dc[0], dc[1], dc[2]};
    if (vertex_color && dc.size() > 3) *vertex_color = true;
  }
  if (opacity) {
    lightusd::tydra::ValueArrayRead<float> od;
    if (lightusd::tydra::ReadFloatArray(
            mesh, "primvars:displayOpacity", kDefaultTime, &od)) {
      if (!od.empty()) *opacity = std::min(1.0f, std::max(0.0f, od[0]));
      if (vertex_color && od.size() > 1) *vertex_color = true;
    }
  }
  const std::string bindPath =
      lightusd::GetInheritedBoundMaterialPath(stage, mesh.GetPath().str());
  if (bindPath.empty()) return;
  lightusd::UsdPrim mat = stage.GetPrimAtPath(bindPath);
  if (!mat.IsValid()) return;
  lightusd::UsdPrim surf = ConnectedPrimCore(stage, mat, "outputs:surface");
  if (!surf.IsValid()) {
    surf = ConnectedPrimCore(stage, mat, "outputs:mtlx:surface");
  }
  if (!surf.IsValid()) return;
  if (base_color) {
    *base_color = Vec3{0.18f, 0.18f, 0.18f};  // UsdPreviewSurface default.
  }
  if (roughness) *roughness = 0.5f;  // UsdPreviewSurface shader default.

  // Scalar PBR params (UsdPreviewSurface inputs:roughness / inputs:metallic).
  if (const lightusd::Value *r = surf.GetPropertyValue("inputs:roughness")) {
    if (const float *f = r->as_float()) *roughness = std::min(1.0f, std::max(0.0f, *f));
  }
  if (const lightusd::Value *m = surf.GetPropertyValue("inputs:metallic")) {
    if (const float *f = m->as_float()) *metallic = std::min(1.0f, std::max(0.0f, *f));
  }
  // Roughness/metallic textures (channel-aware; ORM packing).
  if (rough_tex)
    ResolveScalarTextureCore(stage, surf, "inputs:roughness", tc, rough_tex);
  if (metal_tex)
    ResolveScalarTextureCore(stage, surf, "inputs:metallic", tc, metal_tex);
  if (uv_xforms) {
    if (rough_tex) (*uv_xforms)[kRtTexUvRoughness] = rough_tex->uv_xform;
    if (metal_tex) (*uv_xforms)[kRtTexUvMetallic] = metal_tex->uv_xform;
  }

  // Occlusion (AO) scalar + optional texture.
  if (const lightusd::Value *o = surf.GetPropertyValue("inputs:occlusion"))
    if (const float *f = o->as_float())
      if (occlusion) *occlusion = std::min(1.0f, std::max(0.0f, *f));
  if (occ_tex)
    ResolveScalarTextureCore(stage, surf, "inputs:occlusion", tc, occ_tex);
  if (uv_xforms && occ_tex)
    (*uv_xforms)[kRtTexUvOcclusion] = occ_tex->uv_xform;

  // Displacement: UsdPreviewSurface inputs:displacement offsets the surface along
  // its normal (scene units). A scalar constant and/or a channel-aware height
  // texture (raw, like roughness/opacity). Applied per-vertex at mesh-build time
  // (coarse displacement) -- see AddRTPreviewMeshCore.
  if (const lightusd::Value *d =
          surf.GetPropertyValue("inputs:displacement"))
    if (const float *f = d->as_float())
      if (displacement) *displacement = *f;
  if (displacement_tex)
    ResolveScalarTextureCore(stage, surf, "inputs:displacement", tc,
                             displacement_tex);
  if (uv_xforms && displacement_tex)
    (*uv_xforms)[kRtTexUvDisplacement] = displacement_tex->uv_xform;

  // Transparency: UsdPreviewSurface inputs:opacity (scalar const, multiplied into
  // any displayOpacity) + optional channel-aware texture (commonly the diffuse
  // map's alpha, outputs:a). inputs:opacityThreshold > 0 turns it into an alpha
  // cutout (mask) instead of translucent blending.
  const bool opacity_connected = HasConnectionCore(surf, "inputs:opacity");
  if (const lightusd::Value *o = surf.GetPropertyValue("inputs:opacity"))
    if (const float *f = o->as_float())
      if (opacity && !opacity_connected)
        *opacity *= std::min(1.0f, std::max(0.0f, *f));
  if (opacity_tex)
    ResolveScalarTextureCore(stage, surf, "inputs:opacity", tc, opacity_tex);
  if (uv_xforms && opacity_tex)
    (*uv_xforms)[kRtTexUvOpacity] = opacity_tex->uv_xform;
  if (const lightusd::Value *ot =
          surf.GetPropertyValue("inputs:opacityThreshold"))
    if (const float *f = ot->as_float())
      if (opacity_threshold) *opacity_threshold = std::max(0.0f, *f);

  // Clearcoat: a second specular lobe (weight + roughness), each a scalar const
  // plus optional channel-aware texture. Only contributes under IBL (like base
  // roughness/metallic).
  if (const lightusd::Value *c = surf.GetPropertyValue("inputs:clearcoat"))
    if (const float *f = c->as_float())
      if (clearcoat) *clearcoat = std::min(1.0f, std::max(0.0f, *f));
  if (const lightusd::Value *cr =
          surf.GetPropertyValue("inputs:clearcoatRoughness"))
    if (const float *f = cr->as_float())
      if (clearcoat_roughness)
        *clearcoat_roughness = std::min(1.0f, std::max(0.0f, *f));
  if (clearcoat_tex)
    ResolveScalarTextureCore(stage, surf, "inputs:clearcoat", tc, clearcoat_tex);
  if (clearcoat_rough_tex)
    ResolveScalarTextureCore(stage, surf, "inputs:clearcoatRoughness", tc,
                             clearcoat_rough_tex);
  if (uv_xforms) {
    if (clearcoat_tex)
      (*uv_xforms)[kRtTexUvCoatWeight] = clearcoat_tex->uv_xform;
    if (clearcoat_rough_tex)
      (*uv_xforms)[kRtTexUvCoatRoughness] = clearcoat_rough_tex->uv_xform;
  }

  // Specular workflow: inputs:useSpecularWorkflow swaps the metallic F0 derivation
  // for an explicit inputs:specularColor (constant + optional color texture).
  // inputs:ior sets the dielectric F0 in the (default) metallic workflow; ior 1.5
  // reproduces the fixed 0.04 used before, so the default is byte-identical.
  if (const lightusd::Value *uw =
          surf.GetPropertyValue("inputs:useSpecularWorkflow")) {
    if (const int32_t *i = uw->as_int())
      if (use_specular_workflow) *use_specular_workflow = (*i != 0) ? 1 : 0;
  }
  if (const lightusd::Value *iv = surf.GetPropertyValue("inputs:ior"))
    if (const float *f = iv->as_float())
      if (ior && *f > 0.0f) *ior = *f;
  if (const lightusd::Value *sc =
          surf.GetPropertyValue("inputs:specularColor"))
    if (const float *f = sc->as_float3())
      if (specular_color) *specular_color = Vec3{f[0], f[1], f[2]};
  if (specular_tex_id) {
    auto texture=ConnectedPrimCore(stage,surf,"inputs:specularColor");
    if(texture.IsValid()) {
      const int32_t id=LoadColorTextureCore(texture,tc);
      if(id>=0) {
        *specular_tex_id=id;
        if(specular_color)*specular_color=Vec3{1,1,1};
        if (uv_xforms)
          (*uv_xforms)[kRtTexUvSpecular] = ResolveUvXform(stage, texture);
        if(uv_xform && uv_xform->identity)*uv_xform=ResolveUvXform(stage,texture);
      }
    }
  }

  // Emissive color: constant + optional UsdUVTexture (sRGB color).
  if (const lightusd::Value *e =
          surf.GetPropertyValue("inputs:emissiveColor"))
    if (const float *f = e->as_float3())
      if (emission) *emission = Vec3{f[0], f[1], f[2]};
  if (emission_tex_id) {
    auto texture=ConnectedPrimCore(stage,surf,"inputs:emissiveColor");
    if(texture.IsValid()) {
      const int32_t id=LoadColorTextureCore(texture,tc);
      if(id>=0) {
        *emission_tex_id=id;
        if(emission)*emission=Vec3{1,1,1};
        if (uv_xforms)
          (*uv_xforms)[kRtTexUvEmissive] = ResolveUvXform(stage, texture);
        if(uv_xform && uv_xform->identity)*uv_xform=ResolveUvXform(stage,texture);
      }
    }
  }

  // Constant diffuse color (also the texture's fallback tint).
  if (const lightusd::Value *diffuseColorVal =
          surf.GetPropertyValue("inputs:diffuseColor")) {
    if (const float *f = diffuseColorVal->as_float3()) {
      *base_color = Vec3{f[0], f[1], f[2]};
    }
  }
  // Diffuse texture: inputs:diffuseColor -> UsdUVTexture(inputs:file), honoring
  // its wrapS/wrapT and sourceColorSpace (sRGB by default for color).
  lightusd::UsdPrim tex =
      ConnectedPrimCore(stage, surf, "inputs:diffuseColor");
  if (tex.IsValid()) {
    const int32_t id=LoadColorTextureCore(tex,tc);
    if(id>=0) {
      *tex_id=id;
      *base_color=Vec3{1,1,1};
      if (uv_xforms)
        (*uv_xforms)[kRtTexUvBase] = ResolveUvXform(stage, tex);
      if(uv_xform)*uv_xform=ResolveUvXform(stage,tex);
    }
  }

  // Tangent-space normal map: inputs:normal -> UsdUVTexture(inputs:file). Always
  // raw (non-sRGB); scale/bias default to the UsdPreviewSurface convention
  // (2,-1) that unpacks a [0,1] texel to a [-1,1] tangent-space normal.
  lightusd::UsdPrim ntex = ConnectedPrimCore(stage, surf, "inputs:normal");
  if (ntex.IsValid()) {
    if (const lightusd::Value *fv = ntex.GetPropertyValue("inputs:file")) {
      auto ap = fv->as_asset_path();
      if (!ap) ap = fv->as_string();
      if (ap && !ap->empty()) {
        WrapMode ws = WrapMode::Repeat, wt = WrapMode::Repeat;
        if (const lightusd::Value *v = ntex.GetPropertyValue("inputs:wrapS"))
          if (auto t = v->as_token()) ws = ParseWrapMode(*t);
        if (const lightusd::Value *v = ntex.GetPropertyValue("inputs:wrapT"))
          if (auto t = v->as_token()) wt = ParseWrapMode(*t);
        Vec3 scale{2.0f, 2.0f, 2.0f}, bias{-1.0f, -1.0f, -1.0f};
        if (const lightusd::Value *v = ntex.GetPropertyValue("inputs:scale")) {
          ReadVec3Value(*v, &scale);
        }
        if (const lightusd::Value *v = ntex.GetPropertyValue("inputs:bias")) {
          ReadVec3Value(*v, &bias);
        }
        int32_t id =
            LoadTextureCached(tc, AnchorAssetCore(ntex, *ap), ws, wt, /*srgb=*/false, scale, bias);
        if (id >= 0) {
          *normal_tex_id = id;
          if (uv_xforms)
            (*uv_xforms)[kRtTexUvNormal] = ResolveUvXform(stage, ntex);
          if (uv_xform && uv_xform->identity)
            *uv_xform = ResolveUvXform(stage, ntex);
        }
      }
    }
  }
}

void ApplyDisplayPrimvarsCore(const lightusd::UsdPrim &mesh,
                              MeshJobCore *job) {
  if (!job) return;
  const double kDefaultTime = g_display_primvar_time.load(std::memory_order_relaxed);
  lightusd::tydra::ValueArrayRead<float> dc;
  if (lightusd::tydra::ReadFloatArray(
          mesh, "primvars:displayColor", kDefaultTime, &dc)) {
    if (dc.size() >= 3) job->base_color = Vec3{dc[0], dc[1], dc[2]};
    if (dc.size() > 3) job->vertex_color = true;
  }
  lightusd::tydra::ValueArrayRead<float> od;
  if (lightusd::tydra::ReadFloatArray(
          mesh, "primvars:displayOpacity", kDefaultTime, &od)) {
    if (!od.empty()) job->opacity = std::min(1.0f, std::max(0.0f, od[0]));
    if (od.size() > 1) job->vertex_color = true;
  }
}

void ApplyConstantPrimvarDiffuse(const lightusd::Stage &stage,
                                 const lightusd::UsdPrim &mesh,
                                 const std::string &material_path, double time,
                                 Vec3 *diffuse,
                                 lightusd::tydra::LightRtOpenPBRParams *pbr) {
  const auto material = stage.GetPrimAtPath(material_path);
  const std::string surface = lightusd::ComputeTerminalSource(stage, material, {});
  if (surface.empty()) return;
  auto reader = stage.GetPrimAtPath(lightusd::Path(surface).prim_path());
  std::string port = "inputs:diffuseColor";
  lightusd::AttributeEval eval(&stage);
  for (int depth = 0; depth < 16; ++depth) {
    const std::string source = eval.GetConnectionPath(reader, port);
    if (source.empty()) return;
    const lightusd::Path path(source);
    reader = stage.GetPrimAtPath(path.prim_path());
    if (!reader.IsValid()) return;
    port = path.property_name();
    if (lightusd::IsShader(reader)) break;
  }
  const auto *id = reader.GetPropertyValue("info:id");
  if (!id || !id->as_token() || *id->as_token() != "UsdPrimvarReader_float3" ||
      port != "outputs:result") return;

  Vec3 color{0.0f, 0.0f, 0.0f};
  lightusd::Value fallback;
  if (lightusd::ResolveShaderPortValue(stage, reader, "inputs:fallback", &fallback, time))
    ReadVec3Value(fallback, &color);
  const std::string name = lightusd::GetPrimvarReaderVarname(stage, reader);
  if (!name.empty()) {
    const std::string attribute_name = "primvars:" + name;
    lightusd::EvalOptions options;
    options.time = std::isfinite(time) ? lightusd::TimeQuery::Numeric(time)
                                       : lightusd::TimeQuery::Default();
    options.follow_connections = false;
    for (auto owner = mesh; owner.IsValid(); owner = owner.GetParent()) {
      if (!owner.HasAuthoredProperty(attribute_name)) continue;
      lightusd::tydra::MeshFloatAttribute attr;
      if (lightusd::tydra::ReadMeshFloatAttribute(
              owner, attribute_name, options, 3, 0, 0, &attr)) {
        // Varying data belongs in the geometry stream.
        if (attr.interpolation != "constant") return;
        size_t index = 0;
        if (attr.TupleIndex(0, 0, 0, &index))
          color = {attr.values[index * 3], attr.values[index * 3 + 1],
                   attr.values[index * 3 + 2]};
      } else {
        const auto value = eval.EvalWith(owner, attribute_name, options);
        const auto *tuple = value.success ? value.value.as_float3() : nullptr;
        if (tuple) color = {tuple[0], tuple[1], tuple[2]};
      }
      break;
    }
  }
  *diffuse = color;
  if (pbr) {
    pbr->baseColor[0] = color.x;
    pbr->baseColor[1] = color.y;
    pbr->baseColor[2] = color.z;
  }
}

void AssignResolvedToJob(const ResolvedMat &r, MeshJobCore *job) {
  if (!job) return;
  job->uv_primvar = r.uv_primvar;
  job->uv_primvar1 = r.uv_primvar1;
  job->uv_set_bits = r.uv_set_bits;
  job->base_color = r.base_color;
  job->tex_id = r.tex_id;
  job->tex_id_is_coat_color_fallback = r.tex_id_is_coat_color_fallback;
  job->roughness = r.roughness;
  job->metallic = r.metallic;
  job->normal_tex_id = r.normal_tex_id;
  job->coat_normal_tex_id = r.coat_normal_tex_id;
  job->uv_xform = r.uv_xform;
  job->uv_xforms = r.uv_xforms;
  job->rough_tex = r.rough_tex;
  job->metal_tex = r.metal_tex;
  job->emission = r.emission;
  job->emission_tex_id = r.emission_tex_id;
  job->occlusion = r.occlusion;
  job->occ_tex = r.occ_tex;
  job->opacity = r.opacity;
  job->opacity_tex = r.opacity_tex;
  job->opacity_threshold = r.opacity_threshold;
  job->opacity_presence = r.opacity_presence;
  job->clearcoat = r.clearcoat;
  job->clearcoat_roughness = r.clearcoat_roughness;
  job->clearcoat_tex = r.clearcoat_tex;
  job->clearcoat_rough_tex = r.clearcoat_rough_tex;
  job->specular_color = r.specular_color;
  job->specular_tex_id = r.specular_tex_id;
  job->ior = r.ior;
  job->use_specular_workflow = r.use_specular_workflow;
  job->vertex_color = r.vertex_color;
  job->displacement = r.displacement;
  job->displacement_tex = r.displacement_tex;
  job->has_openpbr = r.has_openpbr;
  job->is_preview_surface = r.is_preview_surface;
  job->openpbr = r.openpbr;
  job->material_path = r.material_path;
  job->materialx_graph_json = r.materialx_graph_json;
}

ResolvedMat CaptureResolvedFromJob(const MeshJobCore &job) {
  ResolvedMat r;
  r.uv_primvar = job.uv_primvar;
  r.uv_primvar1 = job.uv_primvar1;
  r.uv_set_bits = job.uv_set_bits;
  r.base_color = job.base_color;
  r.tex_id = job.tex_id;
  r.tex_id_is_coat_color_fallback = job.tex_id_is_coat_color_fallback;
  r.roughness = job.roughness;
  r.metallic = job.metallic;
  r.normal_tex_id = job.normal_tex_id;
  r.coat_normal_tex_id = job.coat_normal_tex_id;
  r.uv_xform = job.uv_xform;
  r.uv_xforms = job.uv_xforms;
  r.rough_tex = job.rough_tex;
  r.metal_tex = job.metal_tex;
  r.emission = job.emission;
  r.emission_tex_id = job.emission_tex_id;
  r.occlusion = job.occlusion;
  r.occ_tex = job.occ_tex;
  r.opacity = job.opacity;
  r.opacity_tex = job.opacity_tex;
  r.opacity_threshold = job.opacity_threshold;
  r.opacity_presence = job.opacity_presence;
  r.clearcoat = job.clearcoat;
  r.clearcoat_roughness = job.clearcoat_roughness;
  r.clearcoat_tex = job.clearcoat_tex;
  r.clearcoat_rough_tex = job.clearcoat_rough_tex;
  r.specular_color = job.specular_color;
  r.specular_tex_id = job.specular_tex_id;
  r.ior = job.ior;
  r.use_specular_workflow = job.use_specular_workflow;
  r.vertex_color = job.vertex_color;
  r.displacement = job.displacement;
  r.displacement_tex = job.displacement_tex;
  r.has_openpbr = job.has_openpbr;
  r.is_preview_surface = job.is_preview_surface;
  r.openpbr = job.openpbr;
  r.material_path = job.material_path;
  r.materialx_graph_json = job.materialx_graph_json;
  return r;
}

TriMat TriMatFromResolved(const ResolvedMat &r) {
  TriMat m;
  m.base_color = r.base_color;
  m.emission = r.emission;
  m.roughness = r.roughness;
  m.metallic = r.metallic;
  m.tex_id = r.tex_id;
  m.normal_tex_id = r.normal_tex_id;
  m.rough_tex_id = r.rough_tex.id;
  m.metal_tex_id = r.metal_tex.id;
  m.emission_tex_id = r.emission_tex_id;
  m.occ_tex_id = r.occ_tex.id;
  m.occlusion = r.occlusion;
  m.opacity = r.opacity;
  m.opacity_tex_id = r.opacity_tex.id;
  m.opacity_threshold = r.opacity_threshold;
  m.opacity_presence = r.opacity_presence;
  m.clearcoat = r.clearcoat;
  m.clearcoat_roughness = r.clearcoat_roughness;
  m.clearcoat_tex_id = r.clearcoat_tex.id;
  m.clearcoat_rough_tex_id = r.clearcoat_rough_tex.id;
  m.rough_ch = r.rough_tex.ch;
  m.metal_ch = r.metal_tex.ch;
  m.occ_ch = r.occ_tex.ch;
  m.opacity_ch = r.opacity_tex.ch;
  m.clearcoat_ch = r.clearcoat_tex.ch;
  m.clearcoat_rough_ch = r.clearcoat_rough_tex.ch;
  m.rough_tex_scale = r.rough_tex.scale;
  m.rough_tex_bias = r.rough_tex.bias;
  m.metal_tex_scale = r.metal_tex.scale;
  m.metal_tex_bias = r.metal_tex.bias;
  m.occ_tex_scale = r.occ_tex.scale;
  m.occ_tex_bias = r.occ_tex.bias;
  m.opacity_tex_scale = r.opacity_tex.scale;
  m.opacity_tex_bias = r.opacity_tex.bias;
  m.clearcoat_tex_scale = r.clearcoat_tex.scale;
  m.clearcoat_tex_bias = r.clearcoat_tex.bias;
  m.clearcoat_rough_tex_scale = r.clearcoat_rough_tex.scale;
  m.clearcoat_rough_tex_bias = r.clearcoat_rough_tex.bias;
  m.specular_color = r.specular_color;
  m.specular_tex_id = r.specular_tex_id;
  m.ior = r.ior;
  m.use_specular_workflow = r.use_specular_workflow;
  m.is_preview_surface = r.is_preview_surface ? 1 : 0;
  return m;
}

WrapMode ToTusdrWrap(lightusd::tydra::WrapMode w) {
  using CoreWrap = lightusd::tydra::WrapMode;
  switch (w) {
    case CoreWrap::Clamp: return WrapMode::Clamp;
    case CoreWrap::Mirror: return WrapMode::Mirror;
    case CoreWrap::Black: return WrapMode::Black;
    case CoreWrap::Repeat:
    default: return WrapMode::Repeat;
  }
}

uint8_t ToScalarChannel(lightusd::tydra::RenderTexture::Channel ch) {
  using Channel = lightusd::tydra::RenderTexture::Channel;
  switch (ch) {
    case Channel::G: return 1;
    case Channel::B: return 2;
    case Channel::A: return 3;
    case Channel::R:
    case Channel::RGB:
    case Channel::RGBA:
    default: return 0;
  }
}

bool LoadRenderTexture(const lightusd::tydra::RenderScene &scene,
                       int32_t texture_id, TextureCache &tc, bool srgb,
                       const Vec3 *fallback_scale, const Vec3 *fallback_bias,
                       int32_t *out) {
  if (!out || texture_id < 0 ||
      size_t(texture_id) >= scene.textures.size()) {
    return false;
  }
  const lightusd::tydra::RenderTexture &tex =
      scene.textures[size_t(texture_id)];
  // Prefer the RESOLVED image path: `asset_path` is the raw authored string,
  // which in a nested look layer is relative to THAT layer, not to the scene
  // file. `resolved_path` carries the authoring layer's anchor (asset-anchor.hh).
  std::string asset;
  if (tex.image_id >= 0 && size_t(tex.image_id) < scene.images.size()) {
    asset = scene.images[size_t(tex.image_id)].resolved_path;
  }
  // The image of a sparse UDIM texture is its first tile. Keep the pattern,
  // beside that tile, so every tile is loaded.
  if (IsUdimPattern(tex.asset_path) && !IsUdimPattern(asset)) {
    const std::string dir =
        lightusd::AssetResolver::IsAbsolutePath(tex.asset_path)
            ? std::string() : lightusd::io::GetBaseDir(asset);
    asset = dir.empty() ? tex.asset_path
                        : lightusd::io::JoinPath(
                              dir, lightusd::io::GetBaseFilename(tex.asset_path));
  }
  if (asset.empty()) asset = tex.asset_path;
  if (asset.empty()) return false;
  Vec3 scale{tex.scale_value.x, tex.scale_value.y, tex.scale_value.z};
  Vec3 bias{tex.bias.x, tex.bias.y, tex.bias.z};
  if (fallback_scale && fallback_bias &&
      scale.x == 1.0f && scale.y == 1.0f && scale.z == 1.0f &&
      bias.x == 0.0f && bias.y == 0.0f && bias.z == 0.0f) {
    scale = *fallback_scale;
    bias = *fallback_bias;
  }
  // The caller's per-slot default ("color slots sRGB, data slots raw") is only
  // the fallback for "auto": an AUTHORED sourceColorSpace / colorSpace asset
  // metadata overrides it. Without this, a base-color map authored "raw"
  // (linear) was sRGB-decoded a second time, crushing the midtones -- and
  // disagreeing with the legacy resolver, which honors the attribute.
  bool effective_srgb = srgb;
  std::string source_space = tex.source_color_space;
  const bool infer_srgb = source_space.empty() || source_space == "auto";
  lightusd::color::ColorSpaceDesc source_desc;
  lightusd::color::ColorSpaceDesc display_desc;
  lightusd::color::ColorTransform color_transform;
  const lightusd::color::ColorTransform *color_transform_ptr = nullptr;
  if (infer_srgb) {
    // The decoder can inspect the source before expanding grayscale channels.
  } else if (tex.color_transform_valid &&
      lightusd::color::GetBuiltinColorSpace("lin_rec709_scene", &display_desc)) {
    source_desc.name = source_space;
    source_desc.gamma = tex.source_gamma;
    source_desc.linear_bias = tex.source_linear_bias;
    source_desc.kind = tex.source_color_is_data
                           ? lightusd::color::ColorSpaceKind::Data
                           : lightusd::color::ColorSpaceKind::Color;
    color_transform.source = source_desc;
    color_transform.destination = display_desc;
    color_transform.bypass = tex.color_transform_bypass;
    std::copy(tex.source_to_display_linear,
              tex.source_to_display_linear + 9, color_transform.matrix);
    color_transform_ptr = &color_transform;
    effective_srgb = !tex.source_color_is_data &&
                     std::fabs(tex.source_gamma - 2.4f) < 1.0e-5f &&
                     std::fabs(tex.source_linear_bias - 0.055f) < 1.0e-5f;
  } else if (lightusd::color::GetBuiltinColorSpace(source_space, &source_desc) &&
      lightusd::color::GetBuiltinColorSpace("lin_rec709_scene", &display_desc) &&
      lightusd::color::BuildColorTransform(source_desc, display_desc,
                                           &color_transform)) {
    color_transform_ptr = &color_transform;
    // Keep the sRGB hint for linear-light texture resizing. Sampling uses the
    // full transform below (and therefore does not double-decode); linear/data
    // spaces must not fall through to the compatibility sRGB decoder.
    effective_srgb =
        lightusd::color::CanonicalizeToken(source_space).rfind("srgb_", 0) == 0;
  } else if (source_space == "raw" || source_space == "Raw" ||
             source_space == "linear") {
    effective_srgb = false;
  } else if (source_space == "sRGB" || source_space == "srgb") {
    effective_srgb = true;
  }
  const int32_t id =
      LoadTextureCached(tc, asset,
                        tex.wrap_s_use_metadata && StormLookCore()
                            ? WrapMode::Black : ToTusdrWrap(tex.wrap_s),
                        tex.wrap_t_use_metadata && StormLookCore()
                            ? WrapMode::Black : ToTusdrWrap(tex.wrap_t),
                        effective_srgb, scale, bias,
                        color_transform_ptr, infer_srgb);
  if (id < 0) return false;
  *out = id;
  return true;
}

bool LoadRenderScalarTexture(const lightusd::tydra::RenderScene &scene,
                             const lightusd::tydra::ShaderParam &param,
                             TextureCache &tc, bool srgb, ScalarTex *out) {
  if (!out || param.texture_id < 0 ||
      size_t(param.texture_id) >= scene.textures.size()) {
    return false;
  }
  const lightusd::tydra::RenderTexture &tex =
      scene.textures[size_t(param.texture_id)];
  const uint8_t ch = ToScalarChannel(tex.output_channel);
  int32_t id = -1;
  if (!LoadRenderTexture(scene, param.texture_id, tc, srgb, nullptr, nullptr, &id)) {
    return false;
  }
  const float scale_values[4] = {tex.scale_value.x, tex.scale_value.y,
                                 tex.scale_value.z, tex.scale_value.w};
  const float bias_values[4] = {tex.bias.x, tex.bias.y, tex.bias.z, tex.bias.w};
  out->id = id;
  out->ch = ch;
  out->scale = scale_values[std::min<int>(ch, 3)];
  out->bias = bias_values[std::min<int>(ch, 3)];
  return true;
}

void ApplyRenderTextureUvXform(const lightusd::Stage &stage,
                               const lightusd::tydra::RenderScene &scene,
                               int32_t texture_id, bool only_if_identity,
                               UvXform *out) {
  if (!out || texture_id < 0 || size_t(texture_id) >= scene.textures.size()) {
    return;
  }
  if (only_if_identity && !out->identity) return;
  const std::string &prim_path = scene.textures[size_t(texture_id)].prim_path;
  if (prim_path.empty()) return;
  lightusd::UsdPrim tex = stage.GetPrimAtPath(prim_path);
  if (!tex.IsValid()) return;
  *out = ResolveUvXform(stage, tex);
}

void ComposeUvXform(UvXform *out, float scale_u, float scale_v,
                    float offset_u, float offset_v) {
  if (!out) return;
  const float m00 = out->m00, m01 = out->m01;
  const float m10 = out->m10, m11 = out->m11;
  const float tx = out->tx, ty = out->ty;
  out->m00 = scale_u * m00;
  out->m01 = scale_u * m01;
  out->m10 = scale_v * m10;
  out->m11 = scale_v * m11;
  out->tx = scale_u * tx + offset_u;
  out->ty = scale_v * ty + offset_v;
  out->identity = out->m00 == 1.0f && out->m01 == 0.0f &&
                   out->m10 == 0.0f && out->m11 == 1.0f &&
                   out->tx == 0.0f && out->ty == 0.0f;
}

void ApplyMaterialXGraphUvXforms(
    const lightusd::tydra::OpenPBRSurfaceShader &shader,
    const lightusd::tydra::RenderScene &scene,
    const std::string &material_path,
    std::array<UvXform, kRtTexUvLaneCount> *uv_xforms) {
  if (!uv_xforms || shader.nodegraph_json.empty()) return;
  lusdview::DrawMaterialCPU material;
  material.materialXNodeGraphJson = shader.nodegraph_json;
  std::string error;
  if (!lusdview::CompileMaterialXGraphRuntime(&material, &error)) return;

  struct TextureLane {
    int32_t texture_id;
    uint32_t lane;
  };
  std::vector<TextureLane> lanes;
  const auto add = [&](const lightusd::tydra::ShaderParam &input,
                       uint32_t lane) {
    if (input.texture_id >= 0 && lane < kRtTexUvLaneCount)
      lanes.push_back({input.texture_id, lane});
  };
  add(shader.base_color, kRtTexUvBase);
  if (shader.base_color.texture_id < 0)
    add(shader.coat_color, kRtTexUvBase);
  add(shader.specular_color, kRtTexUvSpecular);
  add(shader.normal, kRtTexUvNormal);
  add(shader.coat_normal, kRtTexUvCoatNormal);
  add(shader.displacement, kRtTexUvDisplacement);
  add(shader.is_standard_surface ? shader.specular_roughness
                                 : shader.base_roughness,
      kRtTexUvRoughness);
  add(shader.base_metalness, kRtTexUvMetallic);
  add(shader.emission_color, kRtTexUvEmissive);
  add(shader.opacity, kRtTexUvOpacity);
  add(shader.coat_weight, kRtTexUvCoatWeight);
  add(shader.coat_roughness, kRtTexUvCoatRoughness);
  if (lanes.empty()) return;

  const auto normalize = [](std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    while (path.compare(0, 2, "./") == 0) path.erase(0, 2);
    return path;
  };
  const auto basename = [](const std::string &path) {
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
  };
  const auto belongs_to_material = [&](const lightusd::tydra::RenderTexture &tex) {
    if (material_path.empty() || tex.prim_path.empty()) return false;
    return tex.prim_path.compare(0, material_path.size(), material_path) == 0 &&
           tex.prim_path.size() > material_path.size() &&
           tex.prim_path[material_path.size()] == '/';
  };
  for (const lusdview::MaterialXGraphNodeCPU &node :
       material.materialXGraph.nodes) {
    if ((node.op != lusdview::MaterialXGraphOpCPU::Image &&
         node.op != lusdview::MaterialXGraphOpCPU::TiledImage) ||
        node.imagePath.empty()) continue;
    const std::string wanted = normalize(node.imagePath);
    std::vector<size_t> matches;
    // Resolve the image among this material's texture records first. A single
    // image node can have multiple RenderTexture records when several shader
    // inputs connect to it; all of those records need the same graph UV map.
    // Matching only by asset path across the whole scene can also confuse
    // different materials that reuse a filename with different transforms.
    std::vector<size_t> candidates;
    for (size_t texture_id = 0; texture_id < scene.textures.size();
         ++texture_id) {
      if (belongs_to_material(scene.textures[texture_id]))
        candidates.push_back(texture_id);
    }
    if (candidates.empty()) {
      candidates.resize(scene.textures.size());
      for (size_t i = 0; i < candidates.size(); ++i) candidates[i] = i;
    }
    for (size_t texture_id : candidates) {
      if (scene.textures[texture_id].name == node.name)
        matches.push_back(texture_id);
    }
    if (matches.empty()) {
      for (size_t texture_id = 0; texture_id < scene.textures.size();
           ++texture_id) {
        if (!candidates.empty() &&
            std::find(candidates.begin(), candidates.end(), texture_id) ==
                candidates.end()) continue;
        const auto &texture = scene.textures[texture_id];
        const std::string asset = normalize(texture.asset_path);
        if (!asset.empty() && asset == wanted) matches.push_back(texture_id);
      }
    }
    if (matches.empty()) {
      for (size_t texture_id = 0; texture_id < scene.textures.size();
           ++texture_id) {
        if (!candidates.empty() &&
            std::find(candidates.begin(), candidates.end(), texture_id) ==
                candidates.end()) continue;
        const auto &texture = scene.textures[texture_id];
        const std::string asset = normalize(texture.asset_path);
        if (!asset.empty() &&
            ((asset.size() > wanted.size() &&
              asset.compare(asset.size() - wanted.size(), wanted.size(),
                            wanted) == 0) ||
             (wanted.size() > asset.size() &&
              wanted.compare(wanted.size() - asset.size(), asset.size(),
                             asset) == 0)))
          matches.push_back(texture_id);
      }
    }
    if (matches.empty()) {
      matches.clear();
      const std::string file = basename(wanted);
      std::set<std::string> asset_paths;
      for (size_t texture_id = 0; texture_id < scene.textures.size();
           ++texture_id) {
        if (!candidates.empty() &&
            std::find(candidates.begin(), candidates.end(), texture_id) ==
                candidates.end()) continue;
        const std::string asset = normalize(scene.textures[texture_id].asset_path);
        if (basename(asset) == file) {
          matches.push_back(texture_id);
          asset_paths.insert(asset);
        }
      }
      // Basename matching is safe only if it names one logical file. Keep all
      // repeated records of that file so shared graph outputs update every
      // shader lane that points at the node.
      if (asset_paths.size() > 1) matches.clear();
    }
    for (size_t texture_id : matches) {
      for (const TextureLane &entry : lanes) {
        if (entry.texture_id != static_cast<int32_t>(texture_id)) continue;
        ComposeUvXform(&(*uv_xforms)[entry.lane], node.uvScale[0],
                       node.uvScale[1], node.uvOffset[0], node.uvOffset[1]);
      }
    }
  }
}

void ApplyLightRtOpenPBRParamsToJob(
    const lightusd::tydra::LightRtOpenPBRParams &p,
    MeshJobCore *job) {
  if (!job) return;
  job->base_color = Vec3{p.baseColor[0], p.baseColor[1], p.baseColor[2]};
  job->roughness = std::min(1.0f, std::max(0.0f, p.specularRoughness));
  job->metallic = std::min(1.0f, std::max(0.0f, p.metalness));
  job->emission = Vec3{p.emissionColor[0] * p.emission,
                       p.emissionColor[1] * p.emission,
                       p.emissionColor[2] * p.emission};
  job->opacity *= std::min(1.0f, std::max(0.0f, p.opacity));
  job->clearcoat = std::min(1.0f, std::max(0.0f, p.coatWeight));
  job->clearcoat_roughness = std::max(0.0f, p.coatRoughness);
  job->specular_color = Vec3{p.specularColor[0], p.specularColor[1],
                             p.specularColor[2]};
  job->ior = p.specularIor > 0.0f ? p.specularIor : 1.5f;
}

struct ConvertedMaterial {
  lightusd::tydra::RenderMaterial material;
  lightusd::tydra::RenderScene scene;  // its textures and images
  bool ok{false};
  std::string error;
};

// Reads the stage only and shares nothing: safe to call from several threads.
static std::shared_ptr<ConvertedMaterial> ConvertMaterialCore(
    const lightusd::Stage &stage, const lightusd::UsdPrim &mat,
    const Options *options) {
  lightusd::tydra::ConverterConfig config;
  config.material.load_textures = false;
  config.material.allow_missing_textures = true;
  config.material.mtlx_image_default_raw = options && options->usdrecord_look;
  if (options) config.time_code = options->timecode;
  lightusd::tydra::RenderSceneConverter converter(config);
  auto out = std::make_shared<ConvertedMaterial>();
  out->ok = converter.ConvertMaterial(stage, mat, &out->material, &out->scene);
  if (!out->ok) out->error = converter.GetLastError();
  return out;
}

// Convert the materials `jobs` will ask for, in parallel. Resolution itself stays
// serial and in job order, so texture ids and diagnostics do not depend on this.
static void ConvertMaterialsAhead(
    const lightusd::Stage &stage,
    const std::vector<const std::vector<MeshJobCore> *> &jobs, int threads,
    TextureCache *tc) {
  if (!tc->options ||
      tc->options->material_resolver == Options::MaterialResolver::Legacy)
    return;
  std::vector<const MeshJobCore *> all;
  for (const auto *list : jobs)
    for (const MeshJobCore &job : *list) all.push_back(&job);
  const unsigned nthreads =
      std::min<unsigned>(WorkerThreadCount(threads), unsigned(all.size()));
  if (nthreads < 2) return;
  auto run = [&](size_t count, const std::function<void(size_t)> &fn) {
    std::atomic<size_t> next{0};
    auto worker = [&]() {
      for (size_t i; (i = next.fetch_add(1)) < count;) fn(i);
    };
    std::vector<std::unique_ptr<StackThread>> pool;
    for (unsigned t = 0; t < std::min<size_t>(nthreads, count); ++t)
      pool.push_back(std::make_unique<StackThread>(worker));
    for (auto &th : pool) th->join();
  };
  std::vector<std::string> bound(all.size());
  run(all.size(), [&](size_t i) {
    const lightusd::UsdPrim &prim =
        all[i]->bind_prim.IsValid() ? all[i]->bind_prim : all[i]->prim;
    bound[i] = lightusd::GetInheritedBoundMaterialPath(stage, prim.GetPath().str());
  });
  std::sort(bound.begin(), bound.end());
  bound.erase(std::unique(bound.begin(), bound.end()), bound.end());
  std::vector<std::shared_ptr<ConvertedMaterial>> converted(bound.size());
  run(bound.size(), [&](size_t i) {
    if (bound[i].empty()) return;
    const lightusd::UsdPrim mat = stage.GetPrimAtPath(bound[i]);
    if (mat.IsValid()) converted[i] = ConvertMaterialCore(stage, mat, tc->options);
  });
  for (size_t i = 0; i < bound.size(); ++i)
    if (converted[i]) tc->converted[bound[i]] = std::move(converted[i]);
}

bool ResolveMeshMaterialTydraCore(const lightusd::Stage &stage,
                                  const lightusd::UsdPrim &mesh,
                                  TextureCache &tc, MeshJobCore *job,
                                  std::string *err, bool *degraded,
                                  const std::string &binding_override = {}) {
  if (!job) return false;
  if (degraded) *degraded = false;
  MeshJobCore resolved = *job;
  resolved.tex_id_is_coat_color_fallback = false;
  ApplyDisplayPrimvarsCore(mesh, &resolved);

  const std::string bindPath = binding_override.empty()
                                   ? lightusd::GetInheritedBoundMaterialPath(
                                         stage, mesh.GetPath().str())
                                   : binding_override;
  if (bindPath.empty()) {
    *job = resolved;
    return true;
  }
  lightusd::UsdPrim mat = stage.GetPrimAtPath(bindPath);
  if (!mat.IsValid()) {
    *job = resolved;
    return true;
  }

  std::shared_ptr<ConvertedMaterial> converted;
  const auto ahead = tc.converted.find(bindPath);
  if (ahead != tc.converted.end()) {
    converted = std::move(ahead->second);
    tc.converted.erase(ahead);
  } else {
    converted = ConvertMaterialCore(stage, mat, tc.options);
  }
  lightusd::tydra::RenderScene &scratch = converted->scene;
  lightusd::tydra::RenderMaterial &rm = converted->material;
  if (!converted->ok) {
    if (err) *err = converted->error;
    return false;
  }
  // An unknown surface implementation is still a usable per-material degraded
  // PreviewSurface: the shared converter preserves conventional authored PBR
  // constants/textures around the unsupported node. Consume it here instead of
  // discarding those values and switching to the hand-rolled legacy resolver.
  resolved.material_path = bindPath;
  if (degraded) *degraded = rm.default_fallback;
  for (const auto &diagnostic : rm.diagnostics) {
    using Kind = lightusd::tydra::MaterialDiagnosticKind;
    if (diagnostic.kind == Kind::UnsupportedMaterialXNode &&
        tc.unsupported_mtlx) {
      ++(*tc.unsupported_mtlx);
    }
    if (tc.material_diagnostic_examples &&
        tc.material_diagnostic_examples->size() < 8) {
      std::string example = diagnostic.material_path;
      if (!diagnostic.node_path.empty()) example += " node=" + diagnostic.node_path;
      if (!diagnostic.shader_id.empty()) example += " id=" + diagnostic.shader_id;
      example += " " + diagnostic.message;
      tc.material_diagnostic_examples->push_back(std::move(example));
    }
  }

  using CoreMat = lightusd::tydra::RenderMaterial;
  // Record which textured lanes sample a UV primvar other than the material's
  // primary one. `scratch.textures[i].uv_primvar` is the UsdPrimvarReader
  // varname for that texture, so the comparison is exact rather than inferred
  // from image identity. Two sets are representable; a third collapses to the
  // secondary stream.
  auto note_uv_set = [&](uint32_t lane, int32_t tydra_tex) {
    if (tydra_tex < 0 || size_t(tydra_tex) >= scratch.textures.size()) return;
    const std::string &name = scratch.textures[size_t(tydra_tex)].uv_primvar;
    if (name.empty() || resolved.uv_primvar.empty() ||
        name == resolved.uv_primvar) {
      return;
    }
    SetRtTexUvSet(&resolved.uv_set_bits, lane, 1);
    if (resolved.uv_primvar1.empty()) resolved.uv_primvar1 = name;
  };
  if (rm.shader_type == CoreMat::ShaderType::PreviewSurface &&
      rm.preview_surface) {
    const auto &s = *rm.preview_surface;
    resolved.is_preview_surface = true;
    lightusd::tydra::LightRtOpenPBRParams p;
    if (lightusd::tydra::BuildLightRtOpenPBRParams(rm, &p)) {
      ApplyLightRtOpenPBRParamsToJob(p, &resolved);
      resolved.has_openpbr = true;
      resolved.openpbr = p;
    }
    resolved.occlusion = std::min(1.0f, std::max(0.0f, s.occlusion.value.x));
    resolved.opacity_threshold = std::max(0.0f, s.opacity_threshold.value.x);
    resolved.use_specular_workflow = s.use_specular_workflow ? 1 : 0;
    resolved.displacement = s.displacement.value.x;
    if (LoadRenderTexture(scratch, s.diffuse_color.texture_id, tc, true,
                          nullptr, nullptr, &resolved.tex_id)) {
      resolved.base_color = Vec3{1.0f, 1.0f, 1.0f};
      ApplyRenderTextureUvXform(stage, scratch, s.diffuse_color.texture_id,
                                false, &resolved.uv_xforms[kRtTexUvBase]);
      // Which UV set the base-color texture reads (its UsdPrimvarReader
      // varname). Drives the mesh's `st` selection so a texture bound to a
      // secondary set (`uvSet1`) samples that set, not the primary.
      const int32_t did = s.diffuse_color.texture_id;
      if (did >= 0 && size_t(did) < scratch.textures.size()) {
        resolved.uv_primvar = scratch.textures[size_t(did)].uv_primvar;
      }
    }
    if (LoadRenderTexture(scratch, s.emissive_color.texture_id, tc, true,
                          nullptr, nullptr, &resolved.emission_tex_id)) {
      // A connected color replaces the shader input's fallback; multiplying
      // the texture by that fallback (usually black) erased CPU emission.
      resolved.emission=Vec3{1,1,1};
      ApplyRenderTextureUvXform(stage, scratch, s.emissive_color.texture_id,
                                false, &resolved.uv_xforms[kRtTexUvEmissive]);
      if(resolved.tex_id<0) {
        resolved.uv_primvar=scratch.textures[size_t(s.emissive_color.texture_id)].uv_primvar;
      }
    }
    const Vec3 normal_scale{2.0f, 2.0f, 2.0f};
    const Vec3 normal_bias{-1.0f, -1.0f, -1.0f};
    LoadRenderTexture(scratch, s.normal.texture_id, tc, false,
                      &normal_scale, &normal_bias,
                      &resolved.normal_tex_id);
    ApplyRenderTextureUvXform(stage, scratch, s.normal.texture_id,
                              false, &resolved.uv_xforms[kRtTexUvNormal]);
    if (LoadRenderTexture(scratch, s.specular_color.texture_id, tc, true,
                          nullptr, nullptr, &resolved.specular_tex_id))
      resolved.specular_color=Vec3{1,1,1};
    ApplyRenderTextureUvXform(stage, scratch, s.specular_color.texture_id,
                              false, &resolved.uv_xforms[kRtTexUvSpecular]);
    // UsdPreviewSurface's connected scalar inputs still sample a UsdUVTexture
    // according to that texture's sourceColorSpace. The default "auto" is
    // image-based in Storm (RGB/RGBA byte images decode as sRGB), even when a
    // scalar channel is selected. Keep that as the fallback here; an authored
    // sourceColorSpace="raw" is carried on RenderTexture and overrides it.
    LoadRenderScalarTexture(scratch, s.roughness, tc, true, &resolved.rough_tex);
    LoadRenderScalarTexture(scratch, s.metallic, tc, true, &resolved.metal_tex);
    LoadRenderScalarTexture(scratch, s.occlusion, tc, true, &resolved.occ_tex);
    LoadRenderScalarTexture(scratch, s.opacity, tc, true, &resolved.opacity_tex);
    LoadRenderScalarTexture(scratch, s.clearcoat, tc, true,
                            &resolved.clearcoat_tex);
    LoadRenderScalarTexture(scratch, s.clearcoat_roughness, tc, true,
                            &resolved.clearcoat_rough_tex);
    LoadRenderScalarTexture(scratch, s.displacement, tc, true,
                            &resolved.displacement_tex);
    ApplyRenderTextureUvXform(stage, scratch, s.roughness.texture_id, false,
                              &resolved.uv_xforms[kRtTexUvRoughness]);
    ApplyRenderTextureUvXform(stage, scratch, s.metallic.texture_id, false,
                              &resolved.uv_xforms[kRtTexUvMetallic]);
    ApplyRenderTextureUvXform(stage, scratch, s.occlusion.texture_id, false,
                              &resolved.uv_xforms[kRtTexUvOcclusion]);
    ApplyRenderTextureUvXform(stage, scratch, s.opacity.texture_id, false,
                              &resolved.uv_xforms[kRtTexUvOpacity]);
    ApplyRenderTextureUvXform(stage, scratch, s.clearcoat.texture_id, false,
                              &resolved.uv_xforms[kRtTexUvCoatWeight]);
    ApplyRenderTextureUvXform(stage, scratch, s.clearcoat_roughness.texture_id,
                              false, &resolved.uv_xforms[kRtTexUvCoatRoughness]);
    ApplyRenderTextureUvXform(stage, scratch, s.displacement.texture_id, false,
                              &resolved.uv_xforms[kRtTexUvDisplacement]);
    note_uv_set(kRtTexUvBase, s.diffuse_color.texture_id);
    note_uv_set(kRtTexUvSpecular, s.specular_color.texture_id);
    note_uv_set(kRtTexUvNormal, s.normal.texture_id);
    note_uv_set(kRtTexUvDisplacement, s.displacement.texture_id);
    note_uv_set(kRtTexUvRoughness, s.roughness.texture_id);
    note_uv_set(kRtTexUvMetallic, s.metallic.texture_id);
    note_uv_set(kRtTexUvEmissive, s.emissive_color.texture_id);
    note_uv_set(kRtTexUvOcclusion, s.occlusion.texture_id);
    note_uv_set(kRtTexUvOpacity, s.opacity.texture_id);
    note_uv_set(kRtTexUvCoatWeight, s.clearcoat.texture_id);
    note_uv_set(kRtTexUvCoatRoughness, s.clearcoat_roughness.texture_id);
  } else if (rm.shader_type == CoreMat::ShaderType::OpenPBR && rm.openpbr) {
    const auto &s = *rm.openpbr;
    const auto &roughness_input =
        s.is_standard_surface ? s.specular_roughness : s.base_roughness;
    resolved.materialx_graph_json = s.nodegraph_json;
    lightusd::tydra::LightRtOpenPBRParams p;
    if (lightusd::tydra::BuildLightRtOpenPBRParams(rm, &p)) {
      ApplyLightRtOpenPBRParamsToJob(p, &resolved);
      resolved.has_openpbr = true;
      resolved.openpbr = p;
    }
    if (LoadRenderTexture(scratch, s.base_color.texture_id, tc, true,
                          nullptr, nullptr,
                          &resolved.tex_id)) {
      resolved.base_color = Vec3{1.0f, 1.0f, 1.0f};
      ApplyRenderTextureUvXform(stage, scratch, s.base_color.texture_id,
                                false, &resolved.uv_xforms[kRtTexUvBase]);
    } else if (LoadRenderTexture(scratch, s.coat_color.texture_id, tc, true,
                                 nullptr, nullptr, &resolved.tex_id)) {
      // Keep the texture available to the raster fallback. The CPU evaluator
      // routes this legacy texture slot to the OpenPBR coat-color lobe below.
      resolved.base_color = Vec3{1.0f, 1.0f, 1.0f};
      resolved.tex_id_is_coat_color_fallback = true;
      ApplyRenderTextureUvXform(stage, scratch, s.coat_color.texture_id,
                                false, &resolved.uv_xforms[kRtTexUvBase]);
    }
    LoadRenderTexture(scratch, s.emission_color.texture_id, tc, true,
                      nullptr, nullptr,
                      &resolved.emission_tex_id);
    const Vec3 normal_scale{2.0f, 2.0f, 2.0f};
    const Vec3 normal_bias{-1.0f, -1.0f, -1.0f};
    LoadRenderTexture(scratch, s.normal.texture_id, tc, false,
                      &normal_scale, &normal_bias,
                      &resolved.normal_tex_id);
    LoadRenderTexture(scratch, s.coat_normal.texture_id, tc, false,
                      &normal_scale, &normal_bias,
                      &resolved.coat_normal_tex_id);
    ApplyRenderTextureUvXform(stage, scratch, s.normal.texture_id,
                              false, &resolved.uv_xforms[kRtTexUvNormal]);
    ApplyRenderTextureUvXform(stage, scratch, s.coat_normal.texture_id,
                              false, &resolved.uv_xforms[kRtTexUvCoatNormal]);
    LoadRenderScalarTexture(scratch, roughness_input, tc, false,
                            &resolved.rough_tex);
    LoadRenderScalarTexture(scratch, s.base_metalness, tc, false,
                            &resolved.metal_tex);
    LoadRenderScalarTexture(scratch, s.opacity, tc, false,
                            &resolved.opacity_tex);
    LoadRenderScalarTexture(scratch, s.coat_weight, tc, false,
                            &resolved.clearcoat_tex);
    LoadRenderScalarTexture(scratch, s.coat_roughness, tc, false,
                            &resolved.clearcoat_rough_tex);
    LoadRenderTexture(scratch, s.specular_color.texture_id, tc, true,
                      nullptr, nullptr, &resolved.specular_tex_id);
    ApplyRenderTextureUvXform(stage, scratch, s.emission_color.texture_id,
                              false, &resolved.uv_xforms[kRtTexUvEmissive]);
    ApplyRenderTextureUvXform(stage, scratch, roughness_input.texture_id,
                              false, &resolved.uv_xforms[kRtTexUvRoughness]);
    ApplyRenderTextureUvXform(stage, scratch, s.base_metalness.texture_id,
                              false, &resolved.uv_xforms[kRtTexUvMetallic]);
    ApplyRenderTextureUvXform(stage, scratch, s.opacity.texture_id, false,
                              &resolved.uv_xforms[kRtTexUvOpacity]);
    ApplyRenderTextureUvXform(stage, scratch, s.coat_weight.texture_id, false,
                              &resolved.uv_xforms[kRtTexUvCoatWeight]);
    ApplyRenderTextureUvXform(stage, scratch, s.coat_roughness.texture_id,
                              false, &resolved.uv_xforms[kRtTexUvCoatRoughness]);
    note_uv_set(kRtTexUvBase, s.base_color.texture_id);
    if (s.base_color.texture_id < 0)
      note_uv_set(kRtTexUvBase, s.coat_color.texture_id);
    note_uv_set(kRtTexUvNormal, s.normal.texture_id);
    note_uv_set(kRtTexUvCoatNormal, s.coat_normal.texture_id);
    note_uv_set(kRtTexUvRoughness, roughness_input.texture_id);
    note_uv_set(kRtTexUvMetallic, s.base_metalness.texture_id);
    note_uv_set(kRtTexUvEmissive, s.emission_color.texture_id);
    note_uv_set(kRtTexUvOpacity, s.opacity.texture_id);
    note_uv_set(kRtTexUvCoatWeight, s.coat_weight.texture_id);
    note_uv_set(kRtTexUvCoatRoughness, s.coat_roughness.texture_id);
    ApplyMaterialXGraphUvXforms(s, scratch, bindPath, &resolved.uv_xforms);
  }

  // Data-only materials (notably opacity-only diagnostics) still choose the
  // authored UV set. A color texture is not required to drive geometry UVs.
  if (resolved.tex_id < 0 && resolved.emission_tex_id < 0) {
    for (size_t texture = 0; texture < scratch.textures.size(); ++texture) {
      if (scratch.textures[texture].uv_primvar.empty()) continue;
      resolved.uv_primvar = scratch.textures[texture].uv_primvar;
      ApplyRenderTextureUvXform(stage, scratch, int32_t(texture), false,
                                &resolved.uv_xform);
      break;
    }
  }

  const float* m = scratch.working_to_display_linear;
  const auto to_display = [m](const Vec3 &v) {
    return Vec3{m[0] * v.x + m[1] * v.y + m[2] * v.z,
                m[3] * v.x + m[4] * v.y + m[5] * v.z,
                m[6] * v.x + m[7] * v.y + m[8] * v.z};
  };
  resolved.base_color = to_display(resolved.base_color);
  resolved.emission = to_display(resolved.emission);
  resolved.specular_color = to_display(resolved.specular_color);
  *job = resolved;
  return true;
}

bool MatNear(float a, float b, float eps = 1.0e-4f) {
  return std::fabs(a - b) <= eps;
}

bool MatNear(const Vec3 &a, const Vec3 &b, float eps = 1.0e-4f) {
  return MatNear(a.x, b.x, eps) && MatNear(a.y, b.y, eps) &&
         MatNear(a.z, b.z, eps);
}

bool TextureNear(int32_t a, int32_t b, const TextureCache &tc) {
  if (a == b) return true;
  if (a < 0 || b < 0 || !tc.textures ||
      size_t(a) >= tc.textures->size() ||
      size_t(b) >= tc.textures->size()) {
    return false;
  }
  const Texture &ta = (*tc.textures)[size_t(a)];
  const Texture &tb = (*tc.textures)[size_t(b)];
  if (ta.width != tb.width || ta.height != tb.height ||
      ta.channels != tb.channels || ta.is_udim != tb.is_udim ||
      ta.wrap_s != tb.wrap_s || ta.wrap_t != tb.wrap_t ||
      ta.srgb != tb.srgb ||
      ta.color_transform.source.name != tb.color_transform.source.name ||
      ta.color_transform.destination.name !=
          tb.color_transform.destination.name ||
      ta.color_transform.source.gamma != tb.color_transform.source.gamma ||
      ta.color_transform.source.linear_bias !=
          tb.color_transform.source.linear_bias ||
      ta.color_transform.source.kind != tb.color_transform.source.kind ||
      ta.color_transform.bypass != tb.color_transform.bypass ||
      !MatNear(ta.scale, tb.scale) ||
      !MatNear(ta.bias, tb.bias)) {
    return false;
  }
  for (size_t i = 0; i < 9; ++i) {
    if (std::fabs(ta.color_transform.matrix[i] -
                  tb.color_transform.matrix[i]) > 1.0e-6f) {
      return false;
    }
  }
  if (ta.is_udim) {
    if (ta.udim_tiles.size() != tb.udim_tiles.size()) return false;
    for (size_t i = 0; i < ta.udim_tiles.size(); ++i) {
      const Texture::UdimTile &ua = ta.udim_tiles[i];
      const Texture::UdimTile &ub = tb.udim_tiles[i];
      if (ua.udim != ub.udim || ua.width != ub.width ||
          ua.height != ub.height || ua.channels != ub.channels ||
          ua.pixels != ub.pixels) {
        return false;
      }
    }
    return true;
  }
  return ta.pixels == tb.pixels;
}

bool ScalarTextureNear(const ScalarTex &a, const ScalarTex &b,
                       const TextureCache &tc) {
  return a.ch == b.ch && MatNear(a.scale, b.scale) &&
         MatNear(a.bias, b.bias) && TextureNear(a.id, b.id, tc);
}

void ReportMaterialResolverDiff(const std::string &key,
                                const MeshJobCore &legacy,
                                const MeshJobCore &tydra,
                                const TextureCache &tc) {
  std::vector<std::string> diffs;
  if (legacy.tex_id < 0 && tydra.tex_id < 0 &&
      !MatNear(legacy.base_color, tydra.base_color)) {
    diffs.push_back("baseColor");
  }
  if (legacy.rough_tex.id < 0 && tydra.rough_tex.id < 0 &&
      !MatNear(legacy.roughness, tydra.roughness)) {
    diffs.push_back("roughness");
  }
  if (legacy.metal_tex.id < 0 && tydra.metal_tex.id < 0 &&
      !MatNear(legacy.metallic, tydra.metallic)) {
    diffs.push_back("metallic");
  }
  if (legacy.opacity_tex.id < 0 && tydra.opacity_tex.id < 0 &&
      !MatNear(legacy.opacity, tydra.opacity)) {
    diffs.push_back("opacity");
  }
  if (!MatNear(legacy.opacity_threshold, tydra.opacity_threshold)) {
    diffs.push_back("opacityThreshold");
  }
  if (legacy.emission_tex_id < 0 && tydra.emission_tex_id < 0 &&
      !MatNear(legacy.emission, tydra.emission)) {
    diffs.push_back("emission");
  }
  if (legacy.clearcoat_tex.id < 0 && tydra.clearcoat_tex.id < 0 &&
      !MatNear(legacy.clearcoat, tydra.clearcoat)) {
    diffs.push_back("clearcoat");
  }
  if (legacy.clearcoat_rough_tex.id < 0 && tydra.clearcoat_rough_tex.id < 0 &&
      !MatNear(legacy.clearcoat_roughness, tydra.clearcoat_roughness)) {
    diffs.push_back("clearcoatRoughness");
  }
  if ((legacy.use_specular_workflow || tydra.use_specular_workflow ||
       legacy.specular_tex_id >= 0 || tydra.specular_tex_id >= 0) &&
      !MatNear(legacy.specular_color, tydra.specular_color)) {
    diffs.push_back("specularColor");
  }
  if (!MatNear(legacy.ior, tydra.ior)) diffs.push_back("ior");
  if (!TextureNear(legacy.tex_id, tydra.tex_id, tc)) diffs.push_back("baseTexture");
  if (!TextureNear(legacy.normal_tex_id, tydra.normal_tex_id, tc)) {
    diffs.push_back("normalTexture");
  }
  if (!ScalarTextureNear(legacy.rough_tex, tydra.rough_tex, tc)) {
    diffs.push_back("roughTexture");
  }
  if (!ScalarTextureNear(legacy.metal_tex, tydra.metal_tex, tc)) {
    diffs.push_back("metalTexture");
  }
  if (!ScalarTextureNear(legacy.opacity_tex, tydra.opacity_tex, tc)) {
    diffs.push_back("opacityTexture");
  }
  if (legacy.uv_xform.identity != tydra.uv_xform.identity) {
    diffs.push_back("uvTransform");
  }
  if (diffs.empty()) return;
  std::cerr << "materialResolver compare: " << (key.empty() ? "<unbound>" : key)
            << " differs:";
  for (const std::string &d : diffs) std::cerr << " " << d;
  std::cerr << "\n";
}

// The full resolved-material result for one bound material (everything
// ResolveMeshMaterialCore writes). Memoized by bound-material path so a scene
// with many meshes sharing few materials (e.g. Island's 605k coral meshes over a
// handful of coral materials) resolves each material — and its shader-graph walk
// + texture lookups — exactly once instead of per mesh.

// Resolve a mesh job's material with per-material memoization. The result is a
// pure function of the bound material (+ shared texture cache), so a cache hit
// skips the shader-graph walk entirely. Unbound meshes keep MeshJobCore defaults.
void ResolveMeshMaterialCached(
    const lightusd::Stage &stage, const lightusd::UsdPrim &mesh_in,
    TextureCache &tc, std::unordered_map<std::string, ResolvedMat> &cache,
    MeshJobCore *job) {
  // A GeomSubset job resolves its binding from the SUBSET prim: the inheritance
  // walk finds the subset's own material:binding first, then falls back up the
  // ancestry (mesh, Xform, ...) -- exact UsdShade semantics for face subsets.
  const lightusd::UsdPrim &mesh =
      job->bind_prim.IsValid() ? job->bind_prim : mesh_in;
  const MeshJobCore input_job = *job;
  job->back_material.reset();
  const std::string key =
      lightusd::GetInheritedBoundMaterialPath(stage, mesh.GetPath().str());
  job->fallback_material = FallbackMaterial::None;
  if (key.empty()) {
    const bool has_display_color =
        mesh_in.GetPropertyValueOrEarliestTimeSample("primvars:displayColor") != nullptr;
    job->fallback_material = has_display_color ? FallbackMaterial::DisplayColor
                                               : FallbackMaterial::DefaultColor;
  }
  bool front_cached = false;
  if (!key.empty()) {
    auto it = cache.find(key);
    if (it != cache.end()) {
      AssignResolvedToJob(it->second, job);
      front_cached = true;
    }
  }

  auto resolve_legacy = [&]() {
    ResolveMeshMaterialCore(
        stage, mesh, tc, &job->base_color, &job->tex_id, &job->roughness,
        &job->metallic, &job->normal_tex_id, &job->uv_xform,
        &job->uv_xforms, &job->rough_tex,
        &job->metal_tex, &job->emission, &job->emission_tex_id, &job->occlusion,
        &job->occ_tex, &job->opacity, &job->opacity_tex,
        &job->opacity_threshold, &job->clearcoat, &job->clearcoat_roughness,
        &job->clearcoat_tex, &job->clearcoat_rough_tex, &job->specular_color,
        &job->specular_tex_id, &job->ior, &job->use_specular_workflow,
        &job->vertex_color, &job->displacement, &job->displacement_tex);
    auto material = stage.GetPrimAtPath(key);
    auto surface = ConnectedPrimCore(stage, material, "outputs:surface");
    struct LaneUv {
      uint32_t lane;
      std::string name;
    };
    std::vector<LaneUv> lane_uvs;
    for (const auto& input :
         {std::pair<const char*, bool>{"inputs:diffuseColor", job->tex_id >= 0},
          {"inputs:emissiveColor", job->emission_tex_id >= 0},
          {"inputs:normal", job->normal_tex_id >= 0},
          {"inputs:opacity", job->opacity_tex.id >= 0},
          {"inputs:roughness", job->rough_tex.id >= 0},
          {"inputs:metallic", job->metal_tex.id >= 0}}) {
      if (!input.second) continue;
      const auto texture = ConnectedPrimCore(stage, surface, input.first);
      const std::string uv = ResolveUvPrimvarCore(stage, texture);
      if (uv.empty()) continue;
      const uint32_t lane =
          std::strcmp(input.first, "inputs:diffuseColor") == 0 ? kRtTexUvBase
          : std::strcmp(input.first, "inputs:emissiveColor") == 0 ? kRtTexUvEmissive
          : std::strcmp(input.first, "inputs:normal") == 0 ? kRtTexUvNormal
          : std::strcmp(input.first, "inputs:opacity") == 0 ? kRtTexUvOpacity
          : std::strcmp(input.first, "inputs:roughness") == 0 ? kRtTexUvRoughness
          : kRtTexUvMetallic;
      job->uv_xforms[lane] = ResolveUvXform(stage, texture);
      if (job->uv_primvar.empty()) {
        job->uv_primvar = uv;
        if (job->uv_xform.identity)
          job->uv_xform = ResolveUvXform(stage, texture);
      }
      lane_uvs.push_back({lane, uv});
    }
    for (const LaneUv &entry : lane_uvs) {
      if (entry.name == job->uv_primvar) continue;
      SetRtTexUvSet(&job->uv_set_bits, entry.lane, 1);
      if (job->uv_primvar1.empty()) job->uv_primvar1 = entry.name;
    }
  };

  const Options::MaterialResolver mode =
      tc.options ? tc.options->material_resolver
                 : Options::MaterialResolver::Legacy;
  if (!front_cached && mode == Options::MaterialResolver::Tydra) {
    std::string err;
    bool degraded = false;
    if (!ResolveMeshMaterialTydraCore(stage, mesh, tc, job, &err, &degraded)) {
      if (tc.degraded_materials) (*tc.degraded_materials)++;
      if (!err.empty()) {
        std::cerr << "materialResolver tydra failed for "
                  << (key.empty() ? "<unbound>" : key) << ": " << err
                  << "; using legacy resolver.\n";
      }
      resolve_legacy();
    } else if (degraded && tc.degraded_materials) {
      (*tc.degraded_materials)++;
    }
  } else if (!front_cached && mode == Options::MaterialResolver::Compare) {
    resolve_legacy();
    MeshJobCore legacy = *job;
    MeshJobCore tydra = input_job;
    std::string err;
    bool degraded = false;
    if (ResolveMeshMaterialTydraCore(stage, mesh, tc, &tydra, &err,
                                     &degraded)) {
      ReportMaterialResolverDiff(key, legacy, tydra, tc);
    } else if (!err.empty()) {
      std::cerr << "materialResolver compare: "
                << (key.empty() ? "<unbound>" : key)
                << " tydra failed: " << err << "\n";
    }
    *job = legacy;
  } else if (!front_cached) {
    resolve_legacy();
  }

  // UsdPreviewSurface diffuseColor driven by a UsdPrimvarReader_float3:
  // shade the named primvar per corner, like displayColor.
  if (!key.empty()) {
    job->color_primvar = DiffusePrimvarReaderNameCore(stage, key);
    // A mesh without that primvar keeps the reader's fallback (displayColor
    // path) rather than an empty per-corner colour.
    if (!job->color_primvar.empty() &&
        !job->prim.HasProperty("primvars:" + job->color_primvar))
      job->color_primvar.clear();
    if (!job->color_primvar.empty()) job->vertex_color = true;
  }
  if (!front_cached && !key.empty()) {
    job->opacity_presence = ResolveOpacityPresenceCore(stage, key);
    cache.emplace(key, CaptureResolvedFromJob(*job));
  }
  const double time = tc.options ? tc.options->timecode
                                  : std::numeric_limits<double>::quiet_NaN();
  if (job->is_preview_surface && !key.empty()) {
    ApplyConstantPrimvarDiffuse(stage, mesh_in, key, time, &job->base_color,
                                job->has_openpbr ? &job->openpbr : nullptr);
  }

  // Back-face purpose is exact: if absent, the integrator uses the front
  // material. Resolve it through the shared converter even when the selected
  // front resolver is legacy, because that converter is what preserves a
  // degraded UsdPreviewSurface for unsupported shader implementations.
  const std::string back_key =
      lightusd::GetInheritedBoundMaterialPathForPurpose(
          stage, mesh.GetPath().str(), "back");
  if (back_key.empty()) return;

  auto back_it = cache.find(back_key);
  if (back_it != cache.end()) {
    job->back_material = std::make_shared<ResolvedMat>(back_it->second);
  } else {
    MeshJobCore back_job = input_job;
    back_job.back_material.reset();
    std::string back_err;
    bool back_degraded = false;
    if (!ResolveMeshMaterialTydraCore(stage, mesh, tc, &back_job, &back_err,
                                      &back_degraded, back_key)) {
      if (!back_err.empty()) {
        std::cerr << "materialResolver back-face failed for " << back_key
                  << ": " << back_err << "; using front material.\n";
      }
      return;
    }
    if (back_degraded && tc.degraded_materials) (*tc.degraded_materials)++;
    back_job.opacity_presence = ResolveOpacityPresenceCore(stage, back_key);
    ResolvedMat back = CaptureResolvedFromJob(back_job);
    cache.emplace(back_key, back);
    job->back_material = std::make_shared<ResolvedMat>(std::move(back));
  }
  auto &back = *job->back_material;
  if (back.is_preview_surface) {
    ApplyConstantPrimvarDiffuse(stage, mesh_in, back_key, time, &back.base_color,
                                back.has_openpbr ? &back.openpbr : nullptr);
  }
}

// Split each job whose mesh has material-bound face GeomSubsets into one job
// per bound subset (face mask + the subset as binding source) plus a remainder
// job for unclaimed faces. The streaming concat is one-material-per-job, so
// this is what makes per-face material bindings render: without it every
// triangle of the mesh took the single whole-mesh material (or the default
// gray). Meshes without bound face subsets pass through untouched.
void ExpandGeomSubsetJobsCore(const lightusd::Stage &stage, double time,
                              std::vector<MeshJobCore> *jobs) {
  (void)stage;
  if (!jobs) return;
  std::vector<MeshJobCore> out;
  out.reserve(jobs->size());
  for (MeshJobCore &job : *jobs) {
    // Already split (instanced prototypes may be expanded more than once).
    if (job.bind_prim.IsValid() || !job.subset_faces.empty()) {
      out.push_back(std::move(job));
      continue;
    }
    struct Sub {
      lightusd::UsdPrim prim;
      std::vector<int32_t> faces;
    };
    std::vector<Sub> subs;
    for (const lightusd::UsdPrim &c : job.prim.GetChildren()) {
      if (c.GetTypeName() != "GeomSubset") continue;
      // elementType defaults to "face"; other element types don't split faces.
      bool is_face = true;
      if (const lightusd::Value *et = c.GetPropertyValue("elementType"))
        if (auto t = et->as_token())
          is_face = t->empty() || *t == "face";
      if (!is_face) continue;
      // Material subsets are familyName "materialBind" (accept unauthored).
      if (const lightusd::Value *fn = c.GetPropertyValue("familyName"))
        if (auto t = fn->as_token())
          if (!t->empty() && *t != "materialBind") continue;
      // Only subsets that bind a material split faces; an unbound subset keeps
      // falling back to the whole-mesh material (no ancestor walk here -- that
      // is the mesh's own binding, i.e. the remainder job).
      if (lightusd::GetBoundMaterialPath(c).empty()) continue;
      std::vector<int32_t> faces = ReadIntArrayLazy(c, "indices", time);
      if (faces.empty()) continue;
      subs.push_back({c, std::move(faces)});
    }
    if (subs.empty()) {
      out.push_back(std::move(job));
      continue;
    }
    std::vector<int32_t> counts_probe =
        ReadIntArrayLazy(job.prim, "faceVertexCounts", time);
    const size_t nfaces = counts_probe.size();
    if (nfaces == 0) {
      out.push_back(std::move(job));
      continue;
    }
    // First claim wins on overlap (a materialBind family should be
    // non-overlapping per spec; be deterministic if it isn't).
    std::vector<char> claimed(nfaces, 0);
    for (Sub &s : subs) {
      std::vector<char> mask(nfaces, 0);
      size_t n = 0;
      for (int32_t f : s.faces) {
        if (f >= 0 && size_t(f) < nfaces && !claimed[size_t(f)]) {
          mask[size_t(f)] = 1;
          claimed[size_t(f)] = 1;
          ++n;
        }
      }
      if (n == 0) continue;
      MeshJobCore sj = job;  // copy world/purpose/prim; material resolved later
      sj.subset_faces = std::move(mask);
      sj.bind_prim = s.prim;
      out.push_back(std::move(sj));
    }
    // Remainder: faces no bound subset claimed keep the mesh's own binding.
    size_t unclaimed = 0;
    for (char cl : claimed)
      if (!cl) ++unclaimed;
    if (unclaimed > 0) {
      MeshJobCore rj = std::move(job);
      rj.subset_faces.resize(nfaces);
      for (size_t f = 0; f < nfaces; ++f) rj.subset_faces[f] = claimed[f] ? 0 : 1;
      out.push_back(std::move(rj));
    }
  }
  *jobs = std::move(out);
}

// True when `path` is one of the mask paths or a descendant of one. An empty
// mask matches everything.
bool PathMatchesMask(const std::string &path,
                     const std::vector<std::string> &mask) {
  if (mask.empty()) return true;
  bool has_include = false;
  for (const std::string &entry : mask) {
    if (entry.empty() || entry[0] != '!') continue;
    const std::string excluded = entry.substr(1);
    if (path == excluded ||
        (path.size() > excluded.size() &&
         path.compare(0, excluded.size(), excluded) == 0 &&
         path[excluded.size()] == '/')) return false;
  }
  for (const std::string &m : mask) {
    if (m.empty() || m[0] == '!') continue;
    has_include = true;
    if (path == m) return true;
    if (path.size() > m.size() && path.compare(0, m.size(), m) == 0 &&
        path[m.size()] == '/') {
      return true;
    }
  }
  return !has_include;
}

// True if any of the prim's authored xform ops are time-sampled (so its local
// transform varies with time).
bool PrimHasAnimatedXform(const lightusd::UsdPrim &prim) {
  const lightusd::Value *orderv = prim.GetPropertyValue("xformOpOrder");
  const auto order = orderv ? orderv->as_token_array()
                            : lightusd::StringArrayView();
  if (!order) return false;
  for (std::string op : *order) {
    if (op.rfind("!invert!", 0) == 0) op = op.substr(8);
    if (op == "!resetXformStack!") continue;
    if (prim.HasTimeSamples(op)) return true;
  }
  return false;
}

// True if a renderable prim's authored per-frame data is time-sampled. Points/
// topology affect the BVH directly; authored normals affect the parallel
// smooth-shading buffer, which is rebuilt alongside geometry when smooth
// shading is active.
bool GeometryPrimHasAnimatedData(const lightusd::UsdPrim &prim) {
  const std::string &type = prim.GetTypeName();
  if (lightusd::tydra::IsAnalyticGeomTypeName(type)) {
    for (const char *name : {"size", "radius", "height", "width", "length",
                             "radiusTop", "radiusBottom"}) {
      if (prim.HasTimeSamples(name)) return true;
    }
  }
  if (type == "Mesh") {
    const std::vector<lightusd::Path> *blend_targets =
        prim.GetRelationship("skel:blendShapeTargets");
    return prim.HasTimeSamples("points") ||
           prim.HasTimeSamples("faceVertexIndices") ||
           prim.HasTimeSamples("faceVertexCounts") ||
           prim.HasTimeSamples("normals") ||
           prim.HasTimeSamples("primvars:normals") ||
           (blend_targets && !blend_targets->empty());
  }
  if (type == "BasisCurves" || type == "HermiteCurves" ||
      type == "NurbsCurves" || type == "Points") {
    return prim.HasTimeSamples("points") || prim.HasTimeSamples("widths") ||
           prim.HasTimeSamples("normals") ||
           prim.HasTimeSamples("curveVertexCounts") ||
           prim.HasTimeSamples("velocities") ||
           prim.HasTimeSamples("accelerations");
  }
  if (type == "ParticleField3DGaussianSplat") {
    return prim.HasTimeSamples("positions") ||
           prim.HasTimeSamples("scales") ||
           prim.HasTimeSamples("orientations") ||
           prim.HasTimeSamples("opacities") ||
           prim.HasTimeSamples("sh");
  }
  if (type == "PointInstancer" || type == "UsdGeomPointInstancer") {
    return prim.HasTimeSamples("positions") ||
           prim.HasTimeSamples("orientations") ||
           prim.HasTimeSamples("scales") ||
           prim.HasTimeSamples("protoIndices") ||
           prim.HasTimeSamples("invisibleIds");
  }
  return false;
}

bool IsRenderableGeometryPrim(const lightusd::UsdPrim &prim) {
  const std::string &type = prim.GetTypeName();
  return IsTriangleMeshCore(prim) || type == "BasisCurves" ||
         type == "HermiteCurves" || type == "NurbsCurves" || type == "Points" ||
         type == "ParticleField3DGaussianSplat" || type == "ParticleField" ||
         type == "PointInstancer" || type == "UsdGeomPointInstancer";
}

bool RenderablePrimHasAnimatedGeom(const lightusd::UsdPrim &prim) {
  return GeometryPrimHasAnimatedData(prim);
}

// True if the subtree contains rendered (masked) geometry whose world-space
// data varies with time: authored geometry or some xform op on the path (this
// prim or an ancestor) is animated. Cameras and non-rendered prims are ignored,
// so camera-only animation does not flag the BVH as dynamic.
bool SubtreeGeometryAnimated(const lightusd::UsdPrim &root,
                             const std::vector<std::string> &mask,
                             bool ancestor_xform_animated) {
  // Pre-order with an explicit stack (nesting comes from the file).
  std::vector<std::pair<lightusd::UsdPrim, bool>> stack;
  stack.emplace_back(root, ancestor_xform_animated);
  while (!stack.empty()) {
    const std::pair<lightusd::UsdPrim, bool> item = std::move(stack.back());
    stack.pop_back();
    const lightusd::UsdPrim &prim = item.first;
    // Animated visibility adds or removes the subtree's geometry over time.
    const bool xform_anim = item.second || PrimHasAnimatedXform(prim) ||
                            prim.HasTimeSamples("visibility");
    if (IsRenderableGeometryPrim(prim) &&
        PathMatchesMask(prim.GetPath().str(), mask)) {
      if (xform_anim || RenderablePrimHasAnimatedGeom(prim)) return true;
    }
    const auto children = prim.GetChildren();
    for (auto it = children.rbegin(); it != children.rend(); ++it)
      stack.emplace_back(*it, xform_anim);
  }
  return false;
}

bool SceneGeometryAnimated(const lightusd::Stage &stage,
                           const std::vector<std::string> &mask) {
  for (const lightusd::UsdPrim &root : stage.GetRootPrims()) {
    if (SubtreeGeometryAnimated(root, mask, false)) return true;
  }
  return false;
}

// Only an authored purpose overrides the inherited value. Schema fallback
// "default" must not erase an ancestor's authored purpose.
static lusdr::Purpose LocalPurposeCore(const lightusd::UsdPrim &prim,
                                       lusdr::Purpose inherited) {
  const lightusd::PrimSpec *spec = prim.GetPrimSpec();
  const lightusd::Value *value = spec ? spec->property_value("purpose") : nullptr;
  if (!value) return inherited;
  const auto token = value->as_token();
  if (!token) return inherited;
  if (*token == "default") return lusdr::Purpose::Default;
  if (*token == "render") return lusdr::Purpose::Render;
  if (*token == "proxy") return lusdr::Purpose::Proxy;
  if (*token == "guide") return lusdr::Purpose::Guide;
  return lusdr::Purpose::Other;
}

// usdrecord frames the stage with UsdGeomBBoxCache, which bounds implicit
// surfaces by their analytic extent rather than a tessellation (a 10-gon
// sphere is narrower than its radius). Grow the tessellated `geometry` bounds
// by the world-space extent of each visible implicit surface. Instancer
// prototypes are skipped: their instances are already in `geometry`.
Bounds ComputeUsdRecordFrameBounds(const lightusd::Stage &stage, double time,
                                   uint32_t purpose_mask,
                                   const Bounds &geometry, bool include_lights) {
  Bounds out = geometry;
  // Explicit-stack walk from the pseudo-root children, carrying the world
  // matrix and purpose. A native instance continues into its prototype's
  // children at the instance's world transform, as UsdGeomBBoxCache does with
  // instance proxies. Classes, inactive, invisible and purpose-excluded
  // subtrees are skipped; PointInstancer prototypes are not boundable here.
  struct Item {
    lightusd::UsdPrim prim;
    matrix4d parent_world;
    lusdr::Purpose purpose;
    int instance_depth;
  };
  std::vector<Item> stack;
  for (const lightusd::UsdPrim &root : stage.GetRootPrims())
    stack.push_back({root, matrix4d::identity(), lusdr::Purpose::Default, 0});
  while (!stack.empty()) {
    Item item = std::move(stack.back());
    stack.pop_back();
    const lightusd::UsdPrim &prim = item.prim;
    if (!prim.IsActive() ||
        prim.GetSpecifier() == lightusd::PrimSpecifier::Class)
      continue;
    if (const lightusd::Value *v = prim.GetValueAtTime("visibility", time))
      if (const auto token = v->as_token(); token && *token == "invisible")
        continue;
    const lusdr::Purpose purpose = LocalPurposeCore(prim, item.purpose);
    if (!PurposeVisible(PurposeBit(purpose), purpose_mask)) continue;
    const std::string &type = prim.GetTypeName();
    if (type == "PointInstancer") continue;
    double dmat[16];
    lightusd::tydra::ComputeLocalTransform(prim, dmat, time);
    const matrix4d local = Mat4FromArray(dmat);
    const matrix4d world = lightusd::tydra::HasResetXformStack(prim)
                               ? local : local * item.parent_world;
    const bool implicit = type == "Sphere" || type == "Cube" ||
                          type == "Cylinder" || type == "Cone" ||
                          type == "Capsule" || type == "Plane" ||
                          type == "Cylinder_1" || type == "Capsule_1";
    // UsdLuxBoundableLightBase lights are Boundable too, so UsdGeomBBoxCache
    // (and usdrecord's free camera) frames them; plain -autoframe does not.
    const bool light = include_lights &&
        (type == "SphereLight" || type == "RectLight" || type == "DiskLight" ||
         type == "CylinderLight" || type == "PortalLight");
    double ext[6];
    if ((implicit || light) && lightusd::ComputeExtent(prim, time, ext)) {
      for (int c = 0; c < 8; ++c) {
        const double x = ext[(c & 1) ? 3 : 0], y = ext[(c & 2) ? 4 : 1],
                     z = ext[(c & 4) ? 5 : 2];
        // Row-vector convention (USD): p' = p * M.
        const auto &m = world.m;
        const Vec3 w{float(x * m[0][0] + y * m[1][0] + z * m[2][0] + m[3][0]),
                     float(x * m[0][1] + y * m[1][1] + z * m[2][1] + m[3][1]),
                     float(x * m[0][2] + y * m[1][2] + z * m[2][2] + m[3][2])};
        if (!out.valid) { out.lo = out.hi = w; out.valid = true; }
        out.lo = Vec3{std::min(out.lo.x, w.x), std::min(out.lo.y, w.y), std::min(out.lo.z, w.z)};
        out.hi = Vec3{std::max(out.hi.x, w.x), std::max(out.hi.y, w.y), std::max(out.hi.z, w.z)};
      }
    }
    const lightusd::PrimSpec *ispec = prim.GetPrimSpec();
    if (ispec && !ispec->meta().instance_prototype().empty()) {
      if (item.instance_depth >= 16) continue;  // malformed cycle guard
      const lightusd::UsdPrim proto =
          stage.GetPrimAtPath(ispec->meta().instance_prototype());
      if (proto.IsValid())
        for (const lightusd::UsdPrim &child : proto.GetChildren())
          stack.push_back({child, world, purpose, item.instance_depth + 1});
      continue;
    }
    for (const lightusd::UsdPrim &child : prim.GetChildren())
      stack.push_back({child, world, purpose, item.instance_depth});
  }
  return out;
}

// Serial walk: resolve parent-dependent world matrices (at `time`) + purpose and
// flatten Mesh prims into jobs. `mask` (if non-empty) restricts emission to
// meshes at/under those prim paths (usdrecord --mask); the full tree is still
// walked so transform chains remain correct.
// Emit one placement. Two-level streaming (`sink` set) hands (prim, world,
// purpose) straight to the caller's grouping sink; the flat path (`jobs` set)
// appends a world-space MeshJobCore. Exactly one of jobs/sink is non-null.
static inline void EmitPlacementCore(std::vector<MeshJobCore> *jobs,
                                     const RtInstanceSink *sink, size_t *emitted,
                                     const lightusd::UsdPrim &prim,
                                     const matrix4d &world,
                                     lusdr::Purpose purpose) {
  if (sink) {
    (*sink)(prim, world, purpose);
    if (emitted) ++*emitted;
    return;
  }
  MeshJobCore job;
  job.prim = prim;
  job.world = world;
  job.purpose = purpose;
  jobs->push_back(std::move(job));
}
// Count of placements emitted so far (for the max_jobs budget), from whichever
// sink is active.
static inline size_t EmittedCountCore(const std::vector<MeshJobCore> *jobs,
                                      const size_t *emitted) {
  return emitted ? *emitted : jobs->size();
}

// Forward decls: instance -> world-space MeshJobCore expansion for the GPU flatten
// path (mutually recursive with CollectPreviewImplCore for nesting). `jobs`/`sink`
// select flat-vector vs streaming emit (see EmitPlacementCore).
static void ExpandPointInstancerJobsCore(
    const lightusd::Stage &stage,
    const lightusd::UsdPrim &instancer, const matrix4d &instancer_world,
    lusdr::Purpose purpose, double time,
    const std::vector<std::string> &mask, std::vector<MeshJobCore> *jobs,
    const RtInstanceSink *sink, size_t *emitted, size_t max_jobs);
// Native (scenegraph instanceable) instance: place the prototype's geometry at the
// instance proxy's world transform.
static void ExpandNativeInstanceJobsCore(const lightusd::Stage &stage,
                                         const std::string &proto_path,
                                         const matrix4d &world,
                                         lusdr::Purpose purpose, double time,
                                         std::vector<MeshJobCore> *jobs,
                                         const RtInstanceSink *sink,
                                         size_t *emitted);
// Collect a prototype's mesh jobs in prototype-LOCAL space (root at identity),
// expanding any nested instancers. Shared by both expanders above.
static void CollectExpandedProtoJobsCore(const lightusd::Stage &stage,
                                         const lightusd::UsdPrim &proto,
                                         lusdr::Purpose purpose, double time,
                                         std::vector<MeshJobCore> *out, bool include_curves = false);
// Shared body behind the public vector collector and the streaming placement
// collector.
static void CollectPreviewImplCore(const lightusd::Stage &stage,
                                   const lightusd::UsdPrim &prim,
                                   const matrix4d &parent_world,
                                   lusdr::Purpose inherited_purpose, double time,
                                   const std::vector<std::string> &mask,
                                   std::vector<MeshJobCore> *jobs,
                                   const RtInstanceSink *sink, size_t *emitted,
                                   bool expand_instancers, size_t max_jobs);

static bool CollectPreviewImplNode(const lightusd::Stage &stage,
    const lightusd::UsdPrim &prim, const matrix4d &parent_world,
    lusdr::Purpose inherited_purpose, double time,
    const std::vector<std::string> &mask, std::vector<MeshJobCore> *jobs,
    const RtInstanceSink *sink, size_t *emitted, bool expand_instancers,
    size_t max_jobs, matrix4d *child_world, lusdr::Purpose *child_purpose) {
  if (!prim.IsActive() || prim.GetSpecifier() == lightusd::PrimSpecifier::Class)
    return false;
  // visibility="invisible" prunes the prim and its subtree, exactly like the
  // legacy path (BuildLegacyPurposeVisibility) and per UsdGeomImageable. It
  // used to be ignored here, so invisible prims rendered.
  if (const lightusd::Value *vv = prim.GetValueAtTime("visibility", time)) {
    if (auto t = vv->as_token()) {
      if (*t == "invisible") return false;
    }
  }
  if (max_jobs && EmittedCountCore(jobs, emitted) >= max_jobs)
    return false;  // instance budget reached
  double dmat[16];
  lightusd::tydra::ComputeLocalTransform(prim, dmat, time);
  const matrix4d local = Mat4FromArray(dmat);
  const bool reset = lightusd::tydra::HasResetXformStack(prim);
  const matrix4d world = reset ? local : (local * parent_world);

  lusdr::Purpose purpose = LocalPurposeCore(prim, inherited_purpose);

  // Nested instancing: a prototype subtree may itself contain a PointInstancer or a
  // scenegraph (instanceable) instance. That geometry is NOT baked into this
  // prototype's base BLAS -- CollectProtoMeshNesting records those placements
  // separately and the TLAS flattens them (one level, composed per outer
  // placement). So do not descend here (mirror CollectSceneSplit). No-op for the
  // common leaf prototype (plain meshes), so non-nested scenes are byte-identical.
  if (prim.GetTypeName() == "PointInstancer") {
    // GPU flatten path: expand the instancer into world-space placements (no GPU
    // TLAS). Two-level callers leave expand_instancers=false and stop here.
    if (expand_instancers)
      ExpandPointInstancerJobsCore(stage, prim, world, purpose, time, mask, jobs,
                                   sink, emitted, max_jobs);
    return false;
  }
  {
    const lightusd::PrimSpec *ispec = prim.GetPrimSpec();
    if (ispec && !ispec->meta().instance_prototype().empty()) {
      // Scenegraph (instanceable) native instance proxy: its children come from
      // the prototype. GPU flatten path expands it; two-level callers stop here.
      if (expand_instancers &&
          (!max_jobs || EmittedCountCore(jobs, emitted) < max_jobs) &&
          PathMatchesMask(prim.GetPath().str(), mask))
        ExpandNativeInstanceJobsCore(stage, ispec->meta().instance_prototype(),
                                     world, purpose, time, jobs, sink, emitted);
      return false;
    }
  }
  if ((IsTriangleMeshCore(prim) || (sink && IsCurvePrimCore(prim))) &&
      PathMatchesMask(prim.GetPath().str(), mask)) {
    EmitPlacementCore(jobs, sink, emitted, prim, world, purpose);
  }
  *child_world = world;
  *child_purpose = purpose;
  return true;
}

// Pre-order walk (explicit stack: nesting comes from the file). Once max_jobs
// placements are emitted, every prim still pending is skipped, as the
// recursive form's per-level `break` did.
static void CollectPreviewImplCore(const lightusd::Stage &stage,
                                   const lightusd::UsdPrim &prim,
                                   const matrix4d &parent_world,
                                   lusdr::Purpose inherited_purpose, double time,
                                   const std::vector<std::string> &mask,
                                   std::vector<MeshJobCore> *jobs,
                                   const RtInstanceSink *sink, size_t *emitted,
                                   bool expand_instancers, size_t max_jobs) {
  struct Item {
    lightusd::UsdPrim prim;
    matrix4d parent_world;
    lusdr::Purpose inherited_purpose;
  };
  std::vector<Item> stack;
  stack.push_back(Item{prim, parent_world, inherited_purpose});
  bool stack_root = true;
  while (!stack.empty()) {
    const Item item = std::move(stack.back());
    stack.pop_back();
    if (!stack_root && (max_jobs && EmittedCountCore(jobs, emitted) >= max_jobs)) continue;
    stack_root = false;
    matrix4d child_world{};
    lusdr::Purpose child_purpose{};
    if (!CollectPreviewImplNode(stage, item.prim, item.parent_world,
        item.inherited_purpose, time, mask, jobs, sink, emitted,
        expand_instancers, max_jobs, &child_world, &child_purpose))
      continue;
    const auto children = item.prim.GetChildren();
    for (auto it = children.rbegin(); it != children.rend(); ++it) {
      stack.push_back(Item{*it, child_world, child_purpose});
    }
  }
}

void CollectRTPreviewMeshesCore(const lightusd::Stage &stage,
                                const lightusd::UsdPrim &prim,
                                const matrix4d &parent_world,
                                lusdr::Purpose inherited_purpose, double time,
                                const std::vector<std::string> &mask,
                                std::vector<MeshJobCore> *jobs,
                                bool expand_instancers, size_t max_jobs) {
  CollectPreviewImplCore(stage, prim, parent_world, inherited_purpose, time, mask,
                         jobs, /*sink=*/nullptr, /*emitted=*/nullptr,
                         expand_instancers, max_jobs);
}

size_t CollectRTInstancePlacementsCore(const lightusd::Stage &stage,
                                       const lightusd::UsdPrim &prim,
                                       const matrix4d &parent_world,
                                       lusdr::Purpose inherited_purpose,
                                       double time,
                                       const std::vector<std::string> &mask,
                                       const RtInstanceSink &sink,
                                       size_t max_placements) {
  size_t emitted = 0;
  CollectPreviewImplCore(stage, prim, parent_world, inherited_purpose, time, mask,
                         /*jobs=*/nullptr, &sink, &emitted,
                         /*expand_instancers=*/true, max_placements);
  return emitted;
}

// Expand a UsdGeomPointInstancer into world-space MeshJobCore placements for the
// GPU flatten path. Mirrors CollectPointInstancer's instance iteration (same
// prototype resolution by child name -> stage path, same InstanceTRS *
// instancer_world transform, same invisibleIds/inactiveIds skip), but instead of
// reserving a shared BLAS + emitting an InstanceRT it bakes each prototype's
// mesh jobs to world space per instance. Each prototype's local mesh jobs are
// collected once (with nested instancers expanded recursively) and re-placed per
// instance.
static void ExpandPointInstancerJobsCore(
    const lightusd::Stage &stage,
    const lightusd::UsdPrim &instancer, const matrix4d &instancer_world,
    lusdr::Purpose purpose, double time,
    const std::vector<std::string> &mask, std::vector<MeshJobCore> *jobs,
    const RtInstanceSink *sink, size_t *emitted, size_t max_jobs) {
  if (!PathMatchesMask(instancer.GetPath().str(), mask)) return;
  const std::vector<lightusd::Path> *targets =
      instancer.GetRelationship("prototypes");
  if (!targets || targets->empty()) return;

  // Resolve each prototype target to a live prim (leaf name among the instancer's
  // children first, then an absolute stage lookup -- robust to re-rooting).
  std::unordered_map<std::string, lightusd::UsdPrim> children_by_name;
  for (const lightusd::UsdPrim &c : instancer.GetChildren())
    children_by_name.emplace(c.GetName(), c);

  // Per-prototype local mesh jobs (root at identity), collected lazily on first
  // use and reused across instances. Nested instancers under a prototype expand
  // recursively, so the GPU path renders nested scatters.
  std::vector<std::vector<MeshJobCore>> proto_jobs(targets->size());
  std::vector<bool> proto_done(targets->size(), false);
  std::vector<lightusd::UsdPrim> proto_prim(targets->size());
  for (size_t pi = 0; pi < targets->size(); ++pi) {
    const lightusd::Path &tp = (*targets)[pi];
    auto cit = children_by_name.find(tp.name());
    proto_prim[pi] = (cit != children_by_name.end())
                         ? cit->second
                         : stage.GetPrimAtPath(tp.str());
  }
  auto get_proto_jobs = [&](size_t pi) -> std::vector<MeshJobCore> & {
    if (!proto_done[pi]) {
      proto_done[pi] = true;
      CollectExpandedProtoJobsCore(stage, proto_prim[pi], purpose, time,
                                   &proto_jobs[pi], sink != nullptr);
    }
    return proto_jobs[pi];
  };

  // Per-instance arrays (positions drives the count; the rest default).
  const std::vector<float> positions =
      ReadFloatArrayLazy(instancer, "positions", time);
  if (positions.empty()) return;
  const size_t n = positions.size() / 3;
  const std::vector<int32_t> proto_indices =
      ReadIntArrayLazy(instancer, "protoIndices", time);
  const std::vector<float> orientations =
      ReadFloatArrayLazy(instancer, "orientations", time);
  const std::vector<float> scales = ReadFloatArrayLazy(instancer, "scales", time);
  const std::vector<int64_t> invisible =
      ReadInt64ArrayLazy(instancer, "invisibleIds", time);
  const std::vector<int64_t> inactive =
      ReadInt64ArrayLazy(instancer, "inactiveIds", time);
  const std::vector<int64_t> ids = ReadInt64ArrayLazy(instancer, "ids", time);
  std::unordered_set<int64_t> hidden_set(invisible.begin(), invisible.end());
  hidden_set.insert(inactive.begin(), inactive.end());

  static const float kIdentQuat[4] = {1.0f, 0.0f, 0.0f, 0.0f};  // real-first
  static const float kUnitScale[3] = {1.0f, 1.0f, 1.0f};
  for (size_t i = 0; i < n; ++i) {
    if (max_jobs && EmittedCountCore(jobs, emitted) >= max_jobs)
      break;  // instance budget reached
    if (PointInstanceHidden(i, n, ids, hidden_set)) continue;
    const int32_t pidx = (i < proto_indices.size()) ? proto_indices[i] : 0;
    if (pidx < 0 || size_t(pidx) >= targets->size()) continue;
    const std::vector<MeshJobCore> &pjobs = get_proto_jobs(size_t(pidx));
    if (pjobs.empty()) continue;
    const float *q = (orientations.size() >= (i + 1) * 4) ? &orientations[i * 4]
                                                          : kIdentQuat;
    const float *s =
        (scales.size() >= (i + 1) * 3) ? &scales[i * 3] : kUnitScale;
    const matrix4d inst_world =
        InstanceTRS(&positions[i * 3], q, s) * instancer_world;
    for (const MeshJobCore &pj : pjobs)
      EmitPlacementCore(jobs, sink, emitted, pj.prim, pj.world * inst_world,
                        pj.purpose);
  }
}

// Collect a prototype's mesh jobs in prototype-LOCAL space (the holder/prototype
// root at identity; the instance transform is applied by the caller). Mirrors
// CollectProtoJobs but expands nested instancers (expand_instancers=true) so the
// flatten path renders instancers nested inside a prototype.
static void CollectExpandedProtoJobsCore(const lightusd::Stage &stage,
                                         const lightusd::UsdPrim &proto,
                                         lusdr::Purpose purpose, double time,
                                         std::vector<MeshJobCore> *out, bool include_curves) {
  if (!proto.IsValid()) return;
  // Nested instancers recurse through here once per prototype level (with a
  // ~12 KB frame); a prototype that (indirectly) contains its own instancer
  // would never stop. Bound the nesting instead.
  constexpr int kMaxNestedPrototypeDepth = 32;
  thread_local int nested_prototype_depth = 0;
  if (nested_prototype_depth >= kMaxNestedPrototypeDepth) {
    std::cerr << "WARN: prototype nesting deeper than "
              << kMaxNestedPrototypeDepth << " levels at "
              << proto.GetPath().str() << "; not expanded.\n";
    return;
  }
  struct DepthScope {
    DepthScope() { ++nested_prototype_depth; }
    ~DepthScope() { --nested_prototype_depth; }
  } depth_scope;
  static const std::vector<std::string> kNoMask;
  // A prototype root may itself be a Mesh (a PointInstancer/native prototype can
  // point straight at one); collect it at identity too.
  if (IsTriangleMeshCore(proto) || (include_curves && IsCurvePrimCore(proto))) {
    MeshJobCore j;
    j.prim = proto;
    j.world = matrix4d::identity();
    j.purpose = purpose;
    out->push_back(std::move(j));
  }
  if (include_curves) {
    const RtInstanceSink collect = [&](const lightusd::UsdPrim& prim,
        const matrix4d& world, lusdr::Purpose p) {
      MeshJobCore job;job.prim=prim;job.world=world;job.purpose=p;out->push_back(std::move(job));
    };
    for (const auto& child : proto.GetChildren())
      CollectRTInstancePlacementsCore(stage,child,matrix4d::identity(),purpose,time,kNoMask,collect,0);
  } else {
    for (const lightusd::UsdPrim &child : proto.GetChildren())
      CollectRTPreviewMeshesCore(stage, child, matrix4d::identity(), purpose, time,
                                 kNoMask, out, /*expand_instancers=*/true);
  }
}

// Expand a scenegraph (instanceable) native instance into world-space MeshJobCore
// placements: collect the prototype's geometry once (prototype-local) and bake it
// at the instance proxy's world transform. The prototype path comes from the
// instance proxy's instance_prototype meta; with the `core` loader it resolves to
// a real placed prim (the prototype "holder"), whose own subtree is the geometry.
// This mirrors the CPU two-level CollectSceneSplit native-instance branch (which
// records an InstanceRT at `world` referencing the deduped prototype BLAS), but
// flattens to world space instead.
static void ExpandNativeInstanceJobsCore(const lightusd::Stage &stage,
                                         const std::string &proto_path,
                                         const matrix4d &world,
                                         lusdr::Purpose purpose, double time,
                                         std::vector<MeshJobCore> *jobs,
                                         const RtInstanceSink *sink,
                                         size_t *emitted) {
  lightusd::UsdPrim proto = stage.GetPrimAtPath(proto_path);
  if (!proto.IsValid()) return;
  std::vector<MeshJobCore> proto_jobs;
  CollectExpandedProtoJobsCore(stage, proto, purpose, time, &proto_jobs, sink != nullptr);
  for (const MeshJobCore &pj : proto_jobs)
    EmitPlacementCore(jobs, sink, emitted, pj.prim, pj.world * world, pj.purpose);
}

// `core`-path UsdVol volumes: serial walk resolving world matrices; for each
// Volume prim, follow `field:*` -> field-asset prim -> filePath, load the .vdb
// (relative to `baseDir`), and build a VolumeData for raymarching.
static bool FitCoreVolumeDensity(VolumeData *volume, size_t max_bytes) {
  if (!volume || max_bytes < sizeof(float) || volume->density.empty() ||
      volume->dim[0] <= 0 || volume->dim[1] <= 0 || volume->dim[2] <= 0)
    return false;
  const size_t source_voxels = volume->density.size();
  const size_t max_voxels = max_bytes / sizeof(float);
  if (source_voxels <= max_voxels) return false;
  int dims[3] = {volume->dim[0], volume->dim[1], volume->dim[2]};
  const double scale = std::cbrt(static_cast<double>(max_voxels) /
                                 static_cast<double>(source_voxels));
  for (int a = 0; a < 3; ++a)
    dims[a] = std::max(1, static_cast<int>(std::floor(dims[a] * scale)));
  auto voxel_count = [&]() -> size_t {
    const size_t x = static_cast<size_t>(dims[0]);
    const size_t y = static_cast<size_t>(dims[1]);
    const size_t z = static_cast<size_t>(dims[2]);
    if (x > (std::numeric_limits<size_t>::max)() / y) return 0;
    const size_t xy = x * y;
    if (xy > (std::numeric_limits<size_t>::max)() / z) return 0;
    return xy * z;
  };
  while (voxel_count() > max_voxels) {
    int largest = 0;
    if (dims[1] > dims[largest]) largest = 1;
    if (dims[2] > dims[largest]) largest = 2;
    if (dims[largest] <= 1) break;
    --dims[largest];
  }
  const size_t target_voxels = voxel_count();
  if (target_voxels == 0 || target_voxels >= source_voxels) return false;
  std::vector<float> reduced(target_voxels);
  const size_t sx = static_cast<size_t>(volume->dim[0]);
  const size_t sy = static_cast<size_t>(volume->dim[1]);
  const size_t sz = static_cast<size_t>(volume->dim[2]);
  for (int z = 0; z < dims[2]; ++z) {
    const size_t oz = std::min(
        sz - 1, (static_cast<size_t>(z) * sz) /
                   static_cast<size_t>(dims[2]));
    for (int y = 0; y < dims[1]; ++y) {
      const size_t oy = std::min(
          sy - 1, (static_cast<size_t>(y) * sy) /
                   static_cast<size_t>(dims[1]));
      for (int x = 0; x < dims[0]; ++x) {
        const size_t ox = std::min(
            sx - 1, (static_cast<size_t>(x) * sx) /
                   static_cast<size_t>(dims[0]));
        const size_t dst = (static_cast<size_t>(z) *
                            static_cast<size_t>(dims[1]) +
                            static_cast<size_t>(y)) *
                               static_cast<size_t>(dims[0]) +
                           static_cast<size_t>(x);
        reduced[dst] = volume->density[(oz * sy + oy) * sx + ox];
      }
    }
  }
  volume->density.swap(reduced);
  volume->dim[0] = dims[0];
  volume->dim[1] = dims[1];
  volume->dim[2] = dims[2];
  return true;
}

void ResolveVolumeMaterialCore(const lightusd::Stage &stage,
                               const lightusd::UsdPrim &volume,
                               VolumeData *out) {
  if (!out) return;
  const std::string material_path =
      lightusd::GetInheritedBoundMaterialPath(stage,
                                                     volume.GetPath().str());
  if (material_path.empty()) return;
  const lightusd::UsdPrim material = stage.GetPrimAtPath(material_path);
  if (!material) return;
  const std::string shader_path =
      lightusd::GetVolumeShader(stage, material);
  if (shader_path.empty()) return;
  const lightusd::UsdPrim shader = stage.GetPrimAtPath(shader_path);
  if (!shader) return;

  auto scalar = [&](const char *name, float *dst) {
    lightusd::Value value;
    if (!lightusd::ResolveShaderPortValue(stage, shader, name, &value))
      return;
    if (const float *f = value.as_float()) *dst = *f;
    else if (const double *d = value.as_double()) *dst = float(*d);
  };
  auto color = [&](const char *name, Vec3 *dst) {
    lightusd::Value value;
    if (!lightusd::ResolveShaderPortValue(stage, shader, name, &value))
      return;
    if (const float *f = value.as_float3()) *dst = Vec3{f[0], f[1], f[2]};
  };

  // MaterialX standard_volume/OpenPBR spellings, plus the widespread
  // UsdVolumeShader aliases used by DCC exporters.
  scalar("inputs:density", &out->density_scale);
  color("inputs:scattering_color", &out->albedo);
  color("inputs:scatter_color", &out->albedo);
  color("inputs:emission_color", &out->emission);
  color("inputs:emissionColor", &out->emission);
  scalar("inputs:emission", &out->emission_scale);
  scalar("inputs:emission_intensity", &out->emission_scale);
  scalar("inputs:emissionIntensity", &out->emission_scale);
  out->density_scale = std::max(0.0f, out->density_scale);
  out->emission_scale = std::max(0.0f, out->emission_scale);
}

class SparseFieldSampler final : public VolumeSparseSampler {
 public:
  SparseFieldSampler(std::shared_ptr<lightusd::tydra::vol::FieldCache> cache,
                     lightusd::tydra::vol::ResolvedField field)
      : cache_(std::move(cache)), field_(std::move(field)) {}

  float Sample(const Vec3 &p) const override {
    return SampleWithError(p, nullptr);
  }

  float SampleWithError(const Vec3 &p, std::string *err) const {
    // Each render worker owns its scratch; the cache's sparse tree and sampler
    // are immutable after their synchronized initialization.
    thread_local std::vector<float> values;
    const double point[3] = {p.x, p.y, p.z};
    int components = 0;
    if (!cache_->SampleWorld(field_, point, 1, true, &values, &components, err) ||
        components != 1 || values.empty()) return NAN;
    return values[0];
  }

 private:
  std::shared_ptr<lightusd::tydra::vol::FieldCache> cache_;
  lightusd::tydra::vol::ResolvedField field_;
};

static void RetainMaterialXFields(const lightusd::Stage& stage, const lightusd::UsdPrim& volume,
                                  double time, const std::string& base_dir,
                                  lightusd::tydra::vol::FieldCache& cache,
                                  lightusd::tydra::RenderVolume* out) {
  for (const std::string& rel : volume.GetRelationshipNames()) {
    if (rel.rfind("field:", 0) != 0) continue;
    const std::string binding = rel.substr(6);
    if (out->Field(binding)) continue;
    const auto fail = [&](const std::string& message) {
      out->fields.emplace_back(binding, lightusd::tydra::vol::ResolvedField(), message);
    };
    std::vector<lightusd::Path> targets;
    volume.GetForwardedRelationshipTargets(rel, &targets);
    if (targets.empty()) continue;
    if (targets.size() != 1) { fail("field relationship has multiple targets"); continue; }
    const lightusd::UsdPrim field = stage.GetPrimAtPath(targets[0]);
    if (!field) { fail("field target is missing"); continue; }
    lightusd::tydra::vol::FieldRequest request;
    request.binding = binding;
    request.field_prim = field.GetPath().str();
    request.prim_type = field.GetTypeName();
    const lightusd::Value* fp = field.GetValueAtTime("filePath", time);
    const lightusd::StringView asset = fp ? fp->as_asset_path() : lightusd::StringView();
    if (!asset) { fail("field has no file path"); continue; }
    request.file_path = AnchorAssetCore(field, std::string(asset));
    if (!lightusd::AssetResolver::IsAbsolutePath(request.file_path) && !base_dir.empty())
      request.file_path = base_dir + "/" + request.file_path;
    if (const lightusd::Value* v = field.GetValueAtTime("fieldName", time))
      if (const auto name = v->as_token()) request.field_name = std::string(name);
    if (request.field_name.empty()) {
      request.field_name = binding;
      request.field_name_defaulted = true;
    }
    if (const lightusd::Value* v = field.GetValueAtTime("fieldIndex", time))
      if (const int32_t* index = v->as_int()) request.field_index = *index;
    if (const lightusd::Value* v = field.GetValueAtTime("fieldDataType", time))
      if (const auto value = v->as_token()) request.field_data_type = std::string(value);
    if (const lightusd::Value* v = field.GetValueAtTime("fieldClass", time))
      if (const auto value = v->as_token()) request.field_class = std::string(value);
    double transform[16];
    if (!lightusd::ComputeWorldTransform(stage, field, transform, time)) {
      fail("field transform could not be resolved");
      continue;
    }
    std::memcpy(request.field_to_world, transform, sizeof(transform));
    lightusd::tydra::vol::ResolvedField resolved;
    std::string error;
    if (lightusd::tydra::vol::ResolveWithFirstGridFallback(cache, request, &resolved, &error))
      out->fields.push_back({binding, std::move(resolved)});
    else {
      std::cerr << "WARN: MaterialX volume field '" << binding << "': " << error << "\n";
      out->fields.emplace_back(binding, lightusd::tydra::vol::ResolvedField(), error.empty() ? std::string("field resolution failed") : error);
    }
  }
}

static bool CollectVolumesNode(const lightusd::Stage &stage,
    const lightusd::UsdPrim &prim, const matrix4d &parent_world, double time,
    const std::string &baseDir, std::vector<VolumeData> *out,
    size_t max_density_bytes, size_t *density_bytes_used,
    bool sparse_level_sets,
    const std::shared_ptr<lightusd::tydra::vol::FieldCache> &cache,
    bool retain_materialx_fields, matrix4d *child_world) {
  if (!prim.IsActive()) return false;
  double dmat[16];
  lightusd::tydra::ComputeLocalTransform(prim, dmat, time);
  const matrix4d local = Mat4FromArray(dmat);
  const bool reset = lightusd::tydra::HasResetXformStack(prim);
  const matrix4d world = reset ? local : (local * parent_world);

  if (prim.GetTypeName() == "Volume") {
    bool has_density_relationship = false;
    for (const std::string &name : prim.GetRelationshipNames()) {
      if (name == "field:density") has_density_relationship = true;
    }
    // UsdVol: resolve and decode each `field:<name>` target through the shared
    // resolver (fieldName / fieldIndex / fieldDataType / fieldClass, plus a
    // time-sampled filePath), instead of walking the prims and decoding every
    // grid of the file here.
    const lightusd::usdVol::VDBReadOptions options;
    for (const std::string &relName : prim.GetRelationshipNames()) {
      if (relName.rfind("field:", 0) != 0) continue;
      // One UsdVol prim is one participating medium, not one medium per field.
      // Decode its density relationship once; auxiliary grids in the same VDB
      // are attached below. Without density, the first usable field is used.
      if (has_density_relationship && relName != "field:density") continue;
      const std::vector<lightusd::Path> *targets =
          prim.GetRelationship(relName);
      if (!targets || targets->empty()) continue;
      lightusd::UsdPrim field = stage.GetPrimAtPath((*targets)[0]);
      if (!field) continue;

      lightusd::tydra::vol::FieldRequest request;
      request.binding = relName.substr(std::strlen("field:"));
      request.field_prim = field.GetPath().str();
      request.prim_type = field.GetTypeName();
      const lightusd::Value *fp = field.GetValueAtTime("filePath", time);
      lightusd::StringView asset = fp ? fp->as_asset_path() : lightusd::StringView();
      if (!asset) continue;
      std::string vpath = std::string(asset);
      if (!vpath.empty() &&
          !lightusd::AssetResolver::IsAbsolutePath(vpath) &&
          !baseDir.empty()) {
        vpath = baseDir + "/" + vpath;
      }
      request.file_path = vpath;
      if (const lightusd::Value *fn = field.GetValueAtTime("fieldName", time)) {
        if (lightusd::StringView tk = fn->as_token()) request.field_name = std::string(tk);
      }
      if (request.field_name.empty()) {
        request.field_name = request.binding;
        request.field_name_defaulted = true;
      }
      if (const lightusd::Value *fi = field.GetValueAtTime("fieldIndex", time)) {
        if (const int32_t *index = fi->as_int()) request.field_index = *index;
      }
      if (const lightusd::Value *dt = field.GetValueAtTime("fieldDataType", time)) {
        if (lightusd::StringView tk = dt->as_token())
          request.field_data_type = std::string(tk);
      }
      if (const lightusd::Value *cl = field.GetValueAtTime("fieldClass", time)) {
        if (lightusd::StringView tk = cl->as_token())
          request.field_class = std::string(tk);
      }
      if (const lightusd::Value *rh = field.GetValueAtTime("vectorDataRoleHint", time)) {
        if (lightusd::StringView tk = rh->as_token())
          request.vector_role_hint = std::string(tk);
      }

      lightusd::tydra::vol::ResolvedField resolved;
      std::string resolve_err;
      if (!lightusd::tydra::vol::ResolveWithFirstGridFallback(*cache, request, &resolved,
                                                              &resolve_err)) {
        std::cerr << "WARN: volume '" << prim.GetPath().str() << "': " << resolve_err << "\n";
        continue;
      }
      for (const std::string &w : resolved.warnings) std::cerr << "WARN: " << w << "\n";
      // Keep large scalar level sets sparse for the CPU surface marcher. The
      // dense path remains in use when the grid fits its existing budget.
      if (sparse_level_sets && resolved.level_set && resolved.components == 1 &&
          resolved.has_bounds && max_density_bytes && density_bytes_used) {
        int dims[3];
        long double cells = 1;
        bool valid = true;
        for (int a = 0; a < 3; ++a) {
          const int64_t extent = int64_t(resolved.grid.index_max[a]) -
                                 int64_t(resolved.grid.index_min[a]) + 1;
          if (extent <= 0 || extent > std::numeric_limits<int>::max()) {
            valid = false;
            break;
          }
          dims[a] = int(extent);
          cells *= static_cast<long double>(extent);
        }
        const size_t remaining = *density_bytes_used < max_density_bytes
                                     ? max_density_bytes - *density_bytes_used : 0;
        if (valid && cells > static_cast<long double>(remaining / sizeof(float))) {
          double field_world[16];
          matrix4d world_field, inverse_field;
          if (!lightusd::ComputeWorldTransform(stage, field, field_world, time)) {
            std::cerr << "WARN: volume '" << prim.GetPath().str()
                      << "': cannot resolve field transform\n";
            continue;
          }
          world_field = Mat4FromArray(field_world);
          if (!lusdr::inverse(world_field, inverse_field, 1.0e-12)) {
            std::cerr << "WARN: volume '" << prim.GetPath().str()
                      << "': singular field transform\n";
            continue;
          }
          auto sampler = std::make_shared<SparseFieldSampler>(cache, resolved);
          const Vec3 probe{float(resolved.world_min[0]), float(resolved.world_min[1]),
                           float(resolved.world_min[2])};
          std::string sparse_error;
          if (!std::isfinite(sampler->SampleWithError(probe, &sparse_error))) {
            std::cerr << "WARN: volume '" << prim.GetPath().str()
                      << "': cannot initialize sparse level-set sampler"
                      << (sparse_error.empty() ? "" : ": " + sparse_error) << "\n";
            continue;
          }
          VolumeData vd;
          if (retain_materialx_fields) {
            if (!lusdr::inverse(world, vd.materialx_inv_world, 1.0e-12)) {
              std::cerr << "WARN: MaterialX volume has a singular transform\n";
              continue;
            }
            vd.materialx_world = world;
            vd.materialx_frame = std::isfinite(time) ? float(time) : 0.0f;
            const double rate = stage.GetTimeCodesPerSecond();
            vd.materialx_time = std::isfinite(time) && std::isfinite(rate) && rate > 0
                ? float(time / rate) : 0.0f;
            vd.materialx_volume.prim_path = prim.GetPath().str();
            vd.materialx_volume.fields.push_back({request.binding, resolved});
            vd.materialx_fields = cache;
            RetainMaterialXFields(stage, prim, time, baseDir, *cache, &vd.materialx_volume);
          }
          vd.sparse_density = std::move(sampler);
          for (int a = 0; a < 3; ++a) vd.dim[a] = dims[a];
          vd.bmin = Vec3{float(resolved.world_min[0]), float(resolved.world_min[1]),
                         float(resolved.world_min[2])};
          vd.bmax = Vec3{float(resolved.world_max[0]), float(resolved.world_max[1]),
                         float(resolved.world_max[2])};
          vd.world = world_field;
          vd.inv_world = inverse_field;
          vd.level_set = true;
          double voxel = std::numeric_limits<double>::infinity();
          for (int a = 0; a < 3; ++a) {
            const auto &m = resolved.grid.index_to_world;
            voxel = std::min(voxel, std::sqrt(m[0][a] * m[0][a] +
                                              m[1][a] * m[1][a] + m[2][a] * m[2][a]));
          }
          vd.voxel_size = float(voxel);
          if (!std::isfinite(vd.voxel_size) || vd.voxel_size <= 0.0f) {
            std::cerr << "WARN: volume '" << prim.GetPath().str()
                      << "': invalid level-set voxel size\n";
            continue;
          }
          ResolveVolumeMaterialCore(stage, prim, &vd);
          out->push_back(std::move(vd));
          std::cerr << "volume '" << prim.GetPath().str() << "': using sparse CPU level set\n";
          if (!has_density_relationship) break;
          continue;
        }
      }
      // Under a density budget the decode itself is capped (tinyvdb box-filters
      // by the smallest stride that fits) instead of decoding the full grid
      // and decimating it afterwards.
      lightusd::usdVol::VDBReadOptions decode = options;
      if (max_density_bytes > 0 && density_bytes_used) {
        const size_t used = *density_bytes_used;
        const size_t remaining = used < max_density_bytes ? max_density_bytes - used : 0;
        if (remaining < sizeof(float)) {
          std::cerr << "WARN: skipping volume '" << prim.GetPath().str()
                    << "': density budget exhausted\n";
          continue;
        }
        decode.max_voxels = remaining / sizeof(float);
        decode.downsample = true;
      }
      lightusd::usdVol::VDBGrid grid;
      std::string decode_warn, decode_err;
      if (!cache->TakeDense(resolved, decode, &grid, &decode_warn, &decode_err) ||
          grid.data.empty() || grid.dim[0] <= 0 || grid.dim[1] <= 0 || grid.dim[2] <= 0) {
        std::cerr << "WARN: volume '" << prim.GetPath().str() << "': grid '"
                  << resolved.grid.name << "' not loaded: "
                  << (decode_err.empty() ? decode_warn : decode_err) << "\n";
        continue;
      }

      VolumeData vd;
      if (retain_materialx_fields) {
        if (!lusdr::inverse(world, vd.materialx_inv_world, 1.0e-12)) {
          std::cerr << "WARN: MaterialX volume has a singular transform\n";
          continue;
        }
        vd.materialx_world = world;
        vd.materialx_frame = std::isfinite(time) ? float(time) : 0.0f;
        const double rate = stage.GetTimeCodesPerSecond();
        vd.materialx_time = std::isfinite(time) && std::isfinite(rate) && rate > 0
            ? float(time / rate) : 0.0f;
        vd.materialx_volume.prim_path = prim.GetPath().str();
        vd.materialx_volume.fields.push_back({request.binding, resolved});
        vd.materialx_fields = cache;
        RetainMaterialXFields(stage, prim, time, baseDir, *cache, &vd.materialx_volume);
      }
      vd.dim[0] = grid.dim[0];
      vd.dim[1] = grid.dim[1];
      vd.dim[2] = grid.dim[2];
      // Auxiliary scalar grids of the same file (temperature / emission).
      for (const char *aux_name : {"temperature", "emission", "flame", "heat"}) {
        VolumeScalarField *dst = nullptr;
        if (std::strcmp(aux_name, "temperature") == 0) {
          dst = &vd.temperature_field;
        } else {
          dst = &vd.emission_field;
        }
        if (dst->data.size()) continue;  // first matching alias wins
        lightusd::tydra::vol::FieldRequest aux = request;
        aux.binding = aux_name;
        aux.field_name = aux_name;
        aux.field_index = 0;
        lightusd::tydra::vol::ResolvedField aux_resolved;
        if (!cache->Resolve(aux, &aux_resolved, nullptr)) continue;
        // Shaded together with the density: never decoded finer than it.
        lightusd::usdVol::VDBReadOptions aux_decode = options;
        aux_decode.max_voxels =
            size_t(grid.dim[0]) * size_t(grid.dim[1]) * size_t(grid.dim[2]);
        aux_decode.downsample = true;
        lightusd::usdVol::VDBGrid aux_grid;
        if (!cache->TakeDense(aux_resolved, aux_decode, &aux_grid, nullptr, nullptr)) continue;
        dst->data = std::move(aux_grid.data);
        for (int a = 0; a < 3; ++a) dst->dim[a] = aux_grid.dim[a];
        double aux_lo[3], aux_hi[3];
        lightusd::usdVol::DenseGridBox(aux_grid, aux_lo, aux_hi);
        dst->bmin = Vec3{float(aux_lo[0]), float(aux_lo[1]), float(aux_lo[2])};
        dst->bmax = Vec3{float(aux_hi[0]), float(aux_hi[1]), float(aux_hi[2])};
        dst->background = aux_grid.background;
      }
      vd.density = std::move(grid.data);
      double lo[3], hi[3];
      if (!lightusd::usdVol::DenseGridBox(grid, lo, hi)) {
        std::cerr << "WARN: volume '" << prim.GetPath().str()
                  << "': rotated VDB index map; rendering its axis-aligned bound\n";
      }
      vd.bmin = Vec3{float(lo[0]), float(lo[1]), float(lo[2])};
      vd.bmax = Vec3{float(hi[0]), float(hi[1]), float(hi[2])};
      vd.world = world;
      // UsdVol fieldClass decides the shading: a level set is an isosurface
      // (sphere traced by the integrator), anything else is fog.
      vd.level_set = resolved.level_set;
      matrix4d invw;
      if (!lusdr::inverse(world, invw, 1.0e-12)) invw = matrix4d::identity();
      vd.inv_world = invw;
      vd.background = grid.background;
      ResolveVolumeMaterialCore(stage, prim, &vd);
      if (max_density_bytes > 0 && density_bytes_used) {
        const size_t used = *density_bytes_used;
        const size_t remaining = used < max_density_bytes
                                     ? max_density_bytes - used
                                     : 0;
        if (remaining < sizeof(float)) {
          std::cerr << "WARN: skipping volume '" << prim.GetPath().str()
                    << "': density budget exhausted\n";
          continue;
        }
        const int source_dim[3] = {vd.dim[0], vd.dim[1], vd.dim[2]};
        const size_t source_bytes = vd.density.size() * sizeof(float);
        if (FitCoreVolumeDensity(&vd, remaining)) {
          std::cerr << "WARN: volume '" << prim.GetPath().str()
                    << "' downsampled from " << source_dim[0] << "x"
                    << source_dim[1] << "x" << source_dim[2] << " ("
                    << source_bytes / (1024 * 1024) << " MiB) to "
                    << vd.dim[0] << "x" << vd.dim[1] << "x" << vd.dim[2]
                    << " for the density budget\n";
        }
        *density_bytes_used += vd.density.size() * sizeof(float);
      }
      // After the budget fit: a downsampled grid has coarser voxels, and the
      // level-set tracer steps by this size.
      {
        const Vec3 ext = Sub(vd.bmax, vd.bmin);
        const float ex = vd.dim[0] > 0 ? ext.x / float(vd.dim[0]) : 0.0f;
        const float ey = vd.dim[1] > 0 ? ext.y / float(vd.dim[1]) : 0.0f;
        const float ez = vd.dim[2] > 0 ? ext.z / float(vd.dim[2]) : 0.0f;
        vd.voxel_size = std::min(ex, std::min(ey, ez));
      }
      out->push_back(std::move(vd));
      // Without field:density the first usable field is the medium; the
      // rest (velocity, temperature, ...) are not densities.
      if (!has_density_relationship) break;
    }
  }
  *child_world = world;
  return true;
}

// Pre-order walk (explicit stack: nesting comes from the file, and the
// per-prim work above needs a ~7 KB frame).
static void CollectVolumesCore(const lightusd::Stage &stage,
                        const lightusd::UsdPrim &prim,
                        const matrix4d &parent_world, double time,
                        const std::string &baseDir,
                        std::vector<VolumeData> *out,
                        size_t max_density_bytes, size_t *density_bytes_used,
                        bool sparse_level_sets,
                        const std::shared_ptr<lightusd::tydra::vol::FieldCache> &cache,
                        bool retain_materialx_fields) {
  struct Item {
    lightusd::UsdPrim prim;
    matrix4d parent_world;
  };
  std::vector<Item> stack;
  stack.push_back(Item{prim, parent_world});
  while (!stack.empty()) {
    const Item item = std::move(stack.back());
    stack.pop_back();
    matrix4d child_world{};
    if (!CollectVolumesNode(stage, item.prim, item.parent_world, time, baseDir,
        out, max_density_bytes, density_bytes_used, sparse_level_sets, cache,
        retain_materialx_fields, &child_world))
      continue;
    const auto children = item.prim.GetChildren();
    for (auto it = children.rbegin(); it != children.rend(); ++it) {
      stack.push_back(Item{*it, child_world});
    }
  }
}

// Read a UsdGeomCamera attribute (float, with double fallback).
float ReadCamFloatCore(const lightusd::UsdPrim &prim, const char *name,
                       float fallback) {
  if (const lightusd::Value *v = prim.GetPropertyValue(name)) {
    if (const float *f = v->as_float()) return *f;
    if (const double *d = v->as_double()) return float(*d);
  }
  return fallback;
}

// Find a (named) UsdGeomCamera in the core stage and build a CameraFrame plus
// its aperture aspect (horizontal/vertical). An empty query matches the first
// camera. Mirrors CameraFrameFromGeomCamera but on the core stage with
// bit-exact world transforms.
// One prim of FindCoreCameraFrameRecursive: true if it is the queried camera
// (frame filled in); *world receives its world transform for the children.
static bool FindCoreCameraFrameNode(const lightusd::UsdPrim &prim,
                                    const matrix4d &parent_world,
                                    const std::string &query, double time,
                                    CameraFrame *frame, float *aspect,
                                    matrix4d *world_out) {
  double dmat[16];
  lightusd::tydra::ComputeLocalTransform(prim, dmat, time);
  const matrix4d local = Mat4FromArray(dmat);
  const bool reset = lightusd::tydra::HasResetXformStack(prim);
  const matrix4d world = reset ? local : (local * parent_world);

  if (prim.GetTypeName() == "Camera") {
    const std::string path = prim.GetPath().str();
    const std::string name = prim.GetName();
    const bool match =
        query.empty() || name == query || path == query ||
        (path.size() > query.size() &&
         path.compare(path.size() - query.size(), query.size(), query) == 0 &&
         path[path.size() - query.size() - 1] == '/');
    if (match) {
      const float focal = ReadCamFloatCore(prim, "focalLength", 50.0f);
      const float vap = ReadCamFloatCore(prim, "verticalAperture", 15.2908f);
      const float hap = ReadCamFloatCore(prim, "horizontalAperture", 20.955f);
      float znear = 0.1f, zfar = 1.0e6f;
      if (const lightusd::Value *v = prim.GetPropertyValue("clippingRange")) {
        if (const float *f = v->as_float2()) { znear = f[0]; zfar = f[1]; }
      }
      std::string proj = "perspective";
      if (const lightusd::Value *v = prim.GetPropertyValue("projection")) {
        if (auto t = v->as_token()) proj = *t;
      }
      frame->origin = Vec3{float(world.m[3][0]), float(world.m[3][1]),
                           float(world.m[3][2])};
      frame->right = Normalize(TransformVector(world, Vec3{1.0f, 0.0f, 0.0f}));
      frame->up = Normalize(TransformVector(world, Vec3{0.0f, 1.0f, 0.0f}));
      frame->forward = Normalize(TransformVector(world, Vec3{0.0f, 0.0f, -1.0f}));
      frame->yfov = 2.0f * std::atan(0.5f * vap / std::max(1.0e-6f, focal));
      frame->xmag = hap * 0.1f;  // USD aperture units are tenths of a scene unit.
      frame->ymag = vap * 0.1f;
      frame->shift_x = 2.0f * ReadCamFloatCore(prim,"horizontalApertureOffset",0.0f) / std::max(1.0e-6f,hap);
      frame->shift_y = 2.0f * ReadCamFloatCore(prim,"verticalApertureOffset",0.0f) / std::max(1.0e-6f,vap);
      frame->znear = std::max(1.0e-5f, znear);
      frame->zfar = std::max(frame->znear, zfar);
      frame->ortho = (proj == "orthographic");
      frame->shutter_open = ReadCamFloatCore(prim, "shutter:open", 0.0f);
      frame->shutter_close = ReadCamFloatCore(prim, "shutter:close", 0.0f);
      if (aspect) *aspect = hap / std::max(1.0e-6f, vap);
      return true;
    }
  }
  *world_out = world;
  return false;
}

// First matching camera in pre-order (explicit stack: nesting comes from the
// file).
bool FindCoreCameraFrameRecursive(const lightusd::Stage &stage,
                                  const lightusd::UsdPrim &prim,
                                  const matrix4d &parent_world,
                                  const std::string &query, double time,
                                  CameraFrame *frame, float *aspect) {
  (void)stage;
  std::vector<std::pair<lightusd::UsdPrim, matrix4d>> stack;
  stack.emplace_back(prim, parent_world);
  while (!stack.empty()) {
    const std::pair<lightusd::UsdPrim, matrix4d> item = std::move(stack.back());
    stack.pop_back();
    matrix4d world;
    if (FindCoreCameraFrameNode(item.first, item.second, query, time, frame,
                                aspect, &world))
      return true;
    const auto children = item.first.GetChildren();
    for (auto it = children.rbegin(); it != children.rend(); ++it)
      stack.emplace_back(*it, world);
  }
  return false;
}

bool FindCoreCameraFrame(const lightusd::Stage &stage,
                         const std::string &query, double time,
                         CameraFrame *frame, float *aspect) {
  for (const lightusd::UsdPrim &root : stage.GetRootPrims()) {
    if (FindCoreCameraFrameRecursive(stage, root, matrix4d::identity(), query,
                                     time, frame, aspect)) {
      return true;
    }
  }
  return false;
}

// OpenUSD usdrecord-style auto framing: replicates
// UsdAppUtilsFrameRecorder's default-GfCamera framing (focal 50mm, aperture
// 20.955 x 15.2908 -> horizontal FOV ~23.66 deg, aspect ~1.37). Positions a
// perspective camera on the depth axis so the bbox fits the horizontal FOV,
// front-on for Y-up and rotated for Z-up. Writes the aperture-derived image
// height (width / aspect) to `out_height`.
CameraFrame MakeUsdRecordCamera(const Bounds &bounds, lusdr::Axis up_axis,
                                int width, int *out_height) {
  constexpr float kPi = 3.14159265358979323846f;
  const float focal = 50.0f, hap = 20.955f, vap = 15.2908f;
  const float aspect = hap / vap;  // ~1.370
  const float half_hfov = std::atan(0.5f * hap / focal);
  if (out_height) {
    // FrameRecorder truncates: size_t(float(width) / aspectRatio).
    *out_height = std::max(1, int(float(width) / aspect));
  }

  Vec3 center{0.0f, 0.0f, 0.0f};
  Vec3 dim{2.0f, 2.0f, 2.0f};
  if (bounds.valid) {
    center = Mul(Add(bounds.lo, bounds.hi), 0.5f);
    dim = Sub(bounds.hi, bounds.lo);
  }

  CameraFrame frame;
  frame.yfov = 2.0f * std::atan(0.5f * vap / focal);
  frame.ortho = false;

  // Plane corner (half-extents in the focal plane) and the depth half-extent.
  float plane_x, plane_y, depth;
  Vec3 pos_dir, up_vec, fwd;
  if (up_axis == lusdr::Axis::Z) {
    plane_x = dim.x * 0.5f; plane_y = dim.z * 0.5f; depth = dim.y * 0.5f;
    pos_dir = Vec3{0.0f, -1.0f, 0.0f};  // back up along -Y
    fwd = Vec3{0.0f, 1.0f, 0.0f};
    up_vec = Vec3{0.0f, 0.0f, 1.0f};
  } else if (up_axis == lusdr::Axis::X) {
    plane_x = dim.y * 0.5f; plane_y = dim.z * 0.5f; depth = dim.x * 0.5f;
    pos_dir = Vec3{-1.0f, 0.0f, 0.0f};
    fwd = Vec3{1.0f, 0.0f, 0.0f};
    up_vec = Vec3{0.0f, 0.0f, 1.0f};
  } else {  // Y-up
    plane_x = dim.x * 0.5f; plane_y = dim.y * 0.5f; depth = dim.z * 0.5f;
    pos_dir = Vec3{0.0f, 0.0f, 1.0f};  // back up along +Z (look down -Z)
    fwd = Vec3{0.0f, 0.0f, -1.0f};
    up_vec = Vec3{0.0f, 1.0f, 0.0f};
  }

  // FLAT scene (a single quad, a ground plane, a card): one extent is ~zero. The
  // fixed axis-aligned view above then looks ALONG the plane -- exactly edge-on --
  // so the render comes out empty. The common case is a Z-up quad lying in the XY
  // plane, framed from -Y. Look down the degenerate axis instead so the scene is
  // seen face-on; the two remaining extents become the focal-plane half-extents.
  const float ext[3] = {dim.x, dim.y, dim.z};
  const float max_ext = std::max(ext[0], std::max(ext[1], ext[2]));
  int flat = -1;
  if (max_ext > 0.0f) {
    for (int i = 0; i < 3; i++) {
      if (ext[i] <= 1.0e-4f * max_ext) {
        flat = i;
        break;
      }
    }
  }
  // The axis the default view above already looks down.
  const int view_axis = (up_axis == lusdr::Axis::Z)   ? 1
                        : (up_axis == lusdr::Axis::X) ? 0
                                                         : 2;
  if (flat >= 0 && flat != view_axis) {
    auto unit = [](int a) {
      return Vec3{a == 0 ? 1.0f : 0.0f, a == 1 ? 1.0f : 0.0f,
                  a == 2 ? 1.0f : 0.0f};
    };
    const int up_idx = (up_axis == lusdr::Axis::Z)   ? 2
                       : (up_axis == lusdr::Axis::X) ? 0
                                                        : 1;
    pos_dir = unit(flat);          // stand off on the + side of the plane...
    fwd = Mul(unit(flat), -1.0f);  // ...and look back down at it
    // The scene's up axis lies IN the plane, unless it IS the flat axis (a card
    // standing edge-up); then any in-plane axis serves as the roll reference.
    up_vec = (up_idx == flat) ? unit((flat + 1) % 3) : unit(up_idx);

    plane_x = ext[(flat + 1) % 3] * 0.5f;
    plane_y = ext[(flat + 2) % 3] * 0.5f;
    depth = ext[flat] * 0.5f;
  }

  const float plane_radius =
      std::sqrt(plane_x * plane_x + plane_y * plane_y);
  float distance = plane_radius / std::max(1.0e-6f, std::tan(half_hfov)) + depth;
  (void)kPi;
  // GfCamera's default clipping range is [1, 1e6]; FrameRecorder backs small
  // scenes off by the near distance so they are not clipped.
  constexpr float kGfNear = 1.0f, kGfFar = 1.0e6f;
  if (distance < kGfNear) distance += kGfNear;

  frame.origin = Add(center, Mul(pos_dir, distance));
  frame.forward = Normalize(fwd);
  frame.right = Normalize(Cross(frame.forward, up_vec));
  if (Length(frame.right) < 1.0e-6f) frame.right = Vec3{1.0f, 0.0f, 0.0f};
  frame.up = Normalize(Cross(frame.right, frame.forward));
  // Same clipping range as usdrecord, so near-plane clipping and the window
  // depth AOV agree with Storm.
  frame.znear = kGfNear;
  frame.zfar = kGfFar;
  return frame;
}

// Persistent render context: the loaded core stage, extracted geometry, and the
// built BVH are kept alive so the camera/render parameters can be changed and
// the scene re-rendered repeatedly without re-parsing or rebuilding the BVH
// (memory-persistent rendering, e.g. animation with a moving camera).

// Resolve the camera (named / autoframe / auto-fit) into ctx.camera and the
// image height into ctx.height, from the current ctx.opt + ctx.bounds.
void SetOrthographic(CameraFrame &c, float height, float aspect) {
  c.ortho = true;
  c.ymag = height;
  c.xmag = height * std::max(aspect, 1.0e-6f);
}

void LookAtCamera(CameraFrame &c, const Vec3 &eye, const Vec3 &target, const Vec3 &up,
                  float fov_deg) {
  c.origin = eye;
  c.forward = Normalize(Sub(target, eye));
  c.right = Normalize(Cross(c.forward, up));
  if (Length(c.right) < 1.0e-6f) c.right = Vec3{1.0f, 0.0f, 0.0f};
  c.up = Normalize(Cross(c.right, c.forward));
  c.yfov = fov_deg * 3.14159265358979323846f / 180.0f;
  c.ortho = false;
  c.shift_x = c.shift_y = 0.0f;
  const float dist = Length(Sub(target, eye));
  c.znear = std::max(1.0e-4f, dist * 1.0e-4f);
  c.zfar = std::max(1000.0f, dist * 100.0f);
}

void ResolveCameraCore(RenderContext &ctx) {
  const Options &opt = ctx.opt;
  int height = opt.height;
  if (opt.look_at) {
    if (height <= 0) height = std::max(1, int(std::lround(double(ctx.width) * 9.0 / 16.0)));
    float fov = opt.look_fov_deg;
    if (!(fov > 0.0f)) {
      Options auto_opt = opt;
      auto_opt.camera.clear();
      auto_opt.width = ctx.width;
      fov = float(double(MakeCameraFrame(auto_opt, ctx.bounds, height, ctx.up_axis).yfov) *
                  180.0 / 3.14159265358979323846);
    }
    LookAtCamera(ctx.camera, opt.look_eye, opt.look_target, opt.look_up, fov);
    if (opt.look_ortho_height > 0.0f)
      SetOrthographic(ctx.camera, opt.look_ortho_height,
                      float(ctx.width) / float(std::max(height, 1)));
    ctx.camera.shift_x = opt.look_shift_x;
    ctx.camera.shift_y = opt.look_shift_y;
    ctx.height = height;
    return;
  }
  if (!opt.camera.empty()) {
    float cam_aspect = 16.0f / 9.0f;
    if (FindCoreCameraFrame(ctx.stage, opt.camera, ctx.frame_time, &ctx.camera,
                            &cam_aspect)) {
      if (height <= 0) {
        {
          double dh = double(ctx.width) / double(cam_aspect);
          if (!std::isfinite(dh)) dh = 540.0;
          // usdrecord truncates width/aspect; elsewhere round to nearest.
          dh = std::min(32768.0, dh);
          height = std::max(1, int(opt.usdrecord_look ? std::floor(float(dh)) : std::lround(dh)));
        }
      }
    } else {
      std::cerr << "WARN: camera not found: " << opt.camera
                << ". Using auto-fit.\n";
      if (height <= 0) height = 540;
      Options auto_opt = opt;
      auto_opt.camera.clear();
      auto_opt.width = ctx.width;
      ctx.camera = MakeCameraFrame(auto_opt, ctx.bounds,
                                   height, ctx.up_axis);
    }
  } else if (opt.autoframe) {
    // usdrecord: with no --camera and no RenderSettings camera, use the
    // pipeline primary camera (UsdUtilsGetPrimaryCameraName = "main_cam",
    // matched by prim name) before framing the stage.
    float cam_aspect = 0.0f;
    if (FindCoreCameraFrame(ctx.stage, "main_cam", ctx.frame_time, &ctx.camera,
                            &cam_aspect) && cam_aspect > 0.0f) {
      if (height <= 0) {
        const double dh = std::min(32768.0, double(ctx.width) / double(cam_aspect));
        height = std::max(1, int(std::floor(float(dh))));
      }
    } else {
      ctx.camera = MakeUsdRecordCamera(
          ComputeUsdRecordFrameBounds(ctx.stage, ctx.frame_time, opt.purpose_mask, ctx.bounds,
                                  opt.usdrecord_look),
          ctx.up_axis, ctx.width, &height);
    }
  } else {
    if (height <= 0) height = 540;
    Options auto_opt = opt;
    auto_opt.camera.clear();
    auto_opt.width = ctx.width;
    ctx.camera = MakeCameraFrame(auto_opt, ctx.bounds,
                                 height, ctx.up_axis);
  }
  ctx.height = height;
}

void ResolveBackPlateCore(RenderContext &ctx) {
  ctx.backplates.clear();
  if (ctx.opt.camera.empty()) return;
  lightusd::UsdPrim camera = ctx.stage.GetPrimAtPath(ctx.opt.camera);
  if (!camera.IsValid()) {
    std::vector<lightusd::UsdPrim> stack = ctx.stage.GetRootPrims();
    while (!stack.empty()) {
      const lightusd::UsdPrim prim = stack.back();
      stack.pop_back();
      if (prim.GetTypeName() == "Camera" && prim.GetName() == ctx.opt.camera) {
        camera = prim;
        break;
      }
      for (const lightusd::UsdPrim &child : prim.GetChildren())
        stack.push_back(child);
    }
  }
  if (!camera.IsValid()) return;
  constexpr const char *prefix = "BackPlateAPI:";
  for (const std::string &schema : camera.GetMeta().apiSchemas()) {
    if (schema.rfind(prefix, 0) != 0) continue;
    lightusd::BackPlateData data;
    if (!lightusd::GetBackPlateData(
            ctx.stage, camera, schema.substr(std::strlen(prefix)), &data,
            ctx.frame_time) || data.image.empty() ||
        data.plate_visibility == "invisible") continue;
    auto anchored = [&](const std::string &path) {
      if (path.empty() || path[0] == '/') return path;
      const std::string base = DirName(ctx.opt.input);
      return base.empty() ? path : base + "/" + path;
    };
    BackPlateImage plate;
    if (!LoadBackPlateImage(anchored(data.image), anchored(data.alpha_image),
                            anchored(data.depth_image), &plate)) continue;
    plate.scale_x = data.scale_tweak[0];
    plate.scale_y = data.scale_tweak[1];
    plate.rotate_degrees = data.rotate_xyz_tweak[2];
    plate.translate_x = data.translate_tweak[0];
    plate.translate_y = data.translate_tweak[1];
    plate.gain = {data.luma_gain[0], data.luma_gain[1], data.luma_gain[2]};
    plate.lift = {data.luma_lift[0], data.luma_lift[1], data.luma_lift[2]};
    plate.gamma = {data.luma_gamma[0], data.luma_gamma[1], data.luma_gamma[2]};
    plate.depth_min_offset = data.depth_min_offset;
    plate.depth_normalizing_factor = data.depth_normalizing_factor;
    plate.depth_camera_space_offset = data.depth_camera_space_offset;
    ctx.backplates.push_back(std::move(plate));
  }
}

// Prototype BLAS to build: the holder prim's path + the inherited purpose
// context it was instanced under (part of the dedup key, so instances under a
// guide ancestor get a separate, purpose-culled BLAS).

// A curve prim (BasisCurves / HermiteCurves / NurbsCurves) to ray-trace as hair strands
// in the core path. `world` is the world transform; the linear-strand geometry is
// built into the RenderContext's DirectScene (shared by the flat and TLAS render
// paths) — see BuildCoreCurves.

bool IsCurvePrimCore(const lightusd::UsdPrim &prim) {
  const std::string &t = prim.GetTypeName();
  return t == "BasisCurves" || t == "HermiteCurves" || t == "NurbsCurves";
}

struct CurvePointViewCore {
  lightusd::tydra::ValueArrayRead<float> view;
  // Value clips are materialized here because their temporary Value/ArrayScratch
  // cannot outlive the resolver call. Authored lazy arrays remain borrowed.
  std::vector<float> clipped;
};

bool ReadCurvePointViewCore(
    const lightusd::UsdPrim &prim, double time,
    const lightusd::ValueClipStageLoader &clip_loader,
    CurvePointViewCore *out) {
  if (!out) return false;
  *out = CurvePointViewCore{};
  if (ReadFloatArrayViewLazy(prim, "points", time, &out->view) &&
      !out->view.empty()) {
    return out->view.size() >= 3;
  }
  if (clip_loader) {
    for (lightusd::UsdPrim owner = prim; owner.IsValid();
         owner = owner.GetParent()) {
      const lightusd::PrimSpec *spec = owner.GetPrimSpec();
      if (!spec || !spec->meta().clips().is_dictionary()) continue;
      std::vector<lightusd::ValueClipSet> sets;
      if (!lightusd::ParseValueClipSets(owner, &sets, nullptr)) break;
      for (auto &set : sets) set.prim_path = prim.GetPath().str();
      lightusd::Value clipped;
      if (!lightusd::ResolveValueClipFromSets(
              sets, prim, "points", time, clip_loader, &clipped)) {
        break;
      }
      lightusd::ArrayScratch<float> scratch;
      lightusd::ArrayView<float> view;
      if (!lightusd::GetFloatArrayView(clipped, &scratch, &view)) break;
      out->clipped.assign(view.begin(), view.end());
      out->view.view.data = out->clipped.data();
      out->view.view.size = out->clipped.size();
      return out->view.size() >= 3;
    }
  }
  return false;
}

// Read a curve prim's `points` into a point3f vector for legacy callers that
// need an owning representation. The main chunked path consumes the view above
// directly and avoids this conversion copy.
std::vector<lusdr::value::point3f> ReadCurvePointsCore(
    const lightusd::UsdPrim &prim, double time,
    const lightusd::ValueClipStageLoader &clip_loader) {
  CurvePointViewCore source;
  if (!ReadCurvePointViewCore(prim, time, clip_loader, &source)) return {};
  const float *pf = source.view.begin();
  const size_t pn = source.view.size();
  std::vector<lusdr::value::point3f> pts(pn / 3);
  for (size_t i = 0; i < pts.size(); ++i)
    pts[i] = {pf[3 * i + 0], pf[3 * i + 1], pf[3 * i + 2]};
  return pts;
}

// Build the collected curve jobs into the RenderContext's DirectScene as LightRT
// hair-strand scenes (round by default; flat/ribbon when the prim authors
// `normals`), reusing AppendLinearCurveStrands + the same intersectors the
// legacy direct path uses. Curve hits/occlusion are then traced by RenderImage's
// existing DirectScene path regardless of use_tlas. Returns false only on a
// LightRT build failure.
static size_t RibbonPointIndex(const std::string &basis,
                               const std::string &wrap, size_t n, size_t i);
static size_t RibbonSpanCount(const std::string &type, const std::string &basis,
                              const std::string &wrap, size_t n);

// Refine cubic BasisCurves (bspline / catmullRom / bezier) into polylines with
// `cubic_samples` segments per span, and close periodic linear ones. Widths
// follow the control points (vertex) or the span ends (varying). Returns false
// when the control
// points already are the polyline, or for unsupported curves.
struct BasisCurvePlan {
  std::string type, wrap, basis;
  bool vertex_w{false};  // widths follow the control points, else the span ends
};
static bool ReadBasisCurvePlan(const lightusd::UsdPrim &prim, size_t npts,
                               const std::vector<int> &counts,
                               std::vector<float> *widths, BasisCurvePlan *plan);
static bool RefineBasisCurvesCore(const lightusd::UsdPrim &prim, const float *pts,
                                  size_t npts, const std::vector<int> &counts,
                                  std::vector<float> widths, unsigned cubic_samples,
                                  std::vector<float> *out_pts,
                                  std::vector<int> *out_counts,
                                  std::vector<float> *out_widths) {
  BasisCurvePlan plan;
  if (!ReadBasisCurvePlan(prim, npts, counts, &widths, &plan)) return false;
  const std::string &type = plan.type, &wrap = plan.wrap, &basis = plan.basis;
  const bool vertex_w = plan.vertex_w, periodic = wrap == "periodic";
  const int lrt_basis = basis == "bspline"      ? LRT_CUBIC_BSPLINE
                  : basis == "catmullRom" ? LRT_CUBIC_CATMULL_ROM
                                          : LRT_CUBIC_BEZIER;
  const int samples = type == "linear" ? 1 : int(std::max(1u, cubic_samples));
  const size_t step = type == "linear" || basis != "bezier" ? 1 : 3;
  size_t cursor = 0;
  size_t varying_cursor = 0;
  for (int c : counts) {
    const size_t n = size_t(std::max(0, c));
    size_t spans = RibbonSpanCount(type, basis, wrap, n);
    // Tolerate trailing points of an open bezier.
    if (type == "cubic" && wrap != "periodic" && basis == "bezier") spans = n >= 1 ? (n - 1) / 3 : 0;
    // An open curve has one more varying value than spans, a closed one wraps.
    // (Two points of a "periodic" linear curve make an open segment.)
    const bool closed = periodic && !(type == "linear" && n < 3);
    const size_t nvarying = type == "linear" ? n : closed ? spans : spans + 1;
    if (cursor + n > npts || spans == 0) {
      // Skipped curve: keep the varying-width cursor in step for the rest.
      cursor += n;
      varying_cursor += nvarying;
      out_counts->push_back(0);  // per-curve data stays aligned
      continue;
    }
    int emitted = 0;
    for (size_t s = 0; s < spans; ++s) {
      size_t idx[4];
      for (size_t j = 0; j < 4; ++j)
        idx[j] = type == "linear" ? (s + (j >> 1)) % n
                                  : RibbonPointIndex(basis, wrap, n, s * step + j);
      for (int k = (s == 0 ? 0 : 1); k <= samples; ++k) {
        const float t = float(k) / float(samples), it = 1 - t;
        float w[4];
        if (type == "linear") {
          w[0] = it; w[1] = 0; w[2] = t; w[3] = 0;
        } else {
          lrt_cubic_weights(lrt_basis, t, w);
        }
        float p[3] = {0, 0, 0}, wd = 0;
        for (int j = 0; j < 4; ++j)
          for (int a = 0; a < 3; ++a)
            p[a] += w[j] * pts[(cursor + idx[j]) * 3 + size_t(a)];
        const size_t v1 = closed ? (s + 1) % nvarying : s + 1;
        if (vertex_w) {
          for (int j = 0; j < 4; ++j) wd += w[j] * widths[cursor + idx[j]];
        } else if (widths.size() > varying_cursor + std::max(s, v1)) {
          wd = widths[varying_cursor + s] * it + widths[varying_cursor + v1] * t;
        } else {
          wd = widths.empty() ? 0.02f : widths[0];
        }
        out_pts->insert(out_pts->end(), {p[0], p[1], p[2]});
        out_widths->push_back(wd);
        ++emitted;
      }
    }
    out_counts->push_back(emitted);
    cursor += n;
    varying_cursor += nvarying;
  }
  return !out_pts->empty();
}

static bool ReadBasisCurvePlan(const lightusd::UsdPrim &prim, size_t npts,
                               const std::vector<int> &counts,
                               std::vector<float> *widths, BasisCurvePlan *plan) {
  if (prim.GetTypeName() != "BasisCurves") return false;
  auto token = [&](const char *name, const char *fallback) {
    const lightusd::Value *v = prim.GetPropertyValue(name);
    const auto t = v ? v->as_token() : nullptr;
    return t ? std::string(*t) : std::string(fallback);
  };
  const std::string type = token("type", "cubic");
  const std::string wrap = token("wrap", "nonperiodic");
  const std::string basis = type == "linear" ? "bezier" : token("basis", "bezier");
  if (type != "linear" && type != "cubic") return false;
  if (wrap != "nonperiodic" && wrap != "periodic" && wrap != "pinned") return false;
  if (basis != "bspline" && basis != "catmullRom" && basis != "bezier") return false;
  const bool periodic = wrap == "periodic";
  if (type == "linear" && !periodic) return false;
  bool authored_varying = false;
  if (const auto *spec = prim.GetPrimSpec())
    if (const auto *meta = spec->property_meta("widths"))
      authored_varying = meta->interpolation == "varying";
  bool vertex_w = widths->size() == npts && !authored_varying;
  if (type == "cubic" && wrap == "pinned" && basis != "bezier" && !vertex_w) {
    std::vector<uint32_t> map;
    if (lightusd::tydra::BuildPinnedVaryingMap(counts.data(), counts.size(),
                                               basis == "bspline", widths->size(), &map))
      *widths = lightusd::tydra::GatherTuples(widths->data(), 1, map);
  }
  plan->type = type;
  plan->wrap = wrap;
  plan->basis = basis;
  plan->vertex_w = vertex_w;
  return true;
}

// Round cubic BasisCurves as control points for lrt_cubic_curve_scene_build
// (-memProfile compact). Strands and segments are those AppendCurvePolylines
// makes from the same arguments.
struct CubicStrands {
  std::vector<float> points;          // x y z radius, in world space
  std::vector<uint32_t> span_first;
  std::vector<uint8_t> span_flags;
  std::vector<float> span_radii;      // empty: radii follow the points
  std::vector<uint32_t> strand_span;  // first span of each strand, then the end
  int basis{0};
};
static bool ExtractCubicStrands(const lightusd::UsdPrim &prim, const float *pts,
                                size_t npts, const std::vector<int> &counts,
                                std::vector<float> widths, const matrix4d &world,
                                CubicStrands *out) {
  *out = CubicStrands();
  if (prim.GetTypeName() != "BasisCurves") return false;
  if (widths.size() == 1) widths.assign(npts, float(widths[0]));  // a copy: assign() may free widths[0] first
  BasisCurvePlan plan;
  if (!ReadBasisCurvePlan(prim, npts, counts, &widths, &plan) || plan.type != "cubic")
    return false;
  const bool closed = plan.wrap == "periodic";
  out->basis = plan.basis == "bspline"      ? LRT_CUBIC_BSPLINE
               : plan.basis == "catmullRom" ? LRT_CUBIC_CATMULL_ROM
                                            : LRT_CUBIC_BEZIER;
  const size_t step = plan.basis == "bezier" ? 3 : 1;
  const float half = 0.5f * ApproxScale(world);
  const bool vary = !plan.vertex_w && widths.size() > 1;
  const float constant = widths.empty() ? 0.02f : widths[0];
  size_t cursor = 0, varying_cursor = 0;
  for (int c : counts) {
    const size_t n = size_t(std::max(0, c));
    size_t spans = RibbonSpanCount(plan.type, plan.basis, plan.wrap, n);
    if (!closed && plan.basis == "bezier") spans = n >= 1 ? (n - 1) / 3 : 0;
    const size_t nvarying = closed ? spans : spans + 1;
    if (cursor + n <= npts && spans != 0) {
      const uint32_t first = uint32_t(out->points.size() / 4);
      out->strand_span.push_back(uint32_t(out->span_first.size()));
      for (size_t i = 0; i < spans * step + 4 - step; ++i) {
        const size_t k = cursor + RibbonPointIndex(plan.basis, plan.wrap, n, i);
        const Vec3 p = TransformPoint(
            world, Vec3{pts[k * 3], pts[k * 3 + 1], pts[k * 3 + 2]});
        out->points.insert(out->points.end(),
                           {p.x, p.y, p.z, half * (plan.vertex_w ? widths[k] : constant)});
      }
      for (size_t s = 0; s < spans; ++s) {
        out->span_first.push_back(first + uint32_t(s * step));
        out->span_flags.push_back(uint8_t((s == 0 ? LRT_CUBIC_START : 0) |
                                          (s + 1 == spans ? LRT_CUBIC_END : 0)));
        if (vary) {
          const size_t v1 = closed ? (s + 1) % nvarying : s + 1;
          const bool have = widths.size() > varying_cursor + std::max(s, v1);
          out->span_radii.push_back(half * (have ? widths[varying_cursor + s] : constant));
          out->span_radii.push_back(half * (have ? widths[varying_cursor + v1] : constant));
        }
      }
    }
    cursor += n;
    varying_cursor += nvarying;
  }
  out->strand_span.push_back(uint32_t(out->span_first.size()));
  return !out->span_first.empty();
}

// The spans of strands [s0, s1) as one LightRT scene.
static lrt_tri_scene *BuildCubicScene(const CubicStrands &c, size_t s0, size_t s1,
                                      unsigned segments,
                                      const lrt_tri_build_options &opts,
                                      lrt_result *err) {
  const size_t a = c.strand_span[s0], b = c.strand_span[s1];
  const uint32_t p0 = c.span_first[a];
  std::vector<uint32_t> first(c.span_first.begin() + a, c.span_first.begin() + b);
  for (uint32_t &f : first) f -= p0;
  lrt_cubic_curves d;
  std::memset(&d, 0, sizeof(d));
  d.points = c.points.data() + size_t(p0) * 4;
  d.npoints = size_t(first.back()) + 4;
  d.span_first = first.data();
  d.span_flags = c.span_flags.data() + a;
  d.span_radii = c.span_radii.empty() ? nullptr : c.span_radii.data() + a * 2;
  d.nspans = b - a;
  d.basis = c.basis;
  d.segments = segments;
  d.min_radius = 1.0e-5f;
  return lrt_cubic_curve_scene_build(&d, &opts, err);
}

// Strands of a curve prim without usable tangents: refined BasisCurves, else the
// control polygon. counts becomes the points per emitted polyline. With a null
// curve_points (or curve_radii) that array is not stored, and *first is unset:
// for callers that need only the strands' counts and bounds.
static void AppendCurvePolylines(const lightusd::UsdPrim &prim, const float *pts,
                                 size_t npts, std::vector<int> *counts,
                                 std::vector<float> widths, unsigned cubic_samples,
                                 const matrix4d &world,
                                 std::vector<float> *curve_points,
                                 std::vector<float> *curve_radii,
                                 std::vector<uint32_t> *first,
                                 std::vector<uint32_t> *count,
                                 Bounds *bounds) {
  if (widths.size() == 1) widths.assign(npts, float(widths[0]));  // a copy: assign() may free widths[0] first
  std::vector<float> refined_points, refined_widths;
  std::vector<int> refined_counts;
  if (RefineBasisCurvesCore(prim, pts, npts, *counts, widths, cubic_samples,
                            &refined_points, &refined_counts, &refined_widths)) {
    pts = refined_points.data();
    npts = refined_points.size() / 3;
    *counts = std::move(refined_counts);
    widths = std::move(refined_widths);
  }
  AppendLinearCurveStrands(pts, npts, *counts, widths, world, curve_points,
                           curve_radii, first, count, bounds);
}

// One cubic Bezier span of a BasisCurves prim, in world space.
struct CurveSpan {
  float p[4][3];  // cubic Bezier control points (linear: p1/p2 on the chord)
  float n0[3], n1[3];
  float w0, w1;  // width at span endpoints (pre-world scale)
  bool has_normals;
  size_t curve{0};      // authored curve index (displayColor uniform)
  size_t first_point{0};  // first source point of the curve (vertex colors)
};

// Uniform cubic basis weights at t (bspline / catmullRom / bezier), matching
// EvalCubicBasisWeights in render-converter-curves.cc.
static void RibbonBasisWeights(const std::string &basis, float t, float w[4]) {
  const float t2 = t * t, t3 = t2 * t;
  if (basis == "bspline") {
    w[0] = (1 - 3 * t + 3 * t2 - t3) / 6;
    w[1] = (3 * t3 - 6 * t2 + 4) / 6;
    w[2] = (-3 * t3 + 3 * t2 + 3 * t + 1) / 6;
    w[3] = t3 / 6;
  } else if (basis == "catmullRom") {
    w[0] = 0.5f * (-t3 + 2 * t2 - t);
    w[1] = 0.5f * (3 * t3 - 5 * t2 + 2);
    w[2] = 0.5f * (-3 * t3 + 4 * t2 + t);
    w[3] = 0.5f * (t3 - t2);
  } else {  // bezier
    const float s = 1 - t;
    w[0] = s * s * s;
    w[1] = 3 * t * s * s;
    w[2] = 3 * t2 * s;
    w[3] = t3;
  }
}

// Map a span's local control-point index to the source point index of a curve
// with n points, for periodic (wrap) and pinned (duplicated ends) curves.
static size_t RibbonPointIndex(const std::string &basis,
                               const std::string &wrap, size_t n, size_t i) {
  if (wrap == "periodic") return n ? i % n : 0;
  if (wrap == "pinned" && basis != "bezier") {
    const size_t dup = basis == "bspline" ? 2u : 1u;
    if (i < dup) return 0;
    if (i >= n + dup) return n ? n - 1 : 0;
    return i - dup;
  }
  return i;
}

// Number of spans of one curve (0 = skip it), matching the tessellation plans
// of the Tydra curve converter.
static size_t RibbonSpanCount(const std::string &type, const std::string &basis,
                              const std::string &wrap, size_t n) {
  if (type == "linear") {
    if (wrap == "periodic" && n >= 3) return n;
    return n >= 2 ? n - 1 : 0;
  }
  const bool bezier = basis == "bezier";
  if (wrap == "periodic")
    return n >= 3 && (!bezier || n % 3 == 0) ? (bezier ? n / 3 : n) : 0;
  if (wrap == "pinned" && !bezier) {
    const size_t dup = basis == "bspline" ? 2u : 1u;
    return n >= 2 ? (n + 2 * dup) - 3 : 0;
  }
  if (n < 4 || (bezier && (n - 4) % 3 != 0)) return 0;
  return bezier ? (n - 4) / 3 + 1 : n - 3;
}

// Per-curve varying element count (the number of span endpoints, except for
// linear/periodic curves where it is the point/span count), matching the
// Tydra converter's varying_total.
static size_t RibbonVaryingCount(const std::string &type,
                                 const std::string & /*basis*/,
                                 const std::string &wrap, size_t n,
                                 size_t spans) {
  if (type == "linear") return n;
  if (wrap == "periodic") return spans;
  if (wrap == "pinned" && n < 2) return n;
  return spans + 1;
}

// Append the spans of one BasisCurves prim in world space. Returns false when
// the prim is not an eligible cubic/linear BasisCurves (the caller keeps the
// legacy path).
static bool ExtractBasisCurveSpans(
    const lightusd::UsdPrim &prim, const matrix4d &world, double time,
    const lightusd::tydra::ValueArrayRead<float> &points,
    const std::vector<int> &counts, std::vector<CurveSpan> *out) {
  if (!out || prim.GetTypeName() != "BasisCurves") return false;
  auto token = [&](const char *name, const char *fallback) {
    const lightusd::Value *v = prim.GetPropertyValue(name);
    const auto t = v ? v->as_token() : nullptr;
    return t ? std::string(*t) : std::string(fallback);
  };
  const std::string type = token("type", "cubic");
  if (type != "linear" && type != "cubic") return false;
  std::string basis = type == "linear" ? "bezier" : token("basis", "bezier");
  if (basis != "bezier" && basis != "bspline" && basis != "catmullRom") {
    std::cerr << "WARN: BasisCurves '" << prim.GetPath().str()
              << "': unsupported basis, treating as bezier.\n";
    basis = "bezier";
  }
  const std::string wrap = token("wrap", "nonperiodic");
  const size_t npts = points.size() / 3;

  // Widths (classified by element count; authored interpolation overrides).
  std::vector<float> widths = ReadFloatArrayLazy(prim, "widths", time);
  std::string width_meta;
  if (const auto *spec = prim.GetPrimSpec())
    if (const auto *meta = spec->property_meta("widths"))
      if (!meta->interpolation.empty()) width_meta = meta->interpolation;

  // Normals, authored as `normals` or `primvars:normals`.
  std::string normal_name;
  for (const char *cand : {"normals", "primvars:normals"}) {
    if (prim.GetPropertyValue(cand)) {
      normal_name = cand;
      break;
    }
  }
  std::vector<float> normals =
      normal_name.empty() ? std::vector<float>()
                          : ReadFloatArrayLazy(prim, normal_name.c_str(), time);
  const bool have_normals = normals.size() >= 3 && normals.size() % 3 == 0;
  std::string normal_meta;
  if (have_normals)
    if (const auto *spec = prim.GetPrimSpec())
      if (const auto *meta = spec->property_meta(normal_name))
        if (!meta->interpolation.empty()) normal_meta = meta->interpolation;

  matrix4d inv_world;
  const bool invertible = lusdr::inverse(world, inv_world, 1.0e-12);

  const size_t ncurves = counts.size();
  size_t total_points = 0, varying_total = 0;
  for (int c : counts) {
    const size_t n = size_t(std::max(0, c));
    const size_t spans = RibbonSpanCount(type, basis, wrap, n);
    total_points += n;
    varying_total += RibbonVaryingCount(type, basis, wrap, n, spans);
  }
  // Classify a primvar by element count (metadata wins when authored).
  auto interp_of = [&](size_t elements, const std::string &meta) {
    if (elements == 0) return std::string();
    if (!meta.empty()) return meta;
    if (elements == 1) return std::string("constant");
    if (elements == ncurves) return std::string("uniform");
    if (elements == total_points) return std::string("vertex");
    if (elements == varying_total) return std::string("varying");
    return std::string();
  };
  const std::string w_interp = interp_of(widths.size(), width_meta);
  const std::string n_interp =
      have_normals ? interp_of(normals.size() / 3, normal_meta) : std::string();

  if (type == "cubic" && wrap == "pinned" && basis != "bezier") {
    // One varying value per span end (schema or Storm element counts).
    std::vector<uint32_t> map;
    if (w_interp == "varying" &&
        lightusd::tydra::BuildPinnedVaryingMap(counts.data(), ncurves, basis == "bspline",
                                               widths.size(), &map))
      widths = lightusd::tydra::GatherTuples(widths.data(), 1, map);
    if (n_interp == "varying" &&
        lightusd::tydra::BuildPinnedVaryingMap(counts.data(), ncurves, basis == "bspline",
                                               normals.size() / 3, &map))
      normals = lightusd::tydra::GatherTuples(normals.data(), 3, map);
  }

  size_t cursor = 0, varying_cursor = 0;
  for (size_t ci = 0; ci < ncurves; ++ci) {
    const size_t n = size_t(std::max(0, counts[ci]));
    if (cursor + n > npts) break;
    const size_t spans = RibbonSpanCount(type, basis, wrap, n);
    const bool closed = wrap == "periodic" && !(type == "linear" && n < 3);
    for (size_t sp = 0; sp < spans; ++sp) {
      CurveSpan span;
      span.has_normals = have_normals;
      span.curve = ci;
      span.first_point = cursor;
      size_t idx[4];
      if (type == "linear") {
        const size_t i0 = cursor + sp;
        const size_t i1 = wrap == "periodic" && n >= 3
                              ? cursor + (sp + 1) % n
                              : cursor + sp + 1;
        for (int a = 0; a < 3; ++a) {
          const float q0 = points[i0 * 3 + a], q3 = points[i1 * 3 + a];
          span.p[0][a] = q0;
          span.p[1][a] = (2 * q0 + q3) / 3;
          span.p[2][a] = (q0 + 2 * q3) / 3;
          span.p[3][a] = q3;
        }
        idx[0] = idx[1] = i0 - cursor;
        idx[2] = idx[3] = i1 - cursor;
      } else {
        const size_t step = basis == "bezier" ? 3u : 1u;
        const size_t b = sp * step;
        float q[4][3];
        for (int j = 0; j < 4; ++j) {
          const size_t src = RibbonPointIndex(basis, wrap, n, b + size_t(j));
          idx[j] = src;
          for (int a = 0; a < 3; ++a) q[j][a] = points[(cursor + src) * 3 + a];
        }
        if (basis == "bezier") {
          for (int j = 0; j < 4; ++j)
            for (int a = 0; a < 3; ++a) span.p[j][a] = q[j][a];
        } else if (basis == "bspline") {
          for (int a = 0; a < 3; ++a) {
            span.p[0][a] = (q[0][a] + 4 * q[1][a] + q[2][a]) / 6;
            span.p[1][a] = (2 * q[1][a] + q[2][a]) / 3;
            span.p[2][a] = (q[1][a] + 2 * q[2][a]) / 3;
            span.p[3][a] = (q[1][a] + 4 * q[2][a] + q[3][a]) / 6;
          }
        } else {  // catmullRom
          for (int a = 0; a < 3; ++a) {
            span.p[0][a] = q[1][a];
            span.p[1][a] = q[1][a] + (q[2][a] - q[0][a]) / 6;
            span.p[2][a] = q[2][a] - (q[3][a] - q[1][a]) / 6;
            span.p[3][a] = q[2][a];
          }
        }
      }
      for (int j = 0; j < 4; ++j) {
        const Vec3 wp = TransformPoint(
            world, Vec3{span.p[j][0], span.p[j][1], span.p[j][2]});
        span.p[j][0] = wp.x;
        span.p[j][1] = wp.y;
        span.p[j][2] = wp.z;
      }

      // Endpoint widths: constant/uniform repeat, varying interpolates the
      // span ends, vertex evaluates the basis over the four source widths.
      auto width_at = [&](float t) -> float {
        if (widths.empty()) return 0.02f;
        if (w_interp == "constant") return widths[0];
        if (w_interp == "uniform")
          return widths[std::min(ci, widths.size() - 1)];
        if (w_interp == "varying") {
          const size_t i0 = std::min(varying_cursor + sp, widths.size() - 1);
          const size_t i1 = std::min(varying_cursor + (closed ? (sp + 1) % spans : sp + 1), widths.size() - 1);
          return widths[i0] * (1 - t) + widths[i1] * t;
        }
        float wv[4];
        RibbonBasisWeights(type == "linear" ? "bezier" : basis, t, wv);
        float acc = 0;
        for (int k = 0; k < 4; ++k)
          acc += wv[k] *
                 widths[std::min(cursor + idx[k], widths.empty() ? 0 : npts - 1)];
        return acc;
      };
      span.w0 = width_at(0.0f);
      span.w1 = width_at(1.0f);

      // Endpoint normals, transformed by the inverse transpose (world space).
      for (int end = 0; end < 2; ++end) {
        float *dst = end == 0 ? span.n0 : span.n1;
        dst[0] = dst[1] = dst[2] = 0.0f;
        if (!have_normals) continue;
        const float t = end == 1 ? 1.0f : 0.0f;
        float nw[3] = {0, 0, 1};
        if (n_interp == "constant") {
          for (int a = 0; a < 3; ++a) nw[a] = normals[a];
        } else if (n_interp == "uniform") {
          const size_t i = std::min(ci, normals.size() / 3 - 1);
          for (int a = 0; a < 3; ++a) nw[a] = normals[i * 3 + a];
        } else if (n_interp == "varying") {
          const size_t i0 = std::min(varying_cursor + sp, normals.size() / 3 - 1);
          const size_t i1 =
              std::min(varying_cursor + (closed ? (sp + 1) % spans : sp + 1), normals.size() / 3 - 1);
          for (int a = 0; a < 3; ++a)
            nw[a] = normals[i0 * 3 + a] * (1 - t) + normals[i1 * 3 + a] * t;
        } else if (n_interp == "vertex") {
          float wv[4];
          RibbonBasisWeights(type == "linear" ? "bezier" : basis, t, wv);
          for (int a = 0; a < 3; ++a) {
            float acc = 0;
            for (int k = 0; k < 4; ++k)
              acc += wv[k] * normals[std::min(cursor + idx[k], npts - 1) * 3 + a];
            nw[a] = acc;
          }
        }
        if (invertible) {
          const float x = nw[0], y = nw[1], z = nw[2];
          nw[0] = float(inv_world.m[0][0] * x + inv_world.m[0][1] * y +
                       inv_world.m[0][2] * z);
          nw[1] = float(inv_world.m[1][0] * x + inv_world.m[1][1] * y +
                       inv_world.m[1][2] * z);
          nw[2] = float(inv_world.m[2][0] * x + inv_world.m[2][1] * y +
                       inv_world.m[2][2] * z);
        }
        const float len = std::sqrt(nw[0] * nw[0] + nw[1] * nw[1] +
                                    nw[2] * nw[2]);
        if (len > 1.0e-12f) {
          for (int a = 0; a < 3; ++a) dst[a] = nw[a] / len;
        } else {
          dst[2] = 1.0f;
        }
      }
      out->push_back(span);
    }
    cursor += n;
    varying_cursor += RibbonVaryingCount(type, basis, wrap, n, spans);
  }
  return !out->empty();
}

// The direction of a span at one end. Control points that coincide with the end
// (p2 = p3 in a quadratic piece) give none, so the next one is tried.
// False: the span is a single point.
static bool SpanEndTangent(const CurveSpan &span, int end, float tan[3]) {
  const float *c0 = span.p[0], *c1 = span.p[3];
  auto len2 = [](const float *v) { return v[0] * v[0] + v[1] * v[1] + v[2] * v[2]; };
  const float chord[3] = {c1[0] - c0[0], c1[1] - c0[1], c1[2] - c0[2]};
  for (int k = 1; k < 4; ++k) {
    const float *t0 = end == 0 ? c0 : span.p[3 - k];
    const float *t1 = end == 0 ? span.p[k] : c1;
    for (int a = 0; a < 3; ++a) tan[a] = t1[a] - t0[a];
    if (len2(tan) > 1e-8f * len2(chord)) return true;
  }
  return false;
}

// Split a cubic span into quadratic pieces until the cubic-to-quadratic error
// is under tol*max(r_avg,1e-5) and (oriented) the normal twist is <= 30 deg.
static void SplitSpanToQuadratics(const CurveSpan &span, bool oriented,
                                  float tol, int depth,
                                  std::vector<CurveSpan> *out) {
  if (!out) return;
  const float *p0 = span.p[0], *p1 = span.p[1];
  const float *p2 = span.p[2], *p3 = span.p[3];
  const float third[3] = {p3[0] - 3 * p2[0] + 3 * p1[0] - p0[0],
                         p3[1] - 3 * p2[1] + 3 * p1[1] - p0[1],
                         p3[2] - 3 * p2[2] + 3 * p1[2] - p0[2]};
  const float err = std::sqrt(3.0f) / 36.0f *
                    std::sqrt(third[0] * third[0] + third[1] * third[1] +
                              third[2] * third[2]);
  const float chord = std::sqrt((p3[0] - p0[0]) * (p3[0] - p0[0]) +
                                (p3[1] - p0[1]) * (p3[1] - p0[1]) +
                                (p3[2] - p0[2]) * (p3[2] - p0[2]));
  const float r_avg = 0.5f * (span.w0 + span.w1);
  bool accept = err <= tol * std::max(r_avg, 1.0e-5f);
  if (accept && oriented) {
    const float dot = span.n0[0] * span.n1[0] + span.n0[1] * span.n1[1] +
                      span.n0[2] * span.n1[2];
    accept = dot >= std::cos(30.0f * 3.14159265358979323846f / 180.0f);
  }
  float coord = 0;
  for (int a = 0; a < 3; ++a) coord = std::max({coord, std::fabs(p0[a]), std::fabs(p3[a])});
  if (accept && oriented && r_avg > 0.25f * chord && chord > 4e-6f * coord) {
    // The width vector is interpolated straight across a piece, so a wide one
    // narrows by 1 - cos(half its bend) in the middle. Not for spans of a few
    // float steps: rounding would decide the directions of their halves.
    float t0[3], t1[3];
    SpanEndTangent(span, 0, t0);
    SpanEndTangent(span, 1, t1);
    const float dot = t0[0] * t1[0] + t0[1] * t1[1] + t0[2] * t1[2];
    const float l2 = (t0[0] * t0[0] + t0[1] * t0[1] + t0[2] * t0[2]) *
                     (t1[0] * t1[0] + t1[1] * t1[1] + t1[2] * t1[2]);
    accept = dot >= std::cos(20.0f * 3.14159265358979323846f / 180.0f) * std::sqrt(l2);
  }
  if (depth >= 4 || chord <= 1.0e-12f) accept = true;
  if (accept) {
    CurveSpan q = span;
    for (int a = 0; a < 3; ++a) {
      q.p[0][a] = p0[a];
      q.p[2][a] = p3[a];
      q.p[1][a] = (3 * (p1[a] + p2[a]) - (p0[a] + p3[a])) * 0.25f;
    }
    out->push_back(q);
    return;
  }
  // de Casteljau split at 0.5 (positions), midpoint width and normal.
  CurveSpan l = span, r = span;
  for (int a = 0; a < 3; ++a) {
    const float b0 = 0.5f * (p0[a] + p1[a]);
    const float b1 = 0.5f * (p1[a] + p2[a]);
    const float b2 = 0.5f * (p2[a] + p3[a]);
    const float c0 = 0.5f * (b0 + b1);
    const float c1 = 0.5f * (b1 + b2);
    const float d0 = 0.5f * (c0 + c1);
    l.p[1][a] = b0; l.p[2][a] = c0; l.p[3][a] = d0;
    r.p[0][a] = d0; r.p[1][a] = c1; r.p[2][a] = b2;
  }
  const float wm = 0.5f * (span.w0 + span.w1);
  l.w1 = wm;
  r.w0 = wm;
  float nm[3] = {span.n0[0] + span.n1[0], span.n0[1] + span.n1[1],
                 span.n0[2] + span.n1[2]};
  const float nl = std::sqrt(nm[0] * nm[0] + nm[1] * nm[1] + nm[2] * nm[2]);
  if (nl > 1.0e-12f) {
    for (int a = 0; a < 3; ++a) nm[a] /= nl;
  } else {
    for (int a = 0; a < 3; ++a) nm[a] = span.n0[a];
  }
  for (int a = 0; a < 3; ++a) {
    l.n1[a] = nm[a];
    r.n0[a] = nm[a];
  }
  SplitSpanToQuadratics(l, oriented, tol, depth + 1, out);
  SplitSpanToQuadratics(r, oriented, tol, depth + 1, out);
}

static void FinishPhase(const RenderContext &ctx, const char *phase);

static constexpr size_t kCurveBuildBytesPerSegment = 400;
// Default -curveChunk: segments (or cubic spans) in one curve scene.
static constexpr size_t kDirectCurveChunk = 262144, kInstancedCurveChunk = size_t(1) << 20;

static const char *MemProfileName(Options::MemProfile p) {
  return p == Options::MemProfile::Speed     ? "speed"
         : p == Options::MemProfile::Compact ? "compact"
         : p == Options::MemProfile::Auto    ? "auto"
                                             : "balanced";
}

static void PrintCurveMemoryAdvice(const Options &opt, const std::string &why) {
  const bool compact = opt.mem_profile == Options::MemProfile::Compact;
  std::cerr << "Aborting curve build: " << why << ".\n  Raise -maxMem, restrict with -mask, "
            << (compact ? "or lower -hermiteSegments"
                : opt.mem_profile == Options::MemProfile::Speed
                    ? "use -memProfile balanced, or lower -hermiteSegments"
                    : "use -memProfile compact, or lower -hermiteSegments")
            << ".\n";
}

// LightRT allocates outside the tracked pool: check the process size before
// every curve scene (its scratch is about kCurveBuildBytesPerSegment for each
// stored segment or cubic span), so a scene over the cap stops here and not in
// the kernel. Hold the result while the scene is built: scenes built at the same
// time share the memory that is left.
static BuildGate &CurveBuildGate() {
  static BuildGate *const gate = new BuildGate;  // never destroyed: no exit-time order
  return *gate;
}
static BuildGate::Slot ReserveCurveBuild(const Options &opt, size_t prims) {
  std::string why;
  BuildGate::Slot slot = CurveBuildGate().Enter(
      prims * kCurveBuildBytesPerSegment,
      [&](size_t bytes) { return !MemBudget::Get().WouldExceed(bytes, &why); });
  if (!slot) PrintCurveMemoryAdvice(opt, why);
  return slot;
}

// Pieces a set of curve prims will be cut into, from curveVertexCounts alone:
// round segments (cubic_segments of them in cubic_spans, which -memProfile
// compact stores as control points), flat curve segments and ribbon pieces.
struct CurveCensus {
  uint64_t segments{0}, cubic_spans{0}, cubic_segments{0}, flat_segments{0}, ribbons{0};
  // Most pieces of one curve, which is never split between scenes: stored, and
  // with -memProfile compact.
  uint64_t longest{0}, longest_compact{0};
  uint64_t chunk{0};  // pieces per scene build

  // `instanced` curves are drawn round whatever they author.
  void Add(const lightusd::UsdPrim &prim, double time, const Options &opt, bool instanced) {
    const std::string &type = prim.GetTypeName();
    if (type != "BasisCurves" && type != "HermiteCurves" && type != "NurbsCurves") return;
    auto token = [&](const char *name, const char *fallback) {
      const lightusd::Value *v = prim.GetPropertyValue(name);
      const auto t = v ? v->as_token() : nullptr;
      return t ? std::string(*t) : std::string(fallback);
    };
    chunk = std::max<uint64_t>(chunk, opt.curve_chunk ? opt.curve_chunk
                                      : instanced     ? kInstancedCurveChunk
                                                      : kDirectCurveChunk);
    const unsigned samples = opt.hermite_segments;
    const bool curves = type == "BasisCurves";
    const bool cubic = curves && token("type", "cubic") == "cubic";
    const bool flat = !instanced && (prim.GetPropertyValue("normals") != nullptr ||
                                     (curves && opt.usdrecord_look));
    const bool ribbon = flat && curves && opt.ribbon_mode != RibbonMode::Flat;
    const std::string basis = token("basis", "bezier"), wrap = token("wrap", "nonperiodic");
    for (int32_t c : ReadIntArrayLazy(prim, "curveVertexCounts", time)) {
      if (c < 2) continue;
      const uint64_t spans = cubic ? RibbonSpanCount("cubic", basis, wrap, size_t(c))
                                   : uint64_t(c - 1);
      const uint64_t segs = spans * (cubic || type == "HermiteCurves" ? samples : 1u);
      longest = std::max(longest, segs);
      longest_compact = std::max(longest_compact, cubic && !flat ? spans : segs);
      if (ribbon) {
        // Quadratic pieces depend on the shape; Island's fronds need 1.6 a span.
        ribbons += spans * (cubic && opt.ribbon_mode == RibbonMode::Quad ? 2u : 1u);
      } else if (flat) {
        flat_segments += segs;
      } else {
        segments += segs;
        if (cubic) {
          cubic_spans += spans;
          cubic_segments += segs;
        }
      }
    }
  }
  uint64_t Pieces() const { return segments + flat_segments + ribbons; }
  // Retained bytes: tree, leaves and shading data, as measured on Island.
  uint64_t Bytes(Options::MemProfile p) const {
    const uint64_t other = flat_segments * 70 + ribbons * 110;
    if (p == Options::MemProfile::Compact)
      return cubic_spans * 64 + (segments - cubic_segments) * 36 + other;
    return segments * (p == Options::MemProfile::Speed ? 135 : 36) + other;
  }
  // Scratch of the largest single scene build (see ReserveCurveBuild).
  uint64_t Scratch(Options::MemProfile p) const {
    const bool compact = p == Options::MemProfile::Compact;
    const uint64_t total = compact ? Pieces() - cubic_segments + cubic_spans : Pieces();
    return std::max(std::min(total, chunk), compact ? longest_compact : longest) *
           kCurveBuildBytesPerSegment;
  }
};

// Resolve -memProfile auto and stop before building curves that cannot fit.
static bool PlanCurveMemory(RenderContext &ctx, const CurveCensus &census) {
  using P = Options::MemProfile;
  Options &opt = ctx.opt;
  const bool automatic = opt.mem_profile == P::Auto;
  if (automatic) {
    // The fastest profile whose curves leave half of the free budget to the rest.
    opt.mem_profile = P::Compact;
    for (P p : {P::Speed, P::Balanced})
      if (!MemBudget::Get().WouldExceed(
              size_t(census.Bytes(p) * 2 + census.Scratch(p)), nullptr)) {
        opt.mem_profile = p;
        break;
      }
  }
  const uint64_t bytes = census.Bytes(opt.mem_profile);
  if (opt.stats)
    std::cerr << "memory profile: " << MemProfileName(opt.mem_profile)
              << (automatic ? " (auto)" : "") << ", " << census.Pieces()
              << " curve segment(s), about " << MemBudget::GiB(size_t(bytes)) << "\n";
  std::string why;
  if (census.Pieces() == 0 ||
      !MemBudget::Get().WouldExceed(
          size_t(bytes + census.Scratch(opt.mem_profile)), &why))
    return true;
  PrintCurveMemoryAdvice(opt, why);
  return false;
}

bool BuildCoreCurves(RenderContext &ctx, const std::vector<CurveJobCore> &jobs,
                     double time, bool include_flat) {
  if (jobs.empty()) return true;
  lrt_tri_build_options build_opts;
  std::memset(&build_opts, 0, sizeof(build_opts));
  build_opts.quality = ctx.opt.quality;
  build_opts.layout = LRT_TRI_LAYOUT_AUTO;
  // Prims are independent: a few are built at a time, sharing the threads.
  const unsigned threads = std::max(1, int(WorkerThreadCount(ctx.opt.threads)));
  const unsigned parallel = std::min<unsigned>({4u, threads, unsigned(jobs.size())});
  build_opts.num_threads = std::max(1u, threads / parallel);
  auto make_strands = [](const std::vector<float> &pts,
                         const std::vector<float> &radii,
                         const std::vector<uint32_t> &first,
                         const std::vector<uint32_t> &count) {
    lrt_hair_strands s;
    std::memset(&s, 0, sizeof(s));
    s.points = pts.data();
    s.radius = radii.data();
    s.strand_first = first.data();
    s.strand_count = count.data();
    s.nstrands = first.size();
    s.npoints = radii.size();
    return s;
  };
  size_t chunk_segments = ctx.opt.curve_chunk ? ctx.opt.curve_chunk : kDirectCurveChunk;
  const bool keep_shading = ctx.opt.mem_profile == Options::MemProfile::Speed;
  const bool compact = ctx.opt.mem_profile == Options::MemProfile::Compact;

  // Round cubic strands kept as control points; the chunk limit counts spans.
  auto build_cubic_chunks = [&](const CubicStrands &c, const CurveRuns &runs,
                                std::vector<CurveSceneChunk> *chunks) -> bool {
    lrt_result lrt_err = LRT_RESULT_OK;
    const size_t n = ctx.opt.hermite_segments, strands = c.strand_span.size() - 1;
    for (size_t s0 = 0; s0 < strands;) {
      size_t s1 = s0 + 1;
      while (s1 < strands && c.strand_span[s1 + 1] - c.strand_span[s0] <= chunk_segments) ++s1;
      const size_t a = c.strand_span[s0], count = c.strand_span[s1] - a;
      const BuildGate::Slot slot = ReserveCurveBuild(ctx.opt, count);
      if (!slot) return false;
      CurveSceneChunk chunk;
      chunk.first = chunks->empty() ? 0 : chunks->back().first + chunks->back().count;
      chunk.count = count * n;
      chunk.runs = runs.Slice(a * n, chunk.count);
      chunk.scene.reset(BuildCubicScene(c, s0, s1, unsigned(n), build_opts, &lrt_err));
      if (!chunk.scene) {
        std::cerr << "Failed to build LightRT cubic curve chunk (err=" << int(lrt_err)
                  << "). Try -curveChunk or -memProfile balanced.\n";
        return false;
      }
      chunks->push_back(std::move(chunk));
      s0 = s1;
    }
    return true;
  };

  auto build_curve_chunks = [&](const std::vector<float> &pts,
                                const std::vector<float> &radii,
                                const std::vector<uint32_t> &strand_first,
                                const std::vector<uint32_t> &strand_count,
                                const CurveRuns &runs,
                                std::vector<CurveSceneChunk> *chunks,
                                bool flat, const char *label) -> bool {
    lrt_result lrt_err = LRT_RESULT_OK;
    size_t run_offset = 0;
    for (size_t s = 0; s < strand_first.size();) {
      size_t segs = 0;
      const size_t group_start = s;
      while (s < strand_first.size()) {
        const size_t add = strand_count[s] > 1 ? strand_count[s] - 1 : 0;
        if (segs != 0 && segs + add > chunk_segments) break;
        segs += add;
        ++s;
      }
      if (segs == 0) {
        continue;
      }
      const uint32_t point0 = strand_first[group_start];
      const uint32_t point1 = strand_first[s - 1] + strand_count[s - 1];
      std::vector<float> sub_points(
          pts.begin() + size_t(point0) * 3,
          pts.begin() + size_t(point1) * 3);
      std::vector<float> sub_radii(
          radii.begin() + point0, radii.begin() + point1);
      std::vector<uint32_t> sub_first;
      std::vector<uint32_t> sub_count;
      sub_first.reserve(s - group_start);
      sub_count.reserve(s - group_start);
      for (size_t k = group_start; k < s; ++k) {
        sub_first.push_back(strand_first[k] - point0);
        sub_count.push_back(strand_count[k]);
      }
      lrt_hair_strands hs =
          make_strands(sub_points, sub_radii, sub_first, sub_count);
      CurveSceneChunk chunk;
      chunk.first = chunks->empty() ? 0 :
          chunks->back().first + chunks->back().count;
      chunk.count = segs;
      chunk.runs = runs.Slice(run_offset, segs);
      if (chunk.runs.count != segs) {
        std::cerr << "Failed to map " << label << " curve metadata at chunk ["
                  << chunk.first << ", " << (chunk.first + segs) << "].\n";
        return false;
      }
      run_offset += segs;
      const BuildGate::Slot slot = ReserveCurveBuild(ctx.opt, segs);
      if (!slot) return false;
      chunk.scene.reset(flat ? lrt_flatcurve_scene_build(&hs, &build_opts, &lrt_err)
                             : keep_shading
                                   ? lrt_roundcurve_scene_build(&hs, &build_opts, &lrt_err)
                                   : lrt_roundcurve_shared_scene_build(&hs, &build_opts, &lrt_err));
      if (!chunk.scene) {
        std::cerr << "Failed to build LightRT " << label << " curve chunk ["
                  << chunk.first << ", " << (chunk.first + chunk.count)
                  << "] (err=" << int(lrt_err)
                  << "). Try -curveChunk.\n";
        return false;
      }
      if (!keep_shading) (void)lrt_tri_scene_compact_shading(chunk.scene.get());
      chunks->push_back(std::move(chunk));
    }
    return true;
  };
  ctx.direct.ClearCurveTree();
  ctx.direct.round_curve_chunks.clear();
  ctx.direct.flat_curve_chunks.clear();
  ctx.direct.ribbon_chunks.clear();
  ctx.direct.rfribbon_chunks.clear();
  ctx.direct.round_curve_info.clear();
  ctx.direct.flat_curve_info.clear();

  // Build the analytic ruled-ribbon chunks from flat arrays of quadratic (or
  // cubic) segments. `runs` holds the shading data of every segment.
  auto build_ribbon_chunks = [&](const std::vector<float> &q0,
                                 const std::vector<float> &q1,
                                 const std::vector<float> &q2,
                                 const std::vector<float> &q3,
                                 const std::vector<float> &w0,
                                 const std::vector<float> &w1,
                                 const std::vector<float> &r0,
                                 const std::vector<float> &r1,
                                 const CurveRuns &runs,
                                 bool oriented, bool cubic,
                                 std::vector<CurveSceneChunk> *chunks) -> bool {
    const size_t nseg = runs.count;
    for (size_t start = 0; start < nseg;) {
      const size_t count = std::min(chunk_segments, nseg - start);
      CurveSceneChunk chunk;
      chunk.first = start;
      chunk.count = count;
      chunk.runs = runs.Slice(start, count);
      const BuildGate::Slot slot = ReserveCurveBuild(ctx.opt, count);
      if (!slot) return false;
      lrt_result err = LRT_RESULT_OK;
      if (oriented && cubic) {
        lrt_ribbon3_segments segs;
        std::memset(&segs, 0, sizeof(segs));
        segs.p0 = q0.data() + start * 3;
        segs.p1 = q1.data() + start * 3;
        segs.p2 = q2.data() + start * 3;
        segs.p3 = q3.data() + start * 3;
        segs.w0 = w0.data() + start * 3;
        segs.w1 = w1.data() + start * 3;
        segs.nseg = count;
        chunk.scene.reset(lrt_ribbon3_scene_build(&segs, &build_opts, &err));
      } else if (oriented) {
        lrt_ribbon_segments segs;
        std::memset(&segs, 0, sizeof(segs));
        segs.p0 = q0.data() + start * 3;
        segs.p1 = q1.data() + start * 3;
        segs.p2 = q2.data() + start * 3;
        segs.w0 = w0.data() + start * 3;
        segs.w1 = w1.data() + start * 3;
        segs.nseg = count;
        chunk.scene.reset(lrt_ribbon_scene_build(&segs, &build_opts, &err));
      } else {
        lrt_rfribbon_segments segs;
        std::memset(&segs, 0, sizeof(segs));
        segs.p0 = q0.data() + start * 3;
        segs.p1 = q1.data() + start * 3;
        segs.p2 = q2.data() + start * 3;
        segs.r0 = r0.data() + start;
        segs.r1 = r1.data() + start;
        segs.nseg = count;
        chunk.scene.reset(lrt_rfribbon_scene_build(&segs, &build_opts, &err));
      }
      if (!chunk.scene) {
        std::cerr << "Failed to build LightRT "
                  << (oriented ? (cubic ? "cubic" : "quadratic") : "ray-facing")
                  << " ribbon chunk [" << start << ", " << (start + count)
                  << "] (err=" << int(err) << "). Try -curveChunk.\n";
        return false;
      }
      if (!keep_shading) (void)lrt_tri_scene_compact_shading(chunk.scene.get());
      chunks->push_back(std::move(chunk));
      start += count;
    }
    return true;
  };
  // Process one authored curve prim at a time. The previous implementation
  // accumulated every transformed point/radius in scene-wide vectors before
  // splitting them, which defeated the chunk limit for scenes with many large
  // curve prims. Each local carrier is released after its LightRT chunks are
  // built, so peak memory is bounded by the few source prims built at a time.
  // Points prims: one LightRT point cloud (spheres; ray-facing discs under
  // -usdrecordLook, as Storm's refined sprites).
  std::vector<float> point_centers, point_radii;
  std::vector<TriInfo> point_info;
  auto display_colors = [&](const lightusd::UsdPrim &prim) {
    return ReadFloatArrayLazy(prim, "primvars:displayColor", time);
  };
  for (const CurveJobCore &job : jobs) {
    if (job.prim.GetTypeName() == "Points") {
      lightusd::tydra::ValueArrayRead<float> pts;
      if (!ReadFloatArrayViewLazy(job.prim, "points", time, &pts) ||
          pts.size() < 3)
        continue;
      const size_t n = pts.size() / 3;
      const std::vector<float> widths = ReadFloatArrayLazy(job.prim, "widths", time);
      const std::vector<float> colors = display_colors(job.prim);
      const float scale = ApproxScale(job.world);
      const uint32_t id = CapturePrimId(job.prim.GetPath().str());
      for (size_t i = 0; i < n; ++i) {
        const Vec3 p = TransformPoint(
            job.world, Vec3{pts[i * 3], pts[i * 3 + 1], pts[i * 3 + 2]});
        const float w = widths.size() >= n ? widths[i]
                        : !widths.empty()  ? widths[0] : 1.0f;
        point_centers.insert(point_centers.end(), {p.x, p.y, p.z});
        point_radii.push_back(std::max(1.0e-5f, 0.5f * w * scale));
        TriInfo ti;
        ti.p0 = p;
        ti.base_color = kCurveColor;
        const size_t ci = colors.size() >= n * 3 ? i : 0;
        if (colors.size() >= ci * 3 + 3)
          ti.base_color = Vec3{colors[ci * 3], colors[ci * 3 + 1], colors[ci * 3 + 2]};
        else
          ti.base_color = Vec3{0.5f, 0.5f, 0.5f};
        ti.capture_prim_id = id;
        ti.capture_material_id = CaptureMaterialId("");
        point_info.push_back(ti);
        // Storm/UsdGeomPoints extent includes the widths.
        const float r = point_radii.back();
        Expand(&ctx.bounds, Sub(p, Vec3{r, r, r}));
        Expand(&ctx.bounds, Add(p, Vec3{r, r, r}));
      }
      continue;
    }
  }

  struct PrimCurves {
    std::vector<CurveSceneChunk> round, flat, ribbon, rfribbon;
    Bounds bounds;
    size_t skipped{0}, invalid{0};
  };
  auto build_prim = [&](const CurveJobCore &job, PrimCurves *out) -> bool {
    if (job.prim.GetTypeName() == "Points") return true;
    CurvePointViewCore point_source;
    if (!ReadCurvePointViewCore(job.prim, time, ctx.clip_stage_loader,
                                &point_source)) {
      ++out->skipped;
      ++out->invalid;
      return true;
    }
    std::vector<int32_t> counts32 =
        ReadIntArrayLazy(job.prim, "curveVertexCounts", time);
    if (counts32.empty()) {
      ++out->skipped;
      ++out->invalid;
      return true;
    }
    size_t total_points = 0;
    bool counts_valid = true;
    for (int32_t value : counts32) {
      if (value < 2 || total_points >
                           std::numeric_limits<size_t>::max() -
                               static_cast<size_t>(value)) {
        counts_valid = false;
        break;
      }
      total_points += static_cast<size_t>(value);
    }
    if (!counts_valid || total_points != point_source.view.size() / 3) {
      ++out->skipped;
      ++out->invalid;
      return true;
    }
    std::vector<int> counts(counts32.begin(), counts32.end());
    std::vector<float> widths = ReadFloatArrayLazy(job.prim, "widths", time);
    // Storm draws unoriented BasisCurves as camera-facing ribbons with
    // square ends (no end caps, no round joints): -usdrecordLook traces them,
    // refined cubics included, as flat curves.
    const bool storm_ribbon = ctx.opt.usdrecord_look && include_flat &&
                              job.prim.GetTypeName() == "BasisCurves";
    const bool flat =
        job.prim.GetPropertyValue("normals") != nullptr || storm_ribbon;
    if (flat && !include_flat) return true;
    // Analytic ruled ribbons: cubic/linear BasisCurves with the ribbon kernel
    // enabled. Authored normals select the oriented kernel, otherwise the
    // ray-facing one (unoriented curves under -usdrecordLook).
    if (include_flat && flat && job.prim.GetTypeName() == "BasisCurves" &&
        ctx.opt.ribbon_mode != RibbonMode::Flat) {
      std::vector<CurveSpan> spans;
      std::vector<int> span_counts(counts.begin(), counts.end());
      if (ExtractBasisCurveSpans(job.prim, job.world, time, point_source.view,
                                span_counts, &spans) &&
          (spans[0].has_normals || storm_ribbon)) {
        const bool cubic_mode = ctx.opt.ribbon_mode == RibbonMode::Cubic;
        std::vector<float> q0, q1, q2, q3, wv0, wv1, rv0, rv1;
        CurveRuns runs;
        const std::vector<float> colors = display_colors(job.prim);
        const uint32_t id = CapturePrimId(job.prim.GetPath().str());
        const uint32_t material_id = CaptureMaterialId("");
        const float wscale = ApproxScale(job.world);
        const Vec3 prev_w{0, 0, 1};
        for (const CurveSpan &span : spans) {
          const bool oriented = span.has_normals;
          std::vector<CurveSpan> pieces;
          if (cubic_mode && oriented) {
            pieces.push_back(span);
          } else {
            SplitSpanToQuadratics(span, oriented, 0.02f, 0, &pieces);
          }
          for (const CurveSpan &pc : pieces) {
            float tangent[2][3];
            if (oriented && (!SpanEndTangent(pc, 0, tangent[0]) ||
                             !SpanEndTangent(pc, 1, tangent[1])))
              continue;  // a point: covers nothing and has no width direction
            CurveRun run;
            size_t ci = 0;
            if (colors.size() == counts.size() * 3) ci = std::min(pc.curve, counts.size() - 1);
            else if (colors.size() >= 3) {
              const size_t vtx = std::min(pc.first_point, total_points - 1);
              ci = colors.size() == total_points * 3 ? vtx : 0;
            }
            if (colors.size() >= ci * 3 + 3)
              run.base_color =
                  Vec3{colors[ci * 3], colors[ci * 3 + 1], colors[ci * 3 + 2]};
            else
              run.base_color = Vec3{0.5f, 0.5f, 0.5f};
            run.capture_prim_id = id;
            run.capture_material_id = material_id;
            runs.Append(run, 1);
            for (int a = 0; a < 3; ++a) {
              q0.push_back(pc.p[0][a]);
              q1.push_back(pc.p[1][a]);
              q2.push_back(pc.p[2][a]);
              q3.push_back(pc.p[3][a]);
            }
            if (oriented) {
              for (int end = 0; end < 2; ++end) {
                // Shared with the next piece: with the chord, wide ribbons
                // crack open at the joints.
                const float *tan = tangent[end];
                const float *nn = end == 0 ? pc.n0 : pc.n1;
                float wv[3] = {tan[1] * nn[2] - tan[2] * nn[1],
                               tan[2] * nn[0] - tan[0] * nn[2],
                               tan[0] * nn[1] - tan[1] * nn[0]};
                float wl = std::sqrt(wv[0] * wv[0] + wv[1] * wv[1] + wv[2] * wv[2]);
                const float rr = std::max(1.0e-5f, 0.5f *
                    (end == 0 ? pc.w0 : pc.w1) * wscale);
                if (wl < 1.0e-8f) {
                  // Degenerate: project the previous bitangent onto the plane
                  // perpendicular to the tangent.
                  const float tl =
                      std::sqrt(tan[0] * tan[0] + tan[1] * tan[1] + tan[2] * tan[2]);
                  const float th[3] = {tan[0] / tl, tan[1] / tl, tan[2] / tl};
                  const float pd = prev_w.x * th[0] + prev_w.y * th[1] +
                                   prev_w.z * th[2];
                  wv[0] = prev_w.x - pd * th[0];
                  wv[1] = prev_w.y - pd * th[1];
                  wv[2] = prev_w.z - pd * th[2];
                  wl = std::sqrt(wv[0] * wv[0] + wv[1] * wv[1] + wv[2] * wv[2]);
                  if (wl < 1.0e-8f) {
                    wv[0] = th[1];
                    wv[1] = -th[0];
                    wv[2] = 0.0f;
                    wl = std::sqrt(wv[0] * wv[0] + wv[1] * wv[1] +
                                   wv[2] * wv[2]);
                    if (wl < 1.0e-8f) {
                      wv[0] = 0;
                      wv[1] = th[2];
                      wv[2] = -th[1];
                      wl = 1.0f;
                    }
                  }
                }
                if (end == 0) {
                  for (int a = 0; a < 3; ++a) wv0.push_back(wv[a] / wl * rr);
                } else {
                  for (int a = 0; a < 3; ++a) wv1.push_back(wv[a] / wl * rr);
                }
              }
            } else {
              rv0.push_back(std::max(1.0e-5f, 0.5f * pc.w0 * wscale));
              rv1.push_back(std::max(1.0e-5f, 0.5f * pc.w1 * wscale));
            }
          }
        }
        if (runs.count == 0) return true;
        const bool oriented = spans[0].has_normals;
        const bool cubic_emit = oriented && cubic_mode;
        if (!build_ribbon_chunks(q0, q1, q2, q3, wv0, wv1, rv0, rv1, runs,
                                oriented, cubic_emit,
                                oriented ? &out->ribbon
                                         : &out->rfribbon))
          return false;
        return true;
      }
    }
    std::vector<float> curve_points, curve_radii;
    std::vector<uint32_t> curve_first, curve_count;
    CurveRuns curve_runs;
    CubicStrands cubic;
    const std::vector<int> authored_counts = counts;
    if (compact && !flat)
      ExtractCubicStrands(job.prim, point_source.view.begin(),
                          point_source.view.size() / 3, counts, widths, job.world, &cubic);
    const bool hermite = job.prim.GetTypeName() == "HermiteCurves";
    lightusd::tydra::ValueArrayRead<float> tangents;
    const bool have_tangents =
        hermite && ReadFloatArrayViewLazy(job.prim, "tangents", time, &tangents);
    if (have_tangents && tangents.size() == point_source.view.size()) {
      AppendHermiteCurveStrands(
          point_source.view.begin(), tangents.begin(),
          point_source.view.size() / 3, counts, widths,
          ctx.opt.hermite_segments, job.world, &curve_points,
          &curve_radii, &curve_first, &curve_count, &out->bounds);
    } else {
      if (hermite && have_tangents && !tangents.empty())
        std::cerr << "WARN: HermiteCurves '" << job.prim.GetPath().str()
                  << "' tangents do not match points; using control polygon.\n";
      // Cubic spans are built from their control points, so the points of the
      // polyline are not stored; its counts, radii and bounds are used below.
      AppendCurvePolylines(job.prim, point_source.view.begin(),
                           point_source.view.size() / 3, &counts, widths,
                           ctx.opt.hermite_segments, job.world,
                           cubic.span_first.empty() ? &curve_points : nullptr,
                           &curve_radii, &curve_first, &curve_count,
                           &out->bounds);
    }
    {
      // primvars:displayColor (constant / uniform per curve / first vertex)
      // and the primId, one run per emitted strand. counts has one entry per
      // authored curve; those with fewer than two points emit no strand.
      const std::vector<float> colors = display_colors(job.prim);
      CurveRun run;
      run.capture_prim_id = CapturePrimId(job.prim.GetPath().str());
      run.capture_material_id = CaptureMaterialId("");
      size_t strand = 0, vtx = 0;
      for (size_t k = 0; k < counts.size(); ++k) {
        const size_t c = size_t(std::max(0, counts[k]));
        size_t ci = 0;
        if (colors.size() == counts.size() * 3) ci = k;
        else if (colors.size() == total_points * 3) ci = std::min(vtx, total_points - 1);
        run.base_color = colors.empty() ? kCurveColor : Vec3{0.5f, 0.5f, 0.5f};
        if (colors.size() >= ci * 3 + 3)
          run.base_color = Vec3{colors[ci * 3], colors[ci * 3 + 1], colors[ci * 3 + 2]};
        if (c >= 2 && strand < curve_count.size())
          curve_runs.Append(run, size_t(curve_count[strand++]) - 1);
        vtx += k < counts32.size() ? size_t(std::max(0, counts32[k])) : c;
      }
      // uniform colours index authored curves; refined counts keep one entry
      // per authored curve, vertex colours use the authored first vertex.
    }
    if (curve_first.empty()) {
      ++out->skipped;
      return true;
    }
    // UsdGeomCurves::ComputeExtent: the authored control points padded by
    // the largest half-width (cubic curves stay inside their hull).
    {
      float max_r = 0.0f;
      for (float r : curve_radii) max_r = std::max(max_r, r);
      const float *cp = point_source.view.begin();
      for (size_t i = 0; i < total_points; ++i) {
        const Vec3 p = TransformPoint(job.world,
                                      Vec3{cp[i * 3], cp[i * 3 + 1], cp[i * 3 + 2]});
        Expand(&out->bounds, Sub(p, Vec3{max_r, max_r, max_r}));
        Expand(&out->bounds, Add(p, Vec3{max_r, max_r, max_r}));
      }
    }
    if (!cubic.span_first.empty() &&
        cubic.span_first.size() * ctx.opt.hermite_segments == curve_runs.count) {
      if (!build_cubic_chunks(cubic, curve_runs, &out->round)) return false;
      return true;
    }
    if (!cubic.span_first.empty()) {  // the polyline is needed after all
      counts = authored_counts;
      curve_radii.clear();
      curve_first.clear();
      curve_count.clear();
      AppendCurvePolylines(job.prim, point_source.view.begin(),
                           point_source.view.size() / 3, &counts, widths,
                           ctx.opt.hermite_segments, job.world, &curve_points,
                           &curve_radii, &curve_first, &curve_count,
                           &out->bounds);
    }
    if (!build_curve_chunks(
            curve_points, curve_radii, curve_first, curve_count,
            curve_runs,
            flat ? &out->flat
                 : &out->round,
            flat, flat ? "flat" : "round"))
      return false;
    return true;
  };
  std::vector<PrimCurves> built(jobs.size());
  std::atomic<size_t> next_job{0};
  std::atomic<bool> failed{false};
  auto worker = [&]() {
    for (size_t i; !failed && (i = next_job.fetch_add(1)) < jobs.size();)
      if (!build_prim(jobs[i], &built[i])) failed = true;
  };
  {
    std::vector<std::unique_ptr<StackThread>> pool;
    for (unsigned t = 1; t < parallel; ++t)
      pool.push_back(std::make_unique<StackThread>(worker));
    worker();
    for (auto &th : pool) th->join();
  }
  if (failed) return false;
  // In prim order. Round and flat chunks number their segments across the scene.
  auto append = [](std::vector<CurveSceneChunk> *all, std::vector<CurveSceneChunk> *add,
                   bool across) {
    const size_t base = across && !all->empty() ? all->back().first + all->back().count : 0;
    for (CurveSceneChunk &chunk : *add) {
      chunk.first += base;
      all->push_back(std::move(chunk));
    }
  };
  for (PrimCurves &prim : built) {
    append(&ctx.direct.round_curve_chunks, &prim.round, true);
    append(&ctx.direct.flat_curve_chunks, &prim.flat, true);
    append(&ctx.direct.ribbon_chunks, &prim.ribbon, false);
    append(&ctx.direct.rfribbon_chunks, &prim.rfribbon, false);
    if (prim.bounds.valid) {
      Expand(&ctx.bounds, prim.bounds.lo);
      Expand(&ctx.bounds, prim.bounds.hi);
    }
    ctx.stats.skipped_curves += prim.skipped;
    ctx.stats.invalid_curve_data += prim.invalid;
  }
  ctx.direct.curves_face_viewer = ctx.opt.usdrecord_look;
  {
    using Kind = DirectScene::CurveChunkKind;
    DirectScene &d = ctx.direct;
    for (const auto &list : {std::make_pair(&d.round_curve_chunks, Kind::Segments),
                             std::make_pair(&d.flat_curve_chunks, Kind::Segments),
                             std::make_pair(&d.ribbon_chunks, Kind::Ribbon),
                             std::make_pair(&d.rfribbon_chunks, Kind::RayFacingRibbon)})
      for (const CurveSceneChunk &c : *list.first)
        d.curve_chunk_refs.push_back({&c, list.second});
    if (d.curve_chunk_refs.size() >= 4) {
      std::vector<lrt_tri_scene *> scenes;
      std::vector<lrt_instance> insts(d.curve_chunk_refs.size());
      for (size_t i = 0; i < insts.size(); ++i) {
        scenes.push_back(d.curve_chunk_refs[i].chunk->scene.get());
        std::memset(&insts[i], 0, sizeof(insts[i]));
        insts[i].blas_id = insts[i].instance_id = uint32_t(i);
        insts[i].obj2world[0] = insts[i].obj2world[5] = insts[i].obj2world[10] = 1.0f;
        insts[i].mask = 0xffffffffu;
      }
      // Without the tree every chunk is tested in turn, with the same result.
      lrt_result err = LRT_RESULT_OK;
      d.curve_tlas.reset(lrt_tlas_build(scenes.data(), scenes.size(), insts.data(),
                                        insts.size(), &build_opts, &err));
    }
  }
  if (!point_info.empty()) {
    ctx.direct.points_as_discs = ctx.opt.usdrecord_look;
    lrt_result lrt_err = LRT_RESULT_OK;
    build_opts.num_threads = threads;
    ctx.direct.points.reset(lrt_points_scene_build(
        point_centers.data(), point_radii.data(), nullptr,
        ctx.direct.points_as_discs ? LRT_POINT_DISC : LRT_POINT_SPHERE,
        point_radii.size(), &build_opts, &lrt_err));
    if (!ctx.direct.points) {
      std::cerr << "Failed to build LightRT point scene (err=" << int(lrt_err) << ").\n";
      return false;
    }
    ctx.direct.point_info = std::move(point_info);
    if (ctx.direct.points_as_discs) {
      ctx.direct.point_centers_src = std::move(point_centers);
      ctx.direct.point_radii_src = std::move(point_radii);
    }
  }
  if (ctx.opt.stats) {
    std::cerr << "native curves: round " << ctx.direct.round_curve_chunks.size()
              << " chunk(s), flat " << ctx.direct.flat_curve_chunks.size()
              << " chunk(s), oriented ribbon "
              << ctx.direct.ribbon_chunks.size()
              << " chunk(s), ray-facing ribbon "
              << ctx.direct.rfribbon_chunks.size()
              << " chunk(s), segment limit " << chunk_segments << "\n";
    if (ctx.stats.skipped_curves != 0)
      std::cerr << "native curves skipped: " << ctx.stats.skipped_curves
                << " (invalid data: " << ctx.stats.invalid_curve_data << ")\n";
  }
  return true;
}

bool BuildCoreFlatCurveMeshes(
    const std::vector<CurveJobCore> &jobs, double time,
    const lightusd::ValueClipStageLoader &clip_loader,
    const CameraFrame &camera, const Options &opt,
    std::vector<RTPreviewStats::MeshGeometry> *geos,
    std::vector<Vec3> *base_colors) {
  if (!geos || !base_colors) return false;
  const size_t kChunkTriangles = opt.gpu_triangle_chunk;

  std::vector<float> positions;
  std::vector<uint32_t> indices;
  positions.reserve(kChunkTriangles * 9);
  indices.reserve(kChunkTriangles * 3);
  size_t triangles = 0;
  auto flush = [&]() {
    if (triangles == 0) return;
    RTPreviewStats::MeshGeometry geo;
    geo.positions = std::move(positions);
    geo.indices = std::move(indices);
    geos->push_back(std::move(geo));
    base_colors->push_back(kCurveColor);
    positions.clear();
    indices.clear();
    positions.reserve(kChunkTriangles * 9);
    indices.reserve(kChunkTriangles * 3);
    triangles = 0;
  };
  auto append_vertex = [&](const Vec3 &p, uint32_t *index) {
    *index = static_cast<uint32_t>(positions.size() / 3);
    positions.insert(positions.end(), {p.x, p.y, p.z});
  };
  for (const CurveJobCore &job : jobs) {
    if (job.prim.GetPropertyValue("normals") == nullptr) continue;
    CurvePointViewCore point_source;
    if (!ReadCurvePointViewCore(job.prim, time, clip_loader, &point_source))
      continue;
    const std::vector<int32_t> counts32 =
        ReadIntArrayLazy(job.prim, "curveVertexCounts", time);
    if (counts32.empty()) continue;
    size_t total_points = 0;
    bool valid = true;
    for (int32_t count : counts32) {
      if (count < 2 || total_points >
          std::numeric_limits<size_t>::max() - static_cast<size_t>(count)) {
        valid = false;
        break;
      }
      total_points += static_cast<size_t>(count);
    }
    if (!valid || total_points != point_source.view.size() / 3) continue;
    std::vector<int> counts(counts32.begin(), counts32.end());
    const std::vector<float> widths =
        ReadFloatArrayLazy(job.prim, "widths", time);
    std::vector<float> curve_points, curve_radii;
    std::vector<uint32_t> strand_first, strand_count;
    if (job.prim.GetTypeName() == "HermiteCurves") {
      lightusd::tydra::ValueArrayRead<float> tangents;
      const bool have_tangents = ReadFloatArrayViewLazy(
          job.prim, "tangents", time, &tangents);
      if (have_tangents && tangents.size() == point_source.view.size()) {
        AppendHermiteCurveStrands(
            point_source.view.begin(), tangents.begin(),
            point_source.view.size() / 3, counts, widths,
            opt.hermite_segments, job.world, &curve_points,
            &curve_radii, &strand_first, &strand_count, nullptr);
      } else {
        AppendCurvePolylines(
              job.prim, point_source.view.begin(),
              point_source.view.size() / 3, &counts, widths, opt.hermite_segments,
              job.world, &curve_points, &curve_radii, &strand_first,
            &strand_count, nullptr);
      }
    } else {
      AppendCurvePolylines(
              job.prim, point_source.view.begin(),
              point_source.view.size() / 3, &counts, widths, opt.hermite_segments,
              job.world, &curve_points, &curve_radii, &strand_first,
          &strand_count, nullptr);
    }
    for (size_t strand = 0; strand < strand_first.size(); ++strand) {
      const size_t first = strand_first[strand];
      const size_t count = strand_count[strand];
      for (size_t i = 0; i + 1 < count; ++i) {
        const Vec3 p0{curve_points[(first + i) * 3 + 0],
                      curve_points[(first + i) * 3 + 1],
                      curve_points[(first + i) * 3 + 2]};
        const Vec3 p1{curve_points[(first + i + 1) * 3 + 0],
                      curve_points[(first + i + 1) * 3 + 1],
                      curve_points[(first + i + 1) * 3 + 2]};
        const Vec3 axis = Sub(p1, p0);
        const float axis_len = Length(axis);
        if (!std::isfinite(axis_len) || axis_len <= 1.0e-8f) continue;
        const Vec3 tangent = Mul(axis, 1.0f / axis_len);
        Vec3 side = Cross(tangent, camera.forward);
        if (Length(side) <= 1.0e-6f) side = Cross(tangent, camera.up);
        const float side_len = Length(side);
        if (!std::isfinite(side_len) || side_len <= 1.0e-6f) continue;
        side = Mul(side, 1.0f / side_len);
        const float r0 = curve_radii[first + i];
        const float r1 = curve_radii[first + i + 1];
        if (!std::isfinite(r0) || !std::isfinite(r1) || r0 <= 0.0f ||
            r1 <= 0.0f) continue;
        if (triangles + 2 > kChunkTriangles) flush();
        const Vec3 a = Sub(p0, Mul(side, r0));
        const Vec3 b = Add(p0, Mul(side, r0));
        const Vec3 c = Add(p1, Mul(side, r1));
        const Vec3 d = Sub(p1, Mul(side, r1));
        uint32_t ia, ib, ic, id;
        append_vertex(a, &ia); append_vertex(b, &ib);
        append_vertex(c, &ic); append_vertex(d, &id);
        indices.insert(indices.end(), {ia, ib, ic, ia, ic, id});
        triangles += 2;
      }
    }
  }
  flush();
  return true;
}

bool BuildCoreFlatCurveBounds(
    const std::vector<CurveJobCore> &jobs, double time,
    const lightusd::ValueClipStageLoader &clip_loader, Bounds *bounds) {
  if (!bounds) return false;
  for (const CurveJobCore &job : jobs) {
    if (job.prim.GetPropertyValue("normals") == nullptr) continue;
    CurvePointViewCore point_source;
    if (!ReadCurvePointViewCore(job.prim, time, clip_loader, &point_source))
      continue;
    for (size_t i = 0; i + 2 < point_source.view.size(); i += 3) {
      const Vec3 p = TransformPoint(
          job.world, Vec3{point_source.view[i], point_source.view[i + 1],
                          point_source.view[i + 2]});
      if (std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z))
        Expand(bounds, p);
    }
  }
  return true;
}

// Gaussian splats are not Mesh prims and must not be forced through the
// triangle stream. Build one native LightRT ellipse scene from the composed
// point field instead. The DC SH coefficient is used as the direct primitive's
// albedo; opacity is folded into it until the integrator grows true
// front-to-back splat compositing.
bool BuildCoreGaussianEllipses(const lightusd::Stage &stage,
                               RenderContext &ctx, double time,
                               bool defer_gpu_bvh) {
  std::vector<float> centers;
  std::vector<float> radii;
  std::vector<float> normals;
  std::vector<float> major_axes;
  std::vector<TriInfo> chunk_info;
  size_t budget = ctx.opt.gaussian_max;

  const size_t chunk_size = ctx.opt.gaussian_chunk;

  lrt_tri_build_options opts;
  std::memset(&opts, 0, sizeof(opts));
  opts.quality = ctx.opt.quality;
  opts.layout = LRT_TRI_LAYOUT_AUTO;
  opts.num_threads = WorkerThreadCount(ctx.opt.threads);
  ctx.direct.ellipse_chunks.clear();
  bool build_ok = true;
  size_t total_count = 0;
  auto flush_chunk = [&]() -> bool {
    const size_t count = centers.size() / 3;
    if (count == 0) return true;
    EllipseSceneChunk chunk;
    chunk.first = total_count;
    chunk.count = count;
    chunk.info = std::move(chunk_info);
    if (defer_gpu_bvh) {
      chunk.centers = std::move(centers);
      chunk.radii = std::move(radii);
      chunk.normals = std::move(normals);
      chunk.major_axes = std::move(major_axes);
    } else {
      lrt_result e = LRT_RESULT_OK;
      chunk.scene.reset(lrt_ellipse_scene_build_oriented(
          centers.data(), radii.data(), normals.data(), major_axes.data(), count,
          &opts, &e));
      if (!chunk.scene) {
        std::cerr << "Failed to build LightRT Gaussian ellipse chunk ["
                  << chunk.first << ", " << (chunk.first + count)
                  << "] (err=" << int(e)
                  << "). Try -maxMem, -mask, or -gaussianChunk.\n";
        return false;
      }
    }
    ctx.direct.ellipse_chunks.push_back(std::move(chunk));
    centers.clear();
    radii.clear();
    normals.clear();
    major_axes.clear();
    chunk_info.clear();
    total_count += count;
    return true;
  };
  size_t count_seen = 0;
  // One prim; returns true to descend with *child_world. Driven by the
  // explicit stack below (nesting comes from the file).
  auto visit = [&](const lightusd::UsdPrim &prim, const matrix4d &parent,
                   matrix4d *child_world) -> bool {
    if (!prim.IsActive() || !build_ok) return false;
    double dmat[16];
    lightusd::tydra::ComputeLocalTransform(prim, dmat, time);
    const matrix4d local = Mat4FromArray(dmat);
    const matrix4d world = local * parent;
    if (lightusd::IsParticleField(prim)) {
      lightusd::ParticleFieldData field;
      std::string field_warning;
      if (!lightusd::GetParticleFieldData(
              stage, prim, &field, time, &field_warning)) {
        build_ok = false;
        return false;
      }
      if (!field_warning.empty()) std::cerr << field_warning << "\n";
      // Keep uncompressed USDC arrays borrowed from the retained crate buffer
      // (and decode compressed/lazy values only into the ValueArrayRead's
      // bounded scratch). The previous Copy helper held five complete source
      // arrays live while the final ellipse arrays were being built.
      lightusd::tydra::ValueArrayRead<float> p;
      lightusd::tydra::ValueArrayRead<float> s;
      lightusd::tydra::ValueArrayRead<float> qv;
      lightusd::tydra::ValueArrayRead<float> op;
      const bool have_p = !field.positions_property.empty() &&
          ReadFloatArrayViewLazy(prim, field.positions_property.c_str(), time,
                                 &p);
      const bool have_s = !field.scales_property.empty() &&
          ReadFloatArrayViewLazy(prim, field.scales_property.c_str(), time, &s);
      const bool have_q = !field.orientations_property.empty() &&
          ReadFloatArrayViewLazy(prim, field.orientations_property.c_str(), time,
                                 &qv);
      const bool have_op = !field.opacities_property.empty() &&
          ReadFloatArrayViewLazy(prim, field.opacities_property.c_str(), time,
                                 &op);
      if (!have_p || !have_s || p.size() < 3 || s.size() < 3) {
        *child_world = world;
        return true;
      }
      const size_t n = std::min(p.size() / 3, s.size() / 3);
      GaussianDcReader dc(prim, field.spherical_harmonics_property, time, n);
      const float *pp = p.begin();
      const float *ss = s.begin();
      const float *qq = have_q ? qv.begin() : nullptr;
      const float *oo = have_op ? op.begin() : nullptr;
      for (size_t i = 0; i < n && (budget == 0 || total_count + chunk_info.size() < budget); ++i) {
        ++count_seen;
        const float opacity = (oo && op.size() > 1 && i < op.size())
                                  ? oo[i]
                                  : (oo && op.size() == 1 ? oo[0] : 1.0f);
        const float sx = std::fabs(ss[i * 3]);
        const float sy = std::fabs(ss[i * 3 + 1]);
        const float sz = std::fabs(ss[i * 3 + 2]);
        if (!std::isfinite(opacity) || opacity < 0.01f ||
            !std::isfinite(sx) || !std::isfinite(sy) ||
            !std::isfinite(sz) || sx <= 1.0e-8f || sy <= 1.0e-8f ||
            !std::isfinite(pp[i * 3]) || !std::isfinite(pp[i * 3 + 1]) ||
            !std::isfinite(pp[i * 3 + 2]))
          continue;
        const Vec3 c = TransformPoint(world, Vec3{pp[i * 3], pp[i * 3 + 1],
                                                   pp[i * 3 + 2]});
        lusdr::value::quatf q;
        q.real = 1.0f;
        q.imag[0] = q.imag[1] = q.imag[2] = 0.0f;
        const size_t orientation_index = qv.size() == 4 ? 0 : i * 4;
        if (qq && orientation_index + 3 < qv.size()) {
          q.real = qq[orientation_index]; q.imag[0] = qq[orientation_index + 1];
          q.imag[1] = qq[orientation_index + 2]; q.imag[2] = qq[orientation_index + 3];
        }
        const lusdr::value::matrix3d r = lusdr::to_matrix3x3(q);
        const lusdr::value::matrix4d r4 = lusdr::to_matrix(
            r, lusdr::value::double3{0.0, 0.0, 0.0});
        const Vec3 nx = TransformVector(world, TransformVector(r4, Vec3{1, 0, 0}));
        const Vec3 ny = TransformVector(world, TransformVector(r4, Vec3{0, 1, 0}));
        const Vec3 nz = Normalize(TransformVector(world, TransformVector(r4, Vec3{0, 0, 1})));
        const float kernel_scale = field.kernel == lightusd::ParticleKernel::ConstantSurflet ? 1.0f : 2.0f;
        const float rx = std::max(1.0e-6f, kernel_scale * sx * Length(nx));
        const float ry = std::max(1.0e-6f, kernel_scale * sy * Length(ny));
        centers.insert(centers.end(), {c.x, c.y, c.z});
        radii.insert(radii.end(), {rx, ry});
        normals.insert(normals.end(), {nz.x, nz.y, nz.z});
        const Vec3 major = Normalize(nx);
        major_axes.insert(major_axes.end(), {major.x, major.y, major.z});
        TriInfo ti;
        ti.p0 = c;
        ti.p1 = nz;
        ti.base_color = Vec3{0.72f, 0.72f, 0.72f};
        if (const float* hh = dc.get(i)) {
          ti.base_color = Vec3{
              std::max(0.0f, std::min(1.0f, 0.5f + 0.2820948f * hh[0])),
              std::max(0.0f, std::min(1.0f, 0.5f + 0.2820948f * hh[1])),
              std::max(0.0f, std::min(1.0f, 0.5f + 0.2820948f * hh[2]))};
        }
        ti.base_color = Mul(ti.base_color, opacity);
        chunk_info.push_back(ti);
        Expand(&ctx.bounds, Vec3{c.x - std::max(rx, ry), c.y - std::max(rx, ry), c.z - std::max(rx, ry)});
        Expand(&ctx.bounds, Vec3{c.x + std::max(rx, ry), c.y + std::max(rx, ry), c.z + std::max(rx, ry)});
        if (centers.size() / 3 >= chunk_size) {
          build_ok = flush_chunk();
          if (!build_ok) break;
        }
      }
    }
    *child_world = world;
    return true;
  };
  for (const lightusd::UsdPrim &root : stage.GetRootPrims()) {
    std::vector<std::pair<lightusd::UsdPrim, matrix4d>> stack;
    stack.emplace_back(root, matrix4d::identity());
    while (!stack.empty()) {
      const std::pair<lightusd::UsdPrim, matrix4d> item = std::move(stack.back());
      stack.pop_back();
      matrix4d world;
      if (!visit(item.first, item.second, &world)) continue;
      const auto children = item.first.GetChildren();
      for (auto it = children.rbegin(); it != children.rend(); ++it)
        stack.emplace_back(*it, world);
    }
  }
  if (!build_ok) return false;
  if (!flush_chunk()) return false;
  if (total_count == 0) return true;
  std::cerr << "native Gaussian ellipses: " << total_count
            << " in " << ctx.direct.ellipse_chunks.size() << " chunk(s)";
  if (budget != 0) std::cerr << " / " << count_seen << " budgeted";
  std::cerr << "\n";
  return true;
}

bool BuildDeferredGaussianChunk(const Options &opt, EllipseSceneChunk *chunk) {
  if (!chunk || chunk->scene || chunk->count == 0 ||
      chunk->centers.size() != chunk->count * 3u ||
      chunk->radii.size() != chunk->count * 2u ||
      chunk->normals.size() != chunk->count * 3u ||
      chunk->major_axes.size() != chunk->count * 3u) {
    if (chunk && chunk->scene) return true;
    std::cerr << "Invalid deferred Gaussian ellipse chunk";
    if (chunk) {
      std::cerr << " [" << chunk->first << ", "
                << (chunk->first + chunk->count) << "]";
    }
    std::cerr << ".\n";
    return false;
  }
  lrt_tri_build_options opts;
  std::memset(&opts, 0, sizeof(opts));
  opts.quality = opt.quality;
  opts.layout = LRT_TRI_LAYOUT_AUTO;
  opts.num_threads = WorkerThreadCount(opt.threads);
  lrt_result e = LRT_RESULT_OK;
  chunk->scene.reset(lrt_ellipse_scene_build_oriented(
      chunk->centers.data(), chunk->radii.data(), chunk->normals.data(),
      chunk->major_axes.data(), chunk->count, &opts, &e));
  if (!chunk->scene) {
    std::cerr << "Failed to build LightRT deferred Gaussian ellipse chunk ["
              << chunk->first << ", " << (chunk->first + chunk->count)
              << "] (err=" << int(e)
              << "). Try -maxMem, -mask, or -gaussianChunk.\n";
    return false;
  }
  std::vector<float>().swap(chunk->centers);
  std::vector<float>().swap(chunk->radii);
  std::vector<float>().swap(chunk->normals);
  std::vector<float>().swap(chunk->major_axes);
  return true;
}

// Build a UsdGeomPointInstancer per-instance object->world matrix in the
// row-vector convention (p' = p * M): scale, then orient, then translate, all in
// the instancer's local space (USD's instance transform order). `quat_wxyz` is the
// orientation as the core stage stores it: REAL-FIRST (w, x, y, z). Crate is
// imaginary-first on disk and the reader swizzles on load (crate-reader-unpack.cc),
// so reading these four floats as (x,y,z,w) turns a 30-degree Z rotation into a
// 150-degree X rotation -- it flips the instance upside down. `scale3`/`pos` are
// per-axis scale and translation.
matrix4d InstanceTRS(const float *pos, const float *quat_wxyz,
                     const float *scale3) {
  lusdr::value::quatf q;
  q.real = quat_wxyz[0];
  q.imag[0] = quat_wxyz[1];
  q.imag[1] = quat_wxyz[2];
  q.imag[2] = quat_wxyz[3];
  // 3x3 rotation in the same convention as the rest of the xform stack.
  lusdr::value::matrix3d rot = lusdr::to_matrix3x3(q);
  // p * S * R with S diagonal scales row i of R by scale[i].
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) rot.m[i][j] *= double(scale3[i]);
  lusdr::value::double3 t{double(pos[0]), double(pos[1]), double(pos[2])};
  return lusdr::to_matrix(rot, t);  // translation into row 3
}

// Recursively collect curve prims under `prim`, accumulating world transforms in
// the row-vector convention. Used both at scene level and to gather a
// PointInstancer prototype's curves (relative to the prototype root).
static bool CollectCurvesNode(const lightusd::UsdPrim &prim,
    const matrix4d &parent_world, lusdr::Purpose inherited_purpose, double time,
    std::vector<CurveJobCore> *out, matrix4d *child_world,
    lusdr::Purpose *child_purpose) {
  if (!prim.IsActive()) return false;  // inactive prim + its subtree are pruned
  // visibility="invisible" prunes the prim and its subtree (parity with the
  // legacy path and UsdGeomImageable).
  if (const lightusd::Value *vv = prim.GetValueAtTime("visibility", time)) {
    if (auto t = vv->as_token()) {
      if (*t == "invisible") return false;
    }
  }
  double dmat[16];
  lightusd::tydra::ComputeLocalTransform(prim, dmat, time);
  const matrix4d local = Mat4FromArray(dmat);
  const bool reset = lightusd::tydra::HasResetXformStack(prim);
  const matrix4d world = reset ? local : (local * parent_world);
  lusdr::Purpose purpose = LocalPurposeCore(prim, inherited_purpose);
  // Nested instancers under a prototype are NOT baked into its curve BLAS -- their
  // (curve) instancing is flattened separately, like the mesh path (else the nested
  // instancer's scatter collapses to a single curve copy). No-op for plain curve
  // prototypes.
  if (prim.GetTypeName() == "PointInstancer") return false;
  {
    const lightusd::PrimSpec *s = prim.GetPrimSpec();
    if (s && !s->meta().instance_prototype().empty()) return false;
  }
  if (IsCurvePrimCore(prim)) {
    CurveJobCore cj;
    cj.prim = prim;
    cj.world = world;
    cj.purpose = purpose;
    out->push_back(std::move(cj));
  }
  *child_world = world;
  *child_purpose = purpose;
  return true;
}

// Pre-order walk (explicit stack: nesting comes from the file).
void CollectCurvesCoreRec(const lightusd::UsdPrim &prim,
                          const matrix4d &parent_world,
                          lusdr::Purpose inherited_purpose, double time,
                          std::vector<CurveJobCore> *out) {
  struct Item {
    lightusd::UsdPrim prim;
    matrix4d parent_world;
    lusdr::Purpose inherited_purpose;
  };
  std::vector<Item> stack;
  stack.push_back(Item{prim, parent_world, inherited_purpose});
  while (!stack.empty()) {
    const Item item = std::move(stack.back());
    stack.pop_back();
    matrix4d child_world{};
    lusdr::Purpose child_purpose{};
    if (!CollectCurvesNode(item.prim, item.parent_world, item.inherited_purpose,
        time, out, &child_world, &child_purpose))
      continue;
    const auto children = item.prim.GetChildren();
    for (auto it = children.rbegin(); it != children.rend(); ++it) {
      stack.push_back(Item{*it, child_world, child_purpose});
    }
  }
}

// Collect a PointInstancer prototype's curves with transforms relative to the
// prototype root (root at identity, replaced by the instance transform).
void CollectProtoCurves(const lightusd::Stage &stage,
                        const std::string &proto_path,
                        lusdr::Purpose start_purpose, double time,
                        std::vector<CurveJobCore> *out) {
  lightusd::UsdPrim proto = stage.GetPrimAtPath(proto_path);
  if (!proto.IsValid()) return;
  if (IsCurvePrimCore(proto)) {
    CurveJobCore cj;
    cj.prim = proto;
    cj.world = matrix4d::identity();
    cj.purpose = start_purpose;
    out->push_back(std::move(cj));
  }
  for (const lightusd::UsdPrim &child : proto.GetChildren())
    CollectCurvesCoreRec(child, matrix4d::identity(), start_purpose, time, out);
}

// Reserve (deduped by path+purpose) a curve BLAS for a prototype's curves, shared
// by PointInstancer and native-instance placements. Returns its index in
// curve_inst->protos, or -1 if curve_inst is null or the prototype has no curves.
int32_t ReserveCurveProto(const lightusd::Stage &stage,
                          const std::string &proto_path,
                          lusdr::Purpose purpose, double time,
                          CurveProtoCollect *curve_inst) {
  if (!curve_inst) return -1;
  const std::string key =
      proto_path + "\x1f" + std::to_string(PurposeBit(purpose));
  auto it = curve_inst->ids.find(key);
  if (it != curve_inst->ids.end()) return int32_t(it->second);
  std::vector<CurveJobCore> probe;
  CollectProtoCurves(stage, proto_path, purpose, time, &probe);
  if (probe.empty()) return -1;
  const uint32_t idx = uint32_t(curve_inst->protos.size());
  curve_inst->ids[key] = idx;
  curve_inst->protos.push_back({proto_path, purpose, 0});
  return int32_t(idx);
}

// Expand a UsdGeomPointInstancer into TLAS placements: each prototype becomes a
// deduped BLAS (shared with the native-instance pool) and every visible instance
// becomes an InstanceRT placing that BLAS at scale*orient*translate composed with
// the instancer's world transform. Prototype paths come from the `prototypes`
// relationship; they are normally descendants of the instancer, so we resolve
// each target by leaf name among the instancer's children first (robust to
// whether composition re-rooted the authored target paths) and fall back to an
// absolute stage lookup. `invisibleIds`/`inactiveIds` are skipped. The
// instancer's children are the prototypes, so the caller must NOT descend into
// it. Curve prototypes are deduped into a curve BLAS and instanced through the
// same TLAS as meshes.
void CollectPointInstancer(const lightusd::Stage &stage,
                           const lightusd::UsdPrim &instancer,
                           const matrix4d &instancer_world,
                           lusdr::Purpose purpose, double time,
                           const std::vector<std::string> &mask,
                           std::vector<InstanceRT> *instances,
                           std::unordered_map<std::string, uint32_t> *proto_ids,
                           std::vector<ProtoBuildReq> *protos,
                           CurveProtoCollect *curve_inst, RTPreviewStats *stats,
                           // When set, curve placements go here (in `instancer_world`
                           // space) instead of curve_inst->instances -- used to
                           // capture a NESTED instancer's curve placements per
                           // prototype for later flattening. Curve prototypes are
                           // still deduped into curve_inst.
                           std::vector<CurveInstanceRT> *curve_out) {
  if (!PathMatchesMask(instancer.GetPath().str(), mask)) return;
  const std::vector<lightusd::Path> *targets =
      instancer.GetRelationship("prototypes");
  if (!targets || targets->empty()) return;

  // Resolve each prototype target to a live stage prim and reserve its mesh BLAS
  // id (deduped by path + purpose, matching the native-instance path) and, if the
  // prototype has curves, a curve BLAS id (also deduped) — both stored once and
  // instanced via the TLAS rather than baked per instance.
  std::unordered_map<std::string, lightusd::UsdPrim> children_by_name;
  for (const lightusd::UsdPrim &c : instancer.GetChildren())
    children_by_name.emplace(c.GetName(), c);
  std::vector<int32_t> proto_blas(targets->size(), -1);
  std::vector<int32_t> proto_curve(targets->size(), -1);  // CurveProtoCollect idx
  for (size_t pi = 0; pi < targets->size(); ++pi) {
    const lightusd::Path &tp = (*targets)[pi];
    lightusd::UsdPrim proto;
    auto cit = children_by_name.find(tp.name());
    if (cit != children_by_name.end()) proto = cit->second;
    else proto = stage.GetPrimAtPath(tp.str());
    if (!proto.IsValid()) continue;
    const std::string proto_path = proto.GetPath().str();
    const std::string key =
        proto_path + "\x1f" + std::to_string(PurposeBit(purpose));
    auto it = proto_ids->find(key);
    if (it == proto_ids->end()) {
      const uint32_t blas_id = uint32_t(protos->size()) + 1;  // blas[0] = base
      (*proto_ids)[key] = blas_id;
      protos->push_back({proto_path, purpose, blas_id});
      proto_blas[pi] = int32_t(blas_id);
    } else {
      proto_blas[pi] = int32_t(it->second);
    }
    proto_curve[pi] =
        ReserveCurveProto(stage, proto_path, purpose, time, curve_inst);
  }

  // Per-instance arrays. `positions` drives the instance count; the rest default
  // (identity orientation, unit scale, proto 0) when absent or shorter.
  const std::vector<float> positions =
      ReadFloatArrayLazy(instancer, "positions", time);
  if (positions.empty()) return;
  const size_t n = positions.size() / 3;
  const std::vector<int32_t> proto_indices =
      ReadIntArrayLazy(instancer, "protoIndices", time);
  const std::vector<float> orientations =
      ReadFloatArrayLazy(instancer, "orientations", time);
  const std::vector<float> scales = ReadFloatArrayLazy(instancer, "scales", time);
  const std::vector<int64_t> invisible =
      ReadInt64ArrayLazy(instancer, "invisibleIds", time);
  const std::vector<int64_t> inactive =
      ReadInt64ArrayLazy(instancer, "inactiveIds", time);
  const std::vector<int64_t> ids = ReadInt64ArrayLazy(instancer, "ids", time);
  std::unordered_set<int64_t> hidden_set(invisible.begin(), invisible.end());
  hidden_set.insert(inactive.begin(), inactive.end());

  static const float kIdentQuat[4] = {1.0f, 0.0f, 0.0f, 0.0f};  // real-first
  static const float kUnitScale[3] = {1.0f, 1.0f, 1.0f};
  size_t emitted = 0;
  for (size_t i = 0; i < n; ++i) {
    if (PointInstanceHidden(i, n, ids, hidden_set)) continue;
    const int32_t pidx = (i < proto_indices.size()) ? proto_indices[i] : 0;
    if (pidx < 0 || size_t(pidx) >= proto_blas.size()) continue;
    const int32_t blas_id = proto_blas[size_t(pidx)];
    const int32_t curve_idx = proto_curve[size_t(pidx)];
    if (blas_id < 0 && curve_idx < 0) continue;
    const float *q = (orientations.size() >= (i + 1) * 4) ? &orientations[i * 4]
                                                          : kIdentQuat;
    const float *s =
        (scales.size() >= (i + 1) * 3) ? &scales[i * 3] : kUnitScale;
    const matrix4d inst_world =
        InstanceTRS(&positions[i * 3], q, s) * instancer_world;
    float o2w[12];
    Mat4ToObj2World(inst_world, o2w);
    if (blas_id >= 0) {
      InstanceRT inst;
      inst.blas_id = uint32_t(blas_id);
      std::memcpy(inst.o2w, o2w, sizeof(o2w));
      instances->push_back(inst);
    }
    if (curve_idx >= 0 && curve_inst) {
      CurveInstanceRT ci;
      ci.curve_proto_idx = uint32_t(curve_idx);
      std::memcpy(ci.o2w, o2w, sizeof(o2w));
      (curve_out ? *curve_out : curve_inst->instances).push_back(ci);
    }
    emitted++;
  }
  if (stats) {
    stats->point_instancers++;
    stats->point_instances += emitted;
  }
}

// Walk the composed stage, splitting it into (a) base mesh jobs — geometry not
// under any native instance, emitted in world space — and (b) instance
// placements that reference a per-prototype BLAS. Native instances (prims with
// instance_prototype set) and UsdGeomPointInstancer prims are NOT descended
// into; instead each placement is recorded as an InstanceRT and its prototype
// (deduped by path+purpose) is queued for a BLAS build. This keeps each
// prototype's geometry stored once. Honors `mask`.
static bool CollectSceneSplitNode(const lightusd::Stage &stage,
    const lightusd::UsdPrim &prim, const matrix4d &parent_world,
    lusdr::Purpose inherited_purpose, double time,
    const std::vector<std::string> &mask, std::vector<MeshJobCore> *base_jobs,
    std::vector<InstanceRT> *instances,
    std::unordered_map<std::string, uint32_t> *proto_ids,
    std::vector<ProtoBuildReq> *protos, std::vector<CurveJobCore> *curve_jobs,
    CurveProtoCollect *curve_inst, RTPreviewStats *stats,
    const std::unordered_set<std::string> *proto_holders, matrix4d *child_world,
    lusdr::Purpose *child_purpose) {
  if (!prim.IsActive() || prim.GetSpecifier() == lightusd::PrimSpecifier::Class)
    return false;
  // visibility="invisible" prunes the prim and its subtree (parity with the
  // legacy path and UsdGeomImageable).
  if (const lightusd::Value *vv = prim.GetValueAtTime("visibility", time)) {
    if (auto t = vv->as_token()) {
      if (*t == "invisible") return false;
    }
  }
  double dmat[16];
  lightusd::tydra::ComputeLocalTransform(prim, dmat, time);
  const matrix4d local = Mat4FromArray(dmat);
  const bool reset = lightusd::tydra::HasResetXformStack(prim);
  const matrix4d world = reset ? local : (local * parent_world);

  lusdr::Purpose purpose = LocalPurposeCore(prim, inherited_purpose);

  const lightusd::PrimSpec *spec = prim.GetPrimSpec();
  std::string proto_path = spec ? spec->meta().instance_prototype() : std::string();
  // A prototype HOLDER (the target of some instance_prototype) is itself a placed
  // instanceable prim -- Pixar renders every instanceable sibling, including the one
  // composition picked as the prototype source. So emit it as an instance of its OWN
  // geometry (keyed by its own path, the same BLAS its siblings reference) rather
  // than skipping it. Its subtree is the prototype geometry (collected once via
  // CollectProtoJobs), so do not descend. (Without this, one of N instanceable
  // siblings -- e.g. one of isIronwoodA1's two trees -- silently vanished.)
  if (proto_path.empty() && proto_holders &&
      proto_holders->count(prim.GetPath().str())) {
    proto_path = prim.GetPath().str();
  }
  if (!proto_path.empty()) {
    // Native instance (or self-instancing holder): record placement + queue its
    // prototype. Do not descend (the instance proxy's children come from the
    // prototype).
    if (PathMatchesMask(prim.GetPath().str(), mask)) {
      const std::string key =
          proto_path + "\x1f" + std::to_string(PurposeBit(purpose));
      auto it = proto_ids->find(key);
      uint32_t blas_id;
      if (it == proto_ids->end()) {
        blas_id = uint32_t(protos->size()) + 1;  // blas[0] is the base scene
        (*proto_ids)[key] = blas_id;
        protos->push_back({proto_path, purpose, blas_id});
      } else {
        blas_id = it->second;
      }
      float o2w[12];
      Mat4ToObj2World(world, o2w);
      InstanceRT inst;
      inst.blas_id = blas_id;
      std::memcpy(inst.o2w, o2w, sizeof(o2w));
      instances->push_back(inst);
      // Curves under the prototype: place them per native instance via a deduped
      // curve BLAS (the prototype's own copy is collected once as base geometry).
      const int32_t curve_idx =
          ReserveCurveProto(stage, proto_path, purpose, time, curve_inst);
      if (curve_idx >= 0 && curve_inst) {
        CurveInstanceRT ci;
        ci.curve_proto_idx = uint32_t(curve_idx);
        std::memcpy(ci.o2w, o2w, sizeof(o2w));
        curve_inst->instances.push_back(ci);
      }
    }
    return false;
  }

  // UsdGeomPointInstancer: expand into TLAS placements (one BLAS per prototype,
  // shared with the native-instance pool) plus instanced curves. Its children are
  // the prototypes, so do not descend (that would emit each prototype once,
  // un-instanced).
  if (prim.GetTypeName() == "PointInstancer") {
    CollectPointInstancer(stage, prim, world, purpose, time, mask, instances,
                          proto_ids, protos, curve_inst, stats);
    return false;
  }

  if (IsTriangleMeshCore(prim) &&
      PathMatchesMask(prim.GetPath().str(), mask)) {
    MeshJobCore job;
    job.prim = prim;
    job.world = world;
    job.purpose = purpose;
    base_jobs->push_back(std::move(job));
  } else if (curve_jobs &&
             (IsCurvePrimCore(prim) || prim.GetTypeName() == "Points") &&
             PathMatchesMask(prim.GetPath().str(), mask)) {
    CurveJobCore cj;
    cj.prim = prim;
    cj.world = world;
    cj.purpose = purpose;
    curve_jobs->push_back(std::move(cj));
  }
  *child_world = world;
  *child_purpose = purpose;
  return true;
}

// Pre-order walk over the scene (explicit stack: prim nesting comes from the
// file, and the per-prim work above needs a ~12 KB frame).
void CollectSceneSplit(const lightusd::Stage &stage,
                       const lightusd::UsdPrim &prim,
                       const matrix4d &parent_world,
                       lusdr::Purpose inherited_purpose, double time,
                       const std::vector<std::string> &mask,
                       std::vector<MeshJobCore> *base_jobs,
                       std::vector<InstanceRT> *instances,
                       std::unordered_map<std::string, uint32_t> *proto_ids,
                       std::vector<ProtoBuildReq> *protos,
                       std::vector<CurveJobCore> *curve_jobs,
                       CurveProtoCollect *curve_inst, RTPreviewStats *stats,
                       const std::unordered_set<std::string> *proto_holders) {
  struct Item {
    lightusd::UsdPrim prim;
    matrix4d parent_world;
    lusdr::Purpose inherited_purpose;
  };
  std::vector<Item> stack;
  stack.push_back(Item{prim, parent_world, inherited_purpose});
  while (!stack.empty()) {
    const Item item = std::move(stack.back());
    stack.pop_back();
    matrix4d child_world{};
    lusdr::Purpose child_purpose{};
    if (!CollectSceneSplitNode(stage, item.prim, item.parent_world,
        item.inherited_purpose, time, mask, base_jobs, instances, proto_ids,
        protos, curve_jobs, curve_inst, stats, proto_holders, &child_world,
        &child_purpose))
      continue;
    const auto children = item.prim.GetChildren();
    for (auto it = children.rbegin(); it != children.rend(); ++it) {
      stack.push_back(Item{*it, child_world, child_purpose});
    }
  }
}

// Recurse a prototype subtree collecting its NESTED instance placements (nested
// PointInstancer expansions + scenegraph-instanceable instances), recorded in
// prototype-LOCAL space. Each placement references a deduped leaf-prototype BLAS
// queued into the shared proto_ids/protos pool, so deeper nesting is collected on
// later iterations of the proto loop and composed by the TLAS expansion. Mesh-only:
// nested instanced curves are routed to a throwaway collector (their geometry still
// renders once via the per-prototype curve BLAS). Mirrors the instance branches of
// CollectSceneSplit; base meshes are left to CollectProtoJobs.
static bool CollectProtoMeshNestingNode(const lightusd::Stage &stage,
    const lightusd::UsdPrim &prim, const matrix4d &parent_world,
    lusdr::Purpose inherited_purpose, double time,
    const std::vector<std::string> &mask, std::vector<InstanceRT> *nested,
    std::vector<CurveInstanceRT> *nested_curves,
    std::unordered_map<std::string, uint32_t> *proto_ids,
    std::vector<ProtoBuildReq> *protos, CurveProtoCollect *curve_inst,
    RTPreviewStats *stats,
    matrix4d *child_world, lusdr::Purpose *child_purpose) {
  if (!prim.IsActive()) return false;  // inactive prim + its subtree are pruned
  double dmat[16];
  lightusd::tydra::ComputeLocalTransform(prim, dmat, time);
  const matrix4d local = Mat4FromArray(dmat);
  const bool reset = lightusd::tydra::HasResetXformStack(prim);
  const matrix4d world = reset ? local : (local * parent_world);

  lusdr::Purpose purpose = LocalPurposeCore(prim, inherited_purpose);

  // Nested scenegraph instance: record a placement + queue its prototype.
  const lightusd::PrimSpec *spec = prim.GetPrimSpec();
  const std::string proto_path =
      spec ? spec->meta().instance_prototype() : std::string();
  if (!proto_path.empty()) {
    if (PathMatchesMask(prim.GetPath().str(), mask)) {
      const std::string key =
          proto_path + "\x1f" + std::to_string(PurposeBit(purpose));
      auto it = proto_ids->find(key);
      uint32_t blas_id;
      if (it == proto_ids->end()) {
        blas_id = uint32_t(protos->size()) + 1;
        (*proto_ids)[key] = blas_id;
        protos->push_back({proto_path, purpose, blas_id});
      } else {
        blas_id = it->second;
      }
      InstanceRT inst;
      inst.blas_id = blas_id;
      Mat4ToObj2World(world, inst.o2w);
      nested->push_back(inst);
      // Curves under the nested native instance's prototype, placed (proto-local)
      // via a deduped curve BLAS -- flattened with the outer placements later.
      const int32_t curve_idx =
          ReserveCurveProto(stage, proto_path, purpose, time, curve_inst);
      if (curve_idx >= 0 && nested_curves) {
        CurveInstanceRT ci;
        ci.curve_proto_idx = uint32_t(curve_idx);
        std::memcpy(ci.o2w, inst.o2w, sizeof(inst.o2w));
        nested_curves->push_back(ci);
      }
    }
    return false;
  }

  // Nested PointInstancer: reuse the top-level expander, directing its mesh
  // placements into `nested` and curve placements into `nested_curves` (both
  // prototype-local); mesh + curve protos dedup into the shared pools.
  if (prim.GetTypeName() == "PointInstancer") {
    CollectPointInstancer(stage, prim, world, purpose, time, mask, nested,
                          proto_ids, protos, curve_inst, stats, nested_curves);
    return false;
  }

  *child_world = world;
  *child_purpose = purpose;
  return true;
}

// Pre-order walk over a prototype subtree (explicit stack: nesting comes from
// the file).
void CollectProtoMeshNestingRec(
    const lightusd::Stage &stage, const lightusd::UsdPrim &prim,
    const matrix4d &parent_world, lusdr::Purpose inherited_purpose, double time,
    const std::vector<std::string> &mask, std::vector<InstanceRT> *nested,
    std::vector<CurveInstanceRT> *nested_curves,
    std::unordered_map<std::string, uint32_t> *proto_ids,
    std::vector<ProtoBuildReq> *protos, CurveProtoCollect *curve_inst,
    RTPreviewStats *stats,
    const std::unordered_set<std::string> *proto_holders) {
  struct Item {
    lightusd::UsdPrim prim;
    matrix4d parent_world;
    lusdr::Purpose inherited_purpose;
  };
  std::vector<Item> stack;
  stack.push_back(Item{prim, parent_world, inherited_purpose});
  while (!stack.empty()) {
    const Item item = std::move(stack.back());
    stack.pop_back();
    matrix4d child_world{};
    lusdr::Purpose child_purpose{};
    if (!CollectProtoMeshNestingNode(stage, item.prim, item.parent_world,
        item.inherited_purpose, time, mask, nested, nested_curves, proto_ids,
        protos, curve_inst, stats, &child_world, &child_purpose))
      continue;
    const auto children = item.prim.GetChildren();
    for (auto it = children.rbegin(); it != children.rend(); ++it) {
      if (proto_holders && proto_holders->count(it->GetPath().str())) continue;
      stack.push_back(Item{*it, child_world, child_purpose});
    }
  }
}

// Entry: root the nested-instance walk at the prototype's CHILDREN with an identity
// world (the prototype root's own transform is replaced by each outer placement,
// matching CollectProtoJobs). Appends prototype-local placements to `nested`.
void CollectProtoMeshNesting(
    const lightusd::Stage &stage, const std::string &proto_path,
    lusdr::Purpose purpose, double time, const std::vector<std::string> &mask,
    std::vector<InstanceRT> *nested, std::vector<CurveInstanceRT> *nested_curves,
    std::unordered_map<std::string, uint32_t> *proto_ids,
    std::vector<ProtoBuildReq> *protos, CurveProtoCollect *curve_inst,
    RTPreviewStats *stats,
    const std::unordered_set<std::string> *proto_holders) {
  lightusd::UsdPrim proto = stage.GetPrimAtPath(proto_path);
  if (!proto.IsValid()) return;
  for (const lightusd::UsdPrim &child : proto.GetChildren()) {
    if (proto_holders && proto_holders->count(child.GetPath().str())) continue;
    CollectProtoMeshNestingRec(stage, child, matrix4d::identity(), purpose, time,
                               mask, nested, nested_curves, proto_ids, protos,
                               curve_inst, stats, proto_holders);
  }
}

// Pre-pass: gather the paths of native-instance prototype holders (the targets
// of instance_prototype()). Walks the same prims CollectSceneSplit collects as
// base geometry -- it stops at instance proxies and PointInstancers, so its cost
// is one base-graph traversal (no instance multiplicity), not the expanded set.
void CollectPrototypePaths(const lightusd::UsdPrim &root,
                           std::unordered_set<std::string> *out) {
  // Explicit stack (nesting comes from the file); the result is a set, so
  // visit order does not matter.
  std::vector<lightusd::UsdPrim> stack{root};
  while (!stack.empty()) {
    const lightusd::UsdPrim prim = std::move(stack.back());
    stack.pop_back();
    if (!prim.IsActive()) continue;  // inactive prim + its subtree are pruned
    const lightusd::PrimSpec *spec = prim.GetPrimSpec();
    if (spec && !spec->meta().instance_prototype().empty()) {
      out->insert(spec->meta().instance_prototype());
      continue;  // proxy children come from the prototype; don't descend
    }
    if (prim.GetTypeName() == "PointInstancer") continue;
    for (const lightusd::UsdPrim &child : prim.GetChildren())
      stack.push_back(child);
  }
}

// Collect a prototype's mesh jobs in prototype-LOCAL space (the holder prim at
// identity): traverse the holder's children with parent_world = identity, where
// GetChildren() transparently expands any nested instances inline (bounded —
// built once per unique prototype). The instance's world transform is applied
// later by the TLAS.
void CollectProtoJobs(const lightusd::Stage &stage,
                      const std::string &proto_path,
                      lusdr::Purpose start_purpose, double time,
                      std::vector<MeshJobCore> *jobs) {
  lightusd::UsdPrim proto = stage.GetPrimAtPath(proto_path);
  if (!proto.IsValid()) return;
  static const std::vector<std::string> kNoMask;
  // A prototype root is placed at identity (its own transform is replaced by the
  // instance transform), but if the prototype prim IS a Mesh (a PointInstancer
  // prototype can point straight at a Mesh) it must still be collected.
  if (IsTriangleMeshCore(proto)) {
    MeshJobCore job;
    job.prim = proto;
    job.world = matrix4d::identity();
    job.purpose = start_purpose;
    jobs->push_back(std::move(job));
  }
  for (const lightusd::UsdPrim &child : proto.GetChildren()) {
    CollectRTPreviewMeshesCore(stage, child, matrix4d::identity(), start_purpose,
                               time, kNoMask, jobs);
  }
}

// Build one curve prototype into curve BLASes (round hair) in prototype-LOCAL
// space. The instance transform is applied later by the TLAS. Instanced curves
// are treated as round (the common XGen case; per-instance flat/ribbon curves are
// not separated). Returns false only on a LightRT build failure.
// Splits large prototypes into sub-BLASes so the complete transformed prototype
// is never held at once.
bool BuildCurveBlas(const lightusd::Stage &stage,
                    const std::string &proto_path, lusdr::Purpose purpose,
                    double time, const lrt_tri_build_options &build_opts,
                    const lightusd::ValueClipStageLoader &clip_loader,
                    Blas *out, Bounds *local, const Options &opt,
                    std::vector<Blas> *extra_blas = nullptr,
                    std::vector<Bounds> *extra_bounds = nullptr) {
  std::vector<CurveJobCore> curves;
  CollectProtoCurves(stage, proto_path, purpose, time, &curves);
  if (curves.empty()) return true;

  const TriMat curve_mat = ExtractTriMat([] {
    TriInfo t;
    t.base_color = kCurveColor;
    return t;
  }());
  size_t split_segments = SIZE_MAX;
  if (extra_blas) {
    // Keep the larger historical prototype default, but let the same knob used
    // by direct curves tighten prototype BLAS residency for constrained hosts.
    split_segments = opt.curve_chunk ? opt.curve_chunk : kInstancedCurveChunk;

  }
  std::vector<float> batch_points, batch_radii;
  std::vector<uint32_t> batch_first, batch_count;
  size_t batch_segments = 0;
  Bounds prototype_bounds;
  bool have_blas = false;
  const bool compact = opt.mem_profile == Options::MemProfile::Compact &&
                       extra_blas && extra_bounds;

  auto next_blas = [&]() -> Blas * {
    Blas *dst = out;
    if (have_blas) {
      if (!extra_blas || !extra_bounds) return nullptr;
      extra_blas->emplace_back();
      extra_bounds->emplace_back();
      dst = &extra_blas->back();
    }
    dst->mat_table.push_back(curve_mat);
    dst->is_curve = true;
    have_blas = true;
    return dst;
  };
  auto flush = [&]() -> bool {
    if (batch_first.empty()) return true;
    const BuildGate::Slot slot = ReserveCurveBuild(opt, batch_segments);
    if (!slot) return false;
    Blas *dst = next_blas();
    if (!dst) return false;
    lrt_hair_strands hair;
    std::memset(&hair, 0, sizeof(hair));
    hair.points = batch_points.data();
    hair.radius = batch_radii.data();
    hair.strand_first = batch_first.data();
    hair.strand_count = batch_count.data();
    hair.nstrands = batch_first.size();
    hair.npoints = batch_points.size() / 3;
    lrt_result result = LRT_RESULT_OK;
    dst->scene = opt.mem_profile == Options::MemProfile::Speed
                     ? lrt_roundcurve_scene_build(&hair, &build_opts, &result)
                     : lrt_roundcurve_shared_scene_build(&hair, &build_opts, &result);
    if (!dst->scene) return false;
    batch_points.clear();
    batch_radii.clear();
    batch_first.clear();
    batch_count.clear();
    batch_segments = 0;
    return true;
  };

  for (const CurveJobCore &job : curves) {
    CurvePointViewCore point_source;
    if (!ReadCurvePointViewCore(job.prim, time, clip_loader, &point_source))
      continue;
    const std::vector<int32_t> c32 =
        ReadIntArrayLazy(job.prim, "curveVertexCounts", time);
    if (c32.empty()) continue;
    std::vector<int> counts(c32.begin(), c32.end());
    const std::vector<float> widths =
        ReadFloatArrayLazy(job.prim, "widths", time);
    // Materialize at most this source prim plus one bounded batch.  This is
    // important for clip-backed arrays: the view can be borrowed, while the
    // temporary vectors below are released before the next prim is decoded.
    std::vector<float> prim_points, prim_radii;
    std::vector<uint32_t> prim_first, prim_count;
    CubicStrands cubic;
    const std::vector<int> authored_counts = counts;
    if (compact)
      ExtractCubicStrands(job.prim, point_source.view.begin(),
                          point_source.view.size() / 3, counts, widths, job.world, &cubic);
    if (job.prim.GetTypeName() == "HermiteCurves") {
      lightusd::tydra::ValueArrayRead<float> tangents;
      const bool have_tangents = ReadFloatArrayViewLazy(
          job.prim, "tangents", time, &tangents);
      if (have_tangents && tangents.size() == point_source.view.size()) {
        AppendHermiteCurveStrands(
            point_source.view.begin(), tangents.begin(),
            point_source.view.size() / 3, counts, widths,
            opt.hermite_segments, job.world, &prim_points,
            &prim_radii, &prim_first, &prim_count,
            &prototype_bounds);
      } else {
        AppendCurvePolylines(
              job.prim, point_source.view.begin(),
              point_source.view.size() / 3, &counts, widths, opt.hermite_segments,
              job.world, &prim_points, &prim_radii, &prim_first,
            &prim_count, &prototype_bounds);
      }
    } else {
      auto expand = [&](bool store) {
        counts = authored_counts;
        prim_first.clear();
        prim_count.clear();
        AppendCurvePolylines(job.prim, point_source.view.begin(),
                             point_source.view.size() / 3, &counts, widths,
                             opt.hermite_segments, job.world,
                             store ? &prim_points : nullptr,
                             store ? &prim_radii : nullptr, &prim_first,
                             &prim_count, &prototype_bounds);
      };
      // The cubic spans are built from their control points; the polyline gives
      // the bounds only.
      expand(cubic.span_first.empty());
      if (!cubic.span_first.empty() &&
          cubic.strand_span.size() != prim_first.size() + 1)
        expand(true);
    }
    if (!cubic.span_first.empty() && cubic.strand_span.size() == prim_first.size() + 1) {
      const size_t strands = prim_first.size();
      for (size_t s0 = 0; s0 < strands;) {
        size_t s1 = s0 + 1;
        while (s1 < strands && cubic.strand_span[s1 + 1] - cubic.strand_span[s0] <= split_segments)
          ++s1;
        const BuildGate::Slot slot = ReserveCurveBuild(opt, cubic.strand_span[s1] - cubic.strand_span[s0]);
        if (!slot) return false;
        lrt_result err = LRT_RESULT_OK;
        Blas *dst = next_blas();
        dst->scene = BuildCubicScene(cubic, s0, s1, opt.hermite_segments, build_opts, &err);
        if (!dst->scene) {
          std::cerr << "Failed to build curve BLAS (err=" << int(err) << ").\n";
          return false;
        }
        s0 = s1;
      }
      continue;
    }
    for (size_t s = 0; s < prim_first.size(); ++s) {
      const size_t segments = size_t(prim_count[s]) - 1u;
      if (!batch_first.empty() && batch_segments + segments > split_segments &&
          !flush()) {
        std::cerr << "Failed to build curve BLAS.\n";
        return false;
      }
      const uint32_t base = uint32_t(batch_points.size() / 3);
      const size_t pbegin = size_t(prim_first[s]) * 3;
      const size_t pcount = size_t(prim_count[s]) * 3;
      batch_points.insert(batch_points.end(), prim_points.begin() + pbegin,
                         prim_points.begin() + pbegin + pcount);
      const size_t rbegin = prim_first[s];
      batch_radii.insert(batch_radii.end(), prim_radii.begin() + rbegin,
                         prim_radii.begin() + rbegin + prim_count[s]);
      batch_first.push_back(base);
      batch_count.push_back(prim_count[s]);
      batch_segments += segments;
    }
  }
  if (!flush()) {
    std::cerr << "Failed to build curve BLAS.\n";
    return false;
  }
  if (!have_blas) return true;
  *local = prototype_bounds;
  if (extra_bounds) {
    for (Bounds &bound : *extra_bounds) bound = prototype_bounds;
  }
  return true;
}

// Estimate triangles before streaming. Authored meshes use their face counts;
// common generated shapes have fixed topology. Other analytic shapes reserve
// their exact per-job output after tessellation, rather than inventing Mesh arrays.
inline size_t EstimateTrisForJob(const lightusd::UsdPrim &prim,
                                 double time) {
  if (prim.GetTypeName() == "Cube") return 12;
  if (prim.GetTypeName() == "Sphere") {
    size_t triangles = 20;
    for (int level = 0; level < g_sphere_subdivisions; ++level)
      triangles *= 4;
    return triangles;
  }
  const std::vector<int32_t> counts =
      ReadIntArrayLazy(prim, "faceVertexCounts", time);
  size_t est = 0;
  for (int32_t c : counts)
    if (c >= 3) est += size_t(c - 2);
  return est;
}

// Stream a list of (material-resolved) mesh jobs into packed triangle buffers +
// a bounds, in parallel, appending in job order (deterministic). Geometry is
// emitted in each job's `world` space. `purpose_cull` drops purpose-invisible
// triangles at build time (TLAS path).
// Returns false if a memory-cap allocation failure (std::bad_alloc from
// PoolAlloc) interrupted streaming — the caller then aborts the render cleanly
// instead of letting the process get OOM-killed.
template <class FVec, class TVec>
bool StreamMeshJobs(const std::vector<MeshJobCore> &jobs, uint32_t purpose_mask,
                    const lightusd::Stage *stage, double time,
                    bool want_uvs, bool force_uvs, bool purpose_cull, int threads,
                    FVec *out_vertices, TVec *out_tris, FVec *out_tri_uvs,
                    Bounds *out_bounds, RTPreviewStats *out_stats,
                    std::vector<TriMat> *out_mat_table = nullptr,
                    std::vector<lightusd::tydra::LightRtOpenPBRParams>
                        *out_openpbr_table = nullptr,
                    bool want_colors = false, ByteVec *out_tri_colors = nullptr,
                    bool want_normals = false, FVec *out_tri_normals = nullptr,
                    // Indexed geometry (Phase 2b): when both non-null, emit unique
                    // verts + 3 indices/tri here instead of the de-indexed soup
                    // in out_vertices.
                    FVec *out_uverts = nullptr, IdxVec *out_indices = nullptr,
                    // Coarse displacement: per-vertex offset along the smooth normal
                    // by the resolved displacement (texture from tex_pool). disp_scale
                    // == 0 disables it (then renders are byte-identical to before).
                    const std::vector<Texture> *tex_pool = nullptr,
                    float disp_scale = 0.0f,
                    const lightusd::ValueClipStageLoader& clip_loader = {},
                    // Second UV set stream (6 floats/tri, parallel to
                    // out_tri_uvs); filled only when a material uses it.
                    FVec *out_tri_uvs1 = nullptr,
                    bool materialx_needs_texcoord1 = false,
                    const std::vector<MtlxGeomPropRequest>*
                        geomprop_requests = nullptr,
                    FVec* out_tri_geomprops = nullptr,
                    ByteVec* out_tri_geomprops_valid = nullptr,
                    // Per-job triangle count and bounds, in job order (each
                    // job's triangles are one contiguous run of the outputs).
                    std::vector<size_t>* out_job_tri_counts = nullptr,
                    std::vector<Bounds>* out_job_bounds = nullptr) {
  const bool indexed = (out_uverts && out_indices);
  // Normal buffers must remain parallel to triangles even when only some jobs
  // need generated subdivision/analytic normals. Other jobs store flat normals.
  const bool store_normals = out_tri_normals && (want_normals ||
      g_subdivision_level > 0 || std::any_of(jobs.begin(), jobs.end(),
          [](const MeshJobCore &job) {
            return lightusd::tydra::IsAnalyticGeomTypeName(job.prim.GetTypeName());
          }));
  struct R {
    FVec v;
    TVec t;
    FVec uv;
    FVec uv1;
    FVec geomprops;
    ByteVec geomprops_valid;
    ByteVec col;  // per-corner RGBA8 (12 bytes/tri) when want_colors
    FVec nrm;  // per-corner normals (9 floats/tri) when want_normals
    FVec uvv;  // unique verts (3 floats each) when indexed
    IdxVec idx;  // job-local vertex indices (3/tri) when indexed
    Bounds b;
    RTPreviewStats s;
    TriMat mat;  // this job's single material (slim TriStore path only)
    TriMat back_mat;
    bool has_back{false};
    bool has_openpbr{false};
    lightusd::tydra::LightRtOpenPBRParams openpbr;
    SubdCapture subd;  // -subd direct patches (job-local cage triangle ids)
  };
  // -subd direct applies to the flat (FlatTri) stream only; the instanced
  // stream keeps tessellating.
  constexpr bool kFlatStream =
      std::is_same<typename TVec::value_type, FlatTri>::value;
  const bool capture_subd = kFlatStream && SubdDirectEnabled();
  if (capture_subd && out_tris->empty()) SubdAccumReset();
  const unsigned nthreads =
      std::min<unsigned>(WorkerThreadCount(threads),
                         jobs.empty() ? 1u : unsigned(jobs.size()));

  // Reserve the outputs from a triangle upper bound (so the appends never
  // reallocate), then stream in CHUNKS: only one chunk's per-job buffers are held
  // at a time and appended (in job order) into the reserved outputs before the
  // next chunk runs. This keeps the FULL per-job set and the concatenated copy
  // from ever coexisting -- the transient that drove the streaming-phase peak RSS
  // on big multi-mesh scenes (isCoral's base). Byte-identical to the old
  // all-jobs-then-concat: same job-order append, same content.
  size_t est_tris = 0;
  for (const MeshJobCore &job : jobs) est_tris += EstimateTrisForJob(job.prim, time);
  try {
    // Test the pointers directly (not the `indexed` bool) so the compiler's
    // -Wnonnull analysis can prove the dereferenced output is non-null -- it does
    // not propagate `indexed == (out_uverts && out_indices)` to these sites.
    if (out_uverts && out_indices)
      out_indices->reserve(out_indices->size() + est_tris * 3);
    else if (out_vertices)
      out_vertices->reserve(out_vertices->size() + est_tris * 9);
    out_tris->reserve(out_tris->size() + est_tris);
    if (want_uvs) out_tri_uvs->reserve(out_tri_uvs->size() + est_tris * 6);
    if (want_colors && out_tri_colors)
      out_tri_colors->reserve(out_tri_colors->size() + est_tris * 12);
    if (store_normals)
      out_tri_normals->reserve(out_tri_normals->size() + est_tris * 9);
    if (geomprop_requests && !geomprop_requests->empty() &&
        out_tri_geomprops && out_tri_geomprops_valid) {
      if (geomprop_requests->size() > SIZE_MAX / 49 ||
          est_tris > (SIZE_MAX - out_tri_geomprops->size()) /
                         (geomprop_requests->size() * 12) ||
          est_tris > (SIZE_MAX - out_tri_geomprops_valid->size()) /
                         geomprop_requests->size())
        return false;
      const size_t values_per_triangle = geomprop_requests->size() * 12;
      const size_t bytes_per_triangle = geomprop_requests->size() * 49;
      if (est_tris > SIZE_MAX / bytes_per_triangle)
        return false;
      const size_t geomprop_bytes = est_tris * bytes_per_triangle;
      std::string geomprop_budget_error;
      if (MemBudget::Get().WouldExceed(geomprop_bytes,
                                       &geomprop_budget_error)) {
        std::cerr << "Aborting geomprop triangle stream: "
                  << geomprop_budget_error << ".\n";
        return false;
      }
      out_tri_geomprops->reserve(out_tri_geomprops->size() +
                                 est_tris * values_per_triangle);
      out_tri_geomprops_valid->reserve(out_tri_geomprops_valid->size() +
                                       est_tris * geomprop_requests->size());
    }
  } catch (const std::bad_alloc &) {
    return false;
  }

  std::vector<R> results(jobs.size());
  std::atomic<bool> oom{false};
  const size_t njobs = jobs.size();
  const size_t chunk = std::max<size_t>(size_t(nthreads) * 2u, 1u);
  // The weights come from a walk of the whole stage: only for jobs that use them.
  const bool any_blend = std::any_of(jobs.begin(), jobs.end(), [](const MeshJobCore &job) {
    return job.prim.GetRelationship("skel:blendShapeTargets") != nullptr;
  });
  const std::unordered_map<std::string, float> blend_weights =
      stage && any_blend ? GatherBlendShapeWeightsCore(*stage, time)
                         : std::unordered_map<std::string, float>();
  try {
    for (size_t cstart = 0;
         cstart < njobs && !oom.load(std::memory_order_relaxed);
         cstart += chunk) {
      const size_t cend = std::min(cstart + chunk, njobs);
      std::atomic<size_t> cursor{cstart};
      // A bad_alloc must be caught INSIDE each worker thread (an exception
      // escaping a std::thread calls std::terminate); it signals the cap was hit.
      auto worker = [&]() {
        lightusd::EvalOptions evaluation;
        evaluation.time = lightusd::TimeQuery::Numeric(time);
        evaluation.follow_connections = false;
        evaluation.clip_stage_loader = clip_loader;
        evaluation.clip_stage_cache =
            std::make_shared<lightusd::ValueClipStageCache>();
        try {
          for (;;) {
            const size_t i = cursor.fetch_add(1, std::memory_order_relaxed);
            if (i >= cend || oom.load(std::memory_order_relaxed)) break;
            const MeshJobCore &job = jobs[i];
            R &r = results[i];
            uint32_t jvb = 0;  // job-local vertex base (indices rebased at concat)
            struct CaptureScope {
              explicit CaptureScope(SubdCapture *c) { t_subd_capture = c; }
              ~CaptureScope() { t_subd_capture = nullptr; }
            } capture_scope(capture_subd ? &r.subd : nullptr);
            AddRTPreviewMeshCore(
                job.prim, stage, &blend_weights, job.world, job.purpose,
                purpose_mask, time,
                job.base_color, job.tex_id, job.normal_tex_id, job.roughness,
                job.metallic, job.rough_tex, job.metal_tex, job.emission,
                job.emission_tex_id, job.occlusion, job.occ_tex,
                job.opacity_tex, job.opacity_threshold, job.clearcoat,
                job.clearcoat_roughness, job.clearcoat_tex,
                job.clearcoat_rough_tex, job.specular_color,
                job.specular_tex_id, job.ior, job.use_specular_workflow,
                job.uv_xforms,
                want_uvs, force_uvs, &r.v, &r.t, &r.uv, &r.b, &r.s,
                job.uv_primvar,
                job.subset_faces.empty() ? nullptr : &job.subset_faces,
                purpose_cull, &r.mat,
                job.opacity, want_colors, &r.col, store_normals, &r.nrm,
                indexed ? &r.uvv : nullptr, indexed ? &r.idx : nullptr,
                indexed ? &jvb : nullptr, job.displacement,
                job.displacement_tex.id, job.displacement_tex.ch, tex_pool,
                disp_scale, job.displacement_tex.scale,
                job.displacement_tex.bias, &evaluation, job.opacity_presence,
                (want_uvs && out_tri_uvs1) ? &r.uv1 : nullptr,
                job.uv_primvar1, materialx_needs_texcoord1,
                geomprop_requests, &r.geomprops, &r.geomprops_valid,
                want_normals, job.tex_id_is_coat_color_fallback,
                job.has_openpbr
                    ? Vec3{job.openpbr.coatColor[0], job.openpbr.coatColor[1],
                           job.openpbr.coatColor[2]}
                    : Vec3{1.0f, 1.0f, 1.0f},
                job.color_primvar);
            r.mat.capture_prim_id = CapturePrimId(job.prim.GetPath().str());
            r.mat.capture_material_id = CaptureMaterialId(job.material_path);
            if (!r.uv1.empty()) {
              // Material lanes (RtTexUvLane) -> CPU shader lane slots.
              static const std::pair<uint32_t, uint32_t> kLaneMap[] = {
                  {kRtTexUvBase, kUvLaneDiffuse},
                  {kRtTexUvEmissive, kUvLaneEmissive},
                  {kRtTexUvNormal, kUvLaneNormal},
                  {kRtTexUvRoughness, kUvLaneRough},
                  {kRtTexUvMetallic, kUvLaneMetal},
                  {kRtTexUvOcclusion, kUvLaneOcc},
                  {kRtTexUvOpacity, kUvLaneOpacity},
                  {kRtTexUvCoatWeight, kUvLaneClearcoat},
                  {kRtTexUvCoatRoughness, kUvLaneClearcoatRough},
                  {kRtTexUvSpecular, kUvLaneSpecular}};
              for (const auto &m : kLaneMap)
                SetUvLaneSlot(&r.mat.uv_lane_slot, m.second,
                              RtTexUvSet(job.uv_set_bits, m.first) ? 1u : 0u);
            }
            r.has_openpbr = job.has_openpbr;
            r.mat.is_preview_surface = job.is_preview_surface ? 1 : 0;
            r.mat.fallback_material = job.fallback_material;
            r.openpbr = job.openpbr;
            if (job.back_material) {
              r.back_mat = TriMatFromResolved(*job.back_material);
              r.back_mat.capture_prim_id = r.mat.capture_prim_id;
              r.back_mat.capture_material_id =
                  CaptureMaterialId(job.back_material->material_path);
              r.has_back = true;
              if constexpr (std::is_same<typename TVec::value_type,
                                         FlatTri>::value) {
                // An explicit back-face binding makes that side visible even
                // when doubleSided was otherwise false.
                for (FlatTri &ft : r.t) ft.double_sided = 1;
              }
              r.mat.double_sided = 1;
              r.back_mat.double_sided = 1;
            }
          }
        } catch (const std::bad_alloc &) {
          oom.store(true, std::memory_order_relaxed);
        }
      };
      const unsigned cn =
          std::min<unsigned>(nthreads, unsigned(cend - cstart));
      if (cn <= 1) {
        worker();
      } else {
        std::vector<std::thread> pool;
        pool.reserve(cn);
        for (unsigned t = 0; t < cn; ++t) pool.emplace_back(worker);
        for (std::thread &th : pool) th.join();
      }
      if (oom.load(std::memory_order_relaxed)) break;
      // Append this chunk in job order into the (reserved) outputs; free as we go.
      for (size_t i = cstart; i < cend; ++i) {
        R &r = results[i];
        // Direct pointer test (== indexed) so -Wnonnull can prove the appends below
        // dereference non-null outputs.
        if (out_uverts && out_indices) {
          // Rebase this job's local vertex indices by the BLAS-global vertex
          // count, then append its unique verts. Byte-identical triangle set to
          // the soup path (same vertices, same per-tri order).
          const uint32_t base = uint32_t(out_uverts->size() / 3);
          out_uverts->insert(out_uverts->end(), r.uvv.begin(), r.uvv.end());
          for (uint32_t id : r.idx) out_indices->push_back(base + id);
        } else if (out_vertices) {
          out_vertices->insert(out_vertices->end(), r.v.begin(), r.v.end());
        }
        uint32_t job_mat = 0;
        // Slim store: assign each of this job's triangles a global material id and
        // append the job's material to the shared table (one entry per job). Both
        // the instanced (TriStore) and flat (FlatTri) slim records carry a mat_id.
        if constexpr (std::is_same<typename TVec::value_type, TriStore>::value ||
                      std::is_same<typename TVec::value_type, FlatTri>::value) {
          if (out_mat_table) {
            if (out_openpbr_table && r.has_openpbr) {
              r.mat.openpbr_id = uint32_t(out_openpbr_table->size());
              out_openpbr_table->push_back(r.openpbr);
            }
            const uint32_t mid = uint32_t(out_mat_table->size());
            if (r.has_back) {
              r.mat.backface_id = mid + 1;
              if (out_openpbr_table && jobs[i].back_material->has_openpbr) {
                r.back_mat.openpbr_id = uint32_t(out_openpbr_table->size());
                out_openpbr_table->push_back(jobs[i].back_material->openpbr);
              }
            }
            out_mat_table->push_back(r.mat);
            if (r.has_back) out_mat_table->push_back(r.back_mat);
            if constexpr (std::is_same<typename TVec::value_type, FlatTri>::value)
              for (auto &ts : r.t) ts.mat_id = mid;
            else
              job_mat = mid;
          }
        }
        if (capture_subd && r.subd.active) SubdAccumAppend(&r.subd, out_tris->size());
        if constexpr (std::is_same<typename TVec::value_type, TriStore>::value)
          out_tris->Append(TriStore{job_mat}, r.t.size());
        else
          out_tris->insert(out_tris->end(), r.t.begin(), r.t.end());
        if (want_uvs)
          out_tri_uvs->insert(out_tri_uvs->end(), r.uv.begin(), r.uv.end());
        if (want_uvs && out_tri_uvs1)
          out_tri_uvs1->insert(out_tri_uvs1->end(), r.uv1.begin(), r.uv1.end());
        if (want_colors && out_tri_colors)
          out_tri_colors->insert(out_tri_colors->end(), r.col.begin(),
                                 r.col.end());
        if (store_normals)
          out_tri_normals->insert(out_tri_normals->end(), r.nrm.begin(),
                                  r.nrm.end());
        if (geomprop_requests && out_tri_geomprops && out_tri_geomprops_valid) {
          out_tri_geomprops->insert(out_tri_geomprops->end(),
                                    r.geomprops.begin(), r.geomprops.end());
          out_tri_geomprops_valid->insert(out_tri_geomprops_valid->end(),
                                          r.geomprops_valid.begin(),
                                          r.geomprops_valid.end());
        }
        MergeBounds(out_bounds, r.b);
        MergeStats(out_stats, r.s);
        if (out_job_tri_counts) out_job_tri_counts->push_back(r.t.size());
        if (out_job_bounds) out_job_bounds->push_back(r.b);
        FVec().swap(r.v);
        r.t = TVec();
        FVec().swap(r.uv);
        FVec().swap(r.geomprops);
        ByteVec().swap(r.geomprops_valid);
        ByteVec().swap(r.col);
        FVec().swap(r.nrm);
        FVec().swap(r.uvv);
        IdxVec().swap(r.idx);
      }
    }
  } catch (const std::bad_alloc &) {
    return false;
  }
  if (oom.load(std::memory_order_relaxed)) return false;
  return true;
}

// Expand `g` by a local AABB transformed by a 3x4 object->world (8 corners).
void ExpandBoundsByTransformedO2W(Bounds *g, const Bounds &local,
                                  const float o2w[12]) {
  if (!local.valid) return;
  for (int c = 0; c < 8; ++c) {
    Vec3 corner{(c & 1) ? local.hi.x : local.lo.x,
                (c & 2) ? local.hi.y : local.lo.y,
                (c & 4) ? local.hi.z : local.lo.z};
    Expand(g, TransformPointO2W(o2w, corner));
  }
}

// (Re)stream triangles at `time` and (re)build the BVH. Safe to call repeatedly
// (e.g. once per animation frame): frees the previous BVH and clears the
// previous geometry first. Honors ctx.opt.mask. Geometry/transforms are
// evaluated at `time` (NaN = default value). When the composed scene has native
// instances, builds a two-level BVH (per-prototype BLAS + TLAS) so instanced
// geometry is stored once; otherwise builds a single flat scene (byte-identical
// to the historical path).
static bool HasVolumePrim(const lightusd::UsdPrim &root) {
  std::vector<lightusd::UsdPrim> stack{root};  // explicit: depth from the file
  while (!stack.empty()) {
    const lightusd::UsdPrim prim = std::move(stack.back());
    stack.pop_back();
    if (!prim.IsActive()) continue;
    if (prim.GetTypeName() == "Volume") return true;
    for (const auto &child : prim.GetChildren()) stack.push_back(child);
  }
  return false;
}

static bool HasVolumePrim(const lightusd::Stage &stage) {
  for (const auto &root : stage.GetRootPrims())
    if (HasVolumePrim(root)) return true;
  return false;
}

// The material `path`, everything below it, and what those prims connect to.
static void CollectMaterialPrims(const lightusd::Stage &stage, const std::string &path,
                                 std::unordered_set<const lightusd::PrimSpec *> *out) {
  std::vector<lightusd::UsdPrim> stack{stage.GetPrimAtPath(path)};
  while (!stack.empty()) {
    const lightusd::UsdPrim prim = std::move(stack.back());
    stack.pop_back();
    const lightusd::PrimSpec *spec = prim.IsValid() ? prim.GetPrimSpec() : nullptr;
    if (!spec || !out->insert(spec).second) continue;
    for (const lightusd::UsdPrim &child : prim.GetChildren()) stack.push_back(child);
    if (!spec->has_connections()) continue;
    for (const std::string &name : prim.GetPropertyNames())
      if (const std::vector<lightusd::Path> *targets = spec->connection(name))
        for (const lightusd::Path &target : *targets)
          stack.push_back(stage.GetPrimAtPath(target.prim_path()));
  }
}

// Drop the properties of geometry and material prims, which extraction has
// consumed. Later readers (lights, volumes, cameras, render settings, id maps)
// need the transforms above them, and paths and types, which stay.
static void ReleaseConsumedPrims(lightusd::Stage *stage) {
  const lightusd::Layer *layer = stage->GetRootLayer();
  if (!layer) return;
  bool keep_shaders = false;  // a light input may be connected to one
  std::unordered_set<const lightusd::PrimSpec *> kept;  // volumes read theirs later
  for (const lightusd::PrimSpec &prim : layer->prims()) {
    const std::string &type = prim.type_name();
    if (type == "Volume") {
      const std::string material =
          lightusd::GetInheritedBoundMaterialPath(*stage, prim.path().str());
      if (!material.empty()) CollectMaterialPrims(*stage, material, &kept);
    }
    if (type.size() >= 5 && type.compare(type.size() - 5, 5, "Light") == 0 &&
        prim.has_connections())
      keep_shaders = true;
  }
  stage->ReleasePrimProperties([&](const lightusd::PrimSpec &prim) {
    const std::string &type = prim.type_name();
    if (type == "Material" || type == "Shader") return !keep_shaders && !kept.count(&prim);
    if (type != "Mesh" && type != "BasisCurves") return false;
    for (uint32_t child : prim.child_indices()) {
      const lightusd::PrimSpec *c = layer->prim(child);
      if (!c || c->type_name() != "GeomSubset") return false;
    }
    return true;
  });
}

// A mesh job whose streamed triangles can change over time without its world
// matrix changing: any time-sampled property on the mesh (or its GeomSubset),
// a time-sampled primvar on an ancestor (constant primvars inherit), skinning
// (a skel:skeleton binding on it or an ancestor, or a SkelRoot ancestor) or
// blend shapes. Conservative: such jobs are re-streamed each frame.
static bool MeshJobDeforms(const MeshJobCore &job) {
  auto has_samples = [](const lightusd::UsdPrim &prim) {
    for (const std::string &name : prim.GetPropertyNames())
      if (prim.HasTimeSamples(name)) return true;
    return false;
  };
  if (job.prim && has_samples(job.prim)) return true;
  if (job.bind_prim && has_samples(job.bind_prim)) return true;
  for (lightusd::UsdPrim p = job.prim; p; p = p.GetParent()) {
    if (p.GetTypeName() == "SkelRoot") return true;
    // Constant primvars (displayColor, ...) inherit from ancestors.
    for (const std::string &name : p.GetPropertyNames())
      if (name.rfind("primvars:", 0) == 0 && p.HasTimeSamples(name)) return true;
    for (const char *rel : {"skel:skeleton", "skel:blendShapeTargets"}) {
      const std::vector<lightusd::Path> *targets = p.GetRelationship(rel);
      if (targets && !targets->empty()) return true;
    }
  }
  return false;
}

// Whether the flat -frames update can handle every time-varying value of the
// stage: no value clips, and no time samples on materials, shaders or
// GeomSubsets (materials are resolved once and kept across frames).
static bool StageAllowsFlatFrameUpdate(const RenderContext &ctx) {
  if (ctx.stage.HasValueClips()) return false;
  std::vector<lightusd::UsdPrim> stack;
  for (const lightusd::UsdPrim &root : ctx.stage.GetRootPrims()) stack.push_back(root);
  while (!stack.empty()) {
    const lightusd::UsdPrim prim = stack.back();
    stack.pop_back();
    const std::string &type = prim.GetTypeName();
    if (type == "Material" || type == "Shader" || type == "NodeGraph" ||
        type == "GeomSubset") {
      for (const std::string &name : prim.GetPropertyNames())
        if (prim.HasTimeSamples(name)) return false;
    }
    for (const lightusd::UsdPrim &c : prim.GetChildren()) stack.push_back(c);
  }
  return true;
}

// The flat path's triangle stream, shared by the full build and the -frames
// update so both stream with identical options. Outputs are appended.
struct FlatStreamOut {
  std::vector<float> *vertices;
  std::vector<FlatTri> *tris;
  std::vector<float> *uvs;
  std::vector<float> *uvs1;  // nullptr when no material reads a second UV set
  Bounds *bounds;
  RTPreviewStats *stats;
  std::vector<TriMat> *mats;
  std::vector<lightusd::tydra::LightRtOpenPBRParams> *openpbr;
  ByteVec *colors;
  std::vector<float> *normals;
  std::vector<float> *geomprops;
  ByteVec *geomprops_valid;
  std::vector<size_t> *job_tri_counts;
  std::vector<Bounds> *job_bounds;
};

static bool FlatStreamWantsUv1(const RenderContext &ctx,
                               const std::vector<MeshJobCore> &jobs) {
  return lusdview::MaterialXSurfaceRuntimeNeedsTexcoordIndex(ctx.opt.mtlx_runtime.get(), 1) ||
         std::any_of(jobs.begin(), jobs.end(),
                     [](const MeshJobCore &j) { return j.uv_set_bits != 0; });
}

static bool StreamFlatJobs(RenderContext &ctx, const std::vector<MeshJobCore> &jobs,
                           double time, bool want_colors, const FlatStreamOut &o) {
  const Options &opt = ctx.opt;
  const bool want_uvs = opt.mtlx_runtime || !ctx.textures.empty();
  const float disp_scale = opt.displace ? opt.displace_scale : 0.0f;
  return StreamMeshJobs(jobs, opt.purpose_mask, &ctx.stage, time, want_uvs,
                        opt.mtlx_runtime != nullptr,
                        /*purpose_cull=*/false, opt.threads, o.vertices, o.tris, o.uvs,
                        o.bounds, o.stats, o.mats, o.openpbr, want_colors, o.colors,
                        opt.smooth, o.normals,
                        /*out_uverts=*/static_cast<std::vector<float> *>(nullptr),
                        /*out_indices=*/static_cast<IdxVec *>(nullptr),
                        &ctx.textures, disp_scale, ctx.clip_stage_loader, o.uvs1,
                        lusdview::MaterialXSurfaceRuntimeNeedsTexcoordIndex(
                            opt.mtlx_runtime.get(), 1),
                        &ctx.mtlx_geomprop_requests, o.geomprops, o.geomprops_valid,
                        o.job_tri_counts, o.job_bounds);
}

// Replace the per-corner normals (36 bytes per triangle) and colors (12) of a
// BLAS by a table of the distinct corners and three indices per triangle. The
// values are kept bit for bit. Meshes share most corners between triangles, which
// leaves 16 to 20 bytes; a BLAS that would not get smaller stays as it is.
static void PackBlasCorners(Blas *b) {
  const size_t nt = b->tris.size(), nc = nt * 3;
  if (b->is_curve || nt == 0 || b->tri_normals.size() != nt * 9 || nc >= 0xffffffffu) return;
  const bool colors = b->tri_colors.size() == nt * 12;
  struct Corner {
    uint32_t w[4];  // normal bits, color
  };
  auto corner = [&](size_t i) {
    Corner c{};
    std::memcpy(c.w, &b->tri_normals[i * 3], 12);
    if (colors) std::memcpy(&c.w[3], &b->tri_colors[i * 4], 4);
    return c;
  };
  auto hash = [](const Corner &c) {
    uint64_t h = 0;
    for (uint32_t w : c.w) {
      h = (h ^ w) * 0x9E3779B97F4A7C15ull;
      h ^= h >> 29;
    }
    return size_t(h);
  };
  constexpr uint32_t kEmpty = 0xffffffffu;
  // Bytes: 48 (36 without colors) per triangle now; 12 for indices (at most) and
  // 16 (12) per distinct corner after. Stop where that no longer saves anything.
  const size_t limit = nt * 2;
  try {
    std::vector<Corner> values;
    values.reserve(nt / 2 + 16);
    size_t cap = 64;
    while (cap < nt) cap *= 2;
    std::vector<uint32_t> table(cap, kEmpty);
    IdxVec index(nc);
    for (size_t i = 0; i < nc; ++i) {
      const Corner c = corner(i);
      size_t at = hash(c) & (cap - 1);
      while (table[at] != kEmpty && std::memcmp(&values[table[at]], &c, sizeof(c)) != 0)
        at = (at + 1) & (cap - 1);
      if (table[at] != kEmpty) {
        index[i] = table[at];
        continue;
      }
      if (values.size() >= limit) return;
      index[i] = table[at] = uint32_t(values.size());
      values.push_back(c);
      if (values.size() * 3 > cap * 2) {
        cap *= 2;
        table.assign(cap, kEmpty);
        for (size_t v = 0; v < values.size(); ++v) {
          size_t to = hash(values[v]) & (cap - 1);
          while (table[to] != kEmpty) to = (to + 1) & (cap - 1);
          table[to] = uint32_t(v);
        }
      }
    }
    std::vector<uint32_t>().swap(table);
    const size_t nv = values.size();
    const bool small = nv <= (size_t(1) << 21);
    if (small) {
      IdxVec packed(nt * 2);
      for (size_t t = 0; t < nt; ++t) {
        const uint64_t w = uint64_t(index[t * 3]) | uint64_t(index[t * 3 + 1]) << 21 |
                           uint64_t(index[t * 3 + 2]) << 42;
        packed[t * 2] = uint32_t(w);
        packed[t * 2 + 1] = uint32_t(w >> 32);
      }
      index.swap(packed);
    }
    FloatVec normals(nv * 3);
    IdxVec rgba(colors ? nv : 0);
    for (size_t v = 0; v < nv; ++v) {
      std::memcpy(&normals[v * 3], values[v].w, 12);
      if (colors) rgba[v] = values[v].w[3];
    }
    b->corner_normals.swap(normals);
    b->corner_colors.swap(rgba);
    b->corner_index.swap(index);
    b->corner_index21 = small;
    FloatVec().swap(b->tri_normals);
    if (colors) ByteVec().swap(b->tri_colors);
  } catch (const std::bad_alloc &) {
    // Over -maxMem while packing: the arrays as streamed still work.
  }
}

bool ExtractAndBuildBVH(RenderContext &ctx, double time,
                        const std::function<void()> &scene_collected) {
  const Options &opt = ctx.opt;
  ctx.flat_frame = FlatFrameCache();
  ctx.frame_time = time;
  g_display_primvar_time.store(time, std::memory_order_relaxed);
  if (ctx.tlas) {
    lrt_tlas_free(ctx.tlas);
    ctx.tlas = nullptr;
  }
  if (ctx.scene) {
    lrt_tri_scene_free(ctx.scene);
    ctx.scene = nullptr;
  }
  ctx.vertices.clear();
  ctx.tris.clear();
  SubdAccumReset();
  SubdAccumFinalize(false);  // drop the previous frame's patch scene
  ctx.flat_mats.clear();
  ctx.flat_openpbr_mats.clear();
  ctx.textures.clear();
  ctx.tri_uvs.clear();
  ctx.tri_uvs1.clear();
  ctx.tri_geomprops.clear();
  ctx.tri_geomprops_valid.clear();
  ctx.tri_colors.clear();
  ctx.tri_normals.clear();
  ctx.blas.clear();
  ctx.instances.clear();
  ctx.use_tlas = false;
  ctx.bounds = Bounds();
  ctx.stats = RTPreviewStats();
  ctx.direct.ellipses.reset();
  ctx.direct.ellipse_chunks.clear();
  ctx.direct.gsplat_scene.reset();
  ctx.direct.gsplat_tracer.reset();
  ctx.triangle_chunks.clear();
  ctx.direct.ClearCurveTree();
  ctx.direct.round_curve_chunks.clear();
  ctx.direct.flat_curve_chunks.clear();
  ctx.direct.ribbon_chunks.clear();
  ctx.direct.rfribbon_chunks.clear();
  const bool want_openpbr =
      opt.material_shading == Options::MaterialShading::LightRtBsdf;

  const auto stream_t0 = std::chrono::steady_clock::now();
  std::vector<MeshJobCore> base_jobs;
  std::vector<InstanceRT> instances;
  std::unordered_map<std::string, uint32_t> proto_ids;
  std::vector<ProtoBuildReq> protos;
  std::vector<CurveJobCore> curve_jobs;
  CurveProtoCollect curve_inst;
  // Gather native-instance prototype holders up front so the base-geometry
  // traversal can skip them (they are rendered via their instance proxies).
  std::unordered_set<std::string> proto_holders;
  lightusd::tydra::CollectPrototypePaths(ctx.stage, &proto_holders);
  for (const lightusd::UsdPrim &root : ctx.stage.GetRootPrims()) {
    CollectSceneSplit(ctx.stage, root, matrix4d::identity(),
                      lusdr::Purpose::Default, time, opt.mask, &base_jobs,
                      &instances, &proto_ids, &protos, &curve_jobs, &curve_inst,
                      &ctx.stats, &proto_holders);
  }
  if (scene_collected) scene_collected();
  if (opt.gsplat_cycles) {
    // Cycles splat kernel in a mixed scene: no disc carriers; the splats are
    // traced stochastically on every ray by the CPU integrator.
    AttachGSplatCyclesToDirect(ctx.stage, time, opt.gsplat_srgb, &ctx.direct,
                               opt.camera, opt.gsplat_motion_steps);
  } else if (!BuildCoreGaussianEllipses(ctx.stage, ctx, time)) {
    return false;
  }
  // Curves (BasisCurves/HermiteCurves/NurbsCurves, plus any baked from curve-prototype
  // instancers) build into ctx.direct as LightRT hair scenes; RenderImage traces
  // them via the DirectScene path in both the flat and TLAS render modes.
  FinishPhase(ctx, "scene load");
  // proto_nested[i] = prototype i's nested-instance placements (prototype-local,
  // referencing other prototype BLASes). `protos` GROWS here as nested prototypes
  // are queued, so iterate by index and copy path/purpose first: collecting can
  // reallocate `protos`. Done before any curve is built, so that the memory
  // check below knows the curves of nested prototypes too.
  std::vector<std::vector<InstanceRT>> proto_nested;
  std::vector<std::vector<CurveInstanceRT>> proto_nested_curves;
  for (size_t i = 0; i < protos.size(); ++i) {
    const std::string ppath = protos[i].path;
    const lusdr::Purpose ppurpose = protos[i].purpose;
    std::vector<InstanceRT> nested;
    std::vector<CurveInstanceRT> nested_curves;
    CollectProtoMeshNesting(ctx.stage, ppath, ppurpose, time, opt.mask, &nested,
                            &nested_curves, &proto_ids, &protos, &curve_inst,
                            &ctx.stats, &proto_holders);
    proto_nested.push_back(std::move(nested));
    proto_nested_curves.push_back(std::move(nested_curves));
  }
  if (!curve_jobs.empty() || !curve_inst.protos.empty()) {
    CurveCensus census;
    for (const CurveJobCore &j : curve_jobs) census.Add(j.prim, time, opt, false);
    for (const ProtoBuildReq &p : curve_inst.protos) {
      std::vector<CurveJobCore> jobs;
      CollectProtoCurves(ctx.stage, p.path, p.purpose, time, &jobs);
      for (const CurveJobCore &j : jobs) census.Add(j.prim, time, opt, true);
    }
    if (!PlanCurveMemory(ctx, census)) return false;
  }
  if (!BuildCoreCurves(ctx, curve_jobs, time)) return false;
  FinishPhase(ctx, "direct curves");
  ctx.stats.curve_strands = 0;
  for (const CurveJobCore &cj : curve_jobs)
    if (IsCurvePrimCore(cj.prim)) ++ctx.stats.curve_strands;
  // Curve extraction has copied the render-ready data into ctx.direct. The
  // authored prim handles/world transforms are no longer needed by this build
  // phase; releasing them before mesh material/BLAS work avoids carrying one
  // scene-wide job table alongside the acceleration data.
  std::vector<CurveJobCore>().swap(curve_jobs);
  const auto mesh_stream_t0 = std::chrono::steady_clock::now();

  lrt_tri_build_options build_opts;
  std::memset(&build_opts, 0, sizeof(build_opts));
  build_opts.quality = opt.quality;
  build_opts.layout = LRT_TRI_LAYOUT_AUTO;
  build_opts.max_leaf_size = 0;
  build_opts.num_threads = WorkerThreadCount(opt.threads);

  // Embedded textures: if the input is a .usdz package, open it so material
  // resolution can pull packed textures from the archive (else nullptr -> the
  // texture cache falls back to the filesystem).
  lightusd::USDZReader usdz_archive;
  const lightusd::USDZReader *usdz_ptr = nullptr;
  {
    const std::string &in = opt.input;
    if (in.size() >= 5 && in.compare(in.size() - 5, 5, ".usdz") == 0 &&
        usdz_archive.OpenFile(in)) {
      usdz_ptr = &usdz_archive;
    }
  }

  // -------------------------------------------------------------------------
  // Flat path: no native instances and no instanced curve prototypes. Identical
  // to the historical single-scene build (preserves byte-for-byte renders of
  // self-contained scenes).
  // -------------------------------------------------------------------------
  if (instances.empty() && curve_inst.instances.empty()) {
    ctx.stats.meshes = base_jobs.size();
    {
      TextureCache tc;
      tc.textures = &ctx.textures;
      tc.base_dir = opt.asset_base_dir.empty() ? DirName(opt.input)
                                               : opt.asset_base_dir;
      tc.usdz = usdz_ptr;
      tc.options = &opt;
      tc.degraded_materials = &ctx.stats.degraded_materials;
      tc.unsupported_mtlx = &ctx.stats.unsupported_mtlx;
      tc.material_diagnostic_examples = &ctx.stats.material_diagnostic_examples;
      tc.missing_textures = &ctx.stats.missing_textures;
      tc.texture_mip_fallbacks = &ctx.stats.texture_mip_fallbacks;
      std::unordered_map<std::string, ResolvedMat> mat_cache;
      // Per-face GeomSubset materials: split subset-bound meshes into one job
      // per subset BEFORE resolution, so each job resolves its own material.
      ExpandGeomSubsetJobsCore(ctx.stage, time, &base_jobs);
      ctx.stats.meshes = base_jobs.size();
      ConvertMaterialsAhead(ctx.stage, {&base_jobs}, opt.threads, &tc);
      for (MeshJobCore &job : base_jobs) {
        ResolveMeshMaterialCached(ctx.stage, job.prim, tc, mat_cache, &job);
      }
    }
    UpdateTextureStats(ctx.textures, &ctx.stats);
    bool want_colors = false;
    for (const MeshJobCore &j : base_jobs)
      if (j.vertex_color) { want_colors = true; break; }
    std::vector<size_t> job_tri_counts;
    std::vector<Bounds> job_bounds;
    const FlatStreamOut fo{&ctx.vertices, &ctx.tris, &ctx.tri_uvs,
                           FlatStreamWantsUv1(ctx, base_jobs) ? &ctx.tri_uvs1 : nullptr,
                           &ctx.bounds, &ctx.stats, &ctx.flat_mats,
                           want_openpbr ? &ctx.flat_openpbr_mats : nullptr,
                           &ctx.tri_colors, &ctx.tri_normals, &ctx.tri_geomprops,
                           &ctx.tri_geomprops_valid, &job_tri_counts, &job_bounds};
    if (!StreamFlatJobs(ctx, base_jobs, time, want_colors, fo)) {
      std::cerr << "Aborting: triangle stream exceeded memory cap "
                << MemBudget::GiB(MemBudget::Get().Cap())
                << ".\n  Raise -maxMem, restrict with -mask, or lower -complexity.\n";
      return false;
    }
    const auto stream_t1 = std::chrono::steady_clock::now();
    ctx.stream_seconds =
        std::chrono::duration<double>(stream_t1 - stream_t0).count();
    ctx.stats.build_seconds = ctx.stream_seconds;
    ctx.stats.packed_triangle_bytes =
        uint64_t(ctx.vertices.size()) * sizeof(float);
    const bool have_curves = ctx.direct.points || ctx.direct.has_round_curves() ||
                             ctx.direct.has_flat_curves() ||
                             ctx.direct.has_ribbons() ||
                             ctx.direct.bez_curves || ctx.direct.has_ellipses();
    if (ctx.tris.empty()) {
      if (have_curves) return true;  // curves-only scene: traced via DirectScene
      if (HasVolumePrim(ctx.stage)) return true;  // collected after geometry
      std::cerr << "RT preview (next) found no renderable Mesh triangles.\n";
      return false;
    }
    // LightRT builds its BVH outside our allocator: it copies the triangle
    // vertices into its own layout (~36 B/tri) plus nodes (~kBvhBytesPerTri/tri).
    // Guard the process RSS against the cap before committing to the build.
    std::string why;
    if (MemBudget::Get().WouldExceed(ctx.tris.size() * kBvhBytesPerTri, &why)) {
      std::cerr << "Aborting BVH build: " << why
                << ".\n  Raise -maxMem, restrict with -mask, or lower -complexity.\n";
      return false;
    }
    const size_t chunk_limit = ctx.opt.triangle_chunk;

    const auto bvh_t0 = std::chrono::steady_clock::now();
    for (size_t first = 0; first < ctx.tris.size(); first += chunk_limit) {
      const size_t count = std::min(chunk_limit, ctx.tris.size() - first);
      lrt_result lrt_err = LRT_RESULT_OK;
      TriangleSceneChunk chunk;
      chunk.first = first;
      chunk.count = count;
      chunk.scene.reset(lrt_tri_scene_build(
          ctx.vertices.data() + first * 9, count, &build_opts, &lrt_err));
      if (!chunk.scene) {
        std::cerr << "Failed to build LightRT triangle chunk [" << first << ", "
                  << (first + count) << "] (err=" << int(lrt_err)
                  << "). Try -triangleChunk.\n";
        return false;
      }
      ctx.triangle_chunks.push_back(std::move(chunk));
    }
    if (!SubdAccumFinalize(ctx.opt.stats)) return false;
    const auto bvh_t1 = std::chrono::steady_clock::now();
    ctx.bvh_seconds = std::chrono::duration<double>(bvh_t1 - bvh_t0).count();
    if (ctx.triangle_chunks.size() == 1) {
      // Preserve the established single-scene path and its diagnostics for
      // ordinary-sized inputs.
      ctx.scene = ctx.triangle_chunks.front().scene.release();
      ctx.triangle_chunks.clear();
    } else if (ctx.opt.stats) {
      std::cerr << "native triangle BVHs: " << ctx.triangle_chunks.size()
                << " chunk(s), triangle limit " << chunk_limit << "\n";
    }
    if ((!opt.frames.empty() || opt.mcp) && job_tri_counts.size() == base_jobs.size()) {
      FlatFrameCache &fc = ctx.flat_frame;
      fc.first.resize(base_jobs.size());
      size_t run = 0;
      for (size_t i = 0; i < base_jobs.size(); ++i) {
        fc.first[i] = run;
        run += job_tri_counts[i];
      }
      if (run == ctx.tris.size()) {
        fc.count = std::move(job_tri_counts);
        fc.job_bounds = std::move(job_bounds);
        fc.dynamic.resize(base_jobs.size());
        for (size_t i = 0; i < base_jobs.size(); ++i)
          fc.dynamic[i] = MeshJobDeforms(base_jobs[i]) ? 1 : 0;
        fc.jobs = std::move(base_jobs);
        fc.want_openpbr = want_openpbr;
        fc.valid = StageAllowsFlatFrameUpdate(ctx);
      }
    }
    return true;
  }

  // -------------------------------------------------------------------------
  // Two-level (instanced) path: base BLAS + one BLAS per unique prototype,
  // placed by a TLAS. Geometry is stored once per prototype.
  // -------------------------------------------------------------------------
  ctx.use_tlas = true;
  // Prototype i's own meshes.
  std::vector<std::vector<MeshJobCore>> proto_jobs(protos.size());
  for (size_t i = 0; i < protos.size(); ++i)
    CollectProtoJobs(ctx.stage, protos[i].path, protos[i].purpose, time, &proto_jobs[i]);
  // Material resolution over base + every prototype's meshes (shared cache).
  {
    TextureCache tc;
    tc.textures = &ctx.textures;
    tc.base_dir = opt.asset_base_dir.empty() ? DirName(opt.input)
                                             : opt.asset_base_dir;
    tc.usdz = usdz_ptr;
    tc.options = &opt;
    tc.degraded_materials = &ctx.stats.degraded_materials;
    tc.unsupported_mtlx = &ctx.stats.unsupported_mtlx;
    tc.material_diagnostic_examples = &ctx.stats.material_diagnostic_examples;
    tc.missing_textures = &ctx.stats.missing_textures;
    tc.texture_mip_fallbacks = &ctx.stats.texture_mip_fallbacks;
    std::unordered_map<std::string, ResolvedMat> mat_cache;
    // Per-face GeomSubset materials: split subset-bound meshes (base and
    // prototype alike) into one job per subset before resolution.
    ExpandGeomSubsetJobsCore(ctx.stage, time, &base_jobs);
    std::vector<const std::vector<MeshJobCore> *> all_jobs{&base_jobs};
    for (std::vector<MeshJobCore> &pj : proto_jobs) {
      ExpandGeomSubsetJobsCore(ctx.stage, time, &pj);
      all_jobs.push_back(&pj);
    }
    ConvertMaterialsAhead(ctx.stage, all_jobs, opt.threads, &tc);
    for (MeshJobCore &job : base_jobs) {
      ResolveMeshMaterialCached(ctx.stage, job.prim, tc, mat_cache, &job);
    }
    for (std::vector<MeshJobCore> &pj : proto_jobs) {
      for (MeshJobCore &job : pj) {
        ResolveMeshMaterialCached(ctx.stage, job.prim, tc, mat_cache, &job);
      }
    }
  }
  const auto mesh_stream_materials_t = std::chrono::steady_clock::now();
  UpdateTextureStats(ctx.textures, &ctx.stats);
  const bool want_uvs = opt.mtlx_runtime || !ctx.textures.empty();
  // displayColor/Opacity is stored per-corner (48 B/tri) only for BLAS that
  // actually carry a *varying* (per-vertex/faceVarying/uniform) primvar. A BLAS
  // whose meshes are all constant-color needs no per-tri storage: the shader
  // falls back to the material base_color (which holds the constant displayColor),
  // so this is byte-identical while skipping the dominant Island footprint
  // (isCoral: ~800 MB of per-corner color across prototypes that don't vary).
  auto jobs_have_color = [](const std::vector<MeshJobCore> &jobs) {
    for (const MeshJobCore &j : jobs)
      if (j.vertex_color) return true;
    return false;
  };

  // Partition the (world-space, non-instanced) base geometry into ~2M-triangle
  // groups, each built as its OWN BLAS and placed as a TLAS instance at identity.
  // One 17M-tri base build allocates a huge BVH-scratch arena (2*ntris bnodes)
  // that dominates peak RSS; per-group builds keep that arena small (freed between
  // groups). Byte-identical: same world-space triangles, same closest hits (the
  // groups partition by mesh, so no triangle's coincidences are split).
  const size_t kBaseGroupTris = size_t(1) << 20;  // ~2M tris/group
  std::vector<std::vector<size_t>> base_group_idx;
  {
    std::vector<size_t> cur;
    size_t cur_tris = 0;
    for (size_t i = 0; i < base_jobs.size(); ++i) {
      const size_t e = EstimateTrisForJob(base_jobs[i].prim, time);
      if (!cur.empty() && cur_tris + e > kBaseGroupTris) {
        base_group_idx.push_back(std::move(cur));
        cur.clear();
        cur_tris = 0;
      }
      cur_tris += e;
      cur.push_back(i);
    }
    if (!cur.empty()) base_group_idx.push_back(std::move(cur));
    if (base_group_idx.empty()) base_group_idx.emplace_back();  // keep blas[0]
  }
  const size_t n_base_groups = base_group_idx.size();
  const size_t base_job_count = base_jobs.size();

  // blas layout: [0] base group 0, [1..P] mesh protos, [P+1..P+C] curve protos,
  // [P+C+1..] base groups 1..n-1 (appended so proto/curve ids stay stable).
  const size_t curve_base = 1 + protos.size();
  const size_t n_curve_protos = curve_inst.protos.size();
  ctx.blas.clear();
  ctx.blas.resize(curve_base + n_curve_protos + (n_base_groups - 1));
  std::vector<Bounds> local_bounds(ctx.blas.size());
  auto base_blas_id = [&](size_t g) -> uint32_t {
    return g == 0 ? 0u : uint32_t(curve_base + n_curve_protos + (g - 1));
  };

  // Stream base groups CONCURRENTLY, each into its own disjoint BLAS with internal
  // threads=1: isCoral's base is a few huge meshes, so the per-mesh threading
  // inside one StreamMeshJobs leaves most cores cold; running the groups across a
  // pool instead uses them. Byte-identical -- outputs are disjoint and per-group
  // stats are summed afterward (order-independent).
  std::vector<RTPreviewStats> gstats(n_base_groups);
  std::atomic<bool> gstream_ok{true};
  std::atomic<size_t> gcur{0};
  auto gworker = [&]() {
    for (;;) {
      const size_t g = gcur.fetch_add(1, std::memory_order_relaxed);
      if (g >= n_base_groups || !gstream_ok.load(std::memory_order_relaxed)) break;
      const uint32_t b = base_blas_id(g);
      std::vector<MeshJobCore> gjobs;
      gjobs.reserve(base_group_idx[g].size());
      for (size_t ji : base_group_idx[g])
        gjobs.push_back(std::move(base_jobs[ji]));
      if (!StreamMeshJobs(
              gjobs, opt.purpose_mask, &ctx.stage, time, want_uvs,
              opt.mtlx_runtime != nullptr,
              /*purpose_cull=*/true,
              /*threads=*/1, &ctx.blas[b].vertices, &ctx.blas[b].tris,
              &ctx.blas[b].tri_uvs, &local_bounds[b], &gstats[g],
              &ctx.blas[b].mat_table,
              want_openpbr ? &ctx.blas[b].openpbr_table : nullptr,
              jobs_have_color(gjobs),
              &ctx.blas[b].tri_colors, opt.smooth, &ctx.blas[b].tri_normals,
              /*indexed:*/ &ctx.blas[b].uverts, &ctx.blas[b].indices,
              &ctx.textures, opt.displace ? opt.displace_scale : 0.0f,
              ctx.clip_stage_loader, &ctx.blas[b].tri_uvs1,
              lusdview::MaterialXSurfaceRuntimeNeedsTexcoordIndex(
                  opt.mtlx_runtime.get(), 1),
              &ctx.mtlx_geomprop_requests, &ctx.blas[b].tri_geomprops,
              &ctx.blas[b].tri_geomprops_valid))
        gstream_ok.store(false, std::memory_order_relaxed);
      else if (!opt.coherent_colors)  // which reorders tri_colors itself
        PackBlasCorners(&ctx.blas[b]);
    }
  };
  const unsigned gthreads = std::min<unsigned>(
      WorkerThreadCount(opt.threads), unsigned(n_base_groups ? n_base_groups : 1));
  if (gthreads <= 1) {
    gworker();
  } else {
    std::vector<std::thread> gpool;
    gpool.reserve(gthreads);
    for (unsigned t = 0; t < gthreads; ++t) gpool.emplace_back(gworker);
    for (std::thread &th : gpool) th.join();
  }
  for (const RTPreviewStats &gs : gstats) MergeStats(&ctx.stats, gs);
  // Every base job has now been consumed by exactly one group. In particular,
  // release GeomSubset face masks here; those can be one byte per authored face
  // and otherwise overlap the subsequent prototype material/BLAS phase.
  std::vector<MeshJobCore>().swap(base_jobs);
  std::vector<std::vector<size_t>>().swap(base_group_idx);
  const auto mesh_stream_base_t = std::chrono::steady_clock::now();
  bool stream_ok = gstream_ok.load();
  // Each mesh prototype (local space) -> blas[blas_id].
  auto stream_proto = [&](size_t i, int threads) {
    const uint32_t b = protos[i].blas_id;
    RTPreviewStats discard;
    const bool ok = StreamMeshJobs(proto_jobs[i], opt.purpose_mask, &ctx.stage,
                               time, want_uvs, opt.mtlx_runtime != nullptr,
                               /*purpose_cull=*/true, threads,
                               &ctx.blas[b].vertices, &ctx.blas[b].tris,
                               &ctx.blas[b].tri_uvs, &local_bounds[b], &discard,
                               &ctx.blas[b].mat_table,
                               want_openpbr ? &ctx.blas[b].openpbr_table
                                            : nullptr,
                               jobs_have_color(proto_jobs[i]),
                               &ctx.blas[b].tri_colors, opt.smooth,
                               &ctx.blas[b].tri_normals,
                               /*out_uverts=*/static_cast<FloatVec *>(nullptr),
                               /*out_indices=*/static_cast<IdxVec *>(nullptr),
                               &ctx.textures,
                               opt.displace ? opt.displace_scale : 0.0f,
                               ctx.clip_stage_loader, &ctx.blas[b].tri_uvs1,
                               lusdview::MaterialXSurfaceRuntimeNeedsTexcoordIndex(
                                   opt.mtlx_runtime.get(), 1),
                               &ctx.mtlx_geomprop_requests,
                               &ctx.blas[b].tri_geomprops,
                               &ctx.blas[b].tri_geomprops_valid);
    // The prototype's geometry and material data now live in ctx.blas[b].
    // Do not retain the authored job records while the remaining prototypes
    // build; this is significant for subset-heavy composed scenes.
    std::vector<MeshJobCore>().swap(proto_jobs[i]);
    // Before the next prototype and the BVH builds add to it.
    if (ok && !opt.coherent_colors) PackBlasCorners(&ctx.blas[b]);
    return ok;
  };
  // Small prototypes run side by side, one thread each: starting a team of
  // threads per prototype costs more than their few meshes. Large ones follow
  // one at a time, so that their working buffers never add up.
  constexpr size_t kSmallProtoTris = size_t(1) << 17;
  const int refine_shift = 2 * std::min(std::max(g_subdivision_level, 0), 8);
  std::vector<size_t> small_protos, large_protos;
  for (size_t i = 0; i < protos.size(); ++i) {
    size_t triangles = 0;
    for (const MeshJobCore &job : proto_jobs[i]) {
      triangles += EstimateTrisForJob(job.prim, time) << refine_shift;
      if (triangles > kSmallProtoTris) break;
    }
    (triangles > kSmallProtoTris ? large_protos : small_protos).push_back(i);
  }
  size_t large_single_job = 0;
  for (size_t i : large_protos)
    if (proto_jobs[i].size() == 1) ++large_single_job;
  if (stream_ok) {
    std::atomic<size_t> next{0};
    std::atomic<bool> ok{true};
    auto worker = [&] {
      for (;;) {
        const size_t at = next.fetch_add(1, std::memory_order_relaxed);
        if (at >= small_protos.size() || !ok.load(std::memory_order_relaxed)) break;
        if (!stream_proto(small_protos[at], 1)) ok.store(false, std::memory_order_relaxed);
      }
    };
    const size_t count = std::min<size_t>(WorkerThreadCount(opt.threads), small_protos.size());
    std::vector<std::thread> pool;
    for (size_t t = 1; t < count; ++t) pool.emplace_back(worker);
    worker();
    for (std::thread &t : pool) t.join();
    stream_ok = ok.load();
  }
  const auto mesh_stream_small_t = std::chrono::steady_clock::now();
  if (stream_ok && !large_protos.empty()) {
    const unsigned total_threads = WorkerThreadCount(opt.threads);
    const unsigned parallel = std::min<unsigned>(
        {2u, total_threads, unsigned(large_protos.size())});
    const int per_threads =
        std::max(1, int(total_threads) / int(parallel));
    std::atomic<size_t> next{0};
    std::atomic<bool> ok{true};
    auto large_worker = [&] {
      for (;;) {
        const size_t at = next.fetch_add(1, std::memory_order_relaxed);
        if (at >= large_protos.size() || !ok.load(std::memory_order_relaxed))
          break;
        if (!stream_proto(large_protos[at], per_threads))
          ok.store(false, std::memory_order_relaxed);
      }
    };
    if (parallel <= 1) {
      large_worker();
    } else {
      std::vector<std::thread> pool;
      pool.reserve(parallel);
      for (unsigned t = 1; t < parallel; ++t) pool.emplace_back(large_worker);
      large_worker();
      for (std::thread &t : pool) t.join();
    }
    stream_ok = ok.load();
  }
  const auto mesh_stream_large_t = std::chrono::steady_clock::now();
  if (opt.stats) {
    auto secs = [](std::chrono::steady_clock::time_point a,
                   std::chrono::steady_clock::time_point b) {
      return std::chrono::duration<double>(b - a).count();
    };
    std::cerr << "stream timing: materials "
              << secs(mesh_stream_t0, mesh_stream_materials_t) << " s, base "
              << secs(mesh_stream_materials_t, mesh_stream_base_t) << " s, small protos "
              << secs(mesh_stream_base_t, mesh_stream_small_t) << " s ("
              << small_protos.size() << "), large protos "
              << secs(mesh_stream_small_t, mesh_stream_large_t) << " s ("
              << large_protos.size() << ", single-job " << large_single_job
              << ")\n";
  }
  if (!stream_ok) {
    std::cerr << "Aborting: triangle stream exceeded memory cap "
              << MemBudget::GiB(MemBudget::Get().Cap())
              << ".\n  Raise -maxMem, restrict with -mask, or lower -complexity.\n";
    return false;
  }
  // Each curve prototype -> blas[curve_base + i] (its first sub-BLAS); a large
  // prototype is split into extra sub-BLAS appended at the end of ctx.blas so
  // their LBVH collapses build concurrently. curve_proto_blas[i] lists every
  // sub-BLAS id for prototype i, used below to place one TLAS instance per
  // sub-BLAS at the prototype's transform.
  std::vector<std::vector<uint32_t>> curve_proto_blas(curve_inst.protos.size());
  for (size_t i = 0; i < curve_inst.protos.size(); ++i) {
    const size_t b = curve_base + i;
    std::vector<Blas> extra;
    std::vector<Bounds> extra_b;
    if (!BuildCurveBlas(ctx.stage, curve_inst.protos[i].path,
                        curve_inst.protos[i].purpose, time, build_opts,
                        ctx.clip_stage_loader,
                        &ctx.blas[b], &local_bounds[b], ctx.opt, &extra, &extra_b)) {
      return false;
    }
    curve_proto_blas[i].push_back(uint32_t(b));
    for (size_t j = 0; j < extra.size(); ++j) {
      curve_proto_blas[i].push_back(uint32_t(ctx.blas.size()));
      ctx.blas.push_back(std::move(extra[j]));
      local_bounds.push_back(extra_b[j]);
    }
  }
  const auto stream_t1 = std::chrono::steady_clock::now();
  ctx.stream_seconds =
      std::chrono::duration<double>(stream_t1 - stream_t0).count();

  if (ctx.single_frame) ReleaseConsumedPrims(&ctx.stage);
  FinishPhase(ctx, "prototype geometry");

  // Guard the BLAS builds (LightRT allocates outside our pool): the build adds
  // ~kBvhBytesPerTri per UNIQUE triangle (prototypes stored once).
  {
    size_t unique_tris = 0;
    for (const Blas &b : ctx.blas) unique_tris += b.tris.size();
    std::string why;
    if (MemBudget::Get().WouldExceed(unique_tris * kBvhBytesPerTri, &why)) {
      std::cerr << "Aborting BVH build: " << why
                << ".\n  Raise -maxMem, restrict with -mask, or lower -complexity.\n";
      return false;
    }
  }

  // Build the BLAS with a size-split strategy: LARGE prototypes are built one at
  // a time but each with full intra-build threading (LightRT only parallelizes a
  // single build at >=4096 tris), while the many SMALL prototypes are built in
  // one batch parallelized ACROSS scenes (each single-threaded). Using the batch
  // for everything would force big BLAS single-threaded and regress heavily
  // instanced scenes; the serial loop alone leaves the small-BLAS fleet building
  // one-at-a-time.
  // Drop a BLAS's vertex soup (9 floats/tri) as soon as its BVH is built --
  // ResolveTLASHit recovers a hit triangle's object-space vertices from the BVH
  // leaves (lrt_tri_get_verts, byte-exact). Freeing each soup at build time
  // (rather than all at the end) keeps them from accumulating, so the build-phase
  // peak holds at most one large soup + the built BVHs instead of every soup at
  // once (isCoral ~600 MB off peak). Curve BLAS / unrecoverable leaves keep theirs.
  std::atomic<uint64_t> freed_soup_bytes{0};
  auto drop_soup = [&](size_t b) {
    if (ctx.blas[b].scene && !ctx.blas[b].is_curve &&
        lrt_tri_scene_has_verts(ctx.blas[b].scene)) {
      if (!ctx.blas[b].vertices.empty()) {
        freed_soup_bytes.fetch_add(
            uint64_t(ctx.blas[b].vertices.size()) * sizeof(float),
            std::memory_order_relaxed);
        FloatVec().swap(ctx.blas[b].vertices);
      }
      // Indexed BLAS: the leaf holds the de-indexed verts, so the unique-vertex
      // array + indices are no longer needed (lrt_tri_get_verts recovers hits).
      if (!ctx.blas[b].indices.empty()) {
        freed_soup_bytes.fetch_add(
            uint64_t(ctx.blas[b].uverts.size()) * sizeof(float) +
                uint64_t(ctx.blas[b].indices.size()) * sizeof(uint32_t),
            std::memory_order_relaxed);
        FloatVec().swap(ctx.blas[b].uverts);
        IdxVec().swap(ctx.blas[b].indices);
      }
    }
  };
  // Build a BLAS from whichever geometry form it streamed: indexed (uverts +
  // indices, the base groups) or de-indexed soup (everything else). The leaf is
  // identical either way (lrt_tri_scene_build_indexed gathers through indices).
  auto build_blas = [](Blas &bl, const lrt_tri_build_options *o,
                       lrt_result *e) -> lrt_tri_scene * {
    if (!bl.indices.empty())
      return lrt_tri_scene_build_indexed(bl.uverts.data(), bl.uverts.size() / 3,
                                         bl.indices.data(), bl.tris.size(), o, e);
    return lrt_tri_scene_build(bl.vertices.data(), bl.tris.size(), o, e);
  };
  const auto bvh_t0 = std::chrono::steady_clock::now();
  {
    const size_t nb = ctx.blas.size();
    const size_t kLargeTris = 32768;  // above this, intra-build threading wins
    // Pass 1: large BLAS. Build with BOUNDED concurrency -- kBuildPar builds run
    // at once, each with a few INTRA-build threads (kBuildPar * intra_t cores), so
    // the morton/radix/tree steps (tri_parallel_for) use the cores that a
    // single-threaded build leaves idle (the bvh phase otherwise ran ~3/32 cores).
    // kBuildPar bounds the coexisting build scratch to hold peak under Embree.
    // Byte-identical: each BLAS builds independently from its own geometry.
    std::vector<size_t> large;
    for (size_t b = 0; b < nb; ++b)
      if (ctx.blas[b].tris.size() >= kLargeTris) large.push_back(b);
    lrt_tri_build_options sbuild = build_opts;
    const unsigned kBuildPar = std::min<unsigned>(
        WorkerThreadCount(opt.threads), large.empty() ? 1u : 3u);  // cap for peak
    // Give each concurrent build a few intra-build threads (verified sweet spot
    // ~4: k=3 x 4 = 12 cores, bvh 1.7->1.5s, peak still ~180MB under Embree;
    // higher T tightens peak for little gain). Scales down on smaller machines.
    sbuild.num_threads = std::max(
        1u, std::min(4u, WorkerThreadCount(opt.threads) / kBuildPar));
    std::atomic<size_t> lcur{0};
    std::atomic<bool> lfail{false};
    auto lworker = [&]() {
      for (;;) {
        const size_t i = lcur.fetch_add(1, std::memory_order_relaxed);
        if (i >= large.size() || lfail.load(std::memory_order_relaxed)) break;
        const size_t b = large[i];
        lrt_result e = LRT_RESULT_OK;
        ctx.blas[b].scene = build_blas(ctx.blas[b], &sbuild, &e);
        if (!ctx.blas[b].scene) {
          lfail.store(true, std::memory_order_relaxed);
          break;
        }
        drop_soup(b);
      }
    };
    if (kBuildPar <= 1) {
      lworker();
    } else {
      std::vector<std::unique_ptr<StackThread>> lpool;
      lpool.reserve(kBuildPar);
      for (unsigned t = 0; t < kBuildPar; ++t)
        lpool.push_back(std::make_unique<StackThread>(lworker));
      for (auto &th : lpool) th->join();
    }
    if (lfail.load()) {
      std::cerr << "Failed to build BLAS.\n";
      return false;
    }
    // Pass 2: small BLAS, batched across workers (bntris==0 skips large/empty).
    std::vector<const float *> bverts(nb, nullptr);
    std::vector<size_t> bntris(nb, 0);
    std::vector<lrt_tri_scene *> bscenes(nb, nullptr);
    std::vector<lrt_result> berrs(nb, LRT_RESULT_OK);
    for (size_t b = 0; b < nb; ++b) {
      const size_t nt = ctx.blas[b].tris.size();
      if (nt > 0 && nt < kLargeTris) {
        if (!ctx.blas[b].indices.empty()) {
          // Small indexed BLAS (not expected -- base groups are large -- but kept
          // correct): the soup batch can't consume indexed input, so build it now.
          lrt_result e = LRT_RESULT_OK;
          ctx.blas[b].scene = build_blas(ctx.blas[b], &build_opts, &e);
          if (!ctx.blas[b].scene) {
            std::cerr << "Failed to build BLAS (err=" << int(e) << ").\n";
            return false;
          }
          drop_soup(b);
        } else {
          bverts[b] = ctx.blas[b].vertices.data();
          bntris[b] = nt;
        }
      }
    }
    lrt_tri_scene_build_batch(bverts.data(), bntris.data(), nb, &build_opts,
                              bscenes.data(), berrs.data());
    for (size_t b = 0; b < nb; ++b) {
      if (bntris[b] > 0) {
        ctx.blas[b].scene = bscenes[b];
        if (!bscenes[b]) {
          std::cerr << "Failed to build BLAS (err=" << int(berrs[b]) << ").\n";
          return false;
        }
        drop_soup(b);
      }
    }
  }

  // Phase 5 (opt-in via -coherentColors): reorder each BLAS's per-corner colors
  // from prim_id order into BVH leaf-slot order, so hits within a leaf read
  // adjacent color records instead of scattered ones (the prim_id->slot map is
  // already touched by lrt_tri_get_verts at every hit). Per-BLAS scatter +
  // immediate free of the old array keeps the transient to one BLAS's colors.
  // Off by default: it adds a build-time scatter pass that isn't worth it for the
  // tiny primary-only preview render, but helps render-heavy (hi-res) use.
  // Byte-identical: same 12 bytes, relocated and read back through the same slot.
  if (ctx.opt.coherent_colors) {
    const size_t nb = ctx.blas.size();
    std::atomic<size_t> ccur{0};
    auto cworker = [&]() {
      for (;;) {
        const size_t b = ccur.fetch_add(1, std::memory_order_relaxed);
        if (b >= nb) break;
        Blas &bl = ctx.blas[b];
        if (bl.tri_colors.empty() || !bl.scene) continue;
        const uint32_t ns = lrt_tri_slot_count(bl.scene);
        if (!ns) continue;
        ByteVec cs(size_t(ns) * 12, 0);
        const size_t nt = bl.tris.size();
        for (size_t p = 0; p < nt; p++) {
          const uint32_t slot = lrt_tri_get_slot(bl.scene, uint32_t(p));
          if (slot != LRT_TRI_NO_HIT && size_t(slot) * 12 + 11 < cs.size())
            std::memcpy(&cs[size_t(slot) * 12], &bl.tri_colors[p * 12], 12);
        }
        bl.tri_colors_slot = std::move(cs);
        ByteVec().swap(bl.tri_colors);
      }
    };
    const unsigned cn = std::min<unsigned>(WorkerThreadCount(opt.threads),
                                           nb ? unsigned(nb) : 1u);
    if (cn <= 1) {
      cworker();
    } else {
      std::vector<std::thread> cp;
      cp.reserve(cn);
      for (unsigned t = 0; t < cn; ++t) cp.emplace_back(cworker);
      for (std::thread &th : cp) th.join();
    }
  }

  FinishPhase(ctx, "geometry BVHs");

  // Flatten nested instancing into the single level a TLAS expresses. A prototype
  // whose subtree contains instancers contributed nested placements (in that
  // prototype's local space, `proto_nested[blas-1]`). Each top-level placement of
  // such a prototype must ALSO place that prototype's nested geometry, composed with
  // the outer transform -- recursively, to any depth. Geometry stays deduped (each
  // leaf BLAS is stored once); only the 48 B/placement instance list grows. No-op
  // (byte-identical) when nothing nests.
  {
    const size_t nb = ctx.blas.size();
    bool any_nested = false;
    for (const std::vector<InstanceRT> &v : proto_nested)
      if (!v.empty()) { any_nested = true; break; }
    for (const std::vector<CurveInstanceRT> &v : proto_nested_curves)
      if (!v.empty()) { any_nested = true; break; }
    if (any_nested) {
      // Per-blas flattened nested placements (mesh + curve), in blas-local space.
      // flat[b]/flatC[b] = ALL geometry reachable through nested instancing under b.
      std::vector<std::vector<InstanceRT>> flat(nb);
      std::vector<std::vector<CurveInstanceRT>> flatC(nb);
      std::vector<uint8_t> visit(nb, 0);  // 0=unvisited 1=in-progress 2=done
      std::function<void(uint32_t)> build = [&](uint32_t b) {
        if (b >= nb || visit[b]) return;  // done -> cached; in-progress -> cycle
        visit[b] = 1;
        std::vector<InstanceRT> outM;
        std::vector<CurveInstanceRT> outC;
        const size_t pi = size_t(b) - 1;  // proto index for blas b (base=0: none)
        if (b >= 1) {
          if (pi < proto_nested_curves.size())  // curves directly nested in b
            for (const CurveInstanceRT &c : proto_nested_curves[pi]) outC.push_back(c);
          if (pi < proto_nested.size()) {
            for (const InstanceRT &d : proto_nested[pi]) {  // child placed at d.o2w
              const uint32_t cb = d.blas_id;
              if (cb < nb && ctx.blas[cb].scene) outM.push_back(d);  // child's base
              build(cb);
              if (cb < nb) {
                for (const InstanceRT &g : flat[cb]) {  // child's nested meshes
                  InstanceRT e;
                  e.blas_id = g.blas_id;
                  Compose3x4(d.o2w, g.o2w, e.o2w);  // apply g (cb-local) then d
                  outM.push_back(e);
                }
                for (const CurveInstanceRT &g : flatC[cb]) {  // child's nested curves
                  CurveInstanceRT e;
                  e.curve_proto_idx = g.curve_proto_idx;
                  Compose3x4(d.o2w, g.o2w, e.o2w);
                  outC.push_back(e);
                }
              }
            }
          }
        }
        flat[b] = std::move(outM);
        flatC[b] = std::move(outC);
        visit[b] = 2;
      };

      std::vector<InstanceRT> expanded;
      size_t addedM = 0;
      size_t max_curve_split = 1;
      for (const std::vector<uint32_t> &sub : curve_proto_blas)
        max_curve_split = std::max(max_curve_split, sub.size());
      // Guard the expanded instance arrays against the process memory cap before
      // materializing them (build() is memoized, so this pre-pass is cheap and the
      // expansion loop below reuses the cached flat[]/flatC[]). Nested instancing can
      // multiply the placement count (outer x nested), so a pathological scene could
      // blow the budget on 48 B/placement alone.
      {
        size_t projM = instances.size(), projC = curve_inst.instances.size();
        for (const InstanceRT &it : instances) {
          build(it.blas_id);
          if (it.blas_id < nb) {
            projM += flat[it.blas_id].size();
            projC += flatC[it.blas_id].size();
          }
        }
        std::string why;
        if (MemBudget::Get().WouldExceed(
                projM * sizeof(InstanceRT) + projC * sizeof(CurveInstanceRT),
                &why)) {
          std::cerr << "Aborting nested-instance expansion: " << why
                    << ".\n  Raise -maxMem or restrict with -mask.\n";
          return false;
        }
        // Room for the base groups and curves too: the list below is finished in
        // place, without a second copy of tens of millions of placements.
        expanded.reserve(projM + n_base_groups + projC * max_curve_split);
        curve_inst.instances.reserve(projC);
      }
      for (const InstanceRT &it : instances) {
        expanded.push_back(it);  // the prototype's own base at its outer transform
        build(it.blas_id);
        if (it.blas_id < nb) {
          for (const InstanceRT &g : flat[it.blas_id]) {
            InstanceRT e;
            e.blas_id = g.blas_id;
            Compose3x4(it.o2w, g.o2w, e.o2w);  // leaf-local -> world: apply g then it
            expanded.push_back(e);
            ++addedM;
          }
          for (const CurveInstanceRT &g : flatC[it.blas_id]) {
            CurveInstanceRT e;
            e.curve_proto_idx = g.curve_proto_idx;
            Compose3x4(it.o2w, g.o2w, e.o2w);
            curve_inst.instances.push_back(e);  // nested curve placed in world space
          }
        }
      }
      if (addedM) instances = std::move(expanded);
      ctx.stats.nested_instances = addedM;
      ctx.stats.curve_instances = curve_inst.instances.size();
    }
  }

  // Per-instance RT LOD (-rtLod): append a shared unit-cube [0,1]^3 box BLAS that
  // Proxy instances reference (box-fit onto each prototype's object AABB). Built
  // once; grey default material (TriMat defaults). Skipped unless -rtLod.
  uint32_t rt_lod_box_blas = UINT32_MAX;
  if (opt.rt_lod && opt.rt_lod_proxy) {
    static const float kC[8][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0},
                                   {0, 0, 1}, {1, 0, 1}, {0, 1, 1}, {1, 1, 1}};
    static const int kI[36] = {0, 1, 3, 0, 3, 2, 4, 5, 7, 4, 7, 6,
                               0, 1, 5, 0, 5, 4, 2, 3, 7, 2, 7, 6,
                               0, 2, 6, 0, 6, 4, 1, 3, 7, 1, 7, 5};
    Blas box;
    box.vertices.reserve(36 * 3);
    for (int i = 0; i < 36; ++i)
      for (int k = 0; k < 3; ++k) box.vertices.push_back(kC[kI[i]][k]);
    box.tris.Append(TriStore{0}, 12);  // geometry lives in the lrt scene
    box.mat_table.resize(1);  // one default-grey TriMat
    lrt_result be = LRT_RESULT_OK;
    box.scene = lrt_tri_scene_build(box.vertices.data(), 12, &build_opts, &be);
    if (box.scene) {
      rt_lod_box_blas = uint32_t(ctx.blas.size());
      ctx.blas.push_back(std::move(box));
      Bounds bb; bb.lo = Vec3{0, 0, 0}; bb.hi = Vec3{1, 1, 1}; bb.valid = true;
      local_bounds.push_back(bb);
    } else {
      std::cerr << "rtLod: failed to build proxy box BLAS (err=" << int(be)
                << "); proxies disabled.\n";
    }
  }

  // LightRT tolerates NULL entries in the BLAS array (empty prototypes — e.g.
  // fully purpose-culled) as long as no instance references them, so the BLAS
  // index used by both the TLAS and shade-time ResolveTLASHit is just the
  // ctx.blas index — no compaction/remap needed.
  std::vector<lrt_tri_scene *> blas_ptrs(ctx.blas.size(), nullptr);
  for (size_t b = 0; b < ctx.blas.size(); ++b) blas_ptrs[b] = ctx.blas[b].scene;

  // Placements: instance 0 is the base scene at identity, then each native
  // instance whose prototype BLAS is non-empty, then each instanced curve
  // prototype placement. instance_id indexes ctx.instances (resolved back to
  // blas_id + transform at shade time).
  //
  // For Island-scale scenes this is tens of millions of instances, so validity,
  // bounds and triangle counts are gathered in parallel (order does not matter to
  // any of them); the order base -> instances -> curves fixes the instance ids.
  static const float kIdentO2W[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
  const size_t n_inst_src = instances.size();
  // One TLAS instance per sub-BLAS of each curve instance's prototype (split
  // prototypes have several), all at the instance's transform.
  size_t n_curve_src = 0;
  for (const CurveInstanceRT &ci : curve_inst.instances)
    n_curve_src += curve_proto_blas[ci.curve_proto_idx].size();
  const size_t n_src = n_base_groups + n_inst_src + n_curve_src;
  // The list is finished in the array the instances are in already: base groups
  // (at identity) moved in front, curve placements appended.
  std::vector<InstanceRT> placed = std::move(instances);
  placed.resize(n_src);
  if (n_inst_src && n_base_groups)
    std::memmove(static_cast<void *>(placed.data() + n_base_groups), placed.data(),
                 n_inst_src * sizeof(InstanceRT));
  for (size_t g = 0; g < n_base_groups; ++g) {
    placed[g].blas_id = base_blas_id(g);
    std::memcpy(placed[g].o2w, kIdentO2W, sizeof(kIdentO2W));
  }
  {
    size_t at = n_base_groups + n_inst_src;
    for (const CurveInstanceRT &ci : curve_inst.instances)
      for (uint32_t bid : curve_proto_blas[ci.curve_proto_idx]) {
        placed[at].blas_id = bid;
        std::memcpy(placed[at++].o2w, ci.o2w, sizeof(ci.o2w));
      }
  }
  ctx.stats.curve_instances = curve_inst.instances.size();
  std::vector<CurveInstanceRT>().swap(curve_inst.instances);
  auto src_at = [&](size_t i, uint32_t *blas_id, const float **o2w) {
    *blas_id = placed[i].blas_id;
    *o2w = placed[i].o2w;
  };
  auto blas_ok = [&](uint32_t blas_id) {
    return blas_id < ctx.blas.size() && ctx.blas[blas_id].scene;
  };
  const unsigned ai_threads = std::min<unsigned>(
      WorkerThreadCount(opt.threads), n_src ? unsigned(n_src) : 1u);
  auto run_range = [&](const std::function<void(unsigned, size_t, size_t)> &fn) {
    if (ai_threads <= 1) {
      fn(0u, 0, n_src);
      return;
    }
    std::vector<std::thread> pool;
    pool.reserve(ai_threads);
    for (unsigned t = 0; t < ai_threads; ++t) {
      const size_t b = (n_src * t) / ai_threads;
      const size_t e = (n_src * (t + 1)) / ai_threads;
      pool.emplace_back([&, t, b, e]() { fn(t, b, e); });
    }
    for (std::thread &th : pool) th.join();
  };

  std::vector<uint8_t> valid(n_src);
  run_range([&](unsigned, size_t b, size_t e) {
    for (size_t i = b; i < e; ++i) {
      uint32_t bid;
      const float *o;
      src_at(i, &bid, &o);
      valid[i] = blas_ok(bid) ? 1u : 0u;
    }
  });

  // -rtLod: per-instance view-dependent LOD. Classify each mesh-instance placement
  // (NOT the base non-instanced scene or curve placements) Full/Proxy/Cull from the
  // resolved camera. Auto-fit needs the full-scene bounds BEFORE culling, so
  // accumulate them here and resolve the camera mid-build (idempotent: the
  // post-build ResolveCameraCore re-runs once volumes are folded in). Cull ->
  // valid[i]=0 (drops it from the TLAS via the existing scan/scatter).
  std::vector<uint8_t> rt_lod_level;  // empty unless -rtLod
  if (opt.rt_lod) {
    const size_t inst_lo = n_base_groups;
    const size_t inst_hi = n_base_groups + n_inst_src;
    std::vector<Bounds> pb(ai_threads ? ai_threads : 1);
    run_range([&](unsigned tid, size_t b, size_t e) {
      Bounds lb;
      for (size_t i = b; i < e; ++i) {
        if (!valid[i]) continue;
        uint32_t bid; const float *o; src_at(i, &bid, &o);
        ExpandBoundsByTransformedO2W(&lb, local_bounds[bid], o);
      }
      pb[tid] = lb;
    });
    for (const Bounds &lb : pb)
      if (lb.valid) { Expand(&ctx.bounds, lb.lo); Expand(&ctx.bounds, lb.hi); }
    ResolveCameraCore(ctx);  // fills ctx.camera + ctx.height from ctx.bounds/opt
    const RtLodView view = MakeRtLodView(ctx.camera, ctx.height);
    RtLodConfig cfg;
    cfg.enabled = true;
    cfg.proxy = opt.rt_lod_proxy && rt_lod_box_blas != UINT32_MAX;
    cfg.frustum_cull = opt.rt_lod_frustum_cull;
    cfg.full_px = opt.rt_lod_full_px;
    cfg.cull_px = opt.rt_lod_cull_px;
    rt_lod_level.assign(n_src, uint8_t(RtLod::Full));
    std::atomic<uint32_t> n_full{0}, n_proxy{0}, n_cull{0};
    run_range([&](unsigned, size_t b, size_t e) {
      uint32_t lf = 0, lp = 0, lc = 0;
      for (size_t i = b; i < e; ++i) {
        if (!valid[i] || i < inst_lo || i >= inst_hi) continue;  // mesh instances only
        uint32_t bid; const float *o; src_at(i, &bid, &o);
        const RtLod lvl = ClassifyInstance(view, cfg, o, local_bounds[bid]);
        rt_lod_level[i] = uint8_t(lvl);
        if (lvl == RtLod::Cull) { valid[i] = 0; ++lc; }
        else if (lvl == RtLod::Proxy) ++lp;
        else ++lf;
      }
      n_full += lf; n_proxy += lp; n_cull += lc;
    });
    if (opt.stats)
      std::cerr << "rt-lod: full=" << n_full.load() << " proxy=" << n_proxy.load()
                << " culled=" << n_cull.load() << " (of " << n_inst_src
                << " mesh instances)\n";
  }

  std::vector<Bounds> tls_bounds(ai_threads ? ai_threads : 1);
  std::vector<uint64_t> tls_tris(ai_threads ? ai_threads : 1, 0);
  run_range([&](unsigned tid, size_t b, size_t e) {
    Bounds lb;
    uint64_t lt = 0;
    for (size_t i = b; i < e; ++i) {
      if (!valid[i]) continue;
      uint32_t bid;
      const float *o;
      src_at(i, &bid, &o);
      // -rtLod Proxy: trace the shared box BLAS box-fit onto the prototype's object
      // AABB (its world AABB is identical, so bounds/stats are unaffected).
      float proxy_o2w[12];
      if (!rt_lod_level.empty() && rt_lod_level[i] == uint8_t(RtLod::Proxy) &&
          rt_lod_box_blas != UINT32_MAX) {
        BoxFitO2W(o, local_bounds[bid].lo, local_bounds[bid].hi, proxy_o2w);
        o = proxy_o2w;
        bid = rt_lod_box_blas;
      }
      if (o == proxy_o2w) {
        placed[i].blas_id = bid;
        std::memcpy(placed[i].o2w, o, sizeof(placed[i].o2w));
      }
      ExpandBoundsByTransformedO2W(&lb, local_bounds[bid], o);
      lt += uint64_t(ctx.blas[bid].tris.size());
    }
    tls_bounds[tid] = lb;
    tls_tris[tid] = lt;
  });
  for (const Bounds &lb : tls_bounds) {
    if (lb.valid) {
      Expand(&ctx.bounds, lb.lo);
      Expand(&ctx.bounds, lb.hi);
    }
  }
  ctx.stats.triangles = 0;
  for (uint64_t v : tls_tris) ctx.stats.triangles += v;
  // Close the gaps of dropped placements, in order.
  size_t kept = 0;
  for (size_t i = 0; i < n_src; ++i)
    if (valid[i]) {
      if (kept != i) placed[kept] = placed[i];
      ++kept;
    }
  placed.resize(kept);
  ctx.instances = std::move(placed);
  std::vector<uint8_t>().swap(valid);

  if (ctx.instances.empty()) {
    if (HasVolumePrim(ctx.stage)) return true;
    std::cerr << "RT preview (next) found no renderable Mesh triangles.\n";
    return false;
  }
  ctx.stats.meshes = base_job_count;

  lrt_result terr = LRT_RESULT_OK;
  FinishPhase(ctx, "instance placement");
  // The TLAS reads ctx.instances itself; they stay as they are while it lives.
  static_assert(sizeof(InstanceRT) == sizeof(lrt_placement) &&
                    offsetof(InstanceRT, o2w) == offsetof(lrt_placement, obj2world),
                "InstanceRT is an lrt_placement");
  ctx.tlas = lrt_tlas_build_placements(
      blas_ptrs.data(), blas_ptrs.size(),
      reinterpret_cast<const lrt_placement *>(ctx.instances.data()),
      ctx.instances.size(), &build_opts, &terr);
  FinishPhase(ctx, "instance tree");
  const auto bvh_t1 = std::chrono::steady_clock::now();
  if (!ctx.tlas) {
    std::cerr << "Failed to build LightRT TLAS (err=" << int(terr) << ").\n";
    return false;
  }
  ctx.bvh_seconds = std::chrono::duration<double>(bvh_t1 - bvh_t0).count();
  ctx.stats.build_seconds = ctx.stream_seconds;
  uint64_t blas_bytes = freed_soup_bytes.load();  // soup dropped post-build (above)
  for (const Blas &b : ctx.blas) blas_bytes += uint64_t(b.vertices.size()) * sizeof(float);
  ctx.stats.packed_triangle_bytes = blas_bytes;
  return true;
}

// Collect finite UsdLux lights (Rect/Sphere/Disk/Cylinder/Distant) from the next
// stage into the LightCache, mirroring the legacy CollectLights/AddFiniteLight.
// DomeLights are handled separately as IBL (BuildCoreIbl). Radiance is
// color * intensity * 2^exposure; position/direction come from the world xform
// (UsdLux lights emit along local -Z).
// Emissive MeshLightAPI triangles -> analytic mesh lights, so an area-light mesh
// actually LIGHTS the scene instead of merely glowing. The flatten marked their
// material (TriMat::area_light); this pass is where they become lights, which also
// makes the integrator suppress their emission on an indirect bounce -- otherwise
// they would be counted twice.
//
// One light per triangle, as the legacy flatten does, and every shading point
// loops over all of them: a large emissive mesh is therefore capped, brightest
// first, rather than quietly making the render O(emissive triangles) per sample.
void CollectMeshLightsCore(RenderContext &ctx) {
  ctx.lights.mesh.clear();
  ctx.lights.mesh_cdf.clear();

  // Flat (non-instanced) triangles. On the two-level path this list holds only the
  // base geometry and is routinely EMPTY -- and returning early on that, as this
  // used to, skipped the instanced emitters below along with it.
  const size_t nflat = ctx.flat_mats.empty() ? 0 : ctx.tris.size();
  for (size_t i = 0; i < nflat; ++i) {
    const FlatTri &ft = ctx.tris[i];
    if (ft.mat_id >= ctx.flat_mats.size()) continue;
    const TriMat &m = ctx.flat_mats[ft.mat_id];
    if (!m.area_light || Luminance(m.emission) <= 1.0e-6f) continue;
    const float area = TriangleArea(ft.p0, ft.p1, ft.p2);
    if (!(area > 1.0e-10f)) continue;
    PreviewLight ml;
    ml.kind = PreviewLight::Kind::Mesh;
    ml.position = Mul(Add(Add(ft.p0, ft.p1), ft.p2), 1.0f / 3.0f);
    ml.axis_u = Sub(ft.p1, ft.p0);
    ml.axis_v = Sub(ft.p2, ft.p0);
    ml.normal = ft.n;                  // the OUTWARD normal of the emitting face
    ml.direction = Mul(ft.n, -1.0f);
    ml.radiance = m.emission;
    ml.area = area;
    ml.power = std::max(0.0f, Luminance(ml.radiance) * area);
    ml.tri_id = int(i);
    ctx.lights.mesh.push_back(ml);
  }

  // INSTANCED emissive meshes (the TLAS path). The loop above walks the flat
  // triangle list, which an instanced prototype is deliberately not in -- its
  // geometry is stored once in a BLAS and placed by InstanceRT. So an
  // `instanceable` mesh light registered nothing at all and lit nothing, however
  // bright it was. Each PLACEMENT is its own light (that is what instancing
  // means), so every emissive prototype triangle is emitted once per instance,
  // transformed to world. The prototype's vertex soup is freed after its BVH is
  // built, so the positions come back out of the leaves (lrt_tri_get_verts).
  // Emitters are found once per prototype: a scene can place billions of
  // triangles and have no emissive one.
  std::vector<std::vector<uint32_t>> emitters(ctx.blas.size());
  bool any_emitter = false;
  for (size_t bi = 0; bi < ctx.blas.size(); ++bi) {
    const Blas &b = ctx.blas[bi];
    if (b.is_curve || !b.scene || !lrt_tri_scene_has_verts(b.scene)) continue;
    std::vector<uint8_t> emits(b.mat_table.size());
    bool any = false;
    for (size_t m = 0; m < emits.size(); ++m) {
      emits[m] = b.mat_table[m].area_light &&
                 !(Luminance(b.mat_table[m].emission) <= 1.0e-6f);
      any = any || emits[m];
    }
    if (!any) continue;
    b.tris.ForEachRun([&](uint32_t mid, size_t first, size_t end) {
      if (mid >= emits.size() || !emits[mid]) return;
      for (size_t t = first; t < end; ++t) emitters[bi].push_back(uint32_t(t));
    });
    any_emitter = any_emitter || !emitters[bi].empty();
  }
  const size_t emitting_instances = any_emitter ? ctx.instances.size() : 0;
  for (size_t ii = 0; ii < emitting_instances; ++ii) {
    const InstanceRT &inst = ctx.instances[ii];
    if (inst.blas_id >= ctx.blas.size()) continue;
    const Blas &b = ctx.blas[inst.blas_id];
    for (const uint32_t t : emitters[inst.blas_id]) {
      const TriMat &m = b.mat_table[b.tris[t].mat_id];
      float v0[3], v1[3], v2[3];
      if (!lrt_tri_get_verts(b.scene, uint32_t(t), v0, v1, v2)) continue;
      const Vec3 p0 = TransformPointO2W(inst.o2w, Vec3{v0[0], v0[1], v0[2]});
      const Vec3 p1 = TransformPointO2W(inst.o2w, Vec3{v1[0], v1[1], v1[2]});
      const Vec3 p2 = TransformPointO2W(inst.o2w, Vec3{v2[0], v2[1], v2[2]});
      const float area = TriangleArea(p0, p1, p2);
      if (!(area > 1.0e-10f)) continue;
      const Vec3 n = Normalize(Cross(Sub(p1, p0), Sub(p2, p0)));
      PreviewLight ml;
      ml.kind = PreviewLight::Kind::Mesh;
      ml.position = Mul(Add(Add(p0, p1), p2), 1.0f / 3.0f);
      ml.axis_u = Sub(p1, p0);
      ml.axis_v = Sub(p2, p0);
      ml.normal = n;
      ml.direction = Mul(n, -1.0f);
      ml.radiance = m.emission;
      ml.area = area;
      ml.power = std::max(0.0f, Luminance(ml.radiance) * area);
      ml.tri_id = -1;  // not in the flat list
      ctx.lights.mesh.push_back(ml);
    }
  }

  constexpr size_t kMaxMeshLights = 1024;
  if (ctx.lights.mesh.size() > kMaxMeshLights) {
    const size_t dropped = ctx.lights.mesh.size() - kMaxMeshLights;
    std::partial_sort(ctx.lights.mesh.begin(),
                      ctx.lights.mesh.begin() + kMaxMeshLights,
                      ctx.lights.mesh.end(),
                      [](const PreviewLight &a, const PreviewLight &b) {
                        return a.power > b.power;
                      });
    ctx.lights.mesh.resize(kMaxMeshLights);
    std::cerr << "WARN: " << (dropped + kMaxMeshLights)
              << " emissive mesh-light triangles; keeping the " << kMaxMeshLights
              << " brightest (dropped " << dropped
              << "). Direct lighting from the rest is lost.\n";
  }
  AppendPowerCdf(&ctx.lights.mesh, &ctx.lights.mesh_cdf);
}

Vec3 ReadLuxColor(const lightusd::Stage &stage, const lightusd::UsdPrim &prim,
                  double time) {
  lightusd::AttributeEval eval(&stage);
  eval.SetTime(time);
  float color[]{1.0f, 1.0f, 1.0f};
  eval.EvalFloat3(prim, "inputs:color", color);
  if (eval.EvalOr(prim, "inputs:enableColorTemperature", false)) {
    const auto tint = lusdview::UsdLuxBlackbodyRgb(
        eval.EvalOr(prim, "inputs:colorTemperature", 6500.0f));
    for (int channel = 0; channel < 3; ++channel) color[channel] *= tint[channel];
  }
  return Vec3{color[0], color[1], color[2]};
}

static bool CollectLightsNode(const lightusd::Stage &stage,
    const lightusd::UsdPrim &prim, const matrix4d &parent_world, double time,
    LightCache *cache, bool parent_visible, matrix4d *child_world,
    bool *child_visible) {
  double dmat[16];
  lightusd::tydra::ComputeLocalTransform(prim, dmat, time);
  const matrix4d local = Mat4FromArray(dmat);
  const bool reset = lightusd::tydra::HasResetXformStack(prim);
  const matrix4d world = reset ? local : (local * parent_world);

  // UsdLux prims use the regular inherited visibility property. Do not let an
  // invisible light continue contributing just because light collection walks
  // the stage independently from geometry visibility.
  bool visible = parent_visible;
  if (const lightusd::Value *v = prim.GetPropertyValue("visibility")) {
    auto visibility = v->as_token();
    if (!visibility) visibility = v->as_string();
    if (visibility && *visibility == "invisible") visible = false;
  }

  const std::string &t = prim.GetTypeName();
  PreviewLight::Kind kind = PreviewLight::Kind::Dome;
  bool is_light = true;
  if (t == "RectLight") kind = PreviewLight::Kind::Rect;
  else if (t == "SphereLight") kind = PreviewLight::Kind::Sphere;
  else if (t == "DiskLight") kind = PreviewLight::Kind::Disk;
  else if (t == "CylinderLight") kind = PreviewLight::Kind::Cylinder;
  else if (t == "DistantLight") kind = PreviewLight::Kind::Distant;
  else is_light = false;

  if (is_light && visible) {
    if (kind == PreviewLight::Kind::Sphere) {
      lightusd::AttributeEval eval(&stage);
      eval.SetTime(time);
      if (eval.EvalOr(prim, "treatAsPoint", false)) {
        kind = PreviewLight::Kind::Point;
      }
    }
    const float intensity = ReadCamFloatCore(prim, "inputs:intensity", 1.0f);
    const float exposure = ReadCamFloatCore(prim, "inputs:exposure", 0.0f);
    const Vec3 color = ReadLuxColor(stage, prim, time);
    const float scale = intensity * std::pow(2.0f, exposure);
    PreviewLight dst;
    dst.kind = kind;
    dst.position = Vec3{float(world.m[3][0]), float(world.m[3][1]),
                        float(world.m[3][2])};
    Vec3 dir = TransformVector(world, Vec3{0.0f, 0.0f, -1.0f});  // -Z forward
    dst.direction = Length(dir) > 1.0e-6f ? Normalize(dir) : Vec3{0, -1, 0};
    // The OUTWARD normal of the emitting face, which for a UsdLux light IS its
    // emission direction (rect/disk/cylinder emit along local -Z / radially).
    // This used to be stored negated, while eval_light's emission-cone test and
    // the mesh lights (PreviewLight::Kind::Mesh, normal = the triangle's outward
    // normal) both read it as the emitting face -- so a rect light pointed AT a
    // surface lit nothing at all, and only lit what was behind it.
    dst.normal = dst.direction;
    dst.radiance = Mul(color, scale);
    if (const lightusd::Value *v =
            prim.GetPropertyValue("inputs:shadow:enable")) {
      if (const bool *b = v->as_bool()) dst.shadow_enable = *b;
    }
    const float radius = ReadCamFloatCore(prim, "inputs:radius", 0.5f);
    const float width = ReadCamFloatCore(prim, "inputs:width", 1.0f);
    const float height = ReadCamFloatCore(prim, "inputs:height", 1.0f);
    const float length = ReadCamFloatCore(prim, "inputs:length", 1.0f);
    constexpr float kPi = 3.14159265358979323846f;
    dst.radius = kind == PreviewLight::Kind::Point ? 0.0f : radius;
    dst.width = width;
    dst.height = height;
    dst.length = length;
    // Local axes in world space, so a shaped light can be sampled over its
    // surface: rect/disk live in the local XY plane, a cylinder runs along +X.
    {
      const Vec3 ax = TransformVector(world, Vec3{1.0f, 0.0f, 0.0f});
      const Vec3 ay = TransformVector(world, Vec3{0.0f, 1.0f, 0.0f});
      if (Length(ax) > 1.0e-8f && Length(ay) > 1.0e-8f) {
        dst.axis_u = Normalize(ax);
        dst.axis_v = Normalize(ay);
      } else {
        OrthonormalBasis(dst.normal, &dst.axis_u, &dst.axis_v);
      }
    }
    if (kind == PreviewLight::Kind::Rect) dst.area = width * height;
    else if (kind == PreviewLight::Kind::Sphere) dst.area = 4 * kPi * radius * radius;
    else if (kind == PreviewLight::Kind::Disk) dst.area = kPi * radius * radius;
    else if (kind == PreviewLight::Kind::Cylinder) dst.area = 2 * kPi * radius * length;
    // UsdLux inputs:normalize: hold the light's POWER fixed as its size
    // changes, by dividing the radiance by the shape's full surface area --
    // the same convention as AddFiniteLight on the RenderScene path, lusdview
    // and the mesh lights. A sphere at or below the punctual gate (1e-5) keeps
    // the undivided intensity: it is shaded as a point light (I/d^2), where
    // the division would blow up as r -> 0.
    bool normalize = false;
    if (const lightusd::Value *v =
            prim.GetPropertyValue("inputs:normalize"))
      if (const bool *b = v->as_bool()) normalize = *b;
    if (normalize && dst.area > 1.0e-8f &&
        (kind != PreviewLight::Kind::Sphere || radius > 1.0e-5f)) {
      dst.radiance = Mul(dst.radiance, 1.0f / dst.area);
    }
    // UsdLux DistantLight: unless normalized, `intensity` is the radiance of the
    // sun disk, so the delivered irradiance is intensity * solid angle of the
    // cone (angle = full apex angle in degrees, default 0.53). Hydra Storm
    // applies exactly this factor (hdSt/light.cpp), which turns the 50000
    // schema fallback into ~3.4. It is only RECORDED here; -distantSolidAngle
    // applies it, because the default contract treats intensity as irradiance.
    if (kind == PreviewLight::Kind::Distant) {
      dst.distant_angle = ReadCamFloatCore(prim, "inputs:angle", 0.53f);
      if (!normalize) {
        dst.solid_angle_scale =
            2.0f * kPi * (1.0f - std::cos(dst.distant_angle / 360.0f * kPi));
      }
    }
    // -usdrecordLook: Storm (hdSt/light.cpp _ApproximateAreaLight) draws a
    // shaped light as a point light at its origin with inverse-square falloff
    // and intensity * 2^exposure * "maximum facing profile" area (pi r^2 for
    // sphere/disk, w*h for rect, length*radius for cylinder; 1 when
    // normalized). Rect and disk lights are spots (cutoff = ShapingAPI cone
    // angle, default 90; falloff = focus) without an emitter cosine term.
    if (StormLookCore() &&
        (kind == PreviewLight::Kind::Sphere || kind == PreviewLight::Kind::Rect ||
         kind == PreviewLight::Kind::Disk ||
         kind == PreviewLight::Kind::Cylinder)) {
      const float storm_radius = ReadCamFloatCore(prim, "inputs:radius", 0.5f);
      float profile = 1.0f;
      if (!normalize) {
        if (kind == PreviewLight::Kind::Sphere || kind == PreviewLight::Kind::Disk)
          profile = kPi * storm_radius * storm_radius;
        else if (kind == PreviewLight::Kind::Rect)
          profile = ReadCamFloatCore(prim, "inputs:width", 1.0f) *
                    ReadCamFloatCore(prim, "inputs:height", 1.0f);
        else
          profile = ReadCamFloatCore(prim, "inputs:length", 1.0f) * storm_radius;
      }
      dst.storm_spot = kind == PreviewLight::Kind::Rect ||
                       kind == PreviewLight::Kind::Disk;
      if (dst.storm_spot) {
        const float cone = ReadCamFloatCore(prim, "inputs:shaping:cone:angle", 90.0f);
        dst.storm_spot_cos = std::cos(cone / 180.0f * kPi);
        dst.storm_spot_focus =
            std::max(0.0f, ReadCamFloatCore(prim, "inputs:shaping:focus", 0.0f));
      }
      dst.kind = PreviewLight::Kind::Point;
      dst.radiance = Mul(color, scale * profile);
      dst.area = 0.0f;
      dst.radius = 0.0f;
    }
    dst.power = std::max(0.0f, Luminance(dst.radiance) * std::max(1.0f, dst.area));
    cache->finite.push_back(std::move(dst));
  }
  *child_world = world;
  *child_visible = visible;
  return true;
}

// Pre-order walk (explicit stack: nesting comes from the file).
void CollectLightsCore(const lightusd::Stage &stage,
                       const lightusd::UsdPrim &prim,
                       const matrix4d &parent_world, double time,
                       LightCache *cache, bool parent_visible) {
  struct Item {
    lightusd::UsdPrim prim;
    matrix4d parent_world;
    bool parent_visible;
  };
  std::vector<Item> stack;
  stack.push_back(Item{prim, parent_world, parent_visible});
  while (!stack.empty()) {
    const Item item = std::move(stack.back());
    stack.pop_back();
    matrix4d child_world{};
    bool child_visible{};
    if (!CollectLightsNode(stage, item.prim, item.parent_world, time, cache,
        item.parent_visible, &child_world, &child_visible))
      continue;
    const auto children = item.prim.GetChildren();
    for (auto it = children.rbegin(); it != children.rend(); ++it) {
      stack.push_back(Item{*it, child_world, child_visible});
    }
  }
}

// Load the scene via next, then stream + build the BVH at the initial time.
// First UsdLuxDomeLight in the composed stage (depth-first), or an invalid prim.
// Accumulates the world transform along the way so the caller can read the dome's
// world-space orientation (out_world is the found dome's local-to-world matrix).
lightusd::UsdPrim FindDomeLightRec(const lightusd::UsdPrim &prim,
                                         const matrix4d &parent_world,
                                         double time, matrix4d *out_world) {
  double dmat[16];
  lightusd::tydra::ComputeLocalTransform(prim, dmat, time);
  const matrix4d local = Mat4FromArray(dmat);
  const bool reset = lightusd::tydra::HasResetXformStack(prim);
  const matrix4d world = reset ? local : (local * parent_world);
  if (prim.GetTypeName() == "DomeLight") {
    if (out_world) *out_world = world;
    return prim;
  }
  // The rest of the subtree in pre-order, with an explicit stack (nesting
  // comes from the file).
  std::vector<std::pair<lightusd::UsdPrim, matrix4d>> stack;
  {
    const auto children = prim.GetChildren();
    for (auto it = children.rbegin(); it != children.rend(); ++it)
      stack.emplace_back(*it, world);
  }
  while (!stack.empty()) {
    const std::pair<lightusd::UsdPrim, matrix4d> item = std::move(stack.back());
    stack.pop_back();
    double cmat[16];
    lightusd::tydra::ComputeLocalTransform(item.first, cmat, time);
    const matrix4d clocal = Mat4FromArray(cmat);
    const matrix4d cworld = lightusd::tydra::HasResetXformStack(item.first)
                                ? clocal
                                : (clocal * item.second);
    if (item.first.GetTypeName() == "DomeLight") {
      if (out_world) *out_world = cworld;
      return item.first;
    }
    const auto children = item.first.GetChildren();
    for (auto it = children.rbegin(); it != children.rend(); ++it)
      stack.emplace_back(*it, cworld);
  }
  return lightusd::UsdPrim();
}

// Build the IBL cache from the --env override or a DomeLight; returns false (and
// leaves ibl invalid) if there is no env, so the renderer falls back to the
// headlight.
bool BuildCoreIbl(const lightusd::Stage &stage, const Options &opt,
                  const std::string &base_dir, double time, IblCache *ibl) {
  std::string env_path = opt.env_file;
  lightusd::UsdPrim env_dome;
  Vec3 scale{1.0f, 1.0f, 1.0f};
  bool rotated = false;
  bool have_dome = false;  // a DomeLight prim was found (may be textureless)
  int probe_format = 0;    // texture:format: 2 mirroredBall / 3 angular
  Vec3 rx{1.0f, 0.0f, 0.0f}, ry{0.0f, 1.0f, 0.0f}, rz{0.0f, 0.0f, 1.0f};
  if (env_path.empty()) {
    for (const lightusd::UsdPrim &root : stage.GetRootPrims()) {
      matrix4d dome_world = matrix4d::identity();
      lightusd::UsdPrim dome =
          FindDomeLightRec(root, matrix4d::identity(), time, &dome_world);
      if (!dome.IsValid()) continue;
      have_dome = true;
      env_dome = dome;
      if (const lightusd::Value *v =
              dome.GetPropertyValue("inputs:texture:file")) {
        auto ap = v->as_asset_path();
        if (!ap) ap = v->as_string();
        if (ap) env_path = *ap;
      }
      if (const lightusd::Value *v =
              dome.GetPropertyValue("inputs:texture:format")) {
        auto t = v->as_token();
        if (!t) t = v->as_string();
        if (t) {
          if (*t == "mirroredBall") probe_format = 2;
          else if (*t == "angular") probe_format = 3;
        }
      }
      float intensity = 1.0f;
      if (const lightusd::Value *v = dome.GetPropertyValue("inputs:intensity"))
        if (const float *f = v->as_float()) intensity = *f;
      float exposure = 0.0f;
      if (const lightusd::Value *v = dome.GetPropertyValue("inputs:exposure"))
        if (const float *f = v->as_float()) exposure = *f;
      const Vec3 color = ReadLuxColor(stage, dome, time);
      const float e = intensity * std::exp2(exposure);
      scale = Vec3{color.x * e, color.y * e, color.z * e};
      // Dome orientation: the dome's local axes in world space (rows of the world
      // rotation, normalized to drop any scale). A world direction is mapped into
      // the dome frame by projecting onto them. Only flagged when meaningfully
      // non-identity, so untransformed domes stay byte-identical.
      Vec3 ax{float(dome_world.m[0][0]), float(dome_world.m[0][1]),
              float(dome_world.m[0][2])};
      Vec3 ay{float(dome_world.m[1][0]), float(dome_world.m[1][1]),
              float(dome_world.m[1][2])};
      Vec3 az{float(dome_world.m[2][0]), float(dome_world.m[2][1]),
              float(dome_world.m[2][2])};
      float la = Length(ax), lb = Length(ay), lc = Length(az);
      if (la > 1.0e-8f && lb > 1.0e-8f && lc > 1.0e-8f) {
        ax = Mul(ax, 1.0f / la);
        ay = Mul(ay, 1.0f / lb);
        az = Mul(az, 1.0f / lc);
        float dev = std::fabs(ax.x - 1.0f) + std::fabs(ax.y) + std::fabs(ax.z) +
                    std::fabs(ay.x) + std::fabs(ay.y - 1.0f) + std::fabs(ay.z) +
                    std::fabs(az.x) + std::fabs(az.y) + std::fabs(az.z - 1.0f);
        if (dev > 1.0e-6f) {
          rotated = true;
          rx = ax;
          ry = ay;
          rz = az;
        }
      }
      break;
    }
  }
  EnvImage env;
  if (env_path.empty()) {
    // A DomeLight with no texture:file is a uniform emitter of color*intensity
    // (times exposure). Synthesize a constant environment so it still lights the
    // scene and fills the background, instead of dropping the light entirely
    // (which rendered a textureless dome black on this path). No dome at all ->
    // no IBL (headlight fallback), unchanged.
    if (!have_dome) return false;
    env.width = 2;
    env.height = 1;
    env.pixels.assign(size_t(env.width) * size_t(env.height), scale);
  } else {
    std::string path = env_path;
    if (!lightusd::AssetResolver::IsAbsolutePath(path)) {
      // Resolve against the layer that authored the dome. The input file may be
      // a wrapper in a different directory (the validation jobs reference the
      // converted asset through one), so the scene-file directory is wrong.
      if (env_dome.IsValid()) path = AnchorAssetCore(env_dome, path);
      if (!lightusd::AssetResolver::IsAbsolutePath(path) &&
          !base_dir.empty()) {
        path = base_dir + "/" + path;
      }
    }
    if (!LoadEnvImageFromFile(path, scale, &env, probe_format == 0)) return false;
    env = RemapProbeToLatlong(std::move(env), probe_format);
  }
  const bool textured = !env_path.empty();
  if (!BuildIblFromEnv(std::move(env), ibl)) return false;
  ibl->env.DropFloatPixels();  // only looked up from here on
  ibl->textured = textured;
  ibl->rotated = rotated;
  ibl->rx = rx;
  ibl->ry = ry;
  ibl->rz = rz;
  return true;
}

// Keep dome lighting separate from the camera backdrop, as in FrameRecorder.
bool CollectDomeLightForGpu(const lightusd::Stage &stage, double time,
                            const std::string &base_dir, LightCache *cache) {
  if (!cache || cache->has_dome) return false;
  lightusd::UsdPrim dome;
  matrix4d dome_world = matrix4d::identity();
  for (const lightusd::UsdPrim &root : stage.GetRootPrims()) {
    dome = FindDomeLightRec(root, matrix4d::identity(), time, &dome_world);
    if (dome.IsValid()) break;
  }
  if (!dome.IsValid()) return false;
  const float intensity = ReadCamFloatCore(dome, "inputs:intensity", 1.0f);
  const float exposure = ReadCamFloatCore(dome, "inputs:exposure", 0.0f);
  const Vec3 color = ReadLuxColor(stage, dome, time);
  const float e = intensity * std::exp2(exposure);
  PreviewLight light;
  light.kind = PreviewLight::Kind::Dome;
  light.radiance = Mul(color, e);
  light.power = std::max(0.0f, Luminance(light.radiance));
  light.camera_hidden = true;
  std::string file;
  if (const lightusd::Value *v = dome.GetPropertyValue("inputs:texture:file")) {
    auto ap = v->as_asset_path();
    if (!ap) ap = v->as_string();
    if (ap) file = *ap;
  }
  std::string format;
  if (const lightusd::Value *v = dome.GetPropertyValue("inputs:texture:format")) {
    auto t = v->as_token();
    if (!t) t = v->as_string();
    if (t) format = *t;
  }
  const bool latlong = format.empty() || format == "automatic" || format == "latlong";
  const int probe_format = format == "mirroredBall" ? 2 : format == "angular" ? 3 : 0;
  if (!file.empty() && (latlong || probe_format != 0)) {
    // Resolve relative to the layer that authored the dome (the root-layer
    // anchor covers most assets), then fall back to the scene directory the
    // same way the CPU IBL path does. Without the fallback a relative
    // DomeLight texture was silently dropped on the GPU paths.
    std::string path = lightusd::AssetResolver::IsAbsolutePath(file)
                           ? file : AnchorAssetCore(dome, file);
    if (!lightusd::AssetResolver::IsAbsolutePath(path) && !base_dir.empty()) {
      path = lightusd::AssetResolver::JoinPath(base_dir, path);
    }
    EnvImage env;
    if (LoadEnvImageFromFile(path, Vec3{1.0f, 1.0f, 1.0f}, &env)) {
      cache->dome_image = RemapProbeToLatlong(std::move(env), probe_format);
    }
  } else if (!file.empty()) {
    std::cerr << "WARN: GPU dome texture format '" << format
              << "' unsupported; using a uniform dome\n";
  }
  // Dome local axes in world space (normalized rows of the world rotation).
  Vec3 ax{float(dome_world.m[0][0]), float(dome_world.m[0][1]), float(dome_world.m[0][2])};
  Vec3 ay{float(dome_world.m[1][0]), float(dome_world.m[1][1]), float(dome_world.m[1][2])};
  Vec3 az{float(dome_world.m[2][0]), float(dome_world.m[2][1]), float(dome_world.m[2][2])};
  const float la = Length(ax), lb = Length(ay), lc = Length(az);
  if (la > 1.0e-8f && lb > 1.0e-8f && lc > 1.0e-8f) {
    ax = Mul(ax, 1.0f / la);
    ay = Mul(ay, 1.0f / lb);
    az = Mul(az, 1.0f / lc);
    const float dev = std::fabs(ax.x - 1.0f) + std::fabs(ax.y) + std::fabs(ax.z) +
                      std::fabs(ay.x) + std::fabs(ay.y - 1.0f) + std::fabs(ay.z) +
                      std::fabs(az.x) + std::fabs(az.y) + std::fabs(az.z - 1.0f);
    if (dev > 1.0e-6f) {
      cache->dome_rotated = true;
      cache->dome_rx = ax;
      cache->dome_ry = ay;
      cache->dome_rz = az;
    }
  }
  cache->dome = std::move(light);
  cache->has_dome = true;
  return true;
}

bool PayloadPathWithin(const std::string &path, const std::string &ancestor) {
  if (path == ancestor) return true;
  if (ancestor.empty() || ancestor == "/") return !path.empty() && path[0] == '/';
  return path.size() > ancestor.size() &&
         path.compare(0, ancestor.size(), ancestor) == 0 &&
         path[ancestor.size()] == '/';
}

bool PayloadIntersectsMask(const std::string &payload_path,
                           const std::vector<std::string> &mask) {
  for (const std::string &mask_path : mask) {
    if (mask_path.empty() || mask_path[0] == '!') continue;
    if (PayloadPathWithin(payload_path, mask_path) ||
        PayloadPathWithin(mask_path, payload_path)) {
      return true;
    }
  }
  return false;
}

// The library names its own limit field; name the option that raises it.
static void AppendArrayLimitHint(uint64_t limit, std::string *msg) {
  if (!msg || msg->find("exceeds max_array_elements") == std::string::npos) {
    return;
  }
  if (msg->back() != '\n') *msg += '\n';
  *msg += "hint: raise -maxArrayElements (now " +
          std::to_string(limit) +
          ") for large trusted USDC files";
}

bool LoadCoreStageBudgeted(const Options &opt, lightusd::Stage *stage,
                           std::string *warn, std::string *err,
                           lightusd::ValueClipStageLoader *clip_loader) {
  if (!stage) {
    if (err) *err = "null Stage output";
    return false;
  }
  lightusd::StageSessionOptions session_options;
  // The local-file CLI supports ordinary USD layer-relative references,
  // including sibling directories. Keep its finite load/memory limits while
  // opting into compatibility resolution; API sessions remain untrusted by
  // default.
  session_options.load.input_policy = lightusd::InputPolicy::Trusted;
  session_options.compose = true;
  session_options.composition.load_payloads = true;
  session_options.composition.error_when_asset_not_found = true;
  session_options.composition.variant_overrides = opt.variant_overrides;
  session_options.composition.variant_overrides_by_path = opt.preview_variant_overrides;
  // Host applications (lusdr_host.hh) add translators and search paths here;
  // value clips below copy this configuration, so they translate alike.
  if (const auto &configure = lusdrender::ActiveHostHooks().configure_resolver)
    configure(session_options.resolver);
  // A render mask is also a composition boundary. Loading every payload and
  // filtering its geometry afterwards defeats the memory purpose of -mask on
  // payload-heavy scenes. Keep payloads whose authored prim path intersects a
  // requested subtree; selected payloads may still contain nested payloads.
  if (!opt.mask.empty()) {
    const std::vector<std::string> payload_mask = opt.mask;
    session_options.composition.load_payloads = false;
    session_options.composition.payload_policy =
        [payload_mask](const lightusd::Path &prim_path,
                       const std::string &) {
          return PayloadIntersectsMask(prim_path.str(), payload_mask);
        };
  }
  session_options.load.limits.max_resident_bytes =
      MemBudget::Get().Cap() * 55 / 100;
  session_options.load.limits.max_input_bytes = session_options.load.limits.max_resident_bytes;
  session_options.load.limits.max_asset_bytes = session_options.load.limits.max_resident_bytes;
  session_options.load.limits.max_array_elements = size_t(opt.max_array_elements);
  // The hardened crate/composition defaults cap these separately, so raise
  // them too: otherwise -maxArrayElements cannot load large trusted scenes
  // such as the full Moana Island layers.
  session_options.load.usdc_options.crate_options.max_array_elements =
      size_t(opt.max_array_elements);
  session_options.composition.max_array_elements =
      size_t(opt.max_array_elements);
  session_options.cache_retention = lightusd::CacheRetention::LayersOnly;
  lightusd::StageSession session;
  if (!session.OpenFile(opt.input, session_options)) {
    if (warn) *warn = session.GetWarning();
    if (err) *err = session.GetError();
    AppendArrayLimitHint(opt.max_array_elements, err);
    return false;
  }
  if (!opt.mask.empty()) {
    const std::vector<lightusd::Path> deferred =
        session.GetDeferredPayloadPaths();
    if (!deferred.empty()) {
      std::cerr << "core: " << deferred.size()
                << " payload(s) deferred outside -mask\n";
    }
  }
  if (clip_loader) {
    const std::vector<std::string> dependencies = session.GetLayerDependencies();
    const lightusd::ResolverConfig resolver_config = session_options.resolver;
    const std::string input = opt.input;
    const auto clip_limits = session_options.load.limits;
    // Curves drop a clip error, so warn here, once per file.
    struct ClipWarnings {
      std::mutex mu;
      std::set<std::string> files;
    };
    auto reported = std::make_shared<ClipWarnings>();
    *clip_loader = [resolver_config, dependencies, input, clip_limits, reported](
        const std::string &asset, lightusd::Stage *clip_stage,
        std::string *clip_warn, std::string *clip_err) {
      if (!clip_stage) return false;
      auto base_dir = [](const std::string &file) {
        const size_t slash = file.find_last_of("/\\");
        return slash == std::string::npos ? std::string(".")
                                          : file.substr(0, slash);
      };
      lightusd::AssetResolver resolver(resolver_config);
      std::vector<std::string> candidates;
      candidates.push_back(resolver.ResolvePath(
          asset, base_dir(input), resolver_config.enable_suffix_fallback));
      for (const std::string &dependency : dependencies) {
        candidates.push_back(resolver.ResolvePath(
            asset, base_dir(dependency),
            resolver_config.enable_suffix_fallback));
      }
      std::string resolved;
      for (const std::string &candidate : candidates) {
        if (!candidate.empty() && resolver.Exists(candidate)) {
          resolved = candidate;
          break;
        }
      }
      if (resolved.empty()) {
        if (clip_err) *clip_err = "asset not found: " + asset;
        return false;
      }
      lightusd::StageSessionOptions clip_options;
      clip_options.load.input_policy = lightusd::InputPolicy::Trusted;
      clip_options.load.limits = clip_limits;
      // As for the stage: the crate and composition caps are separate.
      clip_options.load.usdc_options.crate_options.max_array_elements =
          clip_limits.max_array_elements;
      clip_options.composition.max_array_elements =
          clip_limits.max_array_elements;
      clip_options.resolver = resolver_config;
      clip_options.composition.load_payloads = true;
      clip_options.composition.error_when_asset_not_found = true;
      lightusd::StageSession clip_session;
      if (!clip_session.OpenFile(resolved, clip_options)) {
        if (clip_warn) *clip_warn = clip_session.GetWarning();
        std::string message = clip_session.GetError();
        AppendArrayLimitHint(clip_limits.max_array_elements, &message);
        {
          std::lock_guard<std::mutex> lock(reported->mu);
          if (reported->files.insert(resolved).second)
            std::cerr << "WARN: value clip not loaded: " << resolved << ": "
                      << message << "\n";
        }
        if (clip_err) *clip_err = message;
        return false;
      }
      auto taken = clip_session.CloseAndTakeStage();
      if (!taken) {
        if (clip_err) *clip_err = "clip stage is still retained";
        return false;
      }
      *clip_stage = std::move(*taken);
      return true;
    };
  }
  auto taken = session.CloseAndTakeStage();
  if (!taken) {
    if (err) *err = "stage is still retained";
    return false;
  }
  *stage = std::move(*taken);
  if (warn) *warn = session.GetWarning();
  AppendArrayLimitHint(opt.max_array_elements, warn);
  if (err) err->clear();
  return true;
}

bool HasAuthoredProperty(const lightusd::UsdPrim &prim,
                         const char *name) {
  const lightusd::PrimSpec *spec = prim.GetPrimSpec();
  return spec && spec->property(name);
}

uint32_t RenderPurposeMask(const std::vector<std::string> &purposes) {
  uint32_t mask = 0;
  for (const std::string &purpose : purposes) {
    if (purpose == "default") mask |= kPurposeDefaultBit;
    else if (purpose == "render") mask |= kPurposeRenderBit;
    else if (purpose == "proxy") mask |= kPurposeProxyBit;
    else if (purpose == "guide") mask |= kPurposeGuideBit;
  }
  return mask;
}

void AppendCollectionMask(const std::vector<lightusd::Path> &includes,
                          const std::vector<lightusd::Path> &excludes,
                          bool include_root, std::vector<std::string> *mask) {
  if (!mask) return;
  if (!include_root) {
    for (const auto &path : includes) mask->push_back(path.prim_path().str());
  }
  for (const auto &path : excludes) {
    mask->push_back("!" + path.prim_path().str());
  }
}

bool CaptureSource(const std::string& source, CaptureAov* aov) {
  if (source.empty() || source == "Ci" || source == "color") *aov = CaptureAov::Color;
  else if (source == "depth" || source == "z") *aov = CaptureAov::Depth;
  else if (source == "worldNormal" || source == "N") *aov = CaptureAov::WorldNormal;
  else if (source == "geometricNormal") *aov = CaptureAov::GeometricNormal;
  else if (source == "shadingNormal") *aov = CaptureAov::ShadingNormal;
  else if (source == "Neye" || source == "eyeNormal") *aov = CaptureAov::EyeNormal;
  else if (source == "primId") *aov = CaptureAov::PrimId;
  else if (source == "materialId") *aov = CaptureAov::MaterialId;
  else return false;
  return true;
}

bool ApplyUsdRenderOptions(const lightusd::Stage &stage,
                           Options *opt) {
  if (!opt) return false;
  using namespace lightusd;

  UsdPrim pass;
  RenderPassData pass_data;
  if (!opt->render_pass.empty()) {
    pass = stage.GetPrimAtPath(opt->render_pass);
    if (!GetRenderPassData(stage, pass, &pass_data, opt->timecode)) {
      std::cerr << "Invalid RenderPass path: " << opt->render_pass << "\n";
      return false;
    }
    if (!pass_data.command.is_empty()) {
      std::cerr << "WARN: RenderPass command is preserved but never executed\n";
    }
    AppendCollectionMask(pass_data.render_visibility_includes,
                         pass_data.render_visibility_excludes,
                         pass_data.render_visibility_include_root, &opt->mask);
  }

  std::string settings_path = opt->render_settings;
  std::string product_path = opt->render_product;
  if (!pass_data.render_source.empty()) {
    const UsdPrim source = stage.GetPrimAtPath(pass_data.render_source[0]);
    if (IsRenderSettings(source) && settings_path.empty())
      settings_path = source.GetPath().str();
    else if (IsRenderProduct(source) && product_path.empty())
      product_path = source.GetPath().str();
  }
  if (settings_path.empty() && stage.GetMeta().renderSettingsPrimPath_set)
    settings_path = stage.GetMeta().renderSettingsPrimPath;

  UsdPrim settings_prim = settings_path.empty()
                              ? UsdPrim()
                              : stage.GetPrimAtPath(settings_path);
  RenderSettingsData settings;
  if (!settings_path.empty() &&
      !GetRenderSettingsData(stage, settings_prim, &settings, opt->timecode)) {
    std::cerr << "Invalid RenderSettings path: " << settings_path << "\n";
    return false;
  }
  if (settings_prim) {
    if (!opt->width_explicit && HasAuthoredProperty(settings_prim, "resolution"))
      opt->width = std::max(1, settings.resolution[0]);
    if (!opt->height_explicit && HasAuthoredProperty(settings_prim, "resolution"))
      opt->height = std::max(1, settings.resolution[1]);
    if (!opt->camera_explicit && !settings.camera.empty())
      opt->camera = settings.camera[0].prim_path().str();
    if (!opt->purpose_explicit) {
      const uint32_t mask = RenderPurposeMask(settings.included_purposes);
      if (mask) opt->purpose_mask = mask;
    }
    if (product_path.empty() && !settings.products.empty())
      product_path = settings.products[0].prim_path().str();
  }

  if (!product_path.empty()) {
    const UsdPrim product_prim = stage.GetPrimAtPath(product_path);
    RenderProductData product;
    if (!GetRenderProductData(stage, product_prim, &product, opt->timecode)) {
      std::cerr << "Invalid RenderProduct path: " << product_path << "\n";
      return false;
    }
    if (!opt->width_explicit && HasAuthoredProperty(product_prim, "resolution"))
      opt->width = std::max(1, product.resolution[0]);
    if (!opt->height_explicit && HasAuthoredProperty(product_prim, "resolution"))
      opt->height = std::max(1, product.resolution[1]);
    if (!opt->camera_explicit && !product.camera.empty())
      opt->camera = product.camera[0].prim_path().str();
    for (const Path &var_path : product.ordered_vars) {
      RenderVarData var;
      const UsdPrim var_prim = stage.GetPrimAtPath(var_path.prim_path());
      if (!GetRenderVarData(stage, var_prim, &var, opt->timecode)) continue;
      if (!opt->aov_explicit && product.ordered_vars.size() == 1) {
        if (var.source_type != "raw" || !CaptureSource(var.source_name, &opt->aov)) {
          std::cerr << "Unsupported RenderVar source: " << var.source_name << "\n";
          return false;
        }
      } else if (!opt->aov_explicit && !opt->all_render_products && product.ordered_vars.size() > 1) {
        std::cerr << "Multiple RenderVars require --all-products or --aov\n";
        return false;
      }
    }
  }
  return true;
}

bool RefreshVolumesCore(RenderContext &ctx, double time) {
  // UsdVol volumes (OpenVDB) -> dense grids for raymarching. Extend bounds with
  // each volume's world AABB BEFORE resolving the camera, so a volume-only scene
  // (or one whose volume sits away from the origin, e.g. an explosion sim) is
  // framed and rendered instead of leaving the auto-camera looking at an empty
  // origin.
  ctx.volumes.clear();
  ctx.bounds = ctx.geometry_bounds;
  const size_t volume_budget_bytes = std::max<size_t>(
      size_t(64) << 20,
      std::min<size_t>(size_t(512) << 20,
                       MemBudget::Get().Cap() / 16));
  size_t volume_density_bytes = 0;
  const bool sparse_cpu = !ctx.opt.vulkan && !ctx.opt.vulkan_rt && !ctx.opt.use_d3d &&
                          !ctx.opt.hip && !ctx.opt.cuda &&
                          ctx.opt.volume_level_set == Options::VolumeLevelSet::Surface;
  size_t cache_budget = 0;
  if ((sparse_cpu || !ctx.opt.volume_mtlx_file.empty()) && MemBudget::Get().Cap()) {
    const size_t cap = MemBudget::Get().Cap();
    const size_t rss = MemBudget::Get().ProcessRSS();
    const size_t available = cap - std::min(cap, rss);
    // Reserve room for dense fields and the rest of the render. A nonzero
    // minimum means an exhausted budget cannot accidentally mean unlimited.
    const size_t after_dense = available > volume_budget_bytes
                                   ? available - volume_budget_bytes : 1;
    cache_budget = std::max<size_t>(1, std::min(cap / 2, after_dense));
  }
  if (!ctx.opt.volume_mtlx_file.empty() && !cache_budget)
    cache_budget = volume_budget_bytes;
  auto volume_cache = std::make_shared<lightusd::tydra::vol::FieldCache>(
      lightusd::tydra::vol::AssetReader{}, cache_budget);
  for (const lightusd::UsdPrim &root : ctx.stage.GetRootPrims())
    CollectVolumesCore(ctx.stage, root, matrix4d::identity(), time,
                       DirName(ctx.opt.input), &ctx.volumes, volume_budget_bytes,
                       &volume_density_bytes, sparse_cpu, volume_cache,
                       !ctx.opt.volume_mtlx_file.empty());
  if (!ctx.opt.volume_mtlx_file.empty()) {
    std::unique_ptr<lu_mtlx_document, decltype(&lu_mtlx_document_destroy)> document(
        lu_mtlx_document_create(), &lu_mtlx_document_destroy);
    if (!document ||
        !lu_mtlx_document_parse_file(document.get(), ctx.opt.volume_mtlx_file.c_str())) {
      std::cerr << "MaterialX volume document failed: "
                << (document ? lu_mtlx_document_error(document.get()) : "out of memory") << "\n";
      return false;
    }
    std::string resolved_xml;
    if (char *xml = lu_mtlx_document_resolved_xml(document.get())) {
      resolved_xml = xml;
      std::free(xml);
    }
    lightusd::tydra::RenderScene scene;
    for (const VolumeData& volume : ctx.volumes) scene.volumes.push_back(volume.materialx_volume);
    lightusd::tydra::MtlxConverter converter;
    if (!converter.ApplyLookToRenderScene(resolved_xml, ctx.opt.volume_mtlx_look,
                                          &scene, ctx.opt.volume_mtlx_file)) {
      std::cerr << "MaterialX volume look failed: " << converter.GetError() << "\n";
      return false;
    }
    for (size_t i = 0; i < ctx.volumes.size(); ++i)
      ctx.volumes[i].materialx_volume = std::move(scene.volumes[i]);
  }
  ExpandBoundsByVolume(ctx.volumes, &ctx.bounds);
  if (!ctx.volumes.empty()) {
    std::cerr << "rt volumes: " << ctx.volumes.size() << " (dense density "
              << volume_density_bytes / (1024 * 1024) << "/"
              << volume_budget_bytes / (1024 * 1024) << " MiB, cache "
              << volume_cache->bytes_used() / (1024 * 1024);
    if (cache_budget) std::cerr << "/" << cache_budget / (1024 * 1024);
    std::cerr << " MiB)\n";
  }

  return true;
}

bool UpdateFlatFrame(RenderContext &ctx, double t) {
  FlatFrameCache &fc = ctx.flat_frame;
  if (!fc.valid || ctx.use_tlas || ctx.tlas) return false;
  // Direct subdivision patches are rebuilt with the whole frame.
  if (SubdDirectEnabled()) return false;
  const DirectScene &d = ctx.direct;
  if (d.points || d.has_round_curves() || d.has_flat_curves() || d.has_ribbons() ||
      d.bez_curves || d.has_ellipses() || d.gsplat_scene || d.spheres || d.tets ||
      !d.shapes.empty())
    return false;
  const Options &opt = ctx.opt;
  const auto stream_t0 = std::chrono::steady_clock::now();
  // Collect at t exactly as ExtractAndBuildBVH does; the job list must match.
  std::vector<MeshJobCore> jobs;
  std::vector<InstanceRT> instances;
  std::unordered_map<std::string, uint32_t> proto_ids;
  std::vector<ProtoBuildReq> protos;
  std::vector<CurveJobCore> curve_jobs;
  CurveProtoCollect curve_inst;
  RTPreviewStats scratch_stats;
  std::unordered_set<std::string> proto_holders;
  lightusd::tydra::CollectPrototypePaths(ctx.stage, &proto_holders);
  for (const lightusd::UsdPrim &root : ctx.stage.GetRootPrims()) {
    CollectSceneSplit(ctx.stage, root, matrix4d::identity(), lusdr::Purpose::Default, t,
                      opt.mask, &jobs, &instances, &proto_ids, &protos, &curve_jobs,
                      &curve_inst, &scratch_stats, &proto_holders);
  }
  if (!instances.empty() || !curve_inst.instances.empty() || !curve_jobs.empty())
    return false;
  ExpandGeomSubsetJobsCore(ctx.stage, t, &jobs);
  if (jobs.size() != fc.jobs.size()) return false;
  std::vector<MeshJobCore> restream;
  std::vector<size_t> which;
  for (size_t i = 0; i < jobs.size(); ++i) {
    const MeshJobCore &a = jobs[i], &b = fc.jobs[i];
    if (a.prim.GetPath() != b.prim.GetPath() || a.subset_faces != b.subset_faces ||
        bool(a.bind_prim) != bool(b.bind_prim) ||
        (a.bind_prim && a.bind_prim.GetPath() != b.bind_prim.GetPath()) ||
        a.purpose != b.purpose)
      return false;
    const bool moved = std::memcmp(&a.world, &b.world, sizeof(a.world)) != 0;
    if (moved || fc.dynamic[i]) {
      restream.push_back(b);  // keeps the resolved material
      restream.back().world = a.world;
      which.push_back(i);
    }
  }
  const size_t ntris = ctx.tris.size();
  if (!restream.empty()) {
    bool want_colors = false;
    for (const MeshJobCore &j : fc.jobs)
      if (j.vertex_color) { want_colors = true; break; }
    std::vector<float> v, uvs, uvs1, nrm, gp;
    std::vector<FlatTri> tris;
    ByteVec col, gpv;
    std::vector<TriMat> mats;
    std::vector<lightusd::tydra::LightRtOpenPBRParams> openpbr;
    Bounds bounds;
    std::vector<size_t> counts;
    std::vector<Bounds> jb;
    const bool uv1 = FlatStreamWantsUv1(ctx, fc.jobs);
    const FlatStreamOut fo{&v, &tris, &uvs, uv1 ? &uvs1 : nullptr, &bounds, &scratch_stats,
                           &mats, fc.want_openpbr ? &openpbr : nullptr, &col, &nrm, &gp,
                           &gpv, &counts, &jb};
    if (!StreamFlatJobs(ctx, restream, t, want_colors, fo)) return false;
    if (counts.size() != restream.size()) return false;
    size_t total = 0;
    for (size_t k = 0; k < which.size(); ++k) {
      if (counts[k] != fc.count[which[k]]) return false;  // topology changed
      total += counts[k];
    }
    // Per-triangle strides of every parallel buffer, checked before patching.
    auto stride = [&](size_t full, size_t part, size_t *out) {
      if (full == 0 && part == 0) { *out = 0; return true; }
      if (ntris == 0 || total == 0 || full % ntris || part % total) return false;
      *out = full / ntris;
      return part / total == *out;
    };
    size_t sv, suv, suv1, sn, sc, sg, sgv;
    if (!stride(ctx.vertices.size(), v.size(), &sv) || sv != 9 ||
        tris.size() != total || !stride(ctx.tri_uvs.size(), uvs.size(), &suv) ||
        !stride(ctx.tri_uvs1.size(), uvs1.size(), &suv1) ||
        !stride(ctx.tri_normals.size(), nrm.size(), &sn) ||
        !stride(ctx.tri_colors.size(), col.size(), &sc) ||
        !stride(ctx.tri_geomprops.size(), gp.size(), &sg) ||
        !stride(ctx.tri_geomprops_valid.size(), gpv.size(), &sgv))
      return false;
    size_t src = 0;
    for (size_t k = 0; k < which.size(); ++k) {
      const size_t i = which[k], dst = fc.first[i], c = counts[k];
      std::copy_n(v.begin() + src * sv, c * sv, ctx.vertices.begin() + dst * sv);
      for (size_t q = 0; q < c; ++q) {
        FlatTri nt = tris[src + q];
        nt.mat_id = ctx.tris[dst + q].mat_id;  // material table is kept
        ctx.tris[dst + q] = nt;
      }
      if (suv) std::copy_n(uvs.begin() + src * suv, c * suv, ctx.tri_uvs.begin() + dst * suv);
      if (suv1) std::copy_n(uvs1.begin() + src * suv1, c * suv1, ctx.tri_uvs1.begin() + dst * suv1);
      if (sn) std::copy_n(nrm.begin() + src * sn, c * sn, ctx.tri_normals.begin() + dst * sn);
      if (sc) std::copy_n(col.begin() + src * sc, c * sc, ctx.tri_colors.begin() + dst * sc);
      if (sg) std::copy_n(gp.begin() + src * sg, c * sg, ctx.tri_geomprops.begin() + dst * sg);
      if (sgv) std::copy_n(gpv.begin() + src * sgv, c * sgv, ctx.tri_geomprops_valid.begin() + dst * sgv);
      fc.job_bounds[i] = jb[k];
      fc.jobs[i].world = restream[k].world;
      src += c;
    }
    ctx.bounds = Bounds();
    for (const Bounds &b : fc.job_bounds) MergeBounds(&ctx.bounds, b);
    // Rebuild only the BVH chunks holding a re-streamed triangle. Builds are
    // deterministic, so the frame is byte-identical to a -timecode render. A
    // refit (lrt_tri_scene_refit) is not: the kept tree topology can pick a
    // different triangle where two tie on a shared edge, and on a deforming
    // mesh the refit tree traced slower than a rebuild saved.
    const auto bvh_t0 = std::chrono::steady_clock::now();
    lrt_tri_build_options bo;
    std::memset(&bo, 0, sizeof(bo));
    bo.quality = opt.quality;
    bo.layout = LRT_TRI_LAYOUT_AUTO;
    bo.max_leaf_size = 0;
    bo.num_threads = WorkerThreadCount(opt.threads);
    auto touched = [&](size_t first, size_t count) {
      for (size_t i : which)
        if (fc.first[i] < first + count && first < fc.first[i] + fc.count[i]) return true;
      return false;
    };
    auto update = [&](lrt_tri_scene **slot, size_t first, size_t count) {
      if (!touched(first, count)) return true;
      lrt_result e = LRT_RESULT_OK;
      lrt_tri_scene *ns = lrt_tri_scene_build(ctx.vertices.data() + first * 9, count, &bo, &e);
      if (!ns) return false;
      lrt_tri_scene_free(*slot);
      *slot = ns;
      return true;
    };
    if (ctx.scene) {
      if (!update(&ctx.scene, 0, ntris)) return false;
    } else {
      for (TriangleSceneChunk &chunk : ctx.triangle_chunks) {
        lrt_tri_scene *chunk_scene = chunk.scene.release();
        const bool ok = update(&chunk_scene, chunk.first, chunk.count);
        chunk.scene.reset(chunk_scene);
        if (!ok) return false;
      }
    }
    const auto bvh_t1 = std::chrono::steady_clock::now();
    ctx.stream_seconds = std::chrono::duration<double>(bvh_t0 - stream_t0).count();
    ctx.bvh_seconds = std::chrono::duration<double>(bvh_t1 - bvh_t0).count();
  }
  ctx.frame_time = t;
  g_display_primvar_time.store(t, std::memory_order_relaxed);
  return true;
}

bool BuildRenderContext(const Options &opt, RenderContext &ctx) {
  ctx.opt = opt;
  ctx.width = opt.width > 0 ? opt.width : 960;
  ctx.mtlx_geomprop_requests.clear();
  if (ctx.opt.mtlx_runtime) {
    std::vector<lusdview::MaterialXGeomPropValue> requests;
    if (!lusdview::MaterialXSurfaceRuntimeGeomPropRequests(
            ctx.opt.mtlx_runtime.get(), &requests)) {
      std::cerr << "Failed to inspect MaterialX geometry-property requests\n";
      return false;
    }
    ctx.mtlx_geomprop_requests.reserve(requests.size());
    for (const auto& request : requests) {
      MtlxGeomPropRequest converted;
      converted.name = request.name;
      converted.type = static_cast<uint8_t>(request.type);
      switch (request.type) {
        case lusdview::MaterialXGeomPropType::Float:
        case lusdview::MaterialXGeomPropType::Integer:
        case lusdview::MaterialXGeomPropType::Boolean:
          converted.components = 1;
          break;
        case lusdview::MaterialXGeomPropType::Vector2:
          converted.components = 2;
          break;
        case lusdview::MaterialXGeomPropType::Color3:
        case lusdview::MaterialXGeomPropType::Vector3:
          converted.components = 3;
          break;
        case lusdview::MaterialXGeomPropType::Color4:
        case lusdview::MaterialXGeomPropType::Vector4:
          converted.components = 4;
          break;
      }
      converted.integer = request.type == lusdview::MaterialXGeomPropType::Integer ||
                          request.type == lusdview::MaterialXGeomPropType::Boolean;
      ctx.mtlx_geomprop_requests.push_back(std::move(converted));
    }
  }

  const auto load_t0 = std::chrono::steady_clock::now();
  std::string warn, err;
  // LoadUSDComposed resolves references/payloads/sublayers in place (anchored to
  // the input dir), so lusdrender consumes raw reference-composed scenes (e.g.
  // Caldera prefab stubs) directly — no external usdcat --flatten step. Self-
  // contained / pre-flattened inputs skip composition (identical to LoadUSD).
  if (!LoadCoreStageBudgeted(opt, &ctx.stage, &warn, &err,
                             &ctx.clip_stage_loader)) {
    if (!warn.empty()) std::cerr << "WARN: " << warn << "\n";
    std::cerr << "Failed to load USD (next): " << err << "\n";
    return false;
  }
  if (!warn.empty()) std::cerr << "WARN: " << warn << "\n";
  const auto load_t1 = std::chrono::steady_clock::now();
  ctx.load_seconds = std::chrono::duration<double>(load_t1 - load_t0).count();

  if (!ApplyUsdRenderOptions(ctx.stage, &ctx.opt)) return false;
  if (ctx.opt.aov == CaptureAov::ShadingNormal ||
      ctx.opt.aov == CaptureAov::EyeNormal || ctx.opt.all_render_products)
    ctx.opt.smooth = true;
  ctx.width = ctx.opt.width > 0 ? ctx.opt.width : 960;

  // The composed stage is the memory baseline; everything our pool allocator
  // tracks (triangle buffers) must fit in cap - base. Abort now if compose alone
  // already blew the cap.
  std::string why;
  if (MemBudget::Get().WouldExceed(0, &why)) {
    std::cerr << "Aborting after load: " << why
              << ".\n  Raise -maxMem, restrict with -mask, or pre-flatten.\n";
    return false;
  }
  MemBudget::Get().SnapshotBase();

  ctx.up_axis = GetUpAxis(ctx.stage.GetUpAxis());
  ctx.geometry_animated = SceneGeometryAnimated(ctx.stage, ctx.opt.mask);

  // Initial time: default value unless -timecode was given. -defaultTime forces
  // the default (NaN) explicitly.
  const double init_time = ctx.opt.default_time
                               ? std::numeric_limits<double>::quiet_NaN()
                               : ctx.opt.timecode;
  // Image-based lighting: an explicit --env override wins, else the first
  // UsdLuxDomeLight's texture (scaled by intensity*color). Camera-light-only
  // comparisons suppress authored lighting, including a stage DomeLight, but
  // retain an explicitly requested --env.
  // Done before any geometry is built: decoding and filtering a large map needs
  // several times its final size for a moment, and memory use is lowest here. It
  // runs beside the walk that collects the scene; both only read the stage.
  const auto read_policy = WorkerThreadCount(ctx.opt.threads) > 1
                               ? std::launch::async
                               : std::launch::deferred;
  std::future<void> ibl;
  if (!ctx.opt.reference_camera_light || !ctx.opt.env_file.empty()) {
    ibl = std::async(read_policy, [&ctx, init_time] {
      BuildCoreIbl(ctx.stage, ctx.opt, DirName(ctx.opt.input), init_time, &ctx.ibl);
    });
  }
  // Finite UsdLux lights (Rect/Sphere/Disk/Cylinder/Distant) -> ctx.lights, so the
  // shading path lights interiors that the dome can't reach (e.g. ALab's shot rig).
  ctx.lights = LightCache{};
  std::future<void> lights;
  if (!ctx.opt.reference_camera_light) {
    lights = std::async(read_policy, [&ctx, init_time] {
      for (const lightusd::UsdPrim &root : ctx.stage.GetRootPrims())
        CollectLightsCore(ctx.stage, root, matrix4d::identity(), init_time, &ctx.lights);
    });
  }
  auto scene_collected = [&] {
    if (ibl.valid()) ibl.get();
    if (lights.valid()) lights.get();
    if (ctx.opt.stats && ctx.ibl.valid) {
      std::cerr << "ibl: " << ctx.ibl.env.width << "x" << ctx.ibl.env.height
                << " (" << (ctx.opt.env_file.empty() ? "DomeLight" : "--env") << ")\n";
    }
  };
  if (!ExtractAndBuildBVH(ctx, init_time, scene_collected)) return false;

  ctx.geometry_bounds = ctx.bounds;
  if (!RefreshVolumesCore(ctx, init_time)) return false;

  ResolveCameraCore(ctx);
  ResolveBackPlateCore(ctx);

  if (!ctx.opt.reference_camera_light && ctx.opt.distant_solid_angle) {
    for (PreviewLight &light : ctx.lights.finite) {
      if (light.kind != PreviewLight::Kind::Distant) continue;
      const float scale = light.solid_angle_scale * ctx.opt.distant_scale;
      light.radiance = Mul(light.radiance, scale);
      light.power *= scale;
    }
  }
  // RenderImage owns the reference-camera light so it can apply the same
  // override in all shading modes. Keep the stage light cache free of it here:
  // reference-camera-add copies this cache and adds the camera light itself.
  AppendPowerCdf(&ctx.lights.finite, &ctx.lights.finite_cdf);
  if (ctx.opt.stats && !ctx.lights.finite.empty())
    std::cerr << "rt finite lights: " << ctx.lights.finite.size() << "\n";

  if (!ctx.opt.reference_camera_light) CollectMeshLightsCore(ctx);
  if (opt.stats && !ctx.lights.mesh.empty())
    std::cerr << "rt mesh light triangles: " << ctx.lights.mesh.size() << "\n";

  // Extraction/BVH construction and mesh-light collection have consumed all
  // static authored geometry needed by the renderer. Releasing those source
  // arrays avoids retaining a second full copy beside the traced scene. Keep
  // animated scenes intact: later -frames extraction must still read defaults
  // and time samples from the Stage.
  if (!ctx.geometry_animated) {
    const lightusd::Stage::StaticGeometryReleaseStats released =
        ctx.stage.ReleaseStaticGeometryArrays();
    ctx.released_static_geometry_bytes = released.estimated_payload_bytes;
    if (released.property_count != 0) {
      std::cerr << "core: released " << released.property_count
                << " static geometry arrays ("
                << (double(released.estimated_payload_bytes) /
                    (1024.0 * 1024.0))
                << " MiB) after extraction\n";
    }
  }

  return true;
}

// A prim ID names the source mesh, including a shared prototype. Instance
// placements deliberately share that source ID. Reject collisions/unsupported
// hit kinds instead of silently labelling them as background.
static bool WriteCapturePrimMap(const RenderContext& ctx, const std::string& path) {
  using Json = lightusd::minijson::Value;
  std::map<uint32_t, std::string> names;
  bool valid = true;
  ctx.stage.Traverse([&](const lightusd::UsdPrim& prim) {
    const auto name = prim.GetPath().str();
    const uint32_t id = CapturePrimId(name);
    auto found = names.emplace(id, name);
    if (!found.second && found.first->second != name) valid = false;
    return true;
  });
  auto check = [&](const TriMat& mat) {
    if (!mat.capture_prim_id || !names.count(mat.capture_prim_id)) valid = false;
  };
  for (const auto& mat : ctx.flat_mats) check(mat);
  for (const auto& b : ctx.blas) for (const auto& mat : b.mat_table) check(mat);
  // Directly traced curves and points carry their prim's ID; instanced
  // curves and volumes do not.
  auto check_info = [&](const std::vector<TriInfo>& info) {
    for (const TriInfo& ti : info)
      if (!ti.capture_prim_id || !names.count(ti.capture_prim_id)) {
        valid = false;
        return;
      }
  };
  auto check_runs = [&](const std::vector<CurveSceneChunk>& chunks) {
    for (const auto& chunk : chunks)
      for (const CurveRun& run : chunk.runs.runs)
        if (!run.capture_prim_id || !names.count(run.capture_prim_id)) {
          valid = false;
          return;
        }
  };
  check_runs(ctx.direct.round_curve_chunks);
  check_runs(ctx.direct.flat_curve_chunks);
  check_runs(ctx.direct.ribbon_chunks);
  check_runs(ctx.direct.rfribbon_chunks);
  check_info(ctx.direct.round_curve_info);
  check_info(ctx.direct.flat_curve_info);
  check_info(ctx.direct.point_info);
  if (ctx.direct.bez_curves || ctx.stats.curve_instances ||
      !ctx.volumes.empty())
    valid = false;
  if (!valid) {
    std::cerr << "primId capture requires named source meshes without ID collisions (instanced curves/volumes are unsupported)\n";
    return false;
  }
  Json entries = Json::array();
  for (const auto& item : names) entries.push_back(Json{{"id", item.first}, {"primPath", item.second}});
  Json report{{"schemaVersion", 1}, {"background", 0}, {"semantics", "sourcePrim"}, {"prims", entries}};
  std::ofstream out(path + ".ids.json"); out << report.dump(2) << '\n'; out.close();
  return bool(out);
}

// --aov materialId: maps every id in the image back to its bound material
// path ("<fallback>" for prims without one).
static bool WriteCaptureMaterialMap(const RenderContext& ctx, const std::string& path) {
  using Json = lightusd::minijson::Value;
  std::map<uint32_t, std::string> names;
  bool valid = true;
  auto add = [&](const std::string& name) {
    auto found = names.emplace(CaptureMaterialId(name), name.empty() ? kCaptureFallbackMaterial : name);
    if (!found.second && found.first->second != (name.empty() ? kCaptureFallbackMaterial : name))
      valid = false;
  };
  add("");
  ctx.stage.Traverse([&](const lightusd::UsdPrim& prim) {
    if (prim.GetTypeName() == "Material") add(prim.GetPath().str());
    return true;
  });
  auto check = [&](const TriMat& mat) {
    if (!names.count(mat.capture_material_id)) valid = false;
  };
  for (const auto& mat : ctx.flat_mats) check(mat);
  for (const auto& b : ctx.blas) for (const auto& mat : b.mat_table) check(mat);
  if (!valid) {
    std::cerr << "materialId capture: material id collision or unknown material\n";
    return false;
  }
  Json entries = Json::array();
  for (const auto& item : names)
    entries.push_back(Json{{"id", item.first}, {"materialPath", item.second}});
  Json report{{"schemaVersion", 1}, {"background", 0}, {"semantics", "boundMaterial"},
              {"materials", entries}};
  std::ofstream out(path + ".ids.json"); out << report.dump(2) << '\n'; out.close();
  return bool(out);
}

// Storm's refined points (pointDisk.glslfx) under MSAA: the sprite size S (in
// pixels, from the authored width at the point's eye depth) is enlarged to
// S' = S + (16 - S) * 0.0825 below 16 px, plus 0.5, and the disk sample mask
// puts the 50%-coverage edge at radius S'/2 - 0.75. -usdrecordLook rebuilds
// the disc radii to that edge for the current camera.
static bool FitStormPointDiscs(RenderContext &ctx) {
  DirectScene &d = ctx.direct;
  if (!d.points_as_discs || d.point_radii_src.empty() || ctx.height <= 0)
    return true;
  const CameraFrame &cam = ctx.camera;
  const float key[8] = {cam.origin.x, cam.origin.y, cam.origin.z, cam.forward.x,
                        cam.forward.y, cam.forward.z,
                        cam.ortho ? -cam.ymag : cam.yfov, float(ctx.height)};
  if (std::equal(key, key + 8, d.point_fit_key)) return true;
  const size_t n = d.point_radii_src.size();
  std::vector<float> radii(n);
  const float half_h = 0.5f * float(ctx.height);
  const float tan_half = std::tan(0.5f * cam.yfov);
  for (size_t i = 0; i < n; ++i) {
    const Vec3 p{d.point_centers_src[i * 3], d.point_centers_src[i * 3 + 1],
                 d.point_centers_src[i * 3 + 2]};
    const float z = Dot(Sub(p, cam.origin), cam.forward);
    const float px_per_unit =
        cam.ortho ? float(ctx.height) / std::max(1.0e-12f, cam.ymag)
                  : half_h / (std::max(1.0e-12f, tan_half) * std::max(1.0e-12f, z));
    const float r = d.point_radii_src[i];
    float s = 2.0f * r * px_per_unit;
    float edge = 0.0f;
    if (s > 0.0f && z > 0.0f) {
      if (s < 16.0f) s += (16.0f - s) * 0.0825f;
      s += 0.5f;
      edge = std::max(0.0f, 0.5f * s - 0.75f);
    }
    radii[i] = std::max(1.0e-7f, edge / px_per_unit);
  }
  lrt_tri_build_options build_opts;
  std::memset(&build_opts, 0, sizeof(build_opts));
  build_opts.quality = ctx.opt.quality;
  build_opts.layout = LRT_TRI_LAYOUT_AUTO;
  build_opts.num_threads = WorkerThreadCount(ctx.opt.threads);
  lrt_result lrt_err = LRT_RESULT_OK;
  d.points.reset(lrt_points_scene_build(d.point_centers_src.data(), radii.data(),
                                        nullptr, LRT_POINT_DISC, n, &build_opts,
                                        &lrt_err));
  if (!d.points) {
    std::cerr << "Failed to rebuild the point discs (err=" << int(lrt_err) << ").\n";
    return false;
  }
  std::copy(key, key + 8, d.point_fit_key);
  return true;
}

// Render the current camera/parameters of `ctx` and write to `path`.
// Reuses the persistent BVH (no rebuild). Returns the trace time in seconds
// (or a negative value on write failure).
double RenderFrameTo(RenderContext &ctx, const std::string &path) {
  ctx.opt.width = ctx.width;
  std::string budget_error;
  const uint64_t image_bytes = uint64_t(std::max(0, ctx.width)) * uint64_t(std::max(0, ctx.height)) * 16;
  if (ctx.width <= 0 || ctx.width > 32768 || ctx.height <= 0 || ctx.height > 32768 ||
      image_bytes != static_cast<uint64_t>(static_cast<size_t>(image_bytes)) ||
      MemBudget::Get().WouldExceed(size_t(image_bytes), &budget_error)) {
    std::cerr << "Capture image dimensions exceed limits: " << budget_error << "\n"; return -1;
  }
  if (ctx.opt.aov == CaptureAov::PrimId && !WriteCapturePrimMap(ctx, path)) return -1;
  if (!FitStormPointDiscs(ctx)) return -1;
  if (ctx.opt.aov == CaptureAov::MaterialId && !WriteCaptureMaterialMap(ctx, path)) return -1;
  const auto t0 = std::chrono::steady_clock::now();
  lightusd::Image img = RenderImage(
      ctx.scene, &ctx.direct, ctx.tris, ctx.flat_mats, ctx.lights,
      ctx.ibl.valid ? &ctx.ibl : nullptr, ctx.camera, ctx.opt, ctx.height,
      ctx.textures.empty() ? nullptr : &ctx.textures,
      ctx.tri_uvs.empty() ? nullptr : &ctx.tri_uvs,
      ctx.tri_uvs1.size() == ctx.tri_uvs.size() && !ctx.tri_uvs1.empty()
          ? &ctx.tri_uvs1 : nullptr,
      ctx.use_tlas ? ctx.tlas : nullptr,
      ctx.use_tlas ? &ctx.blas : nullptr,
      ctx.use_tlas ? &ctx.instances : nullptr,
      ctx.tri_colors.empty() ? nullptr : &ctx.tri_colors,
      ctx.tri_normals.empty() ? nullptr : &ctx.tri_normals,
      ctx.volumes.empty() ? nullptr : &ctx.volumes,
      ctx.flat_openpbr_mats.empty() ? nullptr : &ctx.flat_openpbr_mats,
      ctx.triangle_chunks.empty() ? nullptr : &ctx.triangle_chunks,
      ctx.backplates.empty() ? nullptr : &ctx.backplates,
      ctx.mtlx_geomprop_requests.empty() ? nullptr : &ctx.mtlx_geomprop_requests,
      ctx.tri_geomprops.empty() ? nullptr : &ctx.tri_geomprops,
      ctx.tri_geomprops_valid.empty() ? nullptr : &ctx.tri_geomprops_valid);
  if (img.width != ctx.width || img.height != ctx.height || img.data.empty()) {
    std::cerr << "CPU render failed.\n";
    return -1;
  }
  const auto t1 = std::chrono::steady_clock::now();
  const bool linear_color_pfm = ctx.opt.mtlx_runtime && ctx.opt.path_trace &&
      path.size() >= 4 && path.substr(path.size()-4) == ".pfm";
  if (ctx.opt.aov != CaptureAov::Color || linear_color_pfm) {
    if (path.size() < 4 || path.substr(path.size() - 4) != ".pfm") {
      std::cerr << "Data AOV output must use .pfm (raw float32, no color transform)\n";
      return -1;
    }
    std::ofstream out(path, std::ios::binary);
    out << "PF\n" << img.width << " " << img.height << "\n-1.0\n";
    for (int y = img.height - 1; y >= 0; --y) for (int x = 0; x < img.width; ++x) {
      const size_t offset = (size_t(y) * size_t(img.width) + size_t(x)) * 16;
      for (unsigned c = 0; c < 3; ++c) {
        uint32_t bits; std::memcpy(&bits, img.data.data() + offset + c * 4, 4);
        char bytes[4]; for (unsigned b = 0; b < 4; ++b) bytes[b] = char(bits >> (8 * b));
        out.write(bytes, 4);
      }
    }
    out.close();
    if (!out) { std::cerr << "Failed to write PFM\n"; return -1; }
    return std::chrono::duration<double>(t1 - t0).count();
  }
  lightusd::image::WriteOption wopt;
  wopt.format = lightusd::image::WriteImageFormat::Autodetect;
  auto ret = lightusd::image::WriteImageToFile(path, img, wopt);
  if (!ret) {
    std::cerr << "Failed to write image: " << ret.error() << "\n";
    return -1.0;
  }
  return std::chrono::duration<double>(t1 - t0).count();
}

// Resident memory after a load/build step (-stats).
static void FinishPhase(const RenderContext &ctx, const char *phase) {
  // Pages of mapped scene files count towards the process size and -maxMem.
  // This step is done with them; anything read again comes from the file cache.
  lightusd::CrateDataSource::DiscardAllMapped();
  if (!ctx.opt.stats) return;
  const std::chrono::duration<double> elapsed =
      std::chrono::steady_clock::now() - ctx.created;
  char at[32];
  std::snprintf(at, sizeof(at), "%.1f s", elapsed.count());
  std::cerr << "at " << at << ", rss after " << phase << ": "
            << MemBudget::GiB(MemBudget::ProcessRSS(ctx.opt.host_services.get()));
#if defined(__linux__)
  std::ifstream status("/proc/self/status");
  for (std::string line; std::getline(status, line);) {
    const char *what = line.rfind("RssFile:", 0) == 0  ? ", of which mapped files "
                       : line.rfind("VmHWM:", 0) == 0 ? ", peak so far "
                                                       : nullptr;
    if (what)
      std::cerr << what
                << MemBudget::GiB(size_t(std::strtoull(line.c_str() + line.find(':') + 1, nullptr, 10)) * 1024);
  }
#endif
  std::cerr << "\n";
}

// Where the retained memory is, by owner (-stats).
static void PrintMemoryBreakdown(const RenderContext &ctx) {
  struct Kind { const char *name; size_t nodes, blocks, shading, extra, count; };
  Kind mesh{"mesh", 0, 0, 0, 0, 0}, curve{"instanced curves", 0, 0, 0, 0, 0},
      direct{"direct curves", 0, 0, 0, 0, 0};
  auto add = [](Kind *k, const lrt_tri_scene *s) {
    if (!s) return;
    size_t n = 0, b = 0, d = 0;
    lrt_tri_scene_memory(s, &n, &b, &d);
    k->nodes += n; k->blocks += b; k->shading += d; ++k->count;
  };
  auto bytes = [](const auto &v) { return v.capacity() * sizeof(v[0]); };
  for (const Blas &b : ctx.blas) {
    Kind *k = b.is_curve ? &curve : &mesh;
    add(k, b.scene);
    k->extra += bytes(b.vertices) + bytes(b.uverts) + bytes(b.indices) +
                b.tris.bytes() + bytes(b.tri_uvs) + bytes(b.tri_uvs1) +
                bytes(b.tri_geomprops) + bytes(b.tri_geomprops_valid) +
                bytes(b.tri_colors) + bytes(b.tri_colors_slot) +
                bytes(b.tri_normals) + bytes(b.mat_table) + bytes(b.corner_normals) +
                bytes(b.corner_colors) + bytes(b.corner_index);
  }
  add(&mesh, ctx.scene);
  for (const TriangleSceneChunk &c : ctx.triangle_chunks) add(&mesh, c.scene.get());
  mesh.extra += bytes(ctx.vertices) + bytes(ctx.tris) + bytes(ctx.tri_uvs) +
                bytes(ctx.tri_uvs1) + bytes(ctx.tri_colors) + bytes(ctx.tri_normals);
  for (const auto *chunks : {&ctx.direct.round_curve_chunks, &ctx.direct.flat_curve_chunks,
                             &ctx.direct.ribbon_chunks, &ctx.direct.rfribbon_chunks})
    for (const CurveSceneChunk &c : *chunks) {
      add(&direct, c.scene.get());
      direct.extra += bytes(c.runs.runs);
    }
  auto mib = [](size_t b) { return double(b) / (1024.0 * 1024.0); };
  for (const Kind *k : {&mesh, &direct, &curve})
    if (k->count)
      std::cerr << "memory " << k->name << ": " << k->count << " scene(s), nodes "
                << mib(k->nodes) << " MiB, leaves " << mib(k->blocks)
                << " MiB, shading " << mib(k->shading) << " MiB, other "
                << mib(k->extra) << " MiB\n";
  if (mesh.count) {
    size_t soup = bytes(ctx.vertices), tris = bytes(ctx.tris), uvs = bytes(ctx.tri_uvs) + bytes(ctx.tri_uvs1),
           colors = bytes(ctx.tri_colors), normals = bytes(ctx.tri_normals), props = 0, corners = 0;
    for (const Blas &b : ctx.blas) {
      soup += bytes(b.vertices) + bytes(b.uverts) + bytes(b.indices);
      tris += b.tris.bytes() + bytes(b.mat_table);
      uvs += bytes(b.tri_uvs) + bytes(b.tri_uvs1);
      colors += bytes(b.tri_colors) + bytes(b.tri_colors_slot) + bytes(b.corner_colors);
      normals += bytes(b.tri_normals) + bytes(b.corner_normals);
      corners += bytes(b.corner_index);
      props += bytes(b.tri_geomprops) + bytes(b.tri_geomprops_valid);
    }
    std::cerr << "memory mesh other: vertices " << mib(soup) << " MiB, materials " << mib(tris)
              << " MiB, uvs " << mib(uvs) << " MiB, colors " << mib(colors) << " MiB, normals "
              << mib(normals) << " MiB, corner indices " << mib(corners) << " MiB, geomprops " << mib(props) << " MiB\n";
  }
  if (!ctx.instances.empty()) {
    size_t nodes = 0, insts = 0;
    lrt_tlas_memory(ctx.tlas, &nodes, &insts);
    std::cerr << "memory instances: " << ctx.instances.size() << ", placements "
              << mib(ctx.instances.size() * sizeof(InstanceRT)) << " MiB, tree " << mib(nodes) << " MiB, other "
              << mib(insts) << " MiB\n";
  }
}

void PrintRTStats(const RenderContext &ctx) {
  std::cerr << "rt preview: 1\n";
  std::cerr << "rt loader: next\n";
  if (ctx.released_static_geometry_bytes != 0)
    std::cerr << "rt released static geometry: "
              << (double(ctx.released_static_geometry_bytes) /
                  (1024.0 * 1024.0))
              << " MiB\n";
  std::cerr << "rt meshes: " << ctx.stats.meshes << "\n";
  std::cerr << "rt skipped meshes: " << ctx.stats.skipped_meshes << "\n";
  std::cerr << "rt missing textures: " << ctx.stats.missing_textures << "\n";
  std::cerr << "rt textures: " << ctx.stats.texture_count
            << " (resident "
            << (double(ctx.stats.texture_resident_bytes) /
                (1024.0 * 1024.0))
            << " MiB)\n";
  std::cerr << "rt texture mip fallbacks: " << ctx.stats.texture_mip_fallbacks
            << "\n";
  size_t backface_materials = 0;
  for (const TriMat &m : ctx.flat_mats)
    backface_materials += m.backface_id < ctx.flat_mats.size();
  for (const Blas &b : ctx.blas)
    for (const TriMat &m : b.mat_table)
      backface_materials += m.backface_id < b.mat_table.size();
  std::cerr << "rt backface materials: " << backface_materials << "\n";
  std::cerr << "rt purpose default triangles: "
            << ctx.stats.purpose_default_triangles << "\n";
  std::cerr << "rt purpose render triangles: "
            << ctx.stats.purpose_render_triangles << "\n";
  std::cerr << "rt purpose proxy triangles: "
            << ctx.stats.purpose_proxy_triangles << "\n";
  std::cerr << "rt purpose guide triangles: "
            << ctx.stats.purpose_guide_triangles << "\n";
  if (ctx.stats.curve_strands > 0)
    std::cerr << "rt curve strands: " << ctx.stats.curve_strands << "\n";
  if (ctx.stats.curve_instances > 0)
    std::cerr << "rt curve instances: " << ctx.stats.curve_instances << "\n";
  if (ctx.stats.skipped_curves > 0)
    std::cerr << "rt skipped curves: " << ctx.stats.skipped_curves
              << " (invalid data: " << ctx.stats.invalid_curve_data << ")\n";
  size_t metadata_bytes = 0;
  auto add = [&](const CurveSceneChunk &chunk, size_t *segments) {
    *segments += chunk.runs.count;
    metadata_bytes += chunk.runs.runs.capacity() * sizeof(CurveRun);
  };
  size_t round_curve_segments = 0, flat_curve_segments = 0;
  size_t ribbon_segments = 0, rfribbon_segments = 0;
  size_t round_curve_chunks = ctx.direct.round_curve_chunks.size();
  size_t flat_curve_chunks = ctx.direct.flat_curve_chunks.size();
  size_t ribbon_chunks = ctx.direct.ribbon_chunks.size();
  size_t rfribbon_chunks = ctx.direct.rfribbon_chunks.size();
  for (const CurveSceneChunk &chunk : ctx.direct.round_curve_chunks)
    add(chunk, &round_curve_segments);
  for (const CurveSceneChunk &chunk : ctx.direct.flat_curve_chunks)
    add(chunk, &flat_curve_segments);
  for (const CurveSceneChunk &chunk : ctx.direct.ribbon_chunks)
    add(chunk, &ribbon_segments);
  for (const CurveSceneChunk &chunk : ctx.direct.rfribbon_chunks)
    add(chunk, &rfribbon_segments);
  if (round_curve_chunks != 0 || flat_curve_chunks != 0 ||
      ribbon_chunks != 0 || rfribbon_chunks != 0) {
    std::cerr << "rt native curve chunks: round " << round_curve_chunks
              << " (" << round_curve_segments << " segments), flat "
              << flat_curve_chunks << " (" << flat_curve_segments
              << " segments), ribbon " << ribbon_chunks << " ("
              << ribbon_segments << " segments), rfribbon " << rfribbon_chunks
              << " (" << rfribbon_segments << " segments), metadata "
              << double(metadata_bytes) / (1024.0 * 1024.0) << " MiB\n";
  }
  size_t native_gaussian_count = 0;
  for (const EllipseSceneChunk &chunk : ctx.direct.ellipse_chunks)
    native_gaussian_count += chunk.info.size();
  if (native_gaussian_count != 0)
    std::cerr << "rt native Gaussian ellipses: " << native_gaussian_count
              << " in " << ctx.direct.ellipse_chunks.size() << " chunk(s)\n";
  std::cerr << "load seconds: " << ctx.load_seconds << "\n";
  std::cerr << "rt triangle stream seconds: " << ctx.stream_seconds << "\n";
  std::cerr << "rt bvh build seconds: " << ctx.bvh_seconds << "\n";
  std::cerr << "memory cap: " << MemBudget::GiB(MemBudget::Get().Cap()) << "\n";
  std::cerr << "tracked buffer peak: "
            << MemBudget::GiB(MemBudget::Get().PeakTracked()) << "\n";
  std::cerr << "process RSS: "
            << MemBudget::GiB(MemBudget::ProcessRSS(ctx.opt.host_services.get()))
            << "\n";
  PrintMemoryBreakdown(ctx);
  // Keep the public -stats fields aligned with the schema-aware renderer. The
  // core path owns the same IblCache representation, so these are exact cache
  // sizes rather than estimates.
  std::cerr << "domelight: "
            << (ctx.ibl.valid && ctx.opt.env_file.empty() ? 1 : 0) << "\n";
  std::cerr << "ibl envmap: " << (ctx.ibl.valid ? 1 : 0) << "\n";
  std::cerr << "ibl diffuse size: "
            << (ctx.ibl.diffuse.width * ctx.ibl.diffuse.height) << "\n";
  std::cerr << "ibl prefilter levels: " << ctx.ibl.prefiltered.size() << "\n";
  std::cerr << "ibl brdf lut size: "
            << (ctx.ibl.brdf_size * ctx.ibl.brdf_size) << "\n";
  // ctx.stats.triangles is the (instance-expanded) renderable triangle count in
  // both paths; ctx.tris is empty in the two-level (TLAS) path.
  if (g_subdivision_level > 0)
    std::cerr << "subdivision level: " << g_subdivision_level << "\n";
  std::cerr << "triangles: " << ctx.stats.triangles << "\n";
  if (ctx.bounds.valid)
    std::cerr << "scene bounds: (" << ctx.bounds.lo.x << ", " << ctx.bounds.lo.y << ", "
              << ctx.bounds.lo.z << ") - (" << ctx.bounds.hi.x << ", " << ctx.bounds.hi.y
              << ", " << ctx.bounds.hi.z << ")\n";
  if (ctx.use_tlas) {
    size_t unique_tris = 0;
    for (const Blas &b : ctx.blas) unique_tris += b.tris.size();
    std::cerr << "rt instancing: tlas\n";
    std::cerr << "rt blas count: " << ctx.blas.size() << "\n";
    std::cerr << "rt instances: " << ctx.instances.size() << "\n";
    std::cerr << "rt point instancers: " << ctx.stats.point_instancers << "\n";
    std::cerr << "rt point instances: " << ctx.stats.point_instances << "\n";
    std::cerr << "rt nested instances: " << ctx.stats.nested_instances << "\n";
    std::cerr << "rt unique triangles: " << unique_tris << "\n";
  } else {
    if (ctx.scene) {
      lrt_tri_stats st;
      std::memset(&st, 0, sizeof(st));
      lrt_tri_scene_stats(ctx.scene, &st);
      std::cerr << "lightrt: " << lrt_tri_kernel_name(ctx.scene) << "\n";
      std::cerr << "bvh nodes: " << st.node_count << ", leaves: " << st.leaf_count
                << ", memory: " << st.memory_bytes << " bytes\n";
    } else {
      size_t nodes = 0, leaves = 0, memory = 0;
      const char *kernel = nullptr;
      for (const TriangleSceneChunk &chunk : ctx.triangle_chunks) {
        lrt_tri_stats st;
        std::memset(&st, 0, sizeof(st));
        lrt_tri_scene_stats(chunk.scene.get(), &st);
        nodes += st.node_count;
        leaves += st.leaf_count;
        memory += st.memory_bytes;
        if (!kernel) kernel = lrt_tri_kernel_name(chunk.scene.get());
      }
      std::cerr << "lightrt: " << (kernel ? kernel : "none") << "\n";
      std::cerr << "bvh chunks: " << ctx.triangle_chunks.size()
                << ", nodes: " << nodes << ", leaves: " << leaves
                << ", memory: " << memory << " bytes\n";
    }
  }
}

// Parse an OpenUSD usdrecord FRAMESPEC list into time codes. Each comma-
// separated spec is "t", "start:end", or "start:end x stride" (stride defaults
// to 1, sign inferred from start/end). Examples: "1", "1:10", "1:10x2",
// "10:1", "1:5,8,12:20x4".
// Upper bound on the number of frames a single -frames spec may enumerate.
// Guards against OOM / non-terminating loops from a huge range or a tiny stride.
static constexpr size_t kMaxFrameSpecFrames = 100000;

bool ParseFrameSpec(const std::string &spec, std::vector<double> *times) {
  std::string s = spec;
  for (char &c : s) {
    if (c == ',') c = ' ';
  }
  std::istringstream iss(s);
  std::string tok;
  while (iss >> tok) {
    double start = 0, end = 0, stride = 1;
    const size_t colon = tok.find(':');
    if (colon == std::string::npos) {
      try {
        start = end = std::stod(tok);
      } catch (...) {
        return false;
      }
    } else {
      std::string a = tok.substr(0, colon);
      std::string rest = tok.substr(colon + 1);
      const size_t xpos = rest.find('x');
      std::string b = (xpos == std::string::npos) ? rest : rest.substr(0, xpos);
      try {
        start = std::stod(a);
        end = std::stod(b);
        if (xpos != std::string::npos) stride = std::stod(rest.substr(xpos + 1));
      } catch (...) {
        return false;
      }
    }
    if (stride == 0) stride = 1;
    stride = std::fabs(stride);
    // Reject non-finite bounds/stride, and a stride so small relative to the
    // range that `t += stride` cannot progress (would spin forever) or the range
    // is so large it would enumerate an unbounded number of frames (OOM). A
    // per-token count computed up front avoids both.
    if (!std::isfinite(start) || !std::isfinite(end) || !std::isfinite(stride)) {
      return false;
    }
    const double span = std::fabs(end - start);
    // stride must move the cursor by at least ~1 ULP at the range magnitude.
    const double min_stride =
        std::max(std::fabs(start), std::fabs(end)) *
        std::numeric_limits<double>::epsilon();
    if (stride <= min_stride) return false;
    const double steps = std::floor(span / stride + 1e-9);
    // +1 for the inclusive endpoint. Cap the total across all tokens.
    if (steps + 1.0 > double(kMaxFrameSpecFrames) ||
        times->size() + size_t(steps) + 1 > kMaxFrameSpecFrames) {
      return false;
    }
    const long n = long(steps);
    const double dir = (start <= end) ? 1.0 : -1.0;
    for (long i = 0; i <= n; ++i) times->push_back(start + dir * stride * double(i));
  }
  return !times->empty();
}

// Substitute a frame number into an output path. Runs of '#' are replaced by the
// zero-padded frame number (width = number of '#'). If there is no '#', the
// frame number is inserted before the extension (.NNNN).
std::string SubstituteFrame(const std::string &path, long frame) {
  const size_t hpos = path.find('#');
  if (hpos != std::string::npos) {
    size_t hend = hpos;
    while (hend < path.size() && path[hend] == '#') ++hend;
    const int width = int(hend - hpos);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%0*ld", width, frame);
    return path.substr(0, hpos) + buf + path.substr(hend);
  }
  const size_t dot = path.find_last_of('.');
  char buf[32];
  std::snprintf(buf, sizeof(buf), ".%04ld", frame);
  if (dot == std::string::npos) return path + buf;
  return path.substr(0, dot) + buf + path.substr(dot);
}

// Structured, greppable end-of-load diagnostic summary, mirroring lusdview's
// `load summary:` line so both tools feed the usd-assets smoke harness the same
// way. Printed unconditionally (independent of -stats) when there is something
// actionable to report. degraded_materials tracks unsupported surfaces rendered through the shared
// resolver's per-material degraded PreviewSurface; missing_textures / skipped
// are real counts.
static void PrintLoadSummaryCore(const RenderContext &ctx) {
  const size_t degraded = ctx.stats.degraded_materials;
  const size_t unsupported_mtlx = ctx.stats.unsupported_mtlx;
  const size_t missing = ctx.stats.missing_textures;
  const size_t skipped = ctx.stats.skipped_meshes;
  if (degraded + missing + unsupported_mtlx + skipped == 0) return;
  std::cerr << "load summary: degraded_materials=" << degraded
            << " missing_textures=" << missing
            << " unsupported_mtlx=" << unsupported_mtlx
            << " skipped=" << skipped << " other=0\n";
  for (const std::string &example : ctx.stats.material_diagnostic_examples) {
    std::cerr << "material diagnostic: " << example << "\n";
  }
}

static std::string CaptureSuffix(const std::string& path) {
  std::string out;
  // Encode separators too: /A_B and /A/B must not collide.
  const char* hex = "0123456789ABCDEF";
  for (unsigned char c : path) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) out += char(c);
    else { out += '_'; out += hex[c >> 4]; out += hex[c & 15]; }
  }
  return out;
}

double RenderCaptureProducts(RenderContext& ctx, const Options& original, const std::string& output) {
  if (!original.all_render_products) return RenderFrameTo(ctx, output);
  using namespace lightusd;
  std::string settings_path = original.render_settings;
  if (settings_path.empty() && ctx.stage.GetMeta().renderSettingsPrimPath_set)
    settings_path = ctx.stage.GetMeta().renderSettingsPrimPath;
  RenderSettingsData settings;
  if (!GetRenderSettingsData(ctx.stage, ctx.stage.GetPrimAtPath(settings_path), &settings, ctx.frame_time) || settings.products.empty()) {
    std::cerr << "--all-products requires RenderSettings with products\n"; return -1;
  }
  double total = 0;
  std::set<std::string> output_paths;
  const size_t dot = output.find_last_of('.');
  const size_t slash = output.find_last_of("/\\");
  const std::string prefix = dot == std::string::npos || (slash != std::string::npos && dot < slash)
      ? output : output.substr(0, dot);
  for (const auto& path : settings.products) {
    RenderProductData product;
    if (!GetRenderProductData(ctx.stage, ctx.stage.GetPrimAtPath(path), &product, ctx.frame_time)) return -1;
    if (product.product_type != "raster") { std::cerr << "Only raster products are supported\n"; return -1; }
    Options options = original;
    options.render_product = path.str();
    options.timecode = ctx.frame_time;
    if (!ApplyUsdRenderOptions(ctx.stage, &options)) return -1;
    std::vector<Path> vars = product.ordered_vars;
    if (vars.empty()) vars.emplace_back();
    for (const auto& var_path : vars) {
      CaptureAov aov = CaptureAov::Color;
      if (!var_path.empty()) {
        RenderVarData var;
        if (!GetRenderVarData(ctx.stage, ctx.stage.GetPrimAtPath(var_path), &var, ctx.frame_time) ||
            var.source_type != "raw" || !CaptureSource(var.source_name, &aov)) {
          std::cerr << "Unsupported RenderVar: " << var_path.str() << "\n"; return -1;
        }
      }
      options.aov = aov;
      ctx.opt = options; ctx.width = options.width;
      ResolveCameraCore(ctx); ResolveBackPlateCore(ctx);
      const std::string file = prefix + "." + CaptureSuffix(path.str()) + "." + CaptureSuffix(var_path.str()) +
          (aov == CaptureAov::Color ? ".png" : ".pfm");
      if (!output_paths.insert(file).second) { std::cerr << "Duplicate product output path\n"; return -1; }
      const double seconds = RenderFrameTo(ctx, file);
      if (seconds < 0) return -1;
      total += seconds;
      std::cerr << "product " << path.str() << " var " << var_path.str() << " -> " << file << "\n";
    }
  }
  return total;
}

void ApplyCoreLookGlobals(const Options &opt) {
  SetCullSingleSidedBackFaces(!opt.usdrecord_sidedness);
  SetSmoothFallbackNormals(opt.usdrecord_normals);
  SetStormLook(opt.usdrecord_look);
  ResetDisplayPrimvarTime();
}

bool AdvanceToTime(RenderContext &ctx, double t, bool geom_animated,
                   bool *updated) {
  if (updated) *updated = false;
  if (geom_animated) {
    // Re-stream only the meshes that change and rebuild their BVH chunks;
    // anything the update cannot handle rebuilds the frame from scratch.
    const bool up = UpdateFlatFrame(ctx, t);
    if (!up && !ExtractAndBuildBVH(ctx, t)) return false;
    if (updated) *updated = up;
    ctx.geometry_bounds = ctx.bounds;
  } else {
    ctx.frame_time = t;  // static geometry: keep BVH, animate camera only
  }
  if (!RefreshVolumesCore(ctx, t)) return false;
  ResolveCameraCore(ctx);
  ResolveBackPlateCore(ctx);
  return true;
}

int RunRTPreviewCore(const Options &opt) {
  ApplyCoreLookGlobals(opt);
  if (opt.all_render_products && (!opt.render_product.empty() || opt.aov_explicit || opt.rt_lod || opt.lod_stream)) {
    std::cerr << "--all-products cannot combine a single product/AOV or view-dependent LOD override\n";
    return EXIT_FAILURE;
  }
  RenderContext ctx;
  ctx.single_frame = opt.frames.empty();
  if (!BuildRenderContext(opt, ctx)) return EXIT_FAILURE;
  PrintLoadSummaryCore(ctx);
  if (opt.stats) PrintRTStats(ctx);

  // Animation: -frames renders one image per time code, re-evaluating geometry,
  // transforms and any animated camera at that time. The scene is parsed once;
  // each frame re-streams + rebuilds the BVH (geometry may deform).
  if (!opt.frames.empty()) {
    std::vector<double> times;
    if (!ParseFrameSpec(opt.frames, &times)) {
      std::cerr << "Invalid -frames FRAMESPEC: " << opt.frames << "\n";
      return EXIT_FAILURE;
    }
    if (opt.output.empty()) {
      std::cerr << "-frames requires an output path (use # for the frame "
                   "number, e.g. frame.####.png).\n";
      return EXIT_FAILURE;
    }
    // If the rendered geometry is static across time (only the camera and/or
    // nothing animates), the BVH built in BuildRenderContext is valid for every
    // frame -- reuse it and only re-resolve the camera per frame. Otherwise
    // re-stream + rebuild the BVH at each time.
    const bool geom_animated = SceneGeometryAnimated(ctx.stage, opt.mask);
    if (opt.stats) {
      std::cerr << "rt frames: " << times.size()
                << ", geometry animated: " << (geom_animated ? 1 : 0)
                << " (BVH " << (geom_animated ? "rebuilt per frame" : "reused")
                << ")\n";
    }
    for (double t : times) {
      bool updated = false;
      if (!AdvanceToTime(ctx, t, geom_animated, &updated)) return EXIT_FAILURE;
      if (opt.stats && geom_animated)
        std::cerr << "frame " << t << ": " << (updated ? "updated" : "rebuilt")
                  << ", stream " << ctx.stream_seconds << "s, bvh "
                  << ctx.bvh_seconds << "s\n";
      const std::string out = SubstituteFrame(opt.output, std::lround(t));
      const double secs = RenderCaptureProducts(ctx, opt, out);
      if (secs < 0.0) return EXIT_FAILURE;
      std::cerr << "frame " << t << " -> " << out << "  (" << secs << "s)\n";
    }
    return EXIT_SUCCESS;
  }

  const double secs = RenderCaptureProducts(ctx, opt, opt.output);
  if (secs < 0.0) return EXIT_FAILURE;
  if (opt.stats) std::cerr << "render seconds: " << secs << "\n";
  return EXIT_SUCCESS;
}

}  // namespace lusdr
