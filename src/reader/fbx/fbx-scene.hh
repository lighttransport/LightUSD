// SPDX-License-Identifier: Apache-2.0
#pragma once
// usdFBX scene model over a parsed Document: objects and connections,
// property templates, GlobalSettings (axes, units, frame rate), Model
// transforms (FBX pivot/offset/pre-post rotation chain, rotation order,
// inherit type), mesh geometry with layer elements, skin clusters, blend
// shapes, materials/textures and animation curves.
//
// Matrices use the USD convention (row vectors, translation in the last
// row; skel::Mat). World matrices are in the target space: right-handed
// Y-up, meters.
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "fbx-parse.hh"
#include "reader/skel-author.hh"

namespace lightusd {
namespace fbx {

using skel::Mat;

constexpr int64_t kTicksPerSecond = 46186158000LL;

struct Object {
  int64_t id = 0;
  uint32_t node = UINT32_MAX;  // document node
  std::string_view cls;        // "Model", "Geometry", "Deformer", ...
  std::string_view sub;        // "Mesh", "LimbNode", "Skin", "Cluster", ...
  std::string name;
};

struct Connection {
  uint32_t child = 0, parent = UINT32_MAX;  // object indices; UINT32_MAX: scene root
  std::string_view prop;                    // OP connections
};

// One animated component curve. Segment k (keys k, k+1) interpolates with
// the flags of key k; cubic segments are Bezier curves with the slopes
// right[k] / left[k + 1] (value per second) and tangent weights.
struct Curve {
  std::vector<double> times;  // seconds, non-decreasing
  std::vector<float> values;
  std::vector<uint32_t> flags;
  std::vector<float> right, left, weight_right, weight_next_left;
  // Resolve slopes from KeyAttrDataFloat (4 floats per key: right slope,
  // next left slope, packed weights, velocity), recomputing automatic
  // tangents as FBX evaluators do.
  void Resolve(const std::vector<float>& data);
  double Eval(double t) const;
};

// Animated property of an object: up to three components. A stack's
// properties are listed layer by layer (bottom first); each layer's value
// overrides or adds to the result of the layers below it.
struct AnimProp {
  uint32_t object = 0;
  std::string prop;            // "Lcl Translation", "DeformPercent", ...
  int curves[3] = {-1, -1, -1};  // into Scene::curves
  double defaults[3] = {0, 0, 0};
  int layer = 0;                // index of the layer in its stack
  bool additive = false;        // BlendMode Additive (otherwise it overrides)
  bool compose_rotation = true;  // additive rotation: compose (by layer) or add angles (by channel)
  bool compose_scale = true;     // additive scale: multiply (otherwise add)
  double Value(const std::vector<Curve>& curves_, int k, double t) const;
};

struct Model {
  uint32_t object = 0;
  int parent = -1;  // model index
  std::vector<int> children;
  bool bone = false;
  int geometry = -1;               // object index of the Mesh geometry
  std::vector<uint32_t> materials;  // object indices, connection order
  // static transform properties (file space)
  double t[3] = {0, 0, 0}, r[3] = {0, 0, 0}, s[3] = {1, 1, 1};
  double roff[3] = {0, 0, 0}, rp[3] = {0, 0, 0}, soff[3] = {0, 0, 0}, sp[3] = {0, 0, 0};
  double pre[3] = {0, 0, 0}, post[3] = {0, 0, 0};
  double gt[3] = {0, 0, 0}, gr[3] = {0, 0, 0}, gs[3] = {1, 1, 1};
  int order = 0;  // FBX EOrder
  bool rotation_active = true;
  int inherit = 1;  // 0 RrSs, 1 RSrs, 2 Rrs
  bool visible = true;
  int attribute = -1;  // object index of a Camera/Light NodeAttribute
};

// A layer element mapped onto the polygon vertices of a mesh.
struct LayerData {
  std::string name;
  std::vector<double> values;   // components per value: `width`
  std::vector<int32_t> indices;  // per polygon vertex, into values / width
  int width = 0;
};

struct MeshGeom {
  std::vector<double> points;      // control points, xyz (geometry space)
  std::vector<int32_t> counts, indices;  // faces of >= 3 vertices only
  std::vector<int32_t> face_of_corner_src;  // unused (kept small)
  bool has_normals = false;
  LayerData normals;
  std::vector<LayerData> uvs;
  std::vector<LayerData> colors;  // rgba sets
  std::vector<int32_t> face_materials;  // per emitted face (-1: none)
};

struct Settings {
  double unit_meters = 0.01;
  double fps = 24.0;
  Mat axis;  // file -> target (rotation * unit scale)
  bool axes_valid = true, left_handed = false;
  std::string creator;
};

class Scene {
 public:
  const Document* doc = nullptr;
  Settings settings;
  std::vector<Object> objects;
  std::vector<Connection> connections;
  std::vector<std::vector<uint32_t>> children;  // connection indices per parent object
  std::vector<std::vector<uint32_t>> parents;   // connection indices per child object
  std::vector<uint32_t> root_children;          // connection indices to the scene root
  std::vector<Model> models;
  std::vector<int> model_of;  // object index -> model index (-1)
  std::vector<Curve> curves;
  std::vector<std::string> notes;  // unsupported/approximated features (feature\tmessage)

