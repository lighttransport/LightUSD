// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.

#include "render-scene-dump.hh"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "external/jsonhpp/nlohmann/json.hpp"

namespace lightusd { namespace tydra {
namespace {

using nlohmann::json;

std::string canon_float(double v) {
  if (std::isnan(v)) return "nan";
  if (std::isinf(v)) return v < 0 ? "-inf" : "inf";
  // Normalize -0 to a stable but distinct token.
  if (v == 0.0) return std::signbit(v) ? "-0" : "0";
  std::ostringstream os;
  os << std::setprecision(std::numeric_limits<double>::max_digits10) << v;
  return os.str();
}

std::string canon_f32(float v) {
  if (std::isnan(v)) return "nan";
  if (std::isinf(v)) return v < 0 ? "-inf" : "inf";
  if (v == 0.0f) return std::signbit(v) ? "-0" : "0";
  std::ostringstream os;
  os << std::setprecision(std::numeric_limits<float>::max_digits10) << v;
  return os.str();
}

json jf(float v) { return json(canon_f32(v)); }
json jd(double v) { return json(canon_float(v)); }


json jf3(const Float3& v) { return json::array({jf(v.x), jf(v.y), jf(v.z)}); }
json jf4(const Float4& v) { return json::array({jf(v.x), jf(v.y), jf(v.z), jf(v.w)}); }
json jf2(const Float2& v) { return json::array({jf(v.x), jf(v.y)}); }

json jm4(const Matrix4& m) {
  json a = json::array();
  for (int i = 0; i < 16; ++i) a.push_back(jf(m.m[i]));
  return a;
}

json jm4d(const Matrix4d& m) {
  json a = json::array();
  for (int i = 0; i < 16; ++i) a.push_back(jd(m.m[i]));
  return a;
}

json jm4raw2d(const double m[4][4]) {
  json a = json::array();
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) a.push_back(jd(m[r][c]));
  return a;
}

template <typename Chunked>
json jchunked_float(const Chunked& c) {
  json a = json::array();
  auto flat = c.flatten();
  for (auto v : flat) a.push_back(jf(static_cast<float>(v)));
  return a;
}

template <typename Chunked>
json jchunked_uint(const Chunked& c) {
  json a = json::array();
  auto flat = c.flatten();
  for (auto v : flat) a.push_back(static_cast<uint64_t>(v));
  return a;
}

template <typename Chunked>
json jchunked_int(const Chunked& c) {
  json a = json::array();
  auto flat = c.flatten();
  for (auto v : flat) a.push_back(static_cast<int64_t>(v));
  return a;
}

json jstr_vec(const std::vector<std::string>& v) {
  json a = json::array();
  for (const auto& s : v) a.push_back(s);
  return a;
}

json ji32_vec(const std::vector<int32_t>& v) {
  json a = json::array();
  for (auto x : v) a.push_back(x);
  return a;
}

json ju32_vec(const std::vector<uint32_t>& v) {
  json a = json::array();
  for (auto x : v) a.push_back(x);
  return a;
}

json ju8_vec(const std::vector<uint8_t>& v) {
  json a = json::array();
  for (auto x : v) a.push_back(x);
  return a;
}

json ji64_vec(const std::vector<int64_t>& v) {
  json a = json::array();
  for (auto x : v) a.push_back(x);
  return a;
}

json jf_vec(const std::vector<float>& v) {
  json a = json::array();
  for (auto x : v) a.push_back(jf(x));
  return a;
}


json jfloat9(const float v[9]) {
  json a = json::array();
  for (int i = 0; i < 9; ++i) a.push_back(jf(v[i]));
  return a;
}


json jdouble3(const double v[3]) {
  json a = json::array();
  for (int i = 0; i < 3; ++i) a.push_back(jd(v[i]));
  return a;
}

json jint3(const int v[3]) {
  json a = json::array();
  for (int i = 0; i < 3; ++i) a.push_back(v[i]);
  return a;
}

// ---- shader params ----
json shader_param(const ShaderParam& p) {
  json j;
  j["texture_id"] = p.texture_id;
  j["value"] = jf4(p.value);
  return j;
}

json preview_surface(const PreviewSurfaceShader& s) {
  json j;
  j["diffuse_color"] = shader_param(s.diffuse_color);
  j["emissive_color"] = shader_param(s.emissive_color);
  j["specular_color"] = shader_param(s.specular_color);
  j["metallic"] = shader_param(s.metallic);
  j["roughness"] = shader_param(s.roughness);
  j["clearcoat"] = shader_param(s.clearcoat);
  j["clearcoat_roughness"] = shader_param(s.clearcoat_roughness);
  j["opacity"] = shader_param(s.opacity);
  j["opacity_threshold"] = shader_param(s.opacity_threshold);
  j["ior"] = shader_param(s.ior);
  j["normal"] = shader_param(s.normal);
  j["displacement"] = shader_param(s.displacement);
  j["occlusion"] = shader_param(s.occlusion);
  j["use_specular_workflow"] = s.use_specular_workflow;
  return j;
}

json openpbr(const OpenPBRSurfaceShader& s) {
  json j;
  // Base
  j["base_weight"] = shader_param(s.base_weight);
  j["base_color"] = shader_param(s.base_color);
  j["base_roughness"] = shader_param(s.base_roughness);
  j["base_diffuse_roughness"] = shader_param(s.base_diffuse_roughness);
  j["base_metalness"] = shader_param(s.base_metalness);
  // Specular
  j["specular_weight"] = shader_param(s.specular_weight);
  j["specular_color"] = shader_param(s.specular_color);
  j["specular_roughness"] = shader_param(s.specular_roughness);
  j["specular_ior"] = shader_param(s.specular_ior);
  j["specular_anisotropy"] = shader_param(s.specular_anisotropy);
  j["specular_roughness_anisotropy"] = shader_param(s.specular_roughness_anisotropy);
  j["specular_rotation"] = shader_param(s.specular_rotation);
  // Transmission
  j["transmission_weight"] = shader_param(s.transmission_weight);
  j["transmission_color"] = shader_param(s.transmission_color);
  j["transmission_depth"] = shader_param(s.transmission_depth);
  j["transmission_scatter"] = shader_param(s.transmission_scatter);
  j["transmission_scatter_anisotropy"] = shader_param(s.transmission_scatter_anisotropy);
  j["transmission_dispersion"] = shader_param(s.transmission_dispersion);
  j["transmission_dispersion_scale"] = shader_param(s.transmission_dispersion_scale);
  // Subsurface
  j["subsurface_weight"] = shader_param(s.subsurface_weight);
  j["subsurface_color"] = shader_param(s.subsurface_color);
  j["subsurface_radius"] = shader_param(s.subsurface_radius);
  j["subsurface_scale"] = shader_param(s.subsurface_scale);
  j["subsurface_anisotropy"] = shader_param(s.subsurface_anisotropy);
  // Coat
  j["coat_weight"] = shader_param(s.coat_weight);
  j["coat_color"] = shader_param(s.coat_color);
  j["coat_roughness"] = shader_param(s.coat_roughness);
  j["coat_rotation"] = shader_param(s.coat_rotation);
  j["coat_ior"] = shader_param(s.coat_ior);
  j["coat_affect_color"] = shader_param(s.coat_affect_color);
  j["coat_affect_roughness"] = shader_param(s.coat_affect_roughness);
  j["coat_darkening"] = shader_param(s.coat_darkening);
  j["coat_anisotropy"] = shader_param(s.coat_anisotropy);
  j["coat_roughness_anisotropy"] = shader_param(s.coat_roughness_anisotropy);
  j["coat_normal"] = shader_param(s.coat_normal);
  // Sheen / fuzz
  j["sheen_weight"] = shader_param(s.sheen_weight);
  j["sheen_color"] = shader_param(s.sheen_color);
  j["sheen_roughness"] = shader_param(s.sheen_roughness);
  j["fuzz_weight"] = shader_param(s.fuzz_weight);
  j["fuzz_color"] = shader_param(s.fuzz_color);
  j["fuzz_roughness"] = shader_param(s.fuzz_roughness);
  j["fuzz_authored"] = s.fuzz_authored;
  // Thin film
  j["thin_film_weight"] = shader_param(s.thin_film_weight);
  j["thin_film_thickness"] = shader_param(s.thin_film_thickness);
  j["thin_film_ior"] = shader_param(s.thin_film_ior);
  // Emission
  j["emission_luminance"] = shader_param(s.emission_luminance);
  j["emission_color"] = shader_param(s.emission_color);
  // Geometry
  j["opacity"] = shader_param(s.opacity);
  j["thin_walled"] = shader_param(s.thin_walled);
  j["normal"] = shader_param(s.normal);
  j["tangent"] = shader_param(s.tangent);
  j["coat_tangent"] = shader_param(s.coat_tangent);
  j["normal_map_scale"] = jf(s.normal_map_scale);
  j["coat_normal_map_scale"] = jf(s.coat_normal_map_scale);
  j["tangent_rotation"] = jf(s.tangent_rotation);
  j["coat_tangent_rotation"] = jf(s.coat_tangent_rotation);
  j["displacement"] = shader_param(s.displacement);
  j["nodegraph_json"] = s.nodegraph_json;
  return j;
}

json material_diag(const MaterialDiagnostic& d) {
  json j;
  j["kind"] = static_cast<int>(d.kind);
  j["material_path"] = d.material_path;
  j["node_path"] = d.node_path;
  j["shader_id"] = d.shader_id;
  j["message"] = d.message;
  return j;
}

json retained_param(const RetainedMaterialParam& p) {
  json j;
  j["shader"] = p.shader;
  j["name"] = p.name;
  j["value"] = shader_param(p.value);
  return j;
}

json material(const RenderMaterial& m) {
  json j;
  j["name"] = m.name;
  j["prim_path"] = m.prim_path;
  j["shader_type"] = static_cast<int>(m.shader_type);
  j["default_fallback"] = m.default_fallback;
  j["diagnostics"] = json::array();
  for (const auto& d : m.diagnostics) j["diagnostics"].push_back(material_diag(d));
  j["retained_params"] = json::array();
  for (const auto& p : m.retained_params) j["retained_params"].push_back(retained_param(p));
  j["preview_surface"] = m.preview_surface ? preview_surface(*m.preview_surface) : json(nullptr);
  j["openpbr"] = m.openpbr ? openpbr(*m.openpbr) : json(nullptr);
  j["preview_surface_nodegraph_json"] = m.preview_surface_nodegraph_json;
  j["double_sided"] = m.double_sided;
  j["alpha_mode"] = static_cast<int>(m.alpha_mode);
  j["alpha_cutoff"] = jf(m.alpha_cutoff);
  j["has_displacement"] = m.has_displacement;
  j["displacement_shader_path"] = m.displacement_shader_path;
  j["has_volume"] = m.has_volume;
  j["volume_shader_path"] = m.volume_shader_path;
  j["volume_nodegraph_json"] = m.volume_nodegraph_json;
  json mx;
  mx["authored"] = m.mtlx_config.authored;
  mx["version"] = m.mtlx_config.version;
  mx["name_space"] = m.mtlx_config.name_space;
  mx["colorspace"] = m.mtlx_config.colorspace;
  mx["source_uri"] = m.mtlx_config.source_uri;
  j["mtlx_config"] = mx;
  return j;
}

json render_texture(const RenderTexture& t) {
  json j;
  j["name"] = t.name;
  j["prim_path"] = t.prim_path;
  j["asset_path"] = t.asset_path;
  j["ktx2_hint"] = t.ktx2_hint;
  j["offset"] = jf2(t.offset);
  j["scale"] = jf2(t.scale);
  j["rotation"] = jf(t.rotation);
  j["has_transform2d"] = t.has_transform2d;
  j["tx_rotation"] = jf(t.tx_rotation);
  j["tx_scale"] = jf2(t.tx_scale);
  j["tx_translation"] = jf2(t.tx_translation);
  j["is_udim"] = t.is_udim;
  j["udim_texture_id"] = t.udim_texture_id;
  j["udim_uv_scale"] = jf2(t.udim_uv_scale);
  j["udim_uv_offset"] = jf2(t.udim_uv_offset);
  j["uv_primvar"] = t.uv_primvar;
  j["wrap_s"] = static_cast<int>(t.wrap_s);
  j["wrap_t"] = static_cast<int>(t.wrap_t);
  j["bias"] = jf4(t.bias);
  j["scale_value"] = jf4(t.scale_value);
  j["image_id"] = t.image_id;
  j["source_color_space"] = t.source_color_space;
  j["target_color_space"] = t.target_color_space;
  j["color_transform_valid"] = t.color_transform_valid;
  j["color_transform_bypass"] = t.color_transform_bypass;
  j["source_color_is_data"] = t.source_color_is_data;
  j["source_gamma"] = jf(t.source_gamma);
  j["source_linear_bias"] = jf(t.source_linear_bias);
  j["source_to_display_linear"] = jfloat9(t.source_to_display_linear);
  j["output_channel"] = static_cast<int>(t.output_channel);
  return j;
}

json udim_tile(const RenderUDIMTexture::Tile& t) {
  json j;
  j["udim"] = t.udim;
  j["image_id"] = t.image_id;
  return j;
}

json udim_texture(const RenderUDIMTexture& t) {
  json j;
  j["prim_name"] = t.prim_name;
  j["abs_path"] = t.abs_path;
  j["display_name"] = t.display_name;
  j["asset_identifier"] = t.asset_identifier;
  j["tiles"] = json::array();
  for (const auto& x : t.tiles) j["tiles"].push_back(udim_tile(x));
  return j;
}

json texture_image(const TextureImage& im) {
  json j;
  j["name"] = im.name;
  j["resolved_path"] = im.resolved_path;
  j["asset_identifier"] = im.asset_identifier;
  j["width"] = im.width;
  j["height"] = im.height;
  j["channels"] = im.channels;
  j["mip_levels"] = im.mip_levels;
  j["component_type"] = static_cast<int>(im.component_type);
  j["color_space"] = static_cast<int>(im.color_space);
  j["data"] = jchunked_uint(im.data);
  j["is_loaded"] = im.is_loaded();
  j["memory_usage"] = im.memory_usage();
  return j;
}

// ---- mesh ----
json vertex_attribute(const VertexAttribute& a) {
  json j;
  j["name"] = a.name;
  j["format"] = static_cast<int>(a.format);
  j["interpolation"] = static_cast<int>(a.interpolation);
  j["float_data"] = jchunked_float(a.float_data);
  j["int_data"] = jchunked_int(a.int_data);
  j["uint_data"] = jchunked_uint(a.uint_data);
  j["indices"] = jchunked_uint(a.indices);
  j["has_indices"] = a.has_indices();
  j["element_count"] = a.element_count();
  j["memory_usage"] = a.memory_usage();
  return j;
}

json material_subset(const RenderMesh::MaterialSubset& s) {
  json j;
  j["face_start"] = s.face_start;
  j["face_count"] = s.face_count;
  j["material_id"] = s.material_id;
  j["name"] = s.name;
  return j;
}

json skin_binding(const RenderMesh::SkinBinding& s) {
  json j;
  j["joint_indices"] = jchunked_uint(s.joint_indices);
  j["joint_weights"] = jchunked_float(s.joint_weights);
  j["influences_per_vertex"] = s.influences_per_vertex;
  j["skeleton_id"] = s.skeleton_id;
  j["skeleton_path"] = s.skeleton_path;
  j["geom_bind_transform"] = jm4(s.geom_bind_transform);
  j["mesh_joint_order"] = jstr_vec(s.mesh_joint_order);
  return j;
}

json blend_shape(const RenderMesh::BlendShape& b) {
  json j;
  j["name"] = b.name;
  j["point_offsets"] = jchunked_float(b.point_offsets);
  j["normal_offsets"] = jchunked_float(b.normal_offsets);
  j["point_indices"] = ju32_vec(b.point_indices);
  j["weight"] = jf(b.weight);
  j["inbetweens"] = json::array();
  for (const auto& inb : b.inbetweens) {
    json x;
    x["name"] = inb.name;
    x["point_offsets"] = jchunked_float(inb.point_offsets);
    x["weight"] = jf(inb.weight);
    j["inbetweens"].push_back(x);
  }
  return j;
}

json render_mesh(const RenderMesh& m) {
  json j;
  j["name"] = m.name;
  j["prim_path"] = m.prim_path;
  j["is_proxy"] = m.is_proxy;
  j["face_vertex_counts"] = jchunked_uint(m.face_vertex_counts);
  j["face_vertex_indices"] = jchunked_uint(m.face_vertex_indices);
  j["subdivision_face_source"] = ju32_vec(m.subdivision_face_source);
  j["points"] = jchunked_float(m.points);
  j["normals"] = jchunked_float(m.normals);
  j["tangents"] = jchunked_float(m.tangents);
  j["texcoords_0"] = jchunked_float(m.texcoords_0);
  j["texcoords_1"] = jchunked_float(m.texcoords_1);
  j["colors"] = jchunked_float(m.colors);
  j["opacities"] = jchunked_float(m.opacities);
  j["texcoords_0_name"] = m.texcoords_0_name;
  j["texcoords_1_name"] = m.texcoords_1_name;
  j["normals_interp"] = static_cast<int>(m.normals_interp);
  j["tangents_interp"] = static_cast<int>(m.tangents_interp);
  j["tangents_triangulated"] = m.tangents_triangulated;
  j["texcoords_0_interp"] = static_cast<int>(m.texcoords_0_interp);
  j["texcoords_1_interp"] = static_cast<int>(m.texcoords_1_interp);
  j["colors_interp"] = static_cast<int>(m.colors_interp);
  j["opacities_interp"] = static_cast<int>(m.opacities_interp);
  j["primvars"] = json::array();
  for (const auto& p : m.primvars) j["primvars"].push_back(vertex_attribute(p));
  j["material_id"] = m.material_id;
  j["material_subsets"] = json::array();
  for (const auto& s : m.material_subsets) j["material_subsets"].push_back(material_subset(s));
  j["face_triangle_offsets"] = ju32_vec(m.face_triangle_offsets);
  j["sanitize_dropped_faces"] = m.sanitize_dropped_faces;
  j["sanitize_face_remap"] = ji32_vec(m.sanitize_face_remap);
  j["skin"] = m.skin ? skin_binding(*m.skin) : json(nullptr);
  j["blend_shapes"] = json::array();
  for (const auto& b : m.blend_shapes) j["blend_shapes"].push_back(blend_shape(b));
  j["hole_faces"] = ju32_vec(m.hole_faces);
  j["left_handed"] = m.left_handed;
  j["double_sided"] = m.double_sided;
  j["triangulated_indices"] = jchunked_uint(m.triangulated_indices);
  j["triangulated_face_vertex_indices"] = jchunked_uint(m.triangulated_face_vertex_indices);
  j["is_triangulated"] = m.is_triangulated;
  j["bbox_min"] = jf3(m.bbox_min);
  j["bbox_max"] = jf3(m.bbox_max);
  j["has_bbox"] = m.has_bbox;
  j["point_count"] = m.point_count();
  j["face_count"] = m.face_count();
  j["has_normals"] = m.has_normals();
  j["has_tangents"] = m.has_tangents();
  j["has_texcoords"] = m.has_texcoords();
  j["has_colors"] = m.has_colors();
  j["has_opacities"] = m.has_opacities();
  j["has_skin"] = m.has_skin();
  j["has_blend_shapes"] = m.has_blend_shapes();
  j["has_alloc_failure"] = m.has_alloc_failure();
  j["memory_usage"] = m.memory_usage();
  return j;
}

// ---- nodes ----
json scene_node(const SceneNode& n) {
  json j;
  j["name"] = n.name;
  j["prim_path"] = n.prim_path;
  j["prototype_path"] = n.prototype_path;
  j["type"] = static_cast<int>(n.type);
  j["has_reset_xform"] = n.has_reset_xform;
  j["is_instance"] = n.is_instance;
  j["local_transform"] = jm4(n.local_transform);
  j["world_transform"] = jm4(n.world_transform);
  j["data_id"] = n.data_id;
  j["parent_id"] = n.parent_id;
  j["children"] = ji32_vec(n.children);
  j["visible"] = n.visible;
  return j;
}

json keyframe(const Keyframe& k) {
  json j;
  j["time"] = jd(k.time);
  j["value"] = jf4(k.value);
  return j;
}

json animation_channel(const AnimationChannel& c) {
  json j;
  j["target_path"] = static_cast<int>(c.target_path);
  j["target_node"] = c.target_node;
  j["target_skeleton"] = c.target_skeleton;
  j["target_prim_path"] = c.target_prim_path;
  j["property_name"] = c.property_name;
  j["target_skeleton_path"] = c.target_skeleton_path;
  j["joint_order"] = jstr_vec(c.joint_order);
  j["blend_shape_order"] = jstr_vec(c.blend_shape_order);
  j["joint_remap"] = ji32_vec(c.joint_remap);
  j["keyframes"] = json::array();
  for (const auto& k : c.keyframes) j["keyframes"].push_back(keyframe(k));
  j["array_values"] = jf_vec(c.array_values);
  j["element_count"] = c.element_count;
  j["value_stride"] = c.value_stride;
  j["is_skeletal"] = c.is_skeletal;
  j["interpolation"] = static_cast<int>(c.interpolation);
  return j;
}

json animation_clip(const AnimationClip& a) {
  json j;
  j["name"] = a.name;
  j["prim_path"] = a.prim_path;
  j["start_time"] = jd(a.start_time);
  j["end_time"] = jd(a.end_time);
  j["channels"] = json::array();
  for (const auto& c : a.channels) j["channels"].push_back(animation_channel(c));
  j["clip_asset_paths"] = jstr_vec(a.clip_asset_paths);
  j["value_clip_baked"] = a.value_clip_baked;
  return j;
}

json skeleton_joint(const SkeletonJoint& s) {
  json j;
  j["name"] = s.name;
  j["path"] = s.path;
  j["parent_id"] = s.parent_id;
  j["bind_transform"] = jm4d(s.bind_transform);
  j["rest_transform"] = jm4d(s.rest_transform);
  j["children"] = ji32_vec(s.children);
  return j;
}

json skeleton(const Skeleton& s) {
  json j;
  j["name"] = s.name;
  j["display_name"] = s.display_name;
  j["prim_path"] = s.prim_path;
  j["joints"] = json::array();
  for (const auto& x : s.joints) j["joints"].push_back(skeleton_joint(x));
  j["root_joint"] = s.root_joint;
  j["animation_id"] = s.animation_id;
  j["animation_source_path"] = s.animation_source_path;
  return j;
}

// ---- points/curves ----
json render_points(const RenderPoints& p) {
  json j;
  j["name"] = p.name;
  j["prim_path"] = p.prim_path;
  j["points"] = jchunked_float(p.points);
  j["normals"] = jchunked_float(p.normals);
  j["widths"] = jchunked_float(p.widths);
  j["colors"] = jchunked_float(p.colors);
  j["colors_interp"] = static_cast<int>(p.colors_interp);
  j["opacities"] = jchunked_float(p.opacities);
  j["opacities_interp"] = static_cast<int>(p.opacities_interp);
  j["material_id"] = p.material_id;
  j["bbox_min"] = jf3(p.bbox_min);
  j["bbox_max"] = jf3(p.bbox_max);
  j["has_bbox"] = p.has_bbox;
  j["point_count"] = p.point_count();
  j["has_widths"] = p.has_widths();
  j["has_colors"] = p.has_colors();
  j["has_opacities"] = p.has_opacities();
  j["has_alloc_failure"] = p.has_alloc_failure();
  j["memory_usage"] = p.memory_usage();
  return j;
}

json render_curves(const RenderCurves& c) {
  json j;
  j["name"] = c.name;
  j["prim_path"] = c.prim_path;
  j["curve_vertex_counts"] = ju32_vec(c.curve_vertex_counts);
  j["points"] = jchunked_float(c.points);
  j["widths"] = jchunked_float(c.widths);
  j["widths_interp"] = static_cast<int>(c.widths_interp);
  j["colors"] = jchunked_float(c.colors);
  j["colors_interp"] = static_cast<int>(c.colors_interp);
  j["opacities"] = jchunked_float(c.opacities);
  j["opacities_interp"] = static_cast<int>(c.opacities_interp);
  j["type"] = static_cast<int>(c.type);
  j["basis"] = static_cast<int>(c.basis);
  j["wrap"] = static_cast<int>(c.wrap);
  j["is_nurbs"] = c.is_nurbs;
  j["is_hermite"] = c.is_hermite;
  j["tessellated_vertex_counts"] = ju32_vec(c.tessellated_vertex_counts);
  j["tessellated_points"] = jchunked_float(c.tessellated_points);
  j["tessellated_normals"] = jchunked_float(c.tessellated_normals);
  j["tessellated_widths"] = jchunked_float(c.tessellated_widths);
  j["tessellated_colors"] = jchunked_float(c.tessellated_colors);
  j["tessellated_opacities"] = jchunked_float(c.tessellated_opacities);
  j["material_id"] = c.material_id;
  j["bbox_min"] = jf3(c.bbox_min);
  j["bbox_max"] = jf3(c.bbox_max);
  j["has_bbox"] = c.has_bbox;
  j["curve_count"] = c.curve_count();
  j["control_point_count"] = c.control_point_count();
  j["tessellated_point_count"] = c.tessellated_point_count();
  j["has_widths"] = c.has_widths();
  j["has_colors"] = c.has_colors();
  j["has_opacities"] = c.has_opacities();
  j["has_alloc_failure"] = c.has_alloc_failure();
  j["memory_usage"] = c.memory_usage();
  return j;
}

json compact_instance(const RenderPointInstancer::CompactInstance& c) {
  json j;
  j["position"] = json::array({jf(c.position[0]), jf(c.position[1]), jf(c.position[2])});
  j["packed_orientation"] = c.packed_orientation;
  j["scale"] = json::array({c.scale[0], c.scale[1], c.scale[2]});
  j["flags"] = c.flags;
  j["prototype_index"] = c.prototype_index;
  j["source_index"] = c.source_index;
  return j;
}

json render_point_instancer(const RenderPointInstancer& p) {
  json j;
  j["name"] = p.name;
  j["prim_path"] = p.prim_path;
  j["prototype_paths"] = jstr_vec(p.prototype_paths);
  j["prototype_node_ids"] = ji32_vec(p.prototype_node_ids);
  j["prototype_mesh_offsets"] = ju32_vec(p.prototype_mesh_offsets);
  j["prototype_mesh_ids"] = ji32_vec(p.prototype_mesh_ids);
  j["prototype_mesh_transforms"] = json::array();
  for (const auto& m : p.prototype_mesh_transforms) j["prototype_mesh_transforms"].push_back(jm4(m));
  j["proto_indices"] = ji32_vec(p.proto_indices);
  j["positions"] = jf_vec(p.positions);
  j["orientations"] = jf_vec(p.orientations);
  j["scales"] = jf_vec(p.scales);
  j["velocities"] = jf_vec(p.velocities);
  j["angular_velocities"] = jf_vec(p.angular_velocities);
  j["ids"] = ji64_vec(p.ids);
  j["invisible_ids"] = ji64_vec(p.invisible_ids);
  j["inactive_ids"] = ji64_vec(p.inactive_ids);
  j["transforms"] = json::array();
  for (const auto& m : p.transforms) j["transforms"].push_back(jm4(m));
  j["instance_visible"] = ju8_vec(p.instance_visible);
  j["compact_instances"] = json::array();
  for (const auto& c : p.compact_instances) j["compact_instances"].push_back(compact_instance(c));
  j["draw_start"] = p.draw_start;
  j["draw_count"] = p.draw_count;
  j["valid"] = p.valid;
  j["validation_error"] = p.validation_error;
  j["instance_count"] = p.instance_count();
  j["visible_instance_count"] = p.visible_instance_count();
  j["has_orientations"] = p.has_orientations();
  j["has_scales"] = p.has_scales();
  j["has_velocities"] = p.has_velocities();
  j["has_angular_velocities"] = p.has_angular_velocities();
  j["has_ids"] = p.has_ids();
  j["prototype_count"] = p.prototype_count();
  j["memory_usage"] = p.memory_usage();
  return j;
}

json point_instance_draw(const RenderPointInstanceDraw& d) {
  json j;
  j["point_instancer_id"] = d.point_instancer_id;
  j["instance_index"] = d.instance_index;
  j["prototype_index"] = d.prototype_index;
  j["mesh_id"] = d.mesh_id;
  j["material_id"] = d.material_id;
  j["expanded_mesh_id"] = d.expanded_mesh_id;
  j["transform"] = jm4(d.transform);
  return j;
}

// ---- lights ----
json light_filter(const LightFilter& f) {
  json j;
  j["prim_path"] = f.prim_path;
  j["kind"] = f.kind;
  j["intensity"] = jf(f.intensity);
  j["color"] = json::array({jf(f.color[0]), jf(f.color[1]), jf(f.color[2])});
  return j;
}

json render_light(const RenderLight& l) {
  json j;
  j["name"] = l.name;
  j["prim_path"] = l.prim_path;
  j["type"] = static_cast<int>(l.type);
  j["color"] = jf3(l.color);
  j["intensity"] = jf(l.intensity);
  j["exposure"] = jf(l.exposure);
  j["normalize"] = l.normalize;
  j["enable_color_temperature"] = l.enable_color_temperature;
  j["color_temperature"] = jf(l.color_temperature);
  j["diffuse"] = jf(l.diffuse);
  j["specular"] = jf(l.specular);
  j["shaping_cone_angle"] = jf(l.shaping_cone_angle);
  j["shaping_focus"] = jf(l.shaping_focus);
  j["shaping_focus_tint"] = jf3(l.shaping_focus_tint);
  j["shaping_cone_softness"] = jf(l.shaping_cone_softness);
  j["shaping_ies_file"] = l.shaping_ies_file;
  j["texture_file"] = l.texture_file;
  j["shaping_ies_angle_scale"] = jf(l.shaping_ies_angle_scale);
  j["shaping_ies_normalize"] = l.shaping_ies_normalize;
  j["light_link_targets"] = jstr_vec(l.light_link_targets);
  j["shadow_link_targets"] = jstr_vec(l.shadow_link_targets);
  j["filter_targets"] = jstr_vec(l.filter_targets);
  j["filters"] = json::array();
  for (const auto& f : l.filters) j["filters"].push_back(light_filter(f));
  j["light_links_all"] = l.light_links_all;
  j["light_link_mesh_indices"] = ji32_vec(l.light_link_mesh_indices);
  j["shadow_links_all"] = l.shadow_links_all;
  j["shadow_link_mesh_indices"] = ji32_vec(l.shadow_link_mesh_indices);
  j["transform"] = jm4(l.transform);
  j["spot_source_radius"] = jf(l.spot_source_radius);
  j["guide_radius"] = jf(l.guide_radius);
  json params = json::object();
  switch (l.type) {
    case LightType::Point:
    case LightType::Sphere:
    case LightType::Geometry:
      params["radius"] = jf(l.params.sphere.radius); break;
    case LightType::Directional:
      params["angle"] = jf(l.params.distant.angle); break;
    case LightType::Spot:
      params["angle"] = jf(l.params.spot.angle); break;
    case LightType::Rect:
      params["width"] = jf(l.params.rect.width); params["height"] = jf(l.params.rect.height); break;
    case LightType::Disk:
      params["radius"] = jf(l.params.disk.radius); break;
    case LightType::Dome:
      params["texture_id"] = l.params.dome.texture_id;
      params["texture_format"] = static_cast<int>(l.params.dome.texture_format); break;
    case LightType::Cylinder:
      params["radius"] = jf(l.params.cylinder.radius); params["length"] = jf(l.params.cylinder.length); break;
  }
  j["params"] = params;
  j["enable_shadow"] = l.enable_shadow;
  j["shadow_color"] = jf3(l.shadow_color);
  j["shadow_distance"] = jf(l.shadow_distance);
  j["shadow_falloff"] = jf(l.shadow_falloff);
  j["shadow_falloff_gamma"] = jf(l.shadow_falloff_gamma);
  return j;
}

json render_back_plate(const RenderBackPlate& b) {
  json j;
  j["instance_name"] = b.instance_name;
  j["image"] = b.image;
  j["alpha_image"] = b.alpha_image;
  j["depth_image"] = b.depth_image;
  j["depth_min_offset"] = jf(b.depth_min_offset);
  j["depth_normalizing_factor"] = jf(b.depth_normalizing_factor);
  j["depth_camera_space_offset"] = jf(b.depth_camera_space_offset);
  j["scale_tweak"] = jf2(b.scale_tweak);
  j["rotate_xyz_tweak"] = jf3(b.rotate_xyz_tweak);
  j["translate_tweak"] = jf3(b.translate_tweak);
  j["luma_gain"] = jf3(b.luma_gain);
  j["luma_lift"] = jf3(b.luma_lift);
  j["luma_gamma"] = jf3(b.luma_gamma);
  j["plate_visibility"] = b.plate_visibility;
  return j;
}

json render_camera(const RenderCamera& c) {
  json j;
  j["name"] = c.name;
  j["prim_path"] = c.prim_path;
  j["type"] = static_cast<int>(c.type);
  j["transform"] = jm4(c.transform);
  j["focal_length"] = jf(c.focal_length);
  j["horizontal_aperture"] = jf(c.horizontal_aperture);
  j["vertical_aperture"] = jf(c.vertical_aperture);
  j["horizontal_aperture_offset"] = jf(c.horizontal_aperture_offset);
  j["vertical_aperture_offset"] = jf(c.vertical_aperture_offset);
  j["ortho_width"] = jf(c.ortho_width);
  j["near_clip"] = jf(c.near_clip);
  j["far_clip"] = jf(c.far_clip);
  j["focus_distance"] = jf(c.focus_distance);
  j["fstop"] = jf(c.fstop);
  j["exposure"] = jf(c.exposure);
  j["stereo_role"] = static_cast<int>(c.stereo_role);
  j["clipping_planes"] = json::array();
  for (const auto& p : c.clipping_planes) j["clipping_planes"].push_back(jf4(p));
  j["back_plates"] = json::array();
  for (const auto& b : c.back_plates) j["back_plates"].push_back(render_back_plate(b));
  j["shutter_open"] = jd(c.shutter_open);
  j["shutter_close"] = jd(c.shutter_close);
  j["fov_y"] = jf(c.fov_y());
  j["fov_x"] = jf(c.fov_x());
  j["aspect_ratio"] = jf(c.aspect_ratio());
  return j;
}

// ---- volumes / particles ----
json vdb_grid_info(const lightusd::usdVol::VDBGridInfo& g) {
  json j;
  j["name"] = g.name;
  j["value_type"] = g.value_type;
  j["grid_class"] = g.grid_class;
  j["components"] = g.components;
  j["source_index"] = g.source_index;
  j["name_index"] = g.name_index;
  j["saved_as_half"] = g.saved_as_half;
  j["point_grid"] = g.point_grid;
  j["has_transform"] = g.has_transform;
  // raw 4x4
  json a = json::array();
  for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) a.push_back(jd(g.index_to_world[r][c]));
  j["index_to_world"] = a;
  j["has_bounds"] = g.has_bounds;
  j["index_min"] = jint3(g.index_min);
  j["index_max"] = jint3(g.index_max);
  j["world_min"] = jdouble3(g.world_min);
  j["world_max"] = jdouble3(g.world_max);
  j["active_voxels"] = g.active_voxels;
  return j;
}

json field_request(const vol::FieldRequest& r) {
  json j;
  j["binding"] = r.binding;
  j["field_prim"] = r.field_prim;
  j["prim_type"] = r.prim_type;
  j["file_path"] = r.file_path;
  j["field_name"] = r.field_name;
  j["field_name_defaulted"] = r.field_name_defaulted;
  j["field_index"] = r.field_index;
  j["field_data_type"] = r.field_data_type;
  j["field_class"] = r.field_class;
  j["vector_role_hint"] = r.vector_role_hint;
  j["field_to_world"] = jm4raw2d(r.field_to_world);
  return j;
}

json resolved_field(const vol::ResolvedField& f) {
  json j;
  j["request"] = field_request(f.request);
  j["grid"] = vdb_grid_info(f.grid);
  j["grid_class"] = f.grid_class;
  j["level_set"] = f.level_set;
  j["value_type"] = f.value_type;
  j["components"] = f.components;
  j["index_to_world"] = jm4raw2d(f.index_to_world);
  j["has_bounds"] = f.has_bounds;
  j["world_min"] = jdouble3(f.world_min);
  j["world_max"] = jdouble3(f.world_max);
  j["warnings"] = jstr_vec(f.warnings);
  return j;
}

json render_volume(const RenderVolume& v) {
  json j;
  j["prim_path"] = v.prim_path;
  j["world_matrix"] = jm4raw2d(v.world_matrix);
  j["has_extent"] = v.has_extent;
  j["extent_is_world"] = v.extent_is_world;
  j["extent_min"] = jdouble3(v.extent_min);
  j["extent_max"] = jdouble3(v.extent_max);
  j["fields"] = json::array();
  for (const auto& f : v.fields) {
    json x;
    x["binding"] = f.binding;
    x["field"] = resolved_field(f.field);
    x["resolution_error"] = f.resolution_error;
    j["fields"].push_back(x);
  }
  j["material_path"] = v.material_path;
  j["material_id"] = v.material_id;
  json mx = json(nullptr);
  if (v.materialx_binding) {
    mx = json::object();
    mx["material_name"] = v.materialx_binding->material_name;
    mx["anchor_path"] = v.materialx_binding->anchor_path;
    mx["resolved_xml"] = v.materialx_binding->resolved_xml ? *v.materialx_binding->resolved_xml : std::string();
  }
  j["materialx_binding"] = mx;
  j["density_scale"] = jf(v.density_scale);
  j["albedo"] = json::array({jf(v.albedo[0]), jf(v.albedo[1]), jf(v.albedo[2])});
  j["emission"] = json::array({jf(v.emission[0]), jf(v.emission[1]), jf(v.emission[2])});
  j["emission_intensity"] = jf(v.emission_intensity);
  j["warnings"] = jstr_vec(v.warnings);
  return j;
}

json render_particle_field(const RenderParticleField& p) {
  json j;
  j["prim_path"] = p.prim_path;
  j["type_name"] = p.type_name;
  j["world_matrix"] = jm4raw2d(p.world_matrix);
  j["count"] = p.count;
  j["positions"] = jf_vec(p.positions);
  j["orientations"] = jf_vec(p.orientations);
  j["scales"] = jf_vec(p.scales);
  j["opacities"] = jf_vec(p.opacities);
  j["sh_degree"] = p.sh_degree;
  j["sh_coefficients"] = jf_vec(p.sh_coefficients);
  j["kernel"] = p.kernel;
  j["projection_mode_hint"] = p.projection_mode_hint;
  j["sorting_mode_hint"] = p.sorting_mode_hint;
  j["warnings"] = jstr_vec(p.warnings);
  return j;
}

// ---- physics ----
json physics_property(const PhysicsProperty& p) {
  json j; j["name"] = p.name; j["value"] = p.value; return j;
}

template <typename T, typename F>
json jvec(const std::vector<T>& v, F f) { json a = json::array(); for (const auto& x : v) a.push_back(f(x)); return a; }

json physics(const PhysicsAnnotations& p) {
  json j;
  j["scenes"] = jvec(p.scenes, [](const PhysicsSceneAnnotation& a) {
    json x; x["prim_path"]=a.prim_path; x["gravity_direction"]=jf3(a.gravity_direction); x["gravity_magnitude"]=jf(a.gravity_magnitude); x["extension_properties"]=jvec(a.extension_properties, physics_property); return x; });
  j["rigid_bodies"] = jvec(p.rigid_bodies, [](const PhysicsRigidBodyAnnotation& a) {
    json x; x["prim_path"]=a.prim_path; x["rigid_body_enabled"]=a.rigid_body_enabled; x["kinematic_enabled"]=a.kinematic_enabled; x["simulation_owner"]=a.simulation_owner;
    x["velocity"]=jf3(a.velocity); x["angular_velocity"]=jf3(a.angular_velocity); x["starts_asleep"]=a.starts_asleep; x["has_mass"]=a.has_mass; x["mass"]=jf(a.mass); x["density"]=jf(a.density);
    x["center_of_mass"]=jf3(a.center_of_mass); x["diagonal_inertia"]=jf3(a.diagonal_inertia); x["principal_axes"]=jf4(a.principal_axes); x["extension_properties"]=jvec(a.extension_properties, physics_property); return x; });
  j["colliders"] = jvec(p.colliders, [](const PhysicsColliderAnnotation& a) {
    json x; x["prim_path"]=a.prim_path; x["collision_enabled"]=a.collision_enabled; x["simulation_owner"]=a.simulation_owner; x["has_mesh_collision"]=a.has_mesh_collision; x["approximation"]=a.approximation; x["extension_properties"]=jvec(a.extension_properties, physics_property); return x; });
  j["joints"] = jvec(p.joints, [](const PhysicsJointAnnotation& a) {
    json x; x["prim_path"]=a.prim_path; x["type_name"]=a.type_name; x["body0"]=a.body0; x["body1"]=a.body1; x["has_body0"]=a.has_body0; x["has_body1"]=a.has_body1; x["local_pos0"]=jf3(a.local_pos0); x["local_pos1"]=jf3(a.local_pos1); x["local_rot0"]=jf4(a.local_rot0); x["local_rot1"]=jf4(a.local_rot1); x["axis"]=jf3(a.axis); x["lower_limit"]=jf(a.lower_limit); x["upper_limit"]=jf(a.upper_limit); x["cone_angle0_limit"]=jf(a.cone_angle0_limit); x["cone_angle1_limit"]=jf(a.cone_angle1_limit); x["min_distance"]=jf(a.min_distance); x["max_distance"]=jf(a.max_distance); x["collision_enabled"]=a.collision_enabled; x["extension_properties"]=jvec(a.extension_properties, physics_property); return x; });
  j["materials"] = jvec(p.materials, [](const PhysicsMaterialAnnotation& a) {
    json x; x["prim_path"]=a.prim_path; x["static_friction"]=jf(a.static_friction); x["dynamic_friction"]=jf(a.dynamic_friction); x["restitution"]=jf(a.restitution); x["density"]=jf(a.density); x["extension_properties"]=jvec(a.extension_properties, physics_property); return x; });
  j["filtered_pairs"] = jvec(p.filtered_pairs, [](const PhysicsFilteredPairsAnnotation& a) {
    json x; x["prim_path"]=a.prim_path; x["filtered_pair_paths"]=jstr_vec(a.filtered_pair_paths); return x; });
  j["articulation_roots"] = jstr_vec(p.articulation_roots);
  return j;
}

json conversion_diagnostic(const ConversionDiagnostic& d) {
  json j; j["disposition"]=static_cast<int>(d.disposition); j["prim_path"]=d.prim_path; j["message"]=d.message; return j;
}

json unsupported_renderable(const UnsupportedRenderable& u) {
  json j; j["prim_path"]=u.prim_path; j["type_name"]=u.type_name; j["reason"]=u.reason; return j;
}

json render_scene_stats(const RenderScene::Stats& s) {
  json j;
  j["node_count"]=s.node_count; j["mesh_count"]=s.mesh_count; j["points_count"]=s.points_count; j["point_cloud_point_count"]=s.point_cloud_point_count;
  j["curves_count"]=s.curves_count; j["curve_count"]=s.curve_count; j["curve_tessellated_point_count"]=s.curve_tessellated_point_count;
  j["point_instancer_count"]=s.point_instancer_count; j["point_instance_count"]=s.point_instance_count; j["visible_point_instance_count"]=s.visible_point_instance_count; j["point_instance_draw_count"]=s.point_instance_draw_count;
  j["material_count"]=s.material_count; j["texture_count"]=s.texture_count; j["image_count"]=s.image_count; j["light_count"]=s.light_count; j["camera_count"]=s.camera_count; j["animation_count"]=s.animation_count; j["skeleton_count"]=s.skeleton_count;
  j["total_vertices"]=s.total_vertices; j["total_triangles"]=s.total_triangles; j["memory_bytes"]=s.memory_bytes; return j;
}

json string_index_map(const std::unordered_map<std::string, int32_t>& m) {
  // nlohmann orders std::string keys; copy to map first for stability.
  std::vector<std::pair<std::string,int32_t>> entries(m.begin(), m.end());
  std::sort(entries.begin(), entries.end(), [](const auto&a, const auto&b){ return a.first < b.first; });
  json j = json::object();
  for (const auto& e : entries) j[e.first] = e.second;
  return j;
}

} // namespace

