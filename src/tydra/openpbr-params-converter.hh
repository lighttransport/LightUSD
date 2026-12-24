// SPDX-License-Identifier: Apache-2.0
// Convert Tydra render materials into the shared LightRT/OpenPBR block.
#pragma once

#include <initializer_list>

#include "render-data.hh"
#include "openpbr-params.hh"

namespace lightusd {
namespace tydra {

inline void CopyShaderParam3ToOpenPBR(const ShaderParam &param, float dst[3]) {
  dst[0] = param.value.x;
  dst[1] = param.value.y;
  dst[2] = param.value.z;
}

inline bool ShaderParamHasTexture(const ShaderParam &param) {
  return param.texture_id >= 0;
}

inline bool AnyShaderParamHasTexture(
    std::initializer_list<const ShaderParam *> params) {
  for (const ShaderParam *p : params) {
    if (p && ShaderParamHasTexture(*p)) return true;
  }
  return false;
}

inline bool BuildRealtimePbrMaterial(
    const RenderMaterial &rm, lightusd::tydra::RealtimePbrMaterial *out) {
  if (!out) return false;
  lightusd::tydra::RealtimePbrMaterial p;
  if (rm.shader_type == RenderMaterial::ShaderType::PreviewSurface &&
      rm.preview_surface) {
    const PreviewSurfaceShader &s = *rm.preview_surface;
    CopyShaderParam3ToOpenPBR(s.diffuse_color, p.baseColor);
    CopyShaderParam3ToOpenPBR(s.specular_color, p.specularColor);
    // UsdPreviewSurface consults inputs:specularColor only when
    // useSpecularWorkflow is on, and its schema fallback is (0,0,0). Carrying
    // that zero into the packed block tinted the whole specular lobe to black
    // in the default metallic workflow, which removed the specular response
    // (and made roughness unobservable) for every preview-surface material.
    // A bound texture is a multiplicative fallback, so neutralise it there too.
    if (!s.use_specular_workflow || s.specular_color.texture_id >= 0) {
      p.specularColor[0] = p.specularColor[1] = p.specularColor[2] = 1.0f;
    }
    p.metalness = s.metallic.value.x;
    p.specularRoughness = s.roughness.value.x;
    p.specularIor = s.ior.value.x > 0.0f ? s.ior.value.x : 1.5f;
    p.coatWeight = s.clearcoat.value.x;
    p.coatRoughness = s.clearcoat_roughness.value.x;
    p.opacity = s.opacity.value.x;
    CopyShaderParam3ToOpenPBR(s.normal, p.normal);
    CopyShaderParam3ToOpenPBR(s.emissive_color, p.emissionColor);
    p.emission = (p.emissionColor[0] > 0.0f || p.emissionColor[1] > 0.0f ||
                  p.emissionColor[2] > 0.0f)
                     ? 1.0f
                     : 0.0f;
    p.hasTextureInputs = AnyShaderParamHasTexture({
        &s.diffuse_color, &s.emissive_color, &s.specular_color, &s.metallic,
        &s.roughness, &s.clearcoat, &s.clearcoat_roughness, &s.opacity,
        &s.normal, &s.displacement, &s.occlusion});
    p.hasNormalInput = ShaderParamHasTexture(s.normal);
    p.previewSurfaceMetallicWorkflow = !s.use_specular_workflow;
  } else if (rm.shader_type == RenderMaterial::ShaderType::OpenPBR &&
             rm.openpbr) {
    const OpenPBRSurfaceShader &s = *rm.openpbr;
    // Standard Surface uses a separate conductor lobe. The CPU OpenPBR
    // material model uses exact dielectric and conductor closures. Preserve
    // those explicitly instead of treating its metalness as OpenPBR's
    // Schlick base lobe.
    p.openPbrCoatRemap = s.is_standard_surface ? 0 : 1;
    p.standardSurface = s.is_standard_surface;
    // Authored coat_darkening (OpenPBR nodedef default 1.0).
    // Standard Surface has no coat darkening: its coat only tints the base
    // through coat_affect_color (default 0), as MaterialX's graph does.
    p.coatDarkening = s.is_standard_surface ? 0.0f : s.coat_darkening.value.x;
    p.baseWeight = s.base_weight.value.x;
    CopyShaderParam3ToOpenPBR(s.base_color, p.baseColor);
    p.diffuseRoughness = s.base_diffuse_roughness.value.x;
    p.diffuseModel = s.is_standard_surface ? 2 : 1; // Oren-Nayar / EON
    p.metalness = s.base_metalness.value.x;
    p.specularWeight = s.specular_weight.value.x;
    CopyShaderParam3ToOpenPBR(s.specular_color, p.specularColor);
    p.specularRoughness = s.specular_roughness.value.x;
    p.specularIor = s.specular_ior.value.x > 0.0f ? s.specular_ior.value.x : 1.5f;
    p.specularAnisotropy = s.specular_anisotropy.value.x;
    p.specularRoughnessAnisotropy = s.specular_roughness_anisotropy.value.x;
    p.specularRotation = s.specular_rotation.value.x;
    p.thinFilmWeight = s.thin_film_weight.value.x;
    p.thinFilmThicknessNm = s.thin_film_thickness.value.x * 1000.0f;
    p.thinFilmIor = s.thin_film_ior.value.x;
    if (s.is_standard_surface) {
      const float roughness = std::clamp(p.specularRoughness, 0.01f, 1.0f);
      const float alpha = roughness * roughness;
      const float anisotropy = std::clamp(s.specular_anisotropy.value.x,
                                          0.0f, 0.98f);
      const float aspect = std::sqrt(1.0f - anisotropy);
      const float alphaX = std::min(alpha / aspect, 1.0f);
      const float alphaY = alpha * aspect;

      p.specularLobeCount = 1;
      RealtimeSpecularLobe& specular = p.specularLobes[0];
      specular.model = 0; // MTLX_SPECULAR_DIELECTRIC
      specular.frame.ior[0] = specular.frame.ior[1] =
          specular.frame.ior[2] = p.specularIor;
      specular.frame.weight = p.specularWeight * (1.0f - p.metalness);
      specular.frame.roughness = alphaX;
      specular.frame.roughnessY = alphaY;
      specular.frame.thinfilmThickness = p.thinFilmThicknessNm;
      specular.frame.thinfilmIor = p.thinFilmIor;
      std::copy(std::begin(p.specularColor), std::end(p.specularColor),
                std::begin(specular.tint));

      // lang=StandardSurface fills an explicit conductor + specular lobe; the
      // reference BSDF zeroes the implicit base whenever an explicit conductor
      // exists, so the substrate diffuse must be carried by a diffuse lobe.
      // Without it a dielectric standard_surface rendered black under IBL.
      p.diffuseLobeCount = 1;
      RealtimeDiffuseLobe& diffuse = p.diffuseLobes[0];
      for (int lane = 0; lane < 3; ++lane) {
        diffuse.color[lane] = p.baseColor[lane];
        diffuse.weightColor[lane] = 1.0f;
      }
      diffuse.weight = p.baseWeight * (1.0f - std::clamp(p.metalness, 0.0f, 1.0f));
      diffuse.roughness = p.diffuseRoughness;
      diffuse.model = p.diffuseModel;

      p.conductorLobeCount = 1;
      RealtimeConductorLobe& conductor = p.conductorLobes[0];
      conductor.weight = p.metalness;
      conductor.roughness = alphaX;
      conductor.roughnessY = alphaY;
      conductor.thinfilmThickness = p.thinFilmThicknessNm;
      conductor.thinfilmIor = p.thinFilmIor;
      for (int lane = 0; lane < 3; ++lane) {
        const float reflectivity = std::clamp(
            p.baseColor[lane] * p.baseWeight, 0.0f, 0.99f);
        const float edge = p.specularColor[lane] * p.specularWeight;
        const float root = std::sqrt(reflectivity);
        const float etaMin = (1.0f - reflectivity) / (1.0f + reflectivity);
        const float etaMax = (1.0f + root) / (1.0f - root);
        const float eta = etaMax + (etaMin - etaMax) * edge;
        const float etaPlus = eta + 1.0f;
        const float etaMinus = eta - 1.0f;
        const float k2 = std::max(
            ((etaPlus * etaPlus * reflectivity - etaMinus * etaMinus) /
             (1.0f - reflectivity)), 0.0f);
        conductor.ior[lane] = eta;
        conductor.extinction[lane] = std::sqrt(k2);
      }
    }
    p.transmission = s.transmission_weight.value.x;
    CopyShaderParam3ToOpenPBR(s.transmission_color, p.transmissionColor);
    p.transmissionDepth = s.transmission_depth.value.x;
    CopyShaderParam3ToOpenPBR(s.transmission_scatter, p.transmissionScatter);
    p.transmissionScatterAnisotropy =
        s.transmission_scatter_anisotropy.value.x;
    p.transmissionDispersion = s.transmission_dispersion.value.x;
    p.transmissionDispersionScale = s.transmission_dispersion_scale.value.x;
    p.subsurface = s.subsurface_weight.value.x;
    CopyShaderParam3ToOpenPBR(s.subsurface_color, p.subsurfaceColor);
    CopyShaderParam3ToOpenPBR(s.subsurface_radius, p.subsurfaceRadius);
    p.subsurfaceScale = s.subsurface_scale.value.x;
    // Phase anisotropy (OpenPBR subsurface_scatter_anisotropy or the
    // standard_surface subsurface_anisotropy; see render-converter-preview.cc).
    p.subsurfaceAnisotropy = s.subsurface_anisotropy.value.x;
    p.coatWeight = s.coat_weight.value.x;
    CopyShaderParam3ToOpenPBR(s.coat_color, p.coatColor);
    p.coatRoughness = s.coat_roughness.value.x;
    p.coatIor = s.coat_ior.value.x > 0.0f ? s.coat_ior.value.x : 1.5f;
    p.coatAnisotropy = s.coat_anisotropy.value.x;
    p.coatRoughnessAnisotropy = s.coat_roughness_anisotropy.value.x;
    p.coatRotation = s.coat_rotation.value.x;
    p.coatAffectColor = s.coat_affect_color.value.x;
    p.coatAffectRoughness = s.coat_affect_roughness.value.x;
    p.sheenWeight = s.sheen_weight.value.x;
    CopyShaderParam3ToOpenPBR(s.sheen_color, p.sheenColor);
    p.sheenRoughness = s.sheen_roughness.value.x;
    p.emission = s.emission_luminance.value.x;
    CopyShaderParam3ToOpenPBR(s.emission_color, p.emissionColor);
    p.opacity = s.opacity.value.x;
    p.geometryThinWalled = s.thin_walled.value.x >= 0.5f;
    CopyShaderParam3ToOpenPBR(s.normal, p.normal);
    p.hasTextureInputs = AnyShaderParamHasTexture({
        &s.base_weight, &s.base_color, &s.base_roughness, &s.base_diffuse_roughness,
        &s.base_metalness,
        &s.specular_weight, &s.specular_color, &s.specular_roughness,
        &s.specular_ior, &s.transmission_weight, &s.transmission_color,
        &s.transmission_depth, &s.subsurface_weight, &s.subsurface_color,
        &s.subsurface_radius, &s.subsurface_scale, &s.coat_weight,
        &s.coat_color, &s.coat_roughness, &s.coat_ior, &s.sheen_weight,
        &s.sheen_color, &s.sheen_roughness, &s.fuzz_weight, &s.fuzz_color,
        &s.fuzz_roughness, &s.thin_film_weight, &s.thin_film_thickness,
        &s.thin_film_ior, &s.emission_luminance, &s.emission_color,
        &s.opacity, &s.thin_walled, &s.normal, &s.coat_normal,
        &s.displacement});
    p.hasNormalInput = ShaderParamHasTexture(s.normal);
  } else {
    return false;
  }
  lightusd::tydra::ClampRealtimePbrMaterial(&p);
  *out = p;
  return true;
}

// Compatibility entry point for lusdrender and downstream callers. New code
// should use BuildRealtimePbrMaterial to avoid coupling Tydra extraction to a
// particular evaluator.
inline bool BuildLightRtOpenPBRParams(
    const RenderMaterial &rm, lightusd::tydra::LightRtOpenPBRParams *out) {
  return BuildRealtimePbrMaterial(rm, out);
}

}  // namespace tydra
}  // namespace lightusd