  bool Build(const Document& d, std::string* err);
  // FBX 6.x: objects named "Class::Name" (no ids), Properties60, mesh data
  // inside the Model, attributes (camera/light properties) on the Model,
  // Connect records by name, and animation in Takes (not read).
  bool legacy() const { return legacy_; }

  // Properties70 lookup (object first, then its class template). Returns the
  // P node or UINT32_MAX.
  uint32_t FindProp(uint32_t object, std::string_view name) const;
  double PropNumber(uint32_t object, std::string_view name, double fallback) const;
  bool PropVec3(uint32_t object, std::string_view name, double out[3]) const;
  std::string PropString(uint32_t object, std::string_view name) const;
  // First child node named `name` of the object's document node.
  uint32_t Child(uint32_t object, std::string_view name) const {
    return doc->Child(objects[object].node, name);
  }
  // Connected objects (children/parents) of a class, optionally via a property.
  std::vector<uint32_t> Sources(uint32_t object, std::string_view cls) const;
  std::vector<uint32_t> Destinations(uint32_t object, std::string_view cls) const;

  // Geometry of a Mesh object (layer elements resolved per polygon vertex).
  bool ReadMesh(uint32_t geometry, MeshGeom* out, std::string* err) const;

  // Animation stacks (object indices) and the animated properties of a stack
  // (all its layers of full weight; muted, partial-weight and solo layers are
  // skipped and reported).
  std::vector<uint32_t> Stacks() const;
  bool StackRange(uint32_t stack, double* begin, double* end) const;
  bool Animation(uint32_t stack, std::vector<AnimProp>* out, std::string* err);

  // World transforms (target space) of all models, with `anim` evaluated at
  // `time` (seconds) when non-null.
  void Evaluate(const std::vector<AnimProp>* anim, double time, std::vector<Mat>* node_world,
                std::vector<Mat>* geometry_world) const;
  // Value of an object property (component `comp`) at `time`.
  double EvalProp(const std::vector<AnimProp>& anim, uint32_t object, const char* prop,
                  double fallback, double time, int comp = 0) const;
  // Whether `object`'s property `prop` is animated in `anim`.
  static bool Animated(const std::vector<AnimProp>& anim, uint32_t object, const char* prop);

  void Note(const std::string& feature, const std::string& message) {
    notes.push_back(feature + "\t" + message);
  }

 private:
  std::unordered_map<int64_t, uint32_t> by_id_;
  bool legacy_ = false;
  uint32_t value_index_ = 4;  // first value of a P (7.x) / Property (6.x) record
  uint32_t settings_node_ = UINT32_MAX;  // GlobalSettings
  bool BuildLegacy(std::string* err);
  bool AddObject(Object o, std::string* err);
  bool AddConnection(uint32_t child, uint32_t parent, std::string_view prop, std::string* err);
  std::unordered_map<std::string, uint32_t> templates_;  // class -> Properties70 node
  bool ReadSettings(std::string* err);
  bool LayerProps(uint32_t layer, int index, bool additive, bool compose_rotation, bool compose_scale,
                  std::vector<AnimProp>* out, std::string* err);
  bool ReadModels(std::string* err);
  bool ReadLayer(uint32_t geom_node, const char* element, const char* values_name,
                 const char* index_name, int width, uint32_t element_node,
                 const std::vector<int32_t>& corner_vertex, const std::vector<int32_t>& corner_face,
                 size_t num_points, size_t num_faces, LayerData* out, std::string* err) const;
};

// Euler rotation (degrees) in FBX order `order` as a row-vector matrix.
Mat EulerMatrix(const double deg[3], int order);

}  // namespace fbx
}  // namespace lightusd