std::string DumpRenderScene(const RenderScene& scene) {
  json j;
  j["schema_version"] = kRenderSceneDumpSchemaVersion;
  j["kind"] = "lightusd::tydra::RenderScene";
  // canonical float policy
  j["float_policy"] = {{"nan","nan"},{"inf","inf"},{"-inf","-inf"},{"signed_zero","-0"},{"float_precision","max_digits10"},{"double_precision","max_digits10"},{"emitted_as","string"}};

  // scene metadata
  j["name"] = scene.name;
  j["default_prim"] = scene.default_prim;
  j["meters_per_unit"] = jf(scene.meters_per_unit);
  j["up_axis"] = static_cast<int>(scene.up_axis);
  j["render_settings_path"] = scene.render_settings_path;
  j["working_color_space"] = scene.working_color_space;
  j["working_to_display_linear"] = jfloat9(scene.working_to_display_linear);
  j["start_time"] = jd(scene.start_time);
  j["end_time"] = jd(scene.end_time);
  j["frames_per_second"] = jd(scene.frames_per_second);

  // scene data
  j["nodes"] = jvec(scene.nodes, scene_node);
  j["meshes"] = jvec(scene.meshes, render_mesh);
  j["points"] = jvec(scene.points, render_points);
  j["curves"] = jvec(scene.curves, render_curves);
  j["point_instancers"] = jvec(scene.point_instancers, render_point_instancer);
  j["point_instance_draws"] = jvec(scene.point_instance_draws, point_instance_draw);
  j["materials"] = jvec(scene.materials, material);
  j["textures"] = jvec(scene.textures, render_texture);
  j["udim_textures"] = jvec(scene.udim_textures, udim_texture);
  j["images"] = jvec(scene.images, texture_image);
  j["lights"] = jvec(scene.lights, render_light);
  j["cameras"] = jvec(scene.cameras, render_camera);
  j["animations"] = jvec(scene.animations, animation_clip);
  j["skeletons"] = jvec(scene.skeletons, skeleton);
  j["volumes"] = jvec(scene.volumes, render_volume);
  // voxel data lives in shared `volume_cache`; not part of canonical scene dump.
  j["volume_cache"] = scene.volume_cache ? json::object({{"present", true}}) : json(nullptr);
  j["particle_fields"] = jvec(scene.particle_fields, render_particle_field);
  j["unsupported_renderables"] = jvec(scene.unsupported_renderables, unsupported_renderable);
  j["conversion_diagnostics"] = jvec(scene.conversion_diagnostics, conversion_diagnostic);
  j["physics"] = physics(scene.physics);
  j["root_nodes"] = ji32_vec(scene.root_nodes);

  j["node_by_path"] = string_index_map(scene.node_by_path);
  j["mesh_by_path"] = string_index_map(scene.mesh_by_path);
  j["points_by_path"] = string_index_map(scene.points_by_path);
  j["curves_by_path"] = string_index_map(scene.curves_by_path);
  j["point_instancer_by_path"] = string_index_map(scene.point_instancer_by_path);
  j["material_by_path"] = string_index_map(scene.material_by_path);
  j["volume_by_path"] = string_index_map(scene.volume_by_path);

  j["memory_usage"] = scene.memory_usage();
  j["stats"] = render_scene_stats(scene.get_stats());

  return j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
}

}} // namespace lightusd::tydra
