// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
// Tydra - light conversion
#include "render-converter-internal.hh"
#include "light-filter.hh"
#include "eval/attribute-eval.hh"
#include "schema/usd-lux.hh"
#include <string>
#include <vector>
namespace lightusd { namespace tydra {
using ::lightusd::UsdPrim;
namespace {

bool GetBool(const ::lightusd::AttributeEval& eval,
             const UsdPrim& prim, const char* name, bool* out) {
  if (!out) return false;
  const auto result = eval.EvalBool(prim, name);
  if (!result) return false;
  *out = *result;
  return true;
}
bool GetFloat(const ::lightusd::AttributeEval& eval,
              const UsdPrim& prim, const char* name, float* out) {
  if (!out) return false;
  if (const auto result = eval.EvalFloat(prim, name)) {
    *out = *result;
    return true;
  }
  if (const auto result = eval.EvalDouble(prim, name)) {
    *out = static_cast<float>(*result);
    return true;
  }
  return false;
}
bool GetFloat3(const ::lightusd::AttributeEval& eval,
               const UsdPrim& prim, const char* name,
               float* x, float* y, float* z) {
  if (!x || !y || !z) return false;
  float result[3];
  if (eval.EvalFloat3(prim, name, result)) {
    *x = result[0]; *y = result[1]; *z = result[2];
    return true;
  }
  double double_result[3];
  if (eval.EvalDouble3(prim, name, double_result)) {
    *x = static_cast<float>(double_result[0]);
    *y = static_cast<float>(double_result[1]);
    *z = static_cast<float>(double_result[2]);
    return true;
  }
  return false;
}
bool GetToken(const ::lightusd::AttributeEval& eval,
              const UsdPrim& prim, const char* name, std::string* out) {
  if (!out) return false;
  if (const auto result = eval.EvalToken(prim, name)) { *out = *result; return true; }
  if (const auto result = eval.EvalString(prim, name)) { *out = *result; return true; }
  return false;
}
bool ReadStringLikeProperty(const ::lightusd::AttributeEval& eval,
                            const UsdPrim& prim, const char* name,
                            std::string* out) {
  if (!out) return false;
  if (GetToken(eval, prim, name, out)) return true;
  if (const auto result = eval.EvalAssetPath(prim, name)) {
    *out = *result;
    return true;
  }
  return false;
}
std::vector<std::string> ReadRelationshipTargets(const UsdPrim& prim, const char* name) {
  std::vector<std::string> out;
  const auto* targets = prim.GetRelationship(name);
  if (!targets) return out;
  out.reserve(targets->size());
  for (const auto& target : *targets) out.push_back(target.str());
  return out;
}

}  // namespace

bool RenderSceneConverter::Impl::ConvertLight(
    const Stage& stage, const UsdPrim& prim, RenderLight* out) {
  if (!out || !::lightusd::tydra::IsLight(prim)) {
    SetLastError("Invalid light prim");
    return false;
  }

  out->name = prim.GetName();
  out->prim_path = prim.GetPath().str();
  ::lightusd::AttributeEval eval(&stage);
  eval.SetTime(config_.time_code);

  // Determine light type
  LightKind kind = GetLightKind(prim);
  switch (kind) {
    case LightKind::DistantLight: out->type = LightType::Directional; break;
    case LightKind::DomeLight: out->type = LightType::Dome; break;
    case LightKind::RectLight: out->type = LightType::Rect; break;
    case LightKind::DiskLight: out->type = LightType::Disk; break;
    case LightKind::SphereLight: out->type = LightType::Sphere; break;
    case LightKind::CylinderLight: out->type = LightType::Cylinder; break;
    case LightKind::GeometryLight: out->type = LightType::Geometry; break;
    case LightKind::PortalLight: out->type = LightType::Rect; break;
    case LightKind::PluginLight:
      out->type = LightType::Point;
      AddConversionWarning(prim.GetPath().str(), "PluginLight '" + prim.GetPath().str() +
                          "': shader registry evaluation is unsupported; "
                          "using point light fallback");
      break;
    case LightKind::LightFilter:
    case LightKind::PluginLightFilter:
      out->type = LightType::Point;
      AddConversionWarning(prim.GetPath().str(), "Light filter '" + prim.GetPath().str() +
                          "': a filter prim is not an emitter; "
                          "using an inert placeholder");
      out->intensity = 0.0f;
      break;
    default: out->type = LightType::Point; break;
  }

  // Common properties
  GetFloat3(eval, prim, "inputs:color", &out->color.x, &out->color.y, &out->color.z);
  GetFloat(eval, prim, "inputs:intensity", &out->intensity);
  GetFloat(eval, prim, "inputs:exposure", &out->exposure);
  GetBool(eval, prim, "inputs:normalize", &out->normalize);
  GetBool(eval, prim, "inputs:enableColorTemperature", &out->enable_color_temperature);
  GetFloat(eval, prim, "inputs:colorTemperature", &out->color_temperature);
  GetFloat(eval, prim, "inputs:diffuse", &out->diffuse);
  GetFloat(eval, prim, "inputs:specular", &out->specular);
  GetFloat(eval, prim, "inputs:shaping:cone:angle", &out->shaping_cone_angle);
  GetFloat(eval, prim, "inputs:shaping:focus", &out->shaping_focus);
  GetFloat3(eval, prim, "inputs:shaping:focusTint", &out->shaping_focus_tint.x,
            &out->shaping_focus_tint.y, &out->shaping_focus_tint.z);
  GetFloat(eval, prim, "inputs:shaping:cone:softness", &out->shaping_cone_softness);
  ReadStringLikeProperty(eval, prim, "inputs:shaping:ies:file",
                        &out->shaping_ies_file);
  GetFloat(eval, prim, "inputs:shaping:ies:angleScale", &out->shaping_ies_angle_scale);
  GetBool(eval, prim, "inputs:shaping:ies:normalize", &out->shaping_ies_normalize);
  out->light_link_targets = ReadRelationshipTargets(prim, "light:link");
  if (out->light_link_targets.empty()) {
    out->light_link_targets = ReadRelationshipTargets(prim, "collection:lightLink:includes");
  }
  out->shadow_link_targets = ReadRelationshipTargets(prim, "shadow:link");
  if (out->shadow_link_targets.empty()) {
    out->shadow_link_targets =
        ReadRelationshipTargets(prim, "collection:shadowLink:includes");
  }
  out->filter_targets = ReadRelationshipTargets(prim, "filters");
  if (out->filter_targets.empty()) {
    out->filter_targets = ReadRelationshipTargets(prim, "light:filters");
  }
  // Resolve portable filter descriptors. An unknown or malformed filter leaves
  // the light unchanged and is reported, never silently applied.
  out->filters.clear();
  for (const std::string& target : out->filter_targets) {
    const UsdPrim filter_prim = stage.GetPrimAtPath(target);
    if (!filter_prim) {
      AddConversionWarning(prim.GetPath().str(),
                           "Light filter '" + target + "': no prim at path");
      continue;
    }
    LightFilter filter;
    std::string filter_error;
    if (!ParseLightFilter(stage, filter_prim, config_.time_code, &filter,
                          &filter_error)) {
      AddConversionWarning(prim.GetPath().str(),
                           "Light filter '" + target + "': " + filter_error);
      continue;
    }
    out->filters.push_back(std::move(filter));
  }
  // Receiver-independent filters fold into the render-ready light so every
  // backend (raster, RT, preview kernels, C API consumers) agrees without a
  // second evaluation step. Shaper-style per-receiver filters would extend
  // LightFilter instead of folding here.
  if (!out->filters.empty()) {
    std::array<float, 3> color{out->color.x, out->color.y, out->color.z};
    ApplyLightFilters(out->filters, &out->intensity, &color);
    out->color.x = color[0];
    out->color.y = color[1];
    out->color.z = color[2];
  }

  // Type-specific properties
  switch (out->type) {
    case LightType::Sphere: {
      out->params.sphere.radius = 0.5f;
      GetFloat(eval, prim, "inputs:radius", &out->params.sphere.radius);
      bool treat_as_point = false;
      GetBool(eval, prim, "treatAsPoint", &treat_as_point);
      out->spot_source_radius = treat_as_point ? 0.0f : out->params.sphere.radius;
      // Cone shaping on a sphere light makes it a spot light.
      float cone_angle = 0.0f;
      if (GetFloat(eval, prim, "inputs:shaping:cone:angle", &cone_angle)) {
        out->type = LightType::Spot;
        out->params.spot.angle = cone_angle * 3.14159265358979323846f / 180.0f;
      } else if (treat_as_point) {
        out->type = LightType::Point;
      }
      break;
    }
    case LightType::Rect:
      out->params.rect.width = 1.0f;
      out->params.rect.height = 1.0f;
      GetFloat(eval, prim, "inputs:width", &out->params.rect.width);
      GetFloat(eval, prim, "inputs:height", &out->params.rect.height);
      ReadStringLikeProperty(eval, prim, "inputs:texture:file", &out->texture_file);
      break;
    case LightType::Disk:
      out->params.disk.radius = 0.5f;
      GetFloat(eval, prim, "inputs:radius", &out->params.disk.radius);
      break;
    case LightType::Cylinder:
      out->params.cylinder.radius = 0.5f;
      out->params.cylinder.length = 1.0f;
      GetFloat(eval, prim, "inputs:radius", &out->params.cylinder.radius);
      GetFloat(eval, prim, "inputs:length", &out->params.cylinder.length);
      break;
    case LightType::Directional:
      out->params.distant.angle = 0.53f;
      GetFloat(eval, prim, "inputs:angle", &out->params.distant.angle);
      break;
    case LightType::Dome: {
      GetFloat(eval, prim, "guideRadius", &out->guide_radius);
      std::string format;
      if (GetToken(eval, prim, "inputs:texture:format", &format)) {
        if (format == "latlong") {
          out->params.dome.texture_format =
              RenderLight::DomeTextureFormat::Latlong;
        } else if (format == "mirroredBall") {
          out->params.dome.texture_format =
              RenderLight::DomeTextureFormat::MirroredBall;
        } else if (format == "angular") {
          out->params.dome.texture_format =
              RenderLight::DomeTextureFormat::Angular;
        } else {
          out->params.dome.texture_format =
              RenderLight::DomeTextureFormat::Automatic;
        }
      }
      break;
    }
    default:
      break;
  }

  // Shadow settings (UsdLux authors `inputs:shadow:enable`; accept the
  // legacy `inputs:enableShadows` spelling too).
  if (!GetBool(eval, prim, "inputs:shadow:enable", &out->enable_shadow)) {
    GetBool(eval, prim, "inputs:enableShadows", &out->enable_shadow);
  }
  GetFloat3(eval, prim, "inputs:shadow:color", &out->shadow_color.x,
            &out->shadow_color.y, &out->shadow_color.z);
  GetFloat(eval, prim, "inputs:shadow:distance", &out->shadow_distance);
  GetFloat(eval, prim, "inputs:shadow:falloff", &out->shadow_falloff);
  GetFloat(eval, prim, "inputs:shadow:falloffGamma", &out->shadow_falloff_gamma);

  // Authored intensity must not turn a filter approximation into an emitter.
  if (kind == LightKind::LightFilter || kind == LightKind::PluginLightFilter)
    out->intensity = 0.0f;

  return true;
}
}}  // namespace lightusd::tydra
