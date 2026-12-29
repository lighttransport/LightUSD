// SPDX-License-Identifier: Apache-2.0
#include "render-converter-internal.hh"
#include "render-extract.hh"
#include "schema/usd-lux.hh"
#include "layer/property-index.hh"
#include <cmath>
#include <string>
namespace lightusd { namespace tydra {
using ::lightusd::PropNameId; using ::lightusd::UsdPrim;
using ::lightusd::Value;
namespace {
bool LocalVisibility(const UsdPrim& prim, PropNameId visibility, double time) {
  const Value* value = !std::isnan(time) && prim.HasTimeSamples(visibility)
                           ? prim.GetValueAtTime(visibility, time)
                           : prim.GetPropertyValue(visibility);
  if (!value) return true;
  if (auto token = value->as_token()) {
    return *token != "invisible";
  }
  if (auto str = value->as_string()) {
    return *str != "invisible";
  }
  return true;
}
}  // namespace

void RenderSceneConverter::Impl::BuildNodeHierarchy(const RenderExtractResult& extracted,
                                              RenderScene* scene) {
  const size_t record_count = extracted.records.size();
  scene->nodes.reserve(record_count);
  scene->node_by_path.reserve(record_count);
  scene->node_by_path.max_load_factor(0.7f);

  const PropNameId visibility_id =
      ::lightusd::GetPropNameTable().intern("visibility");
  for (const RenderPrimRecord& rec : extracted.records) {
    const UsdPrim& prim = rec.prim;
    SceneNode node;
    node.name = prim.GetName();
    node.prim_path = rec.path;
    node.has_reset_xform = rec.has_reset_xform;
    node.is_instance = rec.kind == RenderPrimKind::NativeInstance;
    node.prototype_path = rec.native_prototype;

    // Determine node type
    const std::string& type = rec.type_name;
    if (IsMeshRenderableTypeName(type)) node.type = NodeType::Mesh;
    else if (type == "Points") node.type = NodeType::Points;
    else if (type == "BasisCurves" || type == "NurbsCurves" ||
             type == "HermiteCurves") node.type = NodeType::Curves;
    else if (type == "PointInstancer") node.type = NodeType::PointInstancer;
    else if (type == "Xform") node.type = NodeType::Xform;
    else if (type == "Camera") node.type = NodeType::Camera;
    else if (type == "Skeleton") node.type = NodeType::Skeleton;
    else if (::lightusd::tydra::IsLight(prim)) {
      LightKind kind = GetLightKind(prim);
      switch (kind) {
        case LightKind::DistantLight: node.type = NodeType::DirectionalLight; break;
        case LightKind::DomeLight: node.type = NodeType::DomeLight; break;
        case LightKind::RectLight: node.type = NodeType::RectLight; break;
        case LightKind::DiskLight: node.type = NodeType::DiskLight; break;
        case LightKind::SphereLight: node.type = NodeType::SphereLight; break;
        case LightKind::PointLight: node.type = NodeType::PointLight; break;
        case LightKind::GeometryLight: node.type = NodeType::PointLight; break;
        case LightKind::PortalLight: node.type = NodeType::RectLight; break;
        case LightKind::PluginLight: node.type = NodeType::PointLight; break;
        case LightKind::LightFilter: node.type = NodeType::PointLight; break;
        case LightKind::PluginLightFilter: node.type = NodeType::PointLight; break;
        case LightKind::Unknown: node.type = NodeType::PointLight; break;
        default: node.type = NodeType::PointLight; break;
      }
    }

    // Compute transforms
    for (int i = 0; i < 16; ++i) {
      node.local_transform.m[i] = static_cast<float>(rec.local[i]);
      node.world_transform.m[i] = static_cast<float>(rec.world[i]);
    }

    int32_t node_id = static_cast<int32_t>(scene->nodes.size());
    scene->node_by_path[node.prim_path] = node_id;

    // Set parent
    std::string parent_path = GetParentPath(node.prim_path);
    bool parent_visible = true;
    if (!parent_path.empty() && parent_path != "/") {
      auto it = scene->node_by_path.find(parent_path);
      if (it != scene->node_by_path.end()) {
        node.parent_id = it->second;
        scene->nodes[it->second].children.push_back(node_id);
        parent_visible = scene->nodes[it->second].visible;
      }
    } else {
      scene->root_nodes.push_back(node_id);
    }

    node.visible = parent_visible && LocalVisibility(prim, visibility_id, config_.time_code);

    scene->nodes.push_back(std::move(node));
  }
}
}}  // namespace lightusd::tydra
