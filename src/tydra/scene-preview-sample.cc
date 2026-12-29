// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <thread>
#include <algorithm>
#include <set>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>

#include "core/color-transform.hh"
#include "light-filter.hh"
#include "eval/xform-eval.hh"
#include "layer/asset-anchor.hh"
#include "layer/prim-spec.hh"
#include "schema/geom-point-instancer.hh"
#include "schema/usd-shade.hh"
#include "scene-preview-internal.hh"

namespace lightusd {
namespace tydra {
namespace preview_detail {
namespace {
double Length(const double* a) {
  return std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
}
void Normalize(float* a) {
  const double n = std::sqrt(double(a[0]) * a[0] + double(a[1]) * a[1] +
                             double(a[2]) * a[2]);
  if (n > 1e-20)
    for (int k = 0; k < 3; ++k) a[k] = static_cast<float>(a[k] / n);
}
bool Prefix(const std::string& path, const std::string& root) {
  return path == root ||
         (path.size() > root.size() &&
          path.compare(0, root.size(), root) == 0 && path[root.size()] == '/');
}
uint64_t Rank(const Sample& s) {
  uint64_t h = 14695981039346656037ull;
  const auto* p = reinterpret_cast<const unsigned char*>(s.p);
  for (size_t i = 0; i < sizeof(s.p); ++i) {
    h ^= p[i];
    h *= 1099511628211ull;
  }
  return h;
}
Key Cell(const Sample& s, double size) {
  Key k;
  const double cap = double(INT64_MAX / 4);
  k.x = static_cast<int64_t>(
      std::max(-cap, std::min(cap, std::floor(s.p[0] / size))));
  k.y = static_cast<int64_t>(
      std::max(-cap, std::min(cap, std::floor(s.p[1] / size))));
  k.z = static_cast<int64_t>(
      std::max(-cap, std::min(cap, std::floor(s.p[2] / size))));
  int a = 0;
  if (std::abs(s.n[1]) > std::abs(s.n[a])) a = 1;
  if (std::abs(s.n[2]) > std::abs(s.n[a])) a = 2;
  k.direction = a * 2 + (s.n[a] < 0 ? 1 : 0);
  return k;
}
float Linear(float x) {
  return x <= .04045f ? x / 12.92f : std::pow((x + .055f) / 1.055f, 2.4f);
}
float Attribute(const FloatChunked& data, Interpolation mode, uint32_t vertex,
                uint32_t corner, uint32_t face, size_t components,
                size_t channel, float fallback) {
  size_t i = 0;
  if (mode == Interpolation::Vertex || mode == Interpolation::Varying)
    i = vertex;
  else if (mode == Interpolation::FaceVarying)
    i = corner;
  else if (mode == Interpolation::Uniform)
    i = face;
  return i < data.size() / components ? data[i * components + channel]
                                      : fallback;
}
}  // namespace
// `stop_at`: prototype roots. Visibility/purpose above a prototype root do
// not apply to it (PointInstancer prototypes are commonly kept under an
// invisible scope; the instancer still draws them). Inactive and class
// ancestors still exclude it. A root in `native_roots` is also an ordinary
// instance: its own state places that one instance and says nothing about the
// contents, which the other instances share.
bool Visible(usd::UsdPrim prim, double time,
             const std::set<std::string>* stop_at,
             const std::set<std::string>* native_roots) {
  bool above_root = false;
  for (size_t depth = 0; prim && depth < 1024;
       ++depth, prim = prim.GetParent()) {
    const std::string path = stop_at ? prim.GetPath().str() : "";
    if (native_roots && depth && !above_root && native_roots->count(path))
      return true;
    if (!prim.GetMeta().active ||
        prim.GetSpecifier() == usd::PrimSpecifier::Class)
      return false;
    if (!above_root) {
      const auto visibility = prim.GetValueAtTime("visibility", time);
      // Not GetPropertyValue(): it gives an instance the opinion of the prim
      // that carries its prototype.
      const auto purpose = prim.GetValueAtTime("purpose", time);
      if (visibility && visibility->as_token() == "invisible") return false;
      if (purpose && purpose->as_token() == "guide") return false;
      if (stop_at && stop_at->count(path) &&
          !(native_roots && native_roots->count(path)))
        above_root = true;
    }
  }
  return true;
}
bool IsMaterialSubset(const usd::UsdPrim& prim) {
  if (prim.GetTypeName() != "GeomSubset") return false;
  const auto* family = prim.GetPropertyValue("familyName");
  const std::string name = family ? std::string(family->as_token()) : "";
  return name.empty() || name == "materialBind";
}
std::array<double, 16> Identity() {
  return {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
}
void Multiply(const double* a, const double* b, double* result) {
  double t[16] = {};
  for (int c = 0; c < 4; ++c)
    for (int r = 0; r < 4; ++r)
      for (int k = 0; k < 4; ++k) t[c * 4 + r] += a[k * 4 + r] * b[c * 4 + k];
  std::copy(t, t + 16, result);
}
bool Inverse(const double* m, double* out) {
  double a[4][8] = {};
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) a[r][c] = m[c * 4 + r];
    a[r][4 + r] = 1;
  }
  for (int c = 0; c < 4; ++c) {
    int pivot = c;
    for (int r = c + 1; r < 4; ++r)
      if (std::abs(a[r][c]) > std::abs(a[pivot][c])) pivot = r;
    if (std::abs(a[pivot][c]) < 1e-20) return false;
    for (int k = 0; k < 8; ++k) std::swap(a[c][k], a[pivot][k]);
    const double d = a[c][c];
    for (double& v : a[c]) v /= d;
    for (int r = 0; r < 4; ++r)
      if (r != c) {
        const double v = a[r][c];
        for (int k = 0; k < 8; ++k) a[r][k] -= v * a[c][k];
      }
  }
  for (int c = 0; c < 4; ++c)
    for (int r = 0; r < 4; ++r) out[c * 4 + r] = a[r][4 + c];
  return true;
}
namespace {
struct SampleTransform {
  const double* matrix;
  double inverse[16] = {};
  double scale = 0;
  bool invertible;
  explicit SampleTransform(const double* m)
      : matrix(m), invertible(Inverse(m, inverse)) {
    for (int c = 0; c < 3; ++c) scale = std::max(scale, Length(m + c * 4));
  }
  Sample operator()(const Sample& s) const {
    Sample t = s;
    for (int r = 0; r < 3; ++r)
      t.p[r] = matrix[r] * s.p[0] + matrix[4 + r] * s.p[1] +
               matrix[8 + r] * s.p[2] + matrix[12 + r];
    if (invertible)
      for (int r = 0; r < 3; ++r)
        t.n[r] = static_cast<float>(inverse[r * 4] * s.n[0] +
                                    inverse[r * 4 + 1] * s.n[1] +
                                    inverse[r * 4 + 2] * s.n[2]);
    Normalize(t.n);
    t.radius = static_cast<float>(s.radius * scale);
    return t;
  }
};
}  // namespace
Sample Transform(const Sample& s, const double* m) {
  return SampleTransform(m)(s);
}
std::string Build::prototype_file(const std::string& key) const {
  std::ostringstream s;
  s << std::hex << Hash(key);
  return (directory / "prototypes" / (s.str() + ".samples")).string();
}
bool Build::flush_prototype(const std::string& key) {
  auto it = prototype_buffers.find(key);
  if (it == prototype_buffers.end() || it->second.empty()) return true;
  std::ofstream f(prototype_file(key), std::ios::binary | std::ios::app);
  f.write(reinterpret_cast<const char*>(it->second.data()),
          static_cast<std::streamsize>(it->second.size() * sizeof(Sample)));
  if (!f) {
    result.error = "preview prototype spill write failed";
    return false;
  }
  it->second.clear();
  return true;
}
bool Build::insert(const Sample& s, bool filter_region) {
  if (opts.region_enabled && filter_region)
    for (size_t k = 0; k < 3; ++k)
      if (s.p[k] < opts.region_min[k] || s.p[k] > opts.region_max[k])
        return true;
  if (!std::isfinite(s.p[0]) || !std::isfinite(s.p[1]) ||
      !std::isfinite(s.p[2]) || !std::isfinite(s.radius) || s.radius <= 0 ||
      s.opacity <= 0)
    return true;
  for (int k = 0; k < 3; ++k)
    if (!std::isfinite(s.n[k]) || !std::isfinite(s.color[k])) return true;
  if (!std::isfinite(s.opacity)) return true;
  if (cell_size <= 0) cell_size = std::max(1e-6, double(s.radius));
  for (int axis = 0; axis < 3; ++axis) {
    if (!std::isfinite(s.p[axis] / cell_size) ||
        std::abs(s.p[axis] / cell_size) > 9e18) {
      result.error = "preview coordinates exceed the spatial grid range";
      return false;
    }
  }
  return place(s, Cell(s, cell_size), Rank(s));
}
// True when insert() would accept `s` (region filtering aside) and its grid
// coordinates are representable at `size`; mirrors insert()'s checks so the
// parallel replay can pre-key samples.
bool InsertableSample(const Sample& s, double size) {
  if (!std::isfinite(s.p[0]) || !std::isfinite(s.p[1]) ||
      !std::isfinite(s.p[2]) || !std::isfinite(s.radius) || s.radius <= 0 ||
      s.opacity <= 0 || !std::isfinite(s.opacity))
    return false;
  for (int k = 0; k < 3; ++k)
    if (!std::isfinite(s.n[k]) || !std::isfinite(s.color[k])) return false;
  for (int axis = 0; axis < 3; ++axis)
    if (!std::isfinite(s.p[axis] / size) || std::abs(s.p[axis] / size) > 9e18)
      return false;
  return true;
}
bool Build::place(const Sample& s, const Key& k, uint64_t rank) {
  cells.place(k, s, rank);
  while (cells.size() > max_cells) {
    if (opts.resolution) {
      result.error =
          "explicit preview resolution exceeds the renderer budget; reduce "
          "resolution or raise --preview-budget-mib";
      return false;
    }
    cell_size *= 2;
    // Replay fine cells in first-insertion order, including equal-rank ties.
    std::vector<const Accum*> ordered;
    ordered.reserve(cells.size());
    for (const auto& shard : cells.shards)
      for (const auto& item : shard) ordered.push_back(&item.second);
    std::sort(ordered.begin(), ordered.end(), [](const Accum* a, const Accum* b) {
      return a->order < b->order;
    });
    CellGrid coarse;
    for (const Accum* item : ordered)
      coarse.place(Cell(item->representative, cell_size), item->representative,
                   item->rank);
    cells = std::move(coarse);
  }
  return true;
}
size_t Build::first_receiver(const Ancestors& ancestors, bool* drawn) const {
  size_t first = 0;
  *drawn = true;
  for (size_t i = 0; i < ancestors.size(); ++i) {
    // A point prototype is drawn by its instancer only, also when both are
    // inside another prototype.
    if (point_prototypes.count(ancestors[i].first) ||
        hidden_prototypes.count(ancestors[i].first)) {
      *drawn = false;
      first = i;
    }
  }
  return first;
}
bool Build::emit(
    const Sample& s,
    const std::vector<std::pair<std::string, std::array<double, 16>>>&
        ancestors) {
  bool drawn = true;
  const size_t first = first_receiver(ancestors, &drawn);
  if (drawn && !insert(s)) return false;
  for (size_t i = first; i < ancestors.size(); ++i) {
    const auto& a = ancestors[i];
    auto& buffer = prototype_buffers[a.first];
    buffer.push_back(Transform(s, a.second.data()));
    if (buffer.size() >= 256 && !flush_prototype(a.first)) return false;
  }
  return true;
}
bool Build::replay(
    const std::string& key, const double* world,
    const std::vector<std::pair<std::string, std::array<double, 16>>>&
        ancestors) {
  if (source_capture || opts.region_enabled) {
    if (!source_placement(key, world, ancestors)) return false;
    if (opts.region_enabled) return true;
  }
  if (!flush_prototype(key)) return false;
  std::ifstream f(prototype_file(key), std::ios::binary);
  if (!f) {
    // Never traversed as a prototype (finish_placements runs after every
    // batch): the target is pruned, inactive or absent and renders nothing.
    if (missing_prototypes.insert(key).second && missing_prototypes.size() <= 8)
      result.warning += "scene preview: instance target not composed (inactive, pruned or absent), skipped: " +
                        key + "\n";
    return true;
  }
  const SampleTransform transform(world);
  // 4096 samples are ~230 KB: a reused member buffer, not a stack array
  // (replay runs serially; emit does not re-enter it).
  constexpr size_t kReplayBatch = 4096;
  if (replay_buffer.size() < kReplayBatch) replay_buffer.resize(kReplayBatch);
  Sample* buffer = replay_buffer.data();
  size_t count = 0;
  while (f.read(reinterpret_cast<char*>(buffer),
                static_cast<std::streamsize>(kReplayBatch * sizeof(Sample))) ||
         f.gcount()) {
    const auto bytes = f.gcount();
    if (bytes % sizeof(Sample)) {
      result.error = "truncated preview prototype spill";
      return false;
    }
    for (size_t i = 0; i < static_cast<size_t>(bytes) / sizeof(Sample); ++i)
      if (!emit(transform(buffer[i]), ancestors)) return false;
    count += static_cast<size_t>(bytes) / sizeof(Sample);
    if (!check("prototype-samples", count)) return false;
  }
  if (!f.eof()) {
    result.error = "preview prototype spill read failed";
    return false;
  }
  return true;
}
void Build::prepare_material(const usd::Stage& stage,
                             const usd::UsdPrim& prim) {
  const std::string path = prim.GetPath().str();
  if (materials.count(path)) return;
  auto& m = materials[path];
  RenderSceneConverter convert;
  convert.SetTimeCode(opts.time_code);
  if (!convert.ConvertMaterial(stage, prim, &m.value, &m.scene)) {
    if (result.warning.size() < 16384)
      result.warning += "Preview material fallback: " + path + "\n";
  }
  // Follow the base color to a displayColor primvar reader. The converted
  // parameter keeps only the reader's fallback.
  std::string source = usd::ComputeTerminalSource(stage, prim, {});
  for (const char* input : {"inputs:diffuseColor", "inputs:base_color"}) {
    std::string port = input;
    auto shader = stage.GetPrimAtPath(usd::Path(source).prim_path());
    for (int hop = 0; shader && hop < 16; ++hop) {
      if (usd::GetPrimvarReaderVarname(stage, shader) == "displayColor") {
        m.reads_display_color = true;
        return;
      }
      const auto* spec = shader.GetPrimSpec();
      const auto* target = spec ? spec->connection(port) : nullptr;
      if (!target || target->empty()) break;
      port = target->front().property_name();
      shader = stage.GetPrimAtPath(target->front().prim_path());
    }
  }
}
std::string Build::binding(usd::UsdPrim prim) const {
  std::string selected;
  for (size_t depth = 0; prim && depth < 1024;
       ++depth, prim = prim.GetParent()) {
    for (const char* name : {"material:binding:preview", "material:binding",
                             "material:binding:full"}) {
      const auto* target = prim.GetRelationship(name);
      if (!target || target->empty()) continue;
      const std::string path = target->front().str();
      if (materials.count(path)) {
        if (selected.empty()) selected = path;
        const auto* meta = prim.GetPropertyMeta(name);
        if (meta && meta->bindMaterialAs == "strongerThanDescendants")
          selected = path;
        break;
      }
    }
  }
  return selected;
}
namespace {
// Light filters are lights by type name only: they emit nothing.
bool IsFilterType(const std::string& type) {
  return type.find("LightFilter") != std::string::npos;
}
// Portable filters fold into the cached light's effective intensity and color,
// so an exported cache lights the same way without the filter prims. `copy`
// then drops the relationships: whoever reads the cache must not fold them
// again. Unless `last`, a filter that is not on `stage` (another batch) leaves
// the light untouched for a later call.
void FoldLightFilters(const usd::Stage& stage, const usd::UsdPrim& prim,
                      double time, bool last, usd::PrimSpec* copy,
                      std::string* warning) {
  constexpr const char* relations[] = {"light:filters", "filters"};
  if (!last)
    for (const char* relation : relations)
      if (const auto* targets = prim.GetRelationship(relation))
        for (const auto& target : *targets)
          if (!stage.GetPrimAtPath(target)) return;
  auto warn = [&](const std::string& text) {
    if (warning->size() < 16384) *warning += text + "\n";
  };
  std::vector<LightFilter> filters;
  for (const char* relation : relations) {
    const auto* targets = prim.GetRelationship(relation);
    if (!targets) continue;
    for (const auto& target : *targets) {
      const auto filter_prim = stage.GetPrimAtPath(target);
      if (!filter_prim) {
        warn("Preview light filter missing: " + target.str());
        continue;
      }
      LightFilter filter;
      std::string filter_error;
      if (!ParseLightFilter(stage, filter_prim, time, &filter,
                            &filter_error)) {
        warn("Preview light filter '" + target.str() + "': " + filter_error);
        continue;
      }
      filters.push_back(std::move(filter));
    }
    if (!filters.empty()) break;
  }
  for (const char* relation : relations) copy->remove_relationship(relation);
  if (filters.empty()) return;
  float intensity = 1.0f;
  std::array<float, 3> color{1.0f, 1.0f, 1.0f};
  if (const auto* value = prim.GetValueAtTime("inputs:intensity", time))
    if (const float* authored = value->as_float()) intensity = *authored;
  if (const auto* value = prim.GetValueAtTime("inputs:color", time)) {
    const auto channels = value->as_float_array();
    if (channels.size() >= 3) color = {channels[0], channels[1], channels[2]};
  }
  ApplyLightFilters(filters, &intensity, &color);
  copy->upsert_property("inputs:intensity", usd::Value(intensity));
  copy->upsert_property("inputs:color", usd::Value::MakeColor3f(
                                            color[0], color[1], color[2]));
}
}  // namespace
bool Build::plan(usd::pcp::ComposedBatch& batch) {
  if (!batch.layer) return true;
  usd::Stage stage;
  stage.SetRootLayer(std::move(*batch.layer));
  meta = stage.GetRootLayer()->meta();
  // Capture only the hierarchy needed to expand cameras and lights across
  // batches. The geometry pass keeps native instances shared.
  auto capture_extra_ancestry = [&](usd::UsdPrim prim) {
    for (; prim; prim = prim.GetParent()) {
      const std::string path = prim.GetPath().str();
      auto inserted = extra_source_prims.try_emplace(path);
      if (!inserted.second) break;
      auto& spec = inserted.first->second;
      spec.set_path(usd::Path(path));
      spec.set_specifier(prim.GetSpecifier());
      spec.set_type_name(prim.GetTypeName());
      spec.meta().active = prim.GetMeta().active;
      if (!prim.GetMeta().instance_prototype().empty())
        spec.meta().instance_prototype() = prim.GetMeta().instance_prototype();
      if (prim.GetPropertyValue("xformOpOrder")) {
        auto local = Identity();
        usd::ComputeLocalTransform(prim, local.data(), opts.time_code);
        std::vector<std::string> order;
        if (usd::HasResetXformStack(prim)) order.emplace_back("!resetXformStack!");
        order.emplace_back("xformOp:transform");
        spec.upsert_property("xformOp:transform", usd::Value::MakeMatrix4d(local.data()));
        spec.upsert_property("xformOpOrder", usd::Value::MakeTokenArray(order));
      }
      for (const char* field : {"visibility", "purpose"})
        if (const auto* value = prim.GetValueAtTime(field, opts.time_code))
          spec.upsert_property(field, *value);
    }
  };
  const auto& prims = stage.GetRootLayer()->prims();
  for (size_t i = 0; i < prims.size(); ++i) {
    usd::UsdPrim prim(&prims[i], stage.GetRootLayer(),
                      static_cast<uint32_t>(i));
    if (!prim.GetMeta().instance_prototype().empty()) {
      prototypes.insert(prim.GetMeta().instance_prototype());
      if (prim.GetMeta().instance_prototype() != prim.GetPath().str())
        native_prototypes[prim.GetPath().str()] =
            prim.GetMeta().instance_prototype();
      capture_extra_ancestry(prim);
    }
    if (prim.GetTypeName() == "PointInstancer") {
      for (const auto& p : usd::UsdGeomPointInstancer(prim).GetPrototypes()) {
        prototypes.insert(p.str());
        point_prototypes.insert(p.str());
      }
    }
    const std::string& type = prim.GetTypeName();
    if (type == "Material" || type == "Shader" || type == "NodeGraph") {
      // Discovery may split a Material and its Shader children across batches.
      // Resolve complete graphs only after the planning pass has collected all
      // their small, non-geometry records.
      const auto path = prim.GetPath().str();
      if (!material_specs.count(path))
        material_specs.emplace(path, prims[i].Clone());
    }
    if ((type == "Camera" || type.find("Light") != std::string::npos) &&
        (i >= batch.repeated.size() || !batch.repeated[i])) {
      capture_extra_ancestry(prim);
      auto& source = extra_source_prims.at(prim.GetPath().str());
      auto copy = prims[i].Clone();
      copy.meta().instance_prototype() = source.meta().instance_prototype();
      for (const auto& name : prim.GetPropertyNames()) {
        if (name.rfind("xformOp:", 0) == 0 || name == "xformOpOrder")
          copy.remove_property(name);
        else if (const auto* v = prim.GetValueAtTime(name, opts.time_code)) {
          if (v->type_id() == usd::TypeId::AssetPath) {
            if ((name == "inputs:texture:file" &&
                 (type == "DomeLight" || type == "DomeLight_1" ||
                  type == "RectLight")) ||
                name == "inputs:shaping:ies:file") {
              std::string file = v->as_asset_path();
              if (!file.empty()) {
                const auto anchor =
                    usd::AssetAnchorPath(prims[i].asset_anchor_id());
                if (!fs::path(file).is_absolute() && !anchor.empty())
                  file = usd::ResolveAssetAnchorPath(file, prims[i].asset_anchor_id());
                copy.upsert_property(name, usd::Value::MakeAssetPath(file));
                dependencies.insert(file);
                continue;
              }
            }
            // Baked previews must not retain paths into the original asset
            // tree. Keep an untextured light when its environment/IES texture
            // cannot be represented by the baked surface colors.
            copy.remove_property(name);
            if (result.warning.size() < 16384)
              result.warning +=
                  "Preview uses untextured light: " + prim.GetPath().str() +
                  "\n";
          } else
            copy.upsert_property(name, *v);
        }
      }
      // Keep scene-relative link relationships so a cached preview can compile
      // light/shadow linking masks without the original asset tree.
      for (const char* name :
           {"light:link", "shadow:link", "collection:lightLink:includes",
            "collection:shadowLink:includes"}) {
        if (const auto* targets = prim.GetRelationship(name))
          copy.set_relationship_targets(name, *targets);
      }
      if (!IsFilterType(type))
        FoldLightFilters(stage, prim, opts.time_code, false, &copy,
                         &result.warning);
      for (const char* field : {"xformOp:transform", "xformOpOrder"})
        if (const auto* value = source.property_value(field))
          copy.upsert_property(field, *value);
      copy.clear_child_indices();
      source = std::move(copy);
    }
    if (type != "Mesh") continue;
    const auto* extent = prim.GetPropertyValue("extent");
    if (!extent || extent->array_size() != 2 || !Visible(prim, opts.time_code))
      continue;
    const auto view = extent->view().as_float_array();
    if (view.size() < 6) continue;
    // The reservoir decision depends only on the count and path. Compute
    // world-space corners only for extents that actually enter the sample.
    ++seen_extents;
    const size_t slot = extent_reservoir.size() < 4096
                            ? extent_reservoir.size()
                            : Hash(prim.GetPath().str()) % seen_extents;
    if (slot >= 4096) continue;
    auto m = Identity();
    usd::ComputeWorldTransform(stage, prim, m.data(), opts.time_code);
    std::array<double, 6> bounds = {1e300, 1e300, 1e300, -1e300, -1e300, -1e300};
    for (int c = 0; c < 8; ++c) {
      const double x = view[(c & 1) ? 3 : 0];
      const double y = view[(c & 2) ? 4 : 1];
      const double z = view[(c & 4) ? 5 : 2];
      for (int k = 0; k < 3; ++k) {
        const double coord = m[k] * x + m[4 + k] * y + m[8 + k] * z + m[12 + k];
        bounds[k] = std::min(bounds[k], coord);
        bounds[k + 3] = std::max(bounds[k + 3], coord);
      }
    }
    if (slot == extent_reservoir.size()) extent_reservoir.push_back(bounds);
    else extent_reservoir[slot] = bounds;
  }
  batch.layer = stage.ReleaseRootLayer();
  return check("plan", prims.size());
}
std::string Build::resolve_prototype(std::string path) const {
  for (size_t depth = 0; depth < 1024; ++depth) {
    std::string ancestor = path;
    bool changed = false;
    while (!ancestor.empty()) {
      const auto it = native_prototypes.find(ancestor);
      if (it != native_prototypes.end()) {
        path = it->second + path.substr(ancestor.size());
        changed = true;
        break;
      }
      const auto slash = ancestor.rfind('/');
      if (slash == std::string::npos || slash == 0) break;
      ancestor.resize(slash);
    }
    if (!changed) return path;
  }
  return {};
}
bool Build::finish_plan() {
  if (!finish_extras()) return false;
  std::set<std::string> canonical;
  for (const auto& path : point_prototypes) {
    const auto resolved = resolve_prototype(path);
    if (resolved.empty()) {
      result.error = "cyclic preview prototype aliases";
      return false;
    }
    canonical.insert(resolved);
    prototypes.insert(resolved);
  }
  point_prototypes.swap(canonical);
  native_roots.clear();
  for (const auto& item : native_prototypes)
    if (!point_prototypes.count(item.second)) native_roots.insert(item.second);
  usd::Layer catalog;
  catalog.meta() = meta;
  usd::LayerBuilder builder(catalog);
  for (const auto& item : material_specs) {
    const std::string& path = item.first;
    size_t first = 1, depth = 0;
    while (first < path.size()) {
      const auto end = path.find('/', first);
      const auto name =
          path.substr(first, end == std::string::npos ? end : end - first);
      builder.begin_prim(
          name, end == std::string::npos ? item.second.type_name() : "");
      ++depth;
      if (end == std::string::npos) {
        auto copy = item.second.Clone();
        copy.clear_child_indices();
        *builder.current() = std::move(copy);
        break;
      }
      first = end + 1;
    }
    while (depth--) builder.end_prim();
  }
  builder.finalize();
  if (source_capture && !source_save_catalog(catalog)) return false;
  usd::Stage stage;
  stage.SetRootLayer(std::move(catalog));
  for (const auto& item : material_specs)
    if (item.second.type_name() == "Material")
      prepare_material(stage, stage.GetPrimAtPath(usd::Path(item.first)));
  material_specs.clear();
  return check("materials", materials.size());
}

bool Build::finish_extras() {
  usd::Layer catalog;
  std::map<std::string, uint32_t> indices;
  for (auto& item : extra_source_prims) {
    const auto parent = item.second.path().parent().str();
    const auto index = catalog.add_prim(std::move(item.second));
    const auto found = indices.find(parent);
    if (found == indices.end()) catalog.add_root(index);
    else catalog.set_parent(index, found->second);
    indices.emplace(item.first, index);
  }
  extra_source_prims.clear();
  catalog.finalize();
  usd::Stage stage;
  stage.SetRootLayer(std::move(catalog));
  bool ok = true;
  size_t visited = 0;
  stage.TraverseInstanceProxies([&](const usd::UsdPrim& prim) {
    if ((visited++ & 4095) == 0 && !check("preview-extras", visited)) {
      ok = false;
      return false;
    }
    const auto& type = prim.GetTypeName();
    if ((type != "Camera" && type.find("Light") == std::string::npos) ||
        !Visible(prim, opts.time_code))
      return true;
    if (IsFilterType(type)) return true;
    auto copy = prim.GetPrimSpec()->Clone();
    copy.set_path(prim.GetPath());
    // Filters that were in another batch than their light.
    FoldLightFilters(stage, prim, opts.time_code, true, &copy, &result.warning);
    copy.clear_child_indices();
    copy.meta().instance_prototype().clear();
    for (const char* name :
         {"light:link", "shadow:link", "collection:lightLink:includes",
          "collection:shadowLink:includes"}) {
      if (const auto* targets = prim.GetRelationship(name))
        copy.set_relationship_targets(name, *targets);
    }
    auto world = Identity();
    usd::ComputeWorldTransform(stage, prim, world.data(), opts.time_code);
    copy.upsert_property("xformOp:transform", usd::Value::MakeMatrix4d(world.data()));
    // World space: extras keep their nesting, so a parent must not apply again.
    copy.upsert_property("xformOpOrder", usd::Value::MakeTokenArray(
        std::vector<std::string>{"!resetXformStack!", "xformOp:transform"}));
    extras.push_back(std::move(copy));
    return true;
  });
  return ok;
}

DisplayTint Build::display_tint(const std::string& path) const {
  const auto found = materials.find(path);
  if (found == materials.end()) return {};
  const Material& m = found->second;
  if (m.reads_display_color || (!m.value.preview_surface && !m.value.openpbr))
    return {};
  // The fallback surface of an unsupported material is a neutral multiplier.
  return {m.value.default_fallback, 1.f};
}
std::array<float, 4> Build::shade(const std::string& path,
                                  const RenderMesh& mesh, size_t face,
                                  const float* uv) {
  std::array<float, 4> value = {1, 1, 1, 1};
  auto found = materials.find(path);
  if (found == materials.end()) return value;
  Material& m = found->second;
  const ShaderParam* color = nullptr;
  const ShaderParam* opacity = nullptr;
  if (m.value.preview_surface) {
    color = &m.value.preview_surface->diffuse_color;
    opacity = &m.value.preview_surface->opacity;
  } else if (m.value.openpbr) {
    color = &m.value.openpbr->base_color;
    opacity = &m.value.openpbr->opacity;
  }
  if (m.reads_display_color) color = nullptr;
  auto param = [&](const ShaderParam& p, bool is_color) {
    std::array<float, 4> out = {p.value.x, p.value.y, p.value.z, p.value.w};
    if (p.texture_id < 0 ||
        static_cast<size_t>(p.texture_id) >= m.scene.textures.size())
      return out;
    const auto& t = m.scene.textures[static_cast<size_t>(p.texture_id)];
    std::string file = t.asset_path;
    if (t.image_id >= 0 &&
        static_cast<size_t>(t.image_id) < m.scene.images.size())
      file = m.scene.images[static_cast<size_t>(t.image_id)].resolved_path;
    double u = uv[0] * t.scale.x, v = uv[1] * t.scale.y;
    const double x =
        std::cos(t.rotation) * u - std::sin(t.rotation) * v + t.offset.x;
    v = std::sin(t.rotation) * u + std::cos(t.rotation) * v + t.offset.y;
    u = x;
    if (!std::isfinite(u) || !std::isfinite(v)) return out;
    if (t.is_udim || file.find("<UDIM>") != std::string::npos) {
      if (std::abs(u) > 1000000 || std::abs(v) > 1000000) return out;
      const int tile = 1001 + static_cast<int>(std::floor(u)) +
                       10 * static_cast<int>(std::floor(v));
      if (t.udim_texture_id >= 0 && static_cast<size_t>(t.udim_texture_id) <
                                        m.scene.udim_textures.size()) {
        for (const auto& entry :
             m.scene.udim_textures[static_cast<size_t>(t.udim_texture_id)]
                 .tiles)
          if (entry.udim == static_cast<uint32_t>(tile) &&
              entry.image_id >= 0 &&
              static_cast<size_t>(entry.image_id) < m.scene.images.size())
            file = m.scene.images[static_cast<size_t>(entry.image_id)]
                       .resolved_path;
      }
      const auto pos = file.find("<UDIM>");
      if (pos != std::string::npos) file.replace(pos, 6, std::to_string(tile));
      u -= std::floor(u);
      v -= std::floor(v);
    }
    const bool srgb = is_color && t.source_color_space != "raw" &&
                      t.source_color_space != "data" &&
                      t.source_color_space != "linear" &&
                      (!t.color_transform_valid || t.source_gamma != 1.f);
    const bool ptex = (file.size() > 4 && file.substr(file.size() - 4) == ".ptx") ||
                      (file.size() > 5 && file.substr(file.size() - 5) == ".ptex");
    // Ptex decodes one face per entry: the face must be part of the key, or
    // whichever face a worker decoded first is reused for every face of the
    // file (wrong colours that vary with thread timing).
    const std::string key = file + (srgb ? ":srgb" : ":linear") +
                            (ptex ? ":face" + std::to_string(face) : std::string());
    std::shared_ptr<DecodedImage> held;
    {
    std::lock_guard<std::mutex> lock(shade_mutex);
    // Ptex failures are recorded per file (a missing .ptx would otherwise be
    // re-read and re-reported for every face).
    const auto file_key = std::make_pair(file, srgb);
    if (failed_images.count(file_key))
      return out;
    auto image = images.find(key);
    if (image == images.end()) {
      auto decoded = std::make_shared<DecodedImage>();
      if (images.size() >= 64 ||
          decoder.decoded_bytes() > opts.texture_budget_bytes * 3 / 4)
        images.clear();
      dependencies.insert(file);
      bool ok = false;
      if (ptex)
        ok = decoder.DecodePtexFace(file, static_cast<uint32_t>(face), 0, srgb,
                                    decoded.get());
      else
        ok = decoder.Decode(file, srgb, decoded.get());
      if (!ok) {
        failed_images.insert(file_key);
        return out;
      }
      dependencies.insert(file);
      image = images.emplace(key, std::move(decoded)).first;
    }
    held = image->second;
    }  // shade_mutex
    const auto& img = *held;
    if (img.empty()) return out;
    auto wrap = [](double q, WrapMode mode) {
      if (mode == WrapMode::Repeat) return q - std::floor(q);
      if (mode == WrapMode::Mirror) {
        q = std::fmod(std::abs(q), 2.0);
        return q > 1 ? 2 - q : q;
      }
      return std::max(0.0, std::min(1.0, q));
    };
    if ((t.wrap_s == WrapMode::Black && (u < 0 || u > 1)) ||
        (t.wrap_t == WrapMode::Black && (v < 0 || v > 1)))
      return std::array<float, 4>{0, 0, 0, 0};
    const double px = wrap(u, t.wrap_s) * (img.width - 1),
                 py = (1 - wrap(v, t.wrap_t)) * (img.height - 1);
    const uint32_t ix = static_cast<uint32_t>(px),
                   iy = static_cast<uint32_t>(py);
    const float fx = static_cast<float>(px - ix),
                fy = static_cast<float>(py - iy);
    ::lightusd::color::ColorTransform color_transform;
    color_transform.bypass = t.color_transform_bypass;
    color_transform.source.kind =
        t.source_color_is_data ? ::lightusd::color::ColorSpaceKind::Data
                               : ::lightusd::color::ColorSpaceKind::Color;
    color_transform.source.gamma = t.source_gamma;
    color_transform.source.linear_bias = t.source_linear_bias;
    std::copy(t.source_to_display_linear, t.source_to_display_linear + 9,
              color_transform.matrix);
    if (img.hdr &&
        (t.source_color_space.empty() || t.source_color_space == "auto")) {
      color_transform.source.gamma = 1;
      color_transform.source.linear_bias = 0;
    }
    out = {0, 0, 0, 0};
    for (int dy = 0; dy < 2; ++dy)
      for (int dx = 0; dx < 2; ++dx) {
        const uint32_t xx = std::min(img.width - 1,
                                     ix + static_cast<uint32_t>(dx)),
                       yy = std::min(img.height - 1,
                                     iy + static_cast<uint32_t>(dy));
        const size_t off =
            (size_t(yy) * img.width + xx) * (img.hdr ? 3 : img.channels);
        const float weight = (dx ? fx : 1 - fx) * (dy ? fy : 1 - fy);
        float texel[4] = {1, 1, 1, 1};
        for (size_t c = 0; c < 4; ++c) {
          if (img.hdr) {
            if (c < 3) texel[c] = img.float_pixels[off + c];
          } else if (c < img.channels)
            texel[c] = img.pixels[off + c] / 255.f;
        }
        if (is_color && t.color_transform_valid)
          ::lightusd::color::TransformRGB(color_transform, texel);
        else if (is_color && !img.hdr && t.source_color_space != "raw" &&
                 t.source_color_space != "data" &&
                 t.source_color_space != "linear")
          for (int c = 0; c < 3; ++c) texel[c] = Linear(texel[c]);
        for (size_t c = 0; c < 4; ++c) out[c] += weight * texel[c];
      }
    const float scales[] = {t.scale_value.x, t.scale_value.y, t.scale_value.z,
                            t.scale_value.w};
    const float bias[] = {t.bias.x, t.bias.y, t.bias.z, t.bias.w};
    for (int c = 0; c < 4; ++c) out[c] = out[c] * scales[c] + bias[c];
    if (t.output_channel != RenderTexture::Channel::RGB &&
        t.output_channel != RenderTexture::Channel::RGBA) {
      size_t c = static_cast<size_t>(t.output_channel);
      const float f = out[std::min(size_t(3), c)];
      out = {f, f, f, f};
    }
    return out;
  };
  if (color) {
    const auto c = param(*color, true);
    for (int k = 0; k < 3; ++k) value[k] = std::max(0.f, c[k]);
  }
  if (opacity)
    value[3] = std::max(0.f, std::min(1.f, param(*opacity, false)[0]));
  (void)mesh;
  return value;
}

void Build::appendTextureWarnings() {
  // Workers discover missing textures in varying orders. Publish them by path.
  for (const auto& entry : failed_images) {
    if (result.warning.size() >= 16384) break;
    result.warning += "Preview texture unavailable: " + entry.first + "\n";
  }
  failed_images.clear();
}

bool Build::mesh(
    const usd::Stage& stage, const usd::UsdPrim& prim, const double* world,
    const std::vector<std::pair<std::string, std::array<double, 16>>>&
        ancestors,
    MeshJobOut* out) {
  RenderMesh geometry;
  // Streaming releases geometry after each mesh. Scope its cumulative
  // conversion budget to that same lifetime, independently of worker order.
  RenderSceneConverter cv;
  cv.SetTimeCode(opts.time_code);
  if (!cv.ConvertRenderableMesh(stage, prim, &geometry)) {
    if (cv.GetLastIndividualStatus() == OperationStatus::Unsupported) return true;
    (out ? out->error : result.error) = cv.GetLastError();
    return false;
  }
  if (geometry.points.empty() || geometry.triangulated_indices.empty())
    return true;
  if (out)
    ++out->meshes;
  else
    ++result.source_meshes;
  if (source_capture || (opts.region_enabled && !ancestors.empty())) {
    if (!source_mesh(stage, prim, geometry, world, ancestors)) return false;
    bool drawn = true;
    first_receiver(ancestors, &drawn);
    if (opts.region_enabled && !drawn) return true;
  }
  if (cell_size <= 0) {
    double lo[3] = {1e300, 1e300, 1e300}, hi[3] = {-1e300, -1e300, -1e300};
    for (size_t v = 0; v < geometry.point_count(); ++v)
      for (int k = 0; k < 3; ++k) {
        const double p = geometry.points[v * 3 + static_cast<size_t>(k)];
        lo[k] = std::min(lo[k], p);
        hi[k] = std::max(hi[k], p);
      }
    double extent = 0;
    for (int k = 0; k < 3; ++k) extent = std::max(extent, hi[k] - lo[k]);
    double scale = 0;
    for (int k = 0; k < 3; ++k) scale = std::max(scale, Length(world + k * 4));
    cell_size = std::max(
        1e-9, extent * scale / (opts.resolution ? opts.resolution : 256));
  }
  const bool gpu_geometry = geometry_backend();
  if (!result.error.empty()) return false;
  const std::string material = binding(prim);
  const size_t triangles = geometry.triangulated_indices.size() / 3;
  // Each prototype mesh gets a bounded reusable sample set. The global grid
  // adapts independently, so repeated placements never duplicate triangles.
  const size_t per_mesh =
      std::min(size_t(65536), std::max(size_t(64), max_cells / 64));
  const size_t stride =
      std::max(size_t(1), (triangles + per_mesh - 1) / per_mesh);
  const DisplayTint tint = display_tint(material);
  struct Subset {
    std::string material;
    DisplayTint tint;
    std::set<int32_t> faces;
  };
  std::vector<Subset> subsets;
  usd::AttributeEval eval(&stage);
  eval.SetTime(opts.time_code);
  for (const auto& child : prim.GetChildren())
    if (IsMaterialSubset(child)) {
      auto values = eval.Eval(child, "indices");
      if (!values.success) continue;
      const auto indices = values.value.view().as_int_array();
      std::set<int32_t> faces;
      for (size_t k = 0; k < indices.size(); ++k) faces.insert(indices[k]);
      const std::string bound = binding(child);
      subsets.push_back({bound, display_tint(bound), std::move(faces)});
    }
  const SampleTransform transform(world);
  size_t face = 0;
  for (size_t ti = 0; ti < triangles; ti += stride) {
    while (face + 1 < geometry.face_triangle_offsets.size() &&
           geometry.face_triangle_offsets[face + 1] <= ti)
      ++face;
    uint32_t vi[3], ci[3];
    double p[3][3];
    for (int c = 0; c < 3; ++c) {
      vi[c] = geometry.triangulated_indices[ti * 3 + static_cast<size_t>(c)];
      ci[c] =
          geometry.triangulated_face_vertex_indices.empty()
              ? vi[c]
              : geometry
                    .triangulated_face_vertex_indices[ti * 3 +
                                                      static_cast<size_t>(c)];
      if (vi[c] >= geometry.point_count()) {
        (out ? out->error : result.error) =
            "preview triangulation index out of bounds";
        return false;
      }
      for (int k = 0; k < 3; ++k)
        p[c][k] = geometry.points[vi[c] * 3 + static_cast<size_t>(k)];
    }
    if (opts.region_enabled) {
      bool outside = false;
      double lo[3] = {1e300, 1e300, 1e300}, hi[3] = {-1e300, -1e300, -1e300};
      for (int c = 0; c < 3; ++c) {
        Sample vertex;
        std::copy(p[c], p[c] + 3, vertex.p);
        vertex = transform(vertex);
        for (int k = 0; k < 3; ++k) {
          lo[k] = std::min(lo[k], vertex.p[k]);
          hi[k] = std::max(hi[k], vertex.p[k]);
        }
      }
      for (size_t k = 0; k < 3; ++k)
        outside =
            outside || hi[k] < opts.region_min[k] || lo[k] > opts.region_max[k];
      if (outside) continue;
    }
    double a[3], b[3], normal[3];
    for (int k = 0; k < 3; ++k) {
      a[k] = p[1][k] - p[0][k];
      b[k] = p[2][k] - p[0][k];
    }
    normal[0] = a[1] * b[2] - a[2] * b[1];
    normal[1] = a[2] * b[0] - a[0] * b[2];
    normal[2] = a[0] * b[1] - a[1] * b[0];
    const double twice_area = Length(normal);
    if (twice_area < 1e-20) continue;
    using Weight = std::array<float, 3>;
    static constexpr std::array<Weight, 3> triangle = {
        Weight{1, 0, 0}, Weight{0, 1, 0}, Weight{0, 0, 1}};
    std::vector<Weight> polygon;
    if (opts.region_enabled) {
      polygon.assign(triangle.begin(), triangle.end());
      double world_points[3][3];
      for (int c = 0; c < 3; ++c) {
        Sample point;
        std::copy(p[c], p[c] + 3, point.p);
        point = transform(point);
        std::copy(point.p, point.p + 3, world_points[c]);
      }
      for (size_t axis = 0; axis < 3; ++axis)
        for (int side = 0; side < 2; ++side) {
          std::vector<Weight> clipped;
          auto distance = [&](const Weight& w) {
            double value = 0;
            for (int c = 0; c < 3; ++c)
              value += w[size_t(c)] * world_points[c][axis];
            return side ? opts.region_max[axis] - value
                        : value - opts.region_min[axis];
          };
          for (size_t q = 0; q < polygon.size(); ++q) {
            const auto& a = polygon[q];
            const auto& b = polygon[(q + 1) % polygon.size()];
            const double da = distance(a), db = distance(b);
            if (da >= 0) clipped.push_back(a);
            if ((da >= 0) != (db >= 0)) {
              Weight w{};
              const double t = da / (da - db);
              for (size_t k = 0; k < 3; ++k)
                w[k] = float(a[k] + t * (b[k] - a[k]));
              clipped.push_back(w);
            }
          }
          polygon.swap(clipped);
        }
    }
    const size_t corners = opts.region_enabled ? polygon.size() : triangle.size();
    const Weight* weights = opts.region_enabled ? polygon.data() : triangle.data();
    const std::string* face_material = &material;
    const DisplayTint* face_tint = &tint;
    for (const auto& subset : subsets)
      if (subset.faces.count(static_cast<int32_t>(face))) {
        face_material = &subset.material;
        face_tint = &subset.tint;
        break;
      }
    struct VertexAttributes {
      float normal[3], color[3], uv[2], opacity;
    };
    VertexAttributes attributes[3];
    for (size_t c = 0; c < 3; ++c) {
      auto& attr = attributes[c];
      for (size_t k = 0; k < 3; ++k) {
        attr.normal[k] = Attribute(geometry.normals, geometry.normals_interp,
                                   vi[c], ci[c], uint32_t(face), 3, k,
                                   float(normal[k] / twice_area));
        attr.color[k] =
            face_tint->authored
                ? Attribute(geometry.colors, geometry.colors_interp, vi[c],
                            ci[c], uint32_t(face), 3, k, face_tint->fallback)
                : face_tint->fallback;
      }
      for (size_t k = 0; k < 2; ++k)
        attr.uv[k] = Attribute(geometry.texcoords_0, geometry.texcoords_0_interp,
                               vi[c], ci[c], uint32_t(face), 2, k, 0);
      attr.opacity = Attribute(geometry.opacities, geometry.opacities_interp,
                               vi[c], ci[c], uint32_t(face), 1, 0, 1);
    }
    for (size_t patch = 1; patch + 1 < corners; ++patch) {
      const Weight patch_weights[] = {weights[0], weights[patch], weights[patch + 1]};
      double patch_points[3][3] = {};
      for (int c = 0; c < 3; ++c)
        for (int k = 0; k < 3; ++k)
          for (int q = 0; q < 3; ++q)
            patch_points[c][k] += patch_weights[c][size_t(q)] * p[q][k];
      double pa[3], pb[3], pn[3];
      for (int k = 0; k < 3; ++k) {
        pa[k] = patch_points[1][k] - patch_points[0][k];
        pb[k] = patch_points[2][k] - patch_points[0][k];
      }
      pn[0] = pa[1] * pb[2] - pa[2] * pb[1];
      pn[1] = pa[2] * pb[0] - pa[0] * pb[2];
      pn[2] = pa[0] * pb[1] - pa[1] * pb[0];
      const double area = Length(pn) * .5;
      if (area < 1e-24) continue;
      double spacing = cell_size > 0 ? cell_size : std::sqrt(area);
      // Explicit refinement increases per-triangle texture/surface detail while
      // preserving a bounded prototype working set. Convert world spacing back
      // into the mesh's local units when evaluating the requested resolution.
      const double sample_limit =
          (opts.resolution || (opts.region_enabled))
              ? 4096.0
              : double(std::max(1u, opts.triangle_sample_limit));
      if ((opts.resolution || opts.region_enabled) && transform.scale > 0)
        spacing /= transform.scale;
      const size_t count = std::max(
          size_t(1), static_cast<size_t>(std::min(
                         sample_limit, std::ceil(area / (spacing * spacing)))));
      if (gpu_geometry) {
        Sample vertices[3];
        float texcoords[6] = {};
        for (size_t c = 0; c < 3; ++c) {
          auto& vertex = vertices[c];
          float object_normal[3] = {};
          vertex.opacity = 0;
          for (size_t k = 0; k < 3; ++k) {
            vertex.p[k] = world[k] * patch_points[c][0] +
                          world[4 + k] * patch_points[c][1] +
                          world[8 + k] * patch_points[c][2];
            vertex.color[k] = 0;
            for (size_t q = 0; q < 3; ++q) {
              object_normal[k] += patch_weights[c][q] * attributes[q].normal[k];
              vertex.color[k] += patch_weights[c][q] * attributes[q].color[k];
            }
          }
          for (size_t k = 0; k < 3; ++k)
            vertex.n[k] =
                transform.invertible
                    ? float(transform.inverse[k * 4] * object_normal[0] +
                            transform.inverse[k * 4 + 1] * object_normal[1] +
                            transform.inverse[k * 4 + 2] * object_normal[2])
                    : object_normal[k];
          for (size_t q = 0; q < 3; ++q) {
            for (size_t k = 0; k < 2; ++k)
              texcoords[c * 2 + k] += patch_weights[c][q] * attributes[q].uv[k];
            vertex.opacity += patch_weights[c][q] * attributes[q].opacity;
          }
        }
        const float radius =
            float(std::sqrt(area * stride / (3.141592653589793 * count)) * 1.5 *
                  transform.scale);
        // Scaled to nothing: insert() drops these on the CPU path, but one
        // such record would invalidate the whole dispatch.
        if (!std::isfinite(radius) || radius <= 0) continue;
        if (!queue_geometry(vertices, texcoords, count, radius, *face_material, face,
                            ancestors, world + 12))
          return false;
        continue;
      }
      const float radius = static_cast<float>(
          std::sqrt(area * stride / (3.141592653589793 * count)) * 1.5);
      for (size_t j = 0; j < count; ++j) {
        const double u = std::sqrt((j + .5) / count),
                     v = std::fmod((j + .5) * .6180339887498949, 1.0);
        const float local_w[3] = {static_cast<float>(1 - u),
                                  static_cast<float>(u * (1 - v)),
                                  static_cast<float>(u * v)};
        float w[3] = {};
        for (int c = 0; c < 3; ++c)
          for (int k = 0; k < 3; ++k)
            w[k] += local_w[c] * patch_weights[c][size_t(k)];
        Sample s;
        float uv[2] = {};
        for (int k = 0; k < 3; ++k) {
          s.p[k] = 0;
          s.n[k] = 0;
          for (int c = 0; c < 3; ++c) {
            s.p[k] += w[c] * p[c][k];
            s.n[k] += w[c] * attributes[c].normal[k];
          }
        }
        Normalize(s.n);
        for (int k = 0; k < 2; ++k)
          for (int c = 0; c < 3; ++c)
            uv[k] += w[c] * attributes[c].uv[k];
        // Authored texcoords can be non-finite on degenerate or broken mesh
        // data; keep them from poisoning shading and the GPU sample buffer.
        if (!std::isfinite(uv[0]) || !std::isfinite(uv[1])) uv[0] = uv[1] = 0.0f;
        auto color = shade(*face_material, geometry, face, uv);
        for (int k = 0; k < 3; ++k) {
          float display = 0;
          for (int c = 0; c < 3; ++c)
            display += w[c] * attributes[c].color[k];
          s.color[k] = color[k] * display;
        }
        float alpha = 0;
        for (int c = 0; c < 3; ++c)
          alpha += w[c] * attributes[c].opacity;
        s.opacity = color[3] * alpha;
        s.radius = radius;
        if (out) {
          out->samples.push_back(transform(s));
        } else if (opts.region_enabled) {
          if (!insert(transform(s))) return false;
        } else if (!emit(transform(s), ancestors))
          return false;
      }
    }  // clipped triangle patches
    if (out) continue;  // workers report progress via drain_meshes
    ++triangle_count;
    if ((triangle_count & 4095) == 0 &&
        !check("sample", triangle_count))
      return false;
  }
  return true;
}

bool Build::parallel_meshes() {
  // Paths that write spills/GPU queues or adapt cell_size per mesh stay serial.
  if (source_capture || opts.region_enabled || cell_size <= 0) return false;
  return !geometry_backend();
}

bool Build::drain_meshes(const usd::Stage& stage) {
  if (mesh_jobs.empty() && pending_flushes.empty()) return true;
  const auto* layer = stage.GetRootLayer();
  const auto& prims = layer->prims();
  const size_t n = mesh_jobs.size();
  std::vector<MeshJobOut> outs(n);
  size_t threads = 1;
#if defined(LIGHTUSD_ENABLE_THREAD)
  threads = std::max(1u, std::thread::hardware_concurrency());
  threads = std::max(size_t(1), std::min({threads, size_t(8), (n + 3) / 4}));
#endif
  std::atomic<size_t> next{0};
  auto work = [&]() {
    for (size_t j; (j = next.fetch_add(1)) < n;) {
      const MeshJob& job = mesh_jobs[j];
      usd::UsdPrim prim(&prims[job.prim], layer, job.prim);
      mesh(stage, prim, job.world.data(), job.ancestors, &outs[j]);
      if (!outs[j].error.empty()) {
        next.store(n);  // stop early; the serial pass reports in order
        return;
      }
    }
  };
  if (threads == 1) {
    work();
  } else {
    std::vector<std::thread> pool;
    for (size_t w = 1; w < threads; ++w) pool.emplace_back(work);
    work();
    for (auto& t : pool) t.join();
  }
  // Emit in traversal order so output matches the serial path's ordering.
  for (size_t j = 0; j < n; ++j) {
    result.source_meshes += outs[j].meshes;
    if (!outs[j].error.empty()) {
      result.error = outs[j].error;
      mesh_jobs.clear();
      return false;
    }
    for (const Sample& sample : outs[j].samples)
      if (!emit(sample, mesh_jobs[j].ancestors)) return false;
    std::vector<Sample>().swap(outs[j].samples);
    triangle_count += 64;  // coarse progress for the cancel callback
    if ((j & 63) == 63 && !check("sample", triangle_count)) return false;
  }
  mesh_jobs.clear();
  for (const auto& name : pending_flushes) {
    if (!flush_prototype(name)) return false;
    prototype_buffers.erase(name);
  }
  pending_flushes.clear();
  return true;
}

bool Build::consume(usd::pcp::ComposedBatch& batch) {
  if (!batch.layer) return true;
  if (cell_size <= 0 && !extent_reservoir.empty()) {
    double longest = 0;
    for (int k = 0; k < 3; ++k) {
      std::vector<double> lows, highs;
      for (const auto& b : extent_reservoir) {
        lows.push_back(b[k]);
        highs.push_back(b[k + 3]);
      }
      std::sort(lows.begin(), lows.end());
      std::sort(highs.begin(), highs.end());
      const size_t trim = lows.size() / 100;
      longest = std::max(longest, highs[highs.size() - 1 - trim] - lows[trim]);
    }
    if (longest > 0)
      cell_size = longest / (opts.resolution ? opts.resolution
                                              : std::max(1u, opts.auto_resolution));
  }
  usd::Stage stage;
  stage.SetRootLayer(std::move(*batch.layer));
  const auto* layer = stage.GetRootLayer();
  const auto& prims = layer->prims();
  std::vector<std::pair<std::string, std::array<double, 16>>> ancestors;
  mesh_jobs.clear();
  const bool parallel = parallel_meshes();
  if (!result.error.empty()) return false;
  // World matrix, or the matrix relative to the innermost enclosing prototype
  // root that has no usable world matrix.
  auto place_prim = [&](const usd::UsdPrim& prim) {
    auto matrix = Identity();
    const std::string* root = nullptr;
    if (!singular_prototypes.empty())
      for (const auto& a : ancestors)
        if (singular_prototypes.count(a.first)) root = &a.first;
    if (!root) {
      usd::ComputeWorldTransform(stage, prim, matrix.data(), opts.time_code);
      return matrix;
    }
    for (usd::UsdPrim p = prim; p && p.GetPath().str() != *root;
         p = p.GetParent()) {
      auto local = Identity();
      usd::ComputeLocalTransform(p, local.data(), opts.time_code);
      Multiply(local.data(), matrix.data(), matrix.data());
      if (usd::HasResetXformStack(p)) break;
    }
    return matrix;
  };
  for (size_t i = 0; i < prims.size(); ++i) {
    const bool repeated = i < batch.repeated.size() && batch.repeated[i];
    usd::UsdPrim prim(&prims[i], layer, static_cast<uint32_t>(i));
    const std::string path = prim.GetPath().str();
    if (!repeated) ++result.source_prims;
    while (!ancestors.empty() && !Prefix(path, ancestors.back().first)) {
      if (parallel) {
        // Deferred jobs may still emit into this prototype; flush after them.
        pending_flushes.push_back(ancestors.back().first);
      } else {
        if (!flush_prototype(ancestors.back().first)) return false;
        prototype_buffers.erase(ancestors.back().first);
      }
      ancestors.pop_back();
    }
    const auto& type = prim.GetTypeName();
    const auto& proto = prim.GetMeta().instance_prototype();
    const bool native_instance = !proto.empty() && proto != path;
    const bool proto_root = prototypes.count(path) != 0;
    // An earlier batch produced this prim. A prototype root still encloses the
    // rest of its subtree, which this batch continues.
    if (repeated && (!proto_root || native_instance)) continue;
    const bool renderable = type == "Mesh" || type == "Cube" ||
                            type == "Sphere" || type == "Cylinder" ||
                            type == "Cone" || type == "Capsule" ||
                            type == "Plane";
    if (!renderable && !native_instance && !proto_root &&
        type != "PointInstancer" && type != "Camera" &&
        type.find("Light") == std::string::npos)
      continue;
    const bool visible =
        Visible(prim, opts.time_code, &prototypes, &native_roots);
    // The first native instance also carries the prototype of the others.
    const bool native_root = native_roots.count(path) != 0;
    if (!visible && !native_root) continue;
    auto world = place_prim(prim);
    if (renderable && !native_instance && !proto_root && parallel) {
      mesh_jobs.push_back({static_cast<uint32_t>(i), world, ancestors});
      if (mesh_jobs.size() >= 4096 && !drain_meshes(stage)) return false;
      continue;
    }
    if (proto_root && !native_instance) {
      auto inv = Identity();
      const bool singular = !Inverse(world.data(), inv.data());
      if (singular) {
        inv = Identity();
        singular_prototypes.insert(path);
        // Place the carrying instance like any other singular instance.
        if (native_root && visible && !repeated &&
            !queue_placement(path, world.data(), ancestors))
          return false;
      }
      if (singular || (native_root && !visible)) hidden_prototypes.insert(path);
      if (point_prototypes.count(path)) {
        auto local = Identity();
        usd::ComputeLocalTransform(prim, local.data(), opts.time_code);
        point_prototype_local[path] = local;
      }
      ancestors.emplace_back(path, inv);
      if (repeated) continue;  // Keep the samples already spilled.
      if (singular) world = place_prim(prim);
      std::ofstream create(prototype_file(path), std::ios::binary);
      if (!create) {
        result.error = "cannot create preview prototype spill";
        return false;
      }
    }
    if (native_instance) {
      ++result.source_instances;
      if (!queue_placement(proto, world.data(), ancestors)) return false;
    } else if (renderable) {
      if (!mesh(stage, prim, world.data(), ancestors)) return false;
    } else if (type == "PointInstancer") {
      usd::UsdGeomPointInstancer pi(prim);
      const auto targets = pi.GetPrototypes();
      const auto indices = pi.GetProtoIndices(opts.time_code);
      const auto transforms = pi.ComputeInstanceTransforms(opts.time_code);
      const auto mask = pi.ComputeMaskAtTime(opts.time_code);
      for (size_t j = 0; j < std::min(indices.size(), transforms.size()); ++j) {
        if (j < mask.size() && !mask[j]) continue;
        if (indices[j] < 0 || static_cast<size_t>(indices[j]) >= targets.size())
          continue;
        const std::string target =
            targets[static_cast<size_t>(indices[j])].str();
        double placed[16];
        Multiply(world.data(), transforms[j].matrix, placed);
        ++result.source_instances;
        if (!queue_placement(target, placed, ancestors, true)) return false;
      }
    }
    if ((i & 4095) == 0 && !check("compose", result.source_prims)) return false;
  }
  if (!drain_meshes(stage)) return false;
  if (!flush_geometry()) return false;
  for (const auto& pending : prototype_buffers)
    if (!flush_prototype(pending.first)) return false;
  prototype_buffers.clear();
  return check("batch", result.source_prims);
}

namespace {
bool WriteString(std::ostream& stream, const std::string& value) {
  if (value.size() > 1048576) return false;
  const uint32_t size = static_cast<uint32_t>(value.size());
  stream.write(reinterpret_cast<const char*>(&size), sizeof(size));
  stream.write(value.data(), size);
  return bool(stream);
}
bool ReadString(std::istream& stream, std::string* value) {
  uint32_t size = 0;
  stream.read(reinterpret_cast<char*>(&size), sizeof(size));
  if (!stream || size > 1048576) return false;
  value->resize(size);
  stream.read(&(*value)[0], size);
  return bool(stream);
}
}  // namespace
bool Build::queue_placement(
    const std::string& key, const double* world,
    const std::vector<std::pair<std::string, std::array<double, 16>>>&
        ancestors,
    bool point) {
  const auto canonical = resolve_prototype(key);
  if (canonical.empty()) {
    result.error = "cyclic preview prototype aliases";
    return false;
  }
  if (!placements.is_open())
    placements.open(directory / "prototypes" / "placements", std::ios::binary);
  if (!WriteString(placements, canonical)) {
    result.error = "cannot spill preview placements";
    return false;
  }
  const uint8_t is_point = point ? 1 : 0;
  placements.write(reinterpret_cast<const char*>(&is_point), 1);
  placements.write(reinterpret_cast<const char*>(world), 16 * sizeof(double));
  const uint32_t count = static_cast<uint32_t>(ancestors.size());
  placements.write(reinterpret_cast<const char*>(&count), sizeof(count));
  for (const auto& a : ancestors) {
    if (!WriteString(placements, a.first)) return false;
    placements.write(reinterpret_cast<const char*>(a.second.data()),
                     16 * sizeof(double));
    ++pending_prototype_placements[a.first];
  }
  if (!placements) {
    result.error = "cannot spill preview placements";
    return false;
  }
  return true;
}
// Replays a batch of top-level placements (no enclosing prototypes, no source
// capture/region): samples are transformed, validated, ranked and keyed on
// worker threads. Each shard merges consecutive groups in placement order.
// A possible budget crossing replays the original samples to preserve the
// exact coarsening point.
bool Build::replay_top_batch(std::vector<TopPlacement>* batch) {
  if (batch->empty()) return true;
  struct Item {
    Sample s;
    Key k;
    uint64_t rank;
    bool keyed;
  };
  struct Range {
    size_t placement, begin, end;
  };
  // Bound the prototype cache between batches only: `sources` below points
  // into it for the whole batch.
  if (prototype_sample_cache_bytes > (size_t(512) << 20)) {
    prototype_sample_cache.clear();
    prototype_sample_cache_bytes = 0;
  }
  std::vector<const std::vector<Sample>*> sources(batch->size(), nullptr);
  std::vector<Range> ranges;
  size_t total = 0;
  for (size_t i = 0; i < batch->size(); ++i) {
    const std::string& key = (*batch)[i].key;
    auto it = prototype_sample_cache.find(key);
    if (it == prototype_sample_cache.end()) {
      if (!flush_prototype(key)) return false;
      std::vector<Sample> samples;
      std::ifstream f(prototype_file(key), std::ios::binary);
      if (!f) {
        if (missing_prototypes.insert(key).second && missing_prototypes.size() <= 8)
          result.warning += "scene preview: instance target not composed (inactive, pruned or absent), skipped: " +
                            key + "\n";
      } else {
        f.seekg(0, std::ios::end);
        const auto bytes = static_cast<size_t>(f.tellg());
        f.seekg(0);
        if (bytes % sizeof(Sample)) {
          result.error = "truncated preview prototype spill";
          return false;
        }
        samples.resize(bytes / sizeof(Sample));
        if (!samples.empty() &&
            !f.read(reinterpret_cast<char*>(samples.data()),
                    static_cast<std::streamsize>(bytes))) {
          result.error = "preview prototype spill read failed";
          return false;
        }
      }
      prototype_sample_cache_bytes += samples.size() * sizeof(Sample);
      it = prototype_sample_cache.emplace(key, std::move(samples)).first;
    }
    sources[i] = &it->second;
    const size_t n = it->second.size();
    for (size_t b = 0; b < n; b += 16384)
      ranges.push_back({i, b, std::min(n, b + 16384)});
    total += n;
  }
  std::vector<SampleTransform> transforms;
  transforms.reserve(batch->size());
  for (const auto& p : *batch) transforms.emplace_back(p.world.data());
  const size_t threads_max =
      std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
  static const bool shard_replay = [] {
    const char* setting = std::getenv("LIGHTUSD_PREVIEW_SHARD_REPLAY");
    return !setting || std::strcmp(setting, "0") != 0;
  }();
  // Group by sample count. A placement can contain a single sample, so a
  // fixed number of placements per window creates many tiny thread teams.
  struct Group {
    size_t begin, end, offset;
    bool slow = false;
    size_t unique = 0, new_cells = 0;
    std::array<CellMap, CellGrid::kShards> local;
  };
  for (size_t r = 0; r < ranges.size();) {
    const double cs = cell_size;
    const size_t space = max_cells - cells.size();
    const size_t target = std::min(size_t(131072), std::max(size_t(16384), space));
    size_t n = 0;
    std::vector<Group> groups;
    while (r < ranges.size() && n < target) {
      const size_t begin = r, offset = n;
      do {
        n += ranges[r].end - ranges[r].begin;
        ++r;
      } while (r < ranges.size() && n - offset < 2048);
      groups.push_back({begin, r, offset, false, 0, 0, {}});
    }
    const bool reduce = shard_replay && cs > 0 && n >= 4096;
    std::vector<Item> items(reduce ? 0 : n);
    auto parallel = [&](size_t jobs, auto&& task) {
      std::atomic<size_t> next{0};
      auto work = [&]() {
        for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < jobs;)
          task(i);
      };
      std::vector<std::thread> pool;
      const size_t workers = std::min(threads_max, jobs);
      for (size_t i = 1; i < workers; ++i) pool.emplace_back(work);
      work();
      for (auto& thread : pool) thread.join();
    };
    parallel(groups.size(), [&](size_t g) {
      Group& group = groups[g];
      size_t pos = group.offset;
      for (size_t ri = group.begin; ri < group.end; ++ri) {
        const Range& range = ranges[ri];
        const auto& src = *sources[range.placement];
        const SampleTransform& transform = transforms[range.placement];
        for (size_t j = range.begin; j < range.end; ++j, ++pos) {
          const Sample sample = transform(src[j]);
          if (cs <= 0 || !InsertableSample(sample, cs)) {
            if (reduce) {
              group.slow = true;
            } else {
              items[pos].s = sample;
              items[pos].keyed = false;
            }
            continue;
          }
          const Key key = Cell(sample, cs);
          const uint64_t rank = Rank(sample);
          if (reduce) {
            // A dense placement can hit the same cell thousands of times.
            // Keep its first input ordinal and its lowest-rank representative.
            const size_t shard = CellGrid::shardIndex(key);
            if (CellGrid::placeInShard(group.local[shard], key, sample, rank, pos)) {
              ++group.unique;
              if (n > space && cells.shards[shard].find(key) == cells.shards[shard].end())
                ++group.new_cells;
            }
          } else {
            items[pos] = Item{sample, key, rank, true};
          }
        }
      }
    });
    if (reduce) {
      size_t unique = 0, new_upper_bound = 0;
      bool slow = false;
      for (const Group& group : groups) {
        unique += group.unique;
        new_upper_bound += group.new_cells;
        slow |= group.slow;
      }
      if (slow || new_upper_bound > space) {
        // Recover the exact input position of a budget crossing or invalid
        // coordinate. No global cells have been changed by the local pass.
        for (const auto& group : groups)
          for (size_t i = group.begin; i < group.end; ++i) {
            const auto& range = ranges[i];
            const auto& src = *sources[range.placement];
            for (size_t j = range.begin; j < range.end; ++j)
              if (!insert(transforms[range.placement](src[j]))) return false;
          }
        continue;
      }
      std::array<size_t, CellGrid::kShards> added{};
      auto merge_shard = [&](size_t shard) {
        size_t count = 0;
        for (const Group& group : groups)
          for (const auto& entry : group.local[shard]) {
            const Accum& cell = entry.second;
            count += CellGrid::placeInShard(cells.shards[shard], entry.first,
                                            cell.representative, cell.rank,
                                            cells.next_order + cell.order);
          }
        added[shard] = count;
      };
      if (unique >= 4096) {
        parallel(CellGrid::kShards, merge_shard);
      } else {
        for (size_t shard = 0; shard < CellGrid::kShards; ++shard)
          merge_shard(shard);
      }
      cells.next_order += n;
      for (size_t count : added) cells.count += count;
    } else {
      for (const auto& it : items) {
        const bool ok = it.keyed && cell_size == cs
                            ? place(it.s, it.k, it.rank)
                            : insert(it.s);
        if (!ok) return false;
      }
    }
  }
  batch->clear();
  return check("prototype-samples", total);
}
bool Build::finish_placements() {
  if (!placements.is_open()) return true;
  placements.close();
  const fs::path current = directory / "prototypes" / "placements",
                 next = directory / "prototypes" / "placements.next";
  std::vector<TopPlacement> top_batch;
  size_t top_batch_samples = 0;
  for (size_t round = 0; round < 1024; ++round) {
    std::ifstream input(current, std::ios::binary);
    std::ofstream deferred(next, std::ios::binary);
    uint64_t done = 0, waiting = 0;
    for (;;) {
      if (input.peek() == std::char_traits<char>::eof()) break;
      std::string key;
      auto world = Identity();
      uint32_t count = 0;
      if (!ReadString(input, &key)) {
        result.error = "invalid preview placement spill";
        return false;
      }
      uint8_t is_point = 0;
      input.read(reinterpret_cast<char*>(&is_point), 1);
      input.read(reinterpret_cast<char*>(world.data()), 16 * sizeof(double));
      input.read(reinterpret_cast<char*>(&count), sizeof(count));
      if (count > 1024) {
        result.error = "preview instance nesting limit exceeded";
        return false;
      }
      std::vector<std::pair<std::string, std::array<double, 16>>> ancestors;
      for (uint32_t i = 0; i < count; ++i) {
        std::string path;
        auto inverse = Identity();
        if (!ReadString(input, &path)) return false;
        input.read(reinterpret_cast<char*>(inverse.data()),
                   16 * sizeof(double));
        ancestors.emplace_back(std::move(path), inverse);
      }
      if (!input) {
        result.error = "truncated preview placement spill";
        return false;
      }
      if (pending_prototype_placements[key] == 0) {
        auto placed = world;
        const auto local = point_prototype_local.find(key);
        if (is_point && local != point_prototype_local.end())
          Multiply(world.data(), local->second.data(), placed.data());
        static const bool serial_replay =
            std::getenv("LIGHTUSD_PREVIEW_SERIAL_REPLAY") != nullptr;
        if (!serial_replay && ancestors.empty() && !source_capture &&
            !opts.region_enabled) {
          top_batch.push_back({key, placed});
          auto known = prototype_sample_counts.find(key);
          if (known == prototype_sample_counts.end()) {
            if (!flush_prototype(key)) return false;
            std::error_code size_ec;
            const auto bytes = fs::file_size(prototype_file(key), size_ec);
            known = prototype_sample_counts
                        .emplace(key, size_ec ? 0 : size_t(bytes / sizeof(Sample)))
                        .first;
          }
          top_batch_samples += std::max<size_t>(1, known->second);
          if (top_batch_samples >= (size_t(1) << 20)) {
            if (!replay_top_batch(&top_batch)) return false;
            top_batch_samples = 0;
          }
          ++done;
          if (((done + waiting) & 4095) == 0 && !check("instances", done + waiting))
            return false;
          continue;
        }
        // Keep placement order: flush queued top-level work first.
        if (!replay_top_batch(&top_batch)) return false;
        top_batch_samples = 0;
        if (!replay(key, placed.data(), ancestors)) return false;
        for (const auto& a : ancestors) {
          if (!flush_prototype(a.first)) return false;
          --pending_prototype_placements[a.first];
        }
        ++done;
      } else {
        if (!WriteString(deferred, key)) return false;
        deferred.write(reinterpret_cast<const char*>(&is_point), 1);
        deferred.write(reinterpret_cast<const char*>(world.data()),
                       16 * sizeof(double));
        deferred.write(reinterpret_cast<const char*>(&count), sizeof(count));
        for (const auto& a : ancestors) {
          if (!WriteString(deferred, a.first)) return false;
          deferred.write(reinterpret_cast<const char*>(a.second.data()),
                         16 * sizeof(double));
        }
        ++waiting;
      }
      if (((done + waiting) & 4095) == 0 && !check("instances", done + waiting))
        return false;
    }
    if (!replay_top_batch(&top_batch)) return false;
    top_batch_samples = 0;
    if (!input.eof() || !deferred) {
      result.error = "preview placement spill I/O failed";
      return false;
    }
    input.close();
    deferred.close();
    std::error_code ec;
    fs::rename(next, current, ec);
    if (ec) {
      result.error = "cannot rotate preview placement spill";
      return false;
    }
    if (waiting == 0) return true;
    if (done == 0) {
      result.error = "cyclic or unresolved preview prototype dependencies";
      return false;
    }
  }
  result.error = "preview prototype dependency depth exceeded";
  return false;
}
}  // namespace preview_detail
}  // namespace tydra
}  // namespace lightusd
