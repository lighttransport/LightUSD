// SPDX-License-Identifier: Apache-2.0
// glTF 2.0 -> USD layer (doc/usdgltf.md). tinygltf v3 parses the JSON/GLB
// container with its arena allocator charged to the importer's memory budget;
// external buffers come through the importer's resolver hooks and images are
// retained as bytes (never decoded).
#include "gltf-reader.hh"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <set>

#include "external/meshoptimizer/meshoptimizer.h"
#include "external/tinygltf/tiny_gltf_v3.h"
#include "reader/skel-author.hh"

namespace lightusd {
namespace {
namespace ia = tydra::import_asset;
using skel::Mat;
using Json = ia::Json;

constexpr double kFps = 24.0;  // time codes per second of the authored layer
constexpr double kPi = 3.14159265358979323846;

std::string Str(tg3_str s) { return s.data && s.len ? std::string(s.data, s.len) : std::string(); }
bool Eq(tg3_str s, const char* c) {
  const size_t n = std::strlen(c);
  return s.len == n && (n == 0 || (s.data && std::memcmp(s.data, c, n) == 0));
}
std::string Identifier(const std::string& s, const std::string& fallback) {
  std::string out;
  for (unsigned char c : s) out += (std::isalnum(c) || c == '_') ? char(c) : '_';
  if (out.empty()) out = fallback;
  if (std::isdigit(static_cast<unsigned char>(out[0]))) out = "_" + out;
  return out;
}
struct UniqueNames {
  std::set<std::string> used;
  std::string Get(const std::string& label, const std::string& fallback) {
    const std::string base = Identifier(label, fallback);
    std::string name = base;
    for (size_t k = 1; !used.insert(name).second; ++k) name = base + "_" + std::to_string(k);
    return name;
  }
};

PrimSpec* Define(Layer* layer, const std::string& path, const std::string& type) {
  const auto id = layer->define_prim_at_path(path, type);
  return id == UINT32_MAX ? nullptr : layer->prim_mutable(id);
}
void Set(PrimSpec* p, const std::string& name, Value value, const std::string& type,
         bool uniform = false) {
  p->upsert_property(name, std::move(value), uniform ? PropSlot::kFlagUniform : 0);
  p->set_property_type_name(name, type);
}
// A custom (non-schema) attribute, e.g. gltf:intensity.
void SetCustom(PrimSpec* p, const std::string& name, Value value, const std::string& type) {
  p->upsert_property(name, std::move(value), PropSlot::kFlagCustom);
  p->set_property_type_name(name, type);
}
void SetToken(PrimSpec* p, const std::string& n, const std::string& v, bool uniform = false) {
  Set(p, n, Value::MakeToken(v), "token", uniform);
}
void Declare(PrimSpec* p, const std::string& n, TypeId t, const std::string& type) {
  const auto id = GetPropNameTable().intern(n);
  if (!p->property(id)) p->add_property_slot(id, t, 0);
  p->set_property_type_name(n, type);
}
void Connect(PrimSpec* p, const std::string& n, TypeId t, const std::string& type,
             const std::string& target) {
  Declare(p, n, t, type);
  p->set_connection_targets(n, {Path(target)});
  auto& edit = p->ensure_connection_edit(n);
  edit = ArcListOp();
  edit.authored = true;
  edit.is_explicit = true;
}
void API(PrimSpec* p, const std::string& name) {
  for (const auto& s : p->meta().apiSchemas())
    if (s == name) return;
  p->meta().apiSchemas().push_back(name);
  p->meta().apiSchemasQualifier() = "prepend";
  p->meta().setApiSchemasAuthored();
}
void Interpolation(PrimSpec* p, const std::string& name, const std::string& value,
                   int elements = 1) {
  auto& m = p->ensure_property_meta(name);
  m.interpolation = value;
  m.authored |= PropMeta::kInterpolation;
  if (elements != 1) {
    m.elementSize = elements;
    m.authored |= PropMeta::kElementSize;
  }
}
// A time-sampled attribute with values(k) at times[k].
void Samples(PrimSpec* p, const std::string& name, TypeId t, const std::string& type,
             const std::vector<double>& times, const std::function<Value(size_t)>& value) {
  const PropNameId id = GetPropNameTable().intern(name);
  p->add_property_slot(id, t, PropSlot::kFlagTimeSampled);
  p->set_property_type_name(name, type);
  for (size_t k = 0; k < times.size(); ++k) p->add_time_sample(id, times[k], value(k));
}

// Row-vector (USD) matrix of glTF TRS: v * S * R * T. q is (x, y, z, w).
Mat TRS(const double t[3], const double q[4], const double s[3]) {
  const double x = q[0], y = q[1], z = q[2], w = q[3];
  const double rc[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                           {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                           {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
  Mat m = skel::Identity();
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) m[size_t(i * 4 + j)] = s[i] * rc[j][i];
  for (int i = 0; i < 3; ++i) m[size_t(12 + i)] = t[i];
  return m;
}

int HexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
// RFC 3986 percent-decoding of a relative glTF URI (invalid escapes are kept).
std::string PercentDecode(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      const int hi = HexDigit(s[i + 1]), lo = HexDigit(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out += char(hi * 16 + lo);
        i += 2;
        continue;
      }
    }
    out += s[i];
  }
  return out;
}
bool IsDataURI(const std::string& uri) { return uri.compare(0, 5, "data:") == 0; }
// A relative (percent-decoded) URI with its '.' / '..' segments resolved
// lexically against the .gltf directory. An escape above it (more '..' than
// directories) is allowed only when the filesystem resolver will confine the
// result to its roots (no resolver hooks and an asset search path, which
// Reader::Open checks after canonicalization); otherwise it is refused.
bool ConfineURI(const std::string& uri, const ia::Options& options, std::string* out,
                std::string* why) {
  if (uri.empty() || uri[0] == '/' || uri[0] == '\\' || uri.find('\0') != std::string::npos ||
      (uri.size() >= 2 && uri[1] == ':' && std::isalpha(static_cast<unsigned char>(uri[0])))) {
    *why = "absolute URI '" + uri + "' refused";
    return false;
  }
  std::vector<std::string> parts;
  size_t escapes = 0;
  size_t start = 0;
  for (size_t i = 0; i <= uri.size(); ++i) {
    if (i < uri.size() && uri[i] != '/' && uri[i] != '\\') continue;
    const std::string seg = uri.substr(start, i - start);
    start = i + 1;
    if (seg.empty() || seg == ".") continue;
    if (seg == "..") {
      if (!parts.empty() && parts.back() != "..") parts.pop_back();
      else {
        parts.push_back(seg);
        ++escapes;
      }
      continue;
    }
    parts.push_back(seg);
  }
  if (escapes && (options.open || options.read || options.asset_dirs.empty())) {
    *why = "URI '" + uri + "' resolves outside the glTF file's directory";
    return false;
  }
  out->clear();
  for (const auto& seg : parts) *out += (out->empty() ? "" : "/") + seg;
  if (out->empty()) {
    *why = "URI '" + uri + "' names a directory";
    return false;
  }
  return true;
}
// data:[<mime>][;base64],<payload>; only base64 payloads are accepted.
bool DecodeDataURI(const std::string& uri, std::string* mime, std::vector<uint8_t>* out) {
  const size_t comma = uri.find(',');
  if (comma == std::string::npos) return false;
  const std::string head = uri.substr(5, comma - 5);
  const size_t semi = head.find(';');
  *mime = head.substr(0, semi);
  if (semi == std::string::npos || head.substr(semi + 1) != "base64") return false;
  out->clear();
  out->reserve((uri.size() - comma) / 4 * 3);
  uint32_t acc = 0;
  int bits = 0;
  for (size_t i = comma + 1; i < uri.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(uri[i]);
    int v;
    if (c >= 'A' && c <= 'Z') v = c - 'A';
    else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
    else if (c >= '0' && c <= '9') v = c - '0' + 52;
    else if (c == '+' || c == '-') v = 62;
    else if (c == '/' || c == '_') v = 63;
    else if (c == '=') break;
    else if (std::isspace(c)) continue;
    else return false;
    acc = (acc << 6) | uint32_t(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out->push_back(uint8_t((acc >> bits) & 0xff));
    }
  }
  return true;
}
std::string MimeExtension(const std::string& mime, const std::string& uri) {
  if (mime == "image/png") return "png";
  if (mime == "image/jpeg") return "jpg";
  if (mime == "image/webp") return "webp";
  if (mime == "image/ktx2") return "ktx2";
  const size_t dot = uri.rfind('.');
  if (!IsDataURI(uri) && dot != std::string::npos && uri.find('/', dot) == std::string::npos)
    return uri.substr(dot + 1);
  return "bin";
}

const tg3_value* Extension(const tg3_extras_ext& e, const char* name) {
  for (uint32_t i = 0; i < e.extensions_count; ++i)
    if (Eq(e.extensions[i].name, name)) return &e.extensions[i].value;
  return nullptr;
}
const tg3_value* Member(const tg3_value* v, const char* key) {
  if (!v || v->type != TG3_VALUE_OBJECT) return nullptr;
  for (uint32_t i = 0; i < v->object_count; ++i)
    if (Eq(v->object_data[i].key, key)) return &v->object_data[i].value;
  return nullptr;
}
bool Number(const tg3_value* v, double* out) {
  if (!v) return false;
  if (v->type == TG3_VALUE_INT) *out = double(v->int_val);
  else if (v->type == TG3_VALUE_REAL) *out = v->real_val;
  else return false;
  return std::isfinite(*out);
}
bool Numbers(const tg3_value* v, double* out, uint32_t n) {
  if (!v || v->type != TG3_VALUE_ARRAY || v->array_count != n) return false;
  for (uint32_t i = 0; i < n; ++i)
    if (!Number(&v->array_data[i], &out[i])) return false;
  return true;
}

// Extensions the importer maps (others are reported per unsupported_policy).
const char* const kSupported[] = {"KHR_materials_emissive_strength", "KHR_texture_transform",
                                  "KHR_mesh_quantization", "KHR_lights_punctual",
                                  "KHR_materials_ior", "KHR_materials_clearcoat",
                                  "KHR_texture_basisu", "EXT_texture_webp",
                                  "EXT_meshopt_compression", "KHR_meshopt_compression",
                                  "KHR_materials_variants"};
bool Supported(const std::string& name) {
  for (const char* s : kSupported)
    if (name == s) return true;
  return false;
}

// One primitive's arrays, as authored on a UsdGeomMesh.
struct PrimData {
  std::vector<float> points, normals, colors;
  std::vector<float> tangents;  // xyz + handedness w, per vertex
  int color_comps = 0;
  std::vector<std::vector<float>> uvs;  // TEXCOORD_n, V flipped
  std::vector<int32_t> indices;         // triangle list
  std::vector<int32_t> joints;          // glTF skin joint index per influence
  std::vector<float> weights;
  int influences = 0;
  std::vector<std::vector<float>> targets;  // morph POSITION offsets
  std::vector<std::vector<float>> target_normals;  // morph NORMAL offsets (empty: none)
  // KHR_materials_variants: material per document variant (-1: the
  // primitive's default material); empty without mappings.
  std::vector<int> variant_materials;
};

// An animation channel with its sampler data.
struct Channel {
  int node = -1;
  int path = 0;  // 0 translation, 1 rotation, 2 scale, 3 weights
  int interp = 0;  // 0 LINEAR, 1 STEP, 2 CUBICSPLINE
  size_t comps = 0;
  std::vector<float> times, values;
  void Eval(double t, float* out) const {
    const size_t n = times.size();
    const size_t stride = interp == 2 ? 3 * comps : comps;
    const size_t off = interp == 2 ? comps : 0;  // value within a cubic triple
    auto value = [&](size_t k) { return &values[k * stride + off]; };
    if (n == 0) return;
    if (t <= times[0] || n == 1) {
      std::copy(value(0), value(0) + comps, out);
      return;
    }
    if (t >= times[n - 1]) {
      std::copy(value(n - 1), value(n - 1) + comps, out);
      return;
    }
    const size_t k1 = size_t(std::upper_bound(times.begin(), times.end(), float(t)) - times.begin());
    const size_t k0 = k1 - 1;
    const double dt = double(times[k1]) - double(times[k0]);
    const double s = dt > 0 ? (t - double(times[k0])) / dt : 0.0;
    const float* a = value(k0);
    const float* b = value(k1);
    if (interp == 1) {
      std::copy(a, a + comps, out);
    } else if (interp == 2) {
      const float* out_tan = &values[k0 * stride + 2 * comps];
      const float* in_tan = &values[k1 * stride];
      const double s2 = s * s, s3 = s2 * s;
      for (size_t c = 0; c < comps; ++c)
        out[c] = float((2 * s3 - 3 * s2 + 1) * a[c] + (s3 - 2 * s2 + s) * dt * out_tan[c] +
                       (-2 * s3 + 3 * s2) * b[c] + (s3 - s2) * dt * in_tan[c]);
    } else if (path == 1) {  // slerp
      double d = 0;
      for (int c = 0; c < 4; ++c) d += double(a[c]) * b[c];
      const double sign = d < 0 ? -1.0 : 1.0;
      d = std::fabs(d);
      double wa = 1 - s, wb = s;
      if (d < 0.9995) {
        const double th = std::acos(std::min(1.0, d)), sn = std::sin(th);
        wa = std::sin((1 - s) * th) / sn;
        wb = std::sin(s * th) / sn;
      }
      for (int c = 0; c < 4; ++c) out[c] = float(wa * a[c] + wb * sign * b[c]);
    } else {
      for (size_t c = 0; c < comps; ++c) out[c] = float(a[c] + s * (double(b[c]) - a[c]));
    }
    if (path == 1) {
      double len = 0;
      for (int c = 0; c < 4; ++c) len += double(out[c]) * out[c];
      len = std::sqrt(len);
      if (len > 0)
        for (int c = 0; c < 4; ++c) out[c] = float(out[c] / len);
    }
  }
};

struct NodeTRS {
  double t[3] = {0, 0, 0}, r[4] = {0, 0, 0, 1}, s[3] = {1, 1, 1};
};

// A UsdSkel Skeleton: a glTF skin, or the joint-less skeleton that carries
// the blend shape channels of unskinned morphed meshes.
struct SkelInfo {
  std::string path;
  int skin = -1;
  std::vector<int> nodes;     // joint node per USD joint (parents first)
  std::vector<int> remap;     // glTF skin joint index -> USD joint index
  skel::Skeleton skeleton;
  struct Blend {
    int node;
    size_t target;
    std::string token;
    float weight;
  };
  std::vector<Blend> blends;
};

class Importer {
 public:
  Importer(ia::Reader& reader, const tg3_model& m, const std::string& source, Layer* layer,
           std::string* err)
      : reader_(reader), m_(m), source_(source), layer_(layer), err_(err) {}
  bool Run();
  std::shared_ptr<ImportedAssets> assets = std::make_shared<ImportedAssets>();
  size_t mesh_prims = 0, material_count = 0, texture_count = 0, variant_meshes = 0;

 private:
  bool Fail(const std::string& message) {
    if (err_) *err_ = reader_.failure.empty() ? "glTF: " + message : reader_.failure;
    return false;
  }
  bool Proceed(const char* phase) {
    if (!reader_.options.progress || reader_.options.progress(phase, reader_.bytes,
                                                              reader_.options.max_memory))
      return true;
    reader_.failure = "Import cancelled";
    return Fail("cancelled");
  }
  bool ViewBytes(int bv_index, uint64_t offset, uint64_t need, const uint8_t** out);
  bool DecodeMeshopt(int bv_index, const tg3_value* ext, const char* name);
  template <class T>
  bool ReadAccessor(int index, std::vector<T>* out, size_t* comps, bool integral, const char* what);
  bool ReadFloats(int index, std::vector<float>* out, size_t* comps, const char* what) {
    return ReadAccessor(index, out, comps, false, what);
  }
  bool ReadPrimitive(const tg3_primitive& p, const std::string& where, PrimData* out, bool* skip);
  bool AuthorMesh(const std::string& path, PrimData& d, int material, const SkelInfo* skin,
                  int node, size_t prim_index);
  bool AuthorMaterial(int index, const std::string& path);
  std::string TextureNode(const std::string& mat_path, const std::string& name, int texture,
                          int tex_coord, const tg3_extras_ext& ext, bool srgb, const float scale[4],
                          const float bias[4]);
  bool ImageAsset(int image, std::string* path);
  bool AuthorNodeXform(int node, PrimSpec* p);
  void AuthorCamera(int camera, const std::string& path);
  void AuthorLight(int light, const std::string& path);
  bool BuildSkin(int skin, const std::string& path, SkelInfo* out);
  bool LoadAnimation(uint32_t index);
  bool SampleSkeleton(const SkelInfo& sk, skel::Animation* anim, bool* animated);
  void NodeLocal(int node, double time, NodeTRS* out) const;

  ia::Reader& reader_;
  const tg3_model& m_;
  std::string source_;
  Layer* layer_;
  std::string* err_;
  std::vector<int> parent_, order_;
  std::vector<Mat> world_;                // rest (unanimated) world transforms
  std::vector<std::string> node_path_;     // Xform prim per node ("" when not in the scene)
  std::vector<std::string> material_paths_;
  std::map<int, std::string> image_paths_;
  std::map<int, std::vector<uint8_t>> decoded_views_;  // EXT_meshopt_compression
  std::vector<std::string> variant_names_;  // KHR_materials_variants (identifiers)
  std::string variant_default_;             // variant selecting the default materials
  std::set<std::string> generated_names_;
  std::map<std::string, UniqueNames> children_;  // per parent prim path
  std::vector<Channel> channels_;
  std::vector<double> times_;              // seconds
  std::vector<std::vector<int>> node_channels_;  // node -> channel indices
};

bool Importer::ViewBytes(int bv_index, uint64_t offset, uint64_t need, const uint8_t** out) {
  if (bv_index < 0 || uint32_t(bv_index) >= m_.buffer_views_count)
    return Fail("bufferView index out of range");
  const tg3_buffer_view& bv = m_.buffer_views[bv_index];
  for (const char* name : {"EXT_meshopt_compression", "KHR_meshopt_compression"}) {
    const tg3_value* mo = Extension(bv.ext, name);
    if (!mo) continue;
    auto it = decoded_views_.find(bv_index);
    if (it == decoded_views_.end()) {
      if (!DecodeMeshopt(bv_index, mo, name)) return false;
      it = decoded_views_.find(bv_index);
    }
    const std::vector<uint8_t>& data = it->second;
    if (offset > data.size() || need > data.size() - offset)
      return Fail("accessor exceeds its bufferView");
    *out = data.data() + offset;
    return true;
  }
  if (bv.buffer < 0 || uint32_t(bv.buffer) >= m_.buffers_count)
    return Fail("buffer index out of range");
  const tg3_buffer& b = m_.buffers[bv.buffer];
  if (bv.byte_offset > b.data.count || bv.byte_length > b.data.count - bv.byte_offset)
    return Fail("bufferView exceeds its buffer (missing or short buffer data)");
  if (offset > bv.byte_length || need > bv.byte_length - offset)
    return Fail("accessor exceeds its bufferView");
  *out = b.data.data + bv.byte_offset + offset;
  return true;
}

// EXT_meshopt_compression / KHR_meshopt_compression: the bufferView's bytes
// are meshoptimizer-encoded in extension.buffer (the view's own buffer may be
// a data-less fallback). Decoded once into decoded_views_.
bool Importer::DecodeMeshopt(int bv_index, const tg3_value* mo, const char* name) {
  const std::string w = std::string(name) + " (bufferView " + std::to_string(bv_index) + "): ";
  double buffer = -1, offset = 0, length = -1, stride = -1, count = -1;
  if (!Number(Member(mo, "buffer"), &buffer) || !Number(Member(mo, "byteLength"), &length) ||
      !Number(Member(mo, "byteStride"), &stride) || !Number(Member(mo, "count"), &count))
    return Fail(w + "buffer, byteLength, byteStride and count are required");
  Number(Member(mo, "byteOffset"), &offset);
  const tg3_value* mode_v = Member(mo, "mode");
  const tg3_value* filter_v = Member(mo, "filter");
  auto str = [](const tg3_value* v) {
    return v && v->type == TG3_VALUE_STRING ? Str(v->string_val) : std::string();
  };
  const std::string mode = str(mode_v), filter = filter_v ? str(filter_v) : "NONE";
  if (buffer < 0 || buffer >= double(m_.buffers_count) || offset < 0 || length < 0 ||
      stride < 1 || stride > 256 || count < 0 || offset != std::floor(offset) ||
      length != std::floor(length) || stride != std::floor(stride) || count != std::floor(count) ||
      count > 4294967295.0 || offset > 1.8e19 || length > 1.8e19)
    return Fail(w + "invalid buffer range, byteStride or count");
  const tg3_buffer& src = m_.buffers[size_t(buffer)];
  const uint64_t off = uint64_t(offset), len = uint64_t(length);
  if (off > src.data.count || len > src.data.count - off)
    return Fail(w + "compressed range exceeds its buffer (missing or short buffer data)");
  const size_t n = size_t(count), st = size_t(stride);
  const tg3_buffer_view& bv = m_.buffer_views[bv_index];
  if (uint64_t(n) * st != bv.byte_length)
    return Fail(w + "count * byteStride does not match the bufferView byteLength");
  if (!reader_.ChargeArray(n, st, err_)) return Fail(w + "memory limit");
  std::vector<uint8_t> out(n * st);
  const unsigned char* in = src.data.data + off;
  int rc = -1;
  if (mode == "ATTRIBUTES") {
    if (st % 4) return Fail(w + "ATTRIBUTES byteStride must be a multiple of 4");
    rc = meshopt_decodeVertexBuffer(out.data(), n, st, in, size_t(len));
  } else if (mode == "TRIANGLES" || mode == "INDICES") {
    if (st != 2 && st != 4) return Fail(w + "index byteStride must be 2 or 4");
    if (mode == "TRIANGLES") {
      if (n % 3) return Fail(w + "TRIANGLES count must be a multiple of 3");
      rc = meshopt_decodeIndexBuffer(out.data(), n, st, in, size_t(len));
    } else {
      rc = meshopt_decodeIndexSequence(out.data(), n, st, in, size_t(len));
    }
  } else {
    return Fail(w + "unknown mode '" + mode + "'");
  }
  if (rc != 0) return Fail(w + "corrupt compressed data (meshopt error " + std::to_string(rc) + ")");
  if (filter != "NONE") {
    if (mode != "ATTRIBUTES") return Fail(w + "filters apply to ATTRIBUTES only");
    if (filter == "OCTAHEDRAL" && (st == 4 || st == 8)) meshopt_decodeFilterOct(out.data(), n, st);
    else if (filter == "QUATERNION" && st == 8) meshopt_decodeFilterQuat(out.data(), n, st);
    else if (filter == "EXPONENTIAL") meshopt_decodeFilterExp(out.data(), n, st);
    else if (filter == "COLOR" && (st == 4 || st == 8)) meshopt_decodeFilterColor(out.data(), n, st);
    else return Fail(w + "filter '" + filter + "' is invalid for byteStride " + std::to_string(st));
  }
  if (reader_.options.report) reader_.options.report->Feature(name, "imported", source_);
  decoded_views_[bv_index] = std::move(out);
  return true;
}

double Component(const uint8_t* p, int ct, bool normalized) {
  switch (ct) {
    case TG3_COMPONENT_TYPE_BYTE: {
      int8_t v;
      std::memcpy(&v, p, 1);
      return normalized ? std::max(v / 127.0, -1.0) : v;
    }
    case TG3_COMPONENT_TYPE_UNSIGNED_BYTE:
      return normalized ? p[0] / 255.0 : p[0];
    case TG3_COMPONENT_TYPE_SHORT: {
      int16_t v;
      std::memcpy(&v, p, 2);
      return normalized ? std::max(v / 32767.0, -1.0) : v;
    }
    case TG3_COMPONENT_TYPE_UNSIGNED_SHORT: {
      uint16_t v;
      std::memcpy(&v, p, 2);
      return normalized ? v / 65535.0 : v;
    }
    case TG3_COMPONENT_TYPE_INT: {
      int32_t v;
      std::memcpy(&v, p, 4);
      return v;
    }
    case TG3_COMPONENT_TYPE_UNSIGNED_INT: {
      uint32_t v;
      std::memcpy(&v, p, 4);
      return normalized ? v / 4294967295.0 : v;
    }
    case TG3_COMPONENT_TYPE_FLOAT: {
      float v;
      std::memcpy(&v, p, 4);
      return v;
    }
    case TG3_COMPONENT_TYPE_DOUBLE: {
      double v;
      std::memcpy(&v, p, 8);
      return v;
    }
  }
  return 0;
}

// Accessor `index` as count * comps values: byteStride, normalized and
// quantized integer components (KHR_mesh_quantization) and sparse
// substitution. `integral` requires unsigned integer components (indices,
// joints).
template <class T>
bool Importer::ReadAccessor(int index, std::vector<T>* out, size_t* comps_out, bool integral,
                            const char* what) {
  const std::string w = what;
  if (index < 0 || uint32_t(index) >= m_.accessors_count)
    return Fail(w + ": accessor index out of range");
  const tg3_accessor& a = m_.accessors[index];
  const int ct = a.component_type;
  const int comps = tg3_num_components(a.type), cs = tg3_component_size(ct);
  if (comps <= 0 || cs <= 0) return Fail(w + ": invalid accessor type");
  if (integral && ct != TG3_COMPONENT_TYPE_UNSIGNED_BYTE &&
      ct != TG3_COMPONENT_TYPE_UNSIGNED_SHORT && ct != TG3_COMPONENT_TYPE_UNSIGNED_INT)
    return Fail(w + ": accessor must have unsigned integer components");
  if ((a.type == TG3_TYPE_MAT2 || a.type == TG3_TYPE_MAT3 || a.type == TG3_TYPE_MAT4) && cs < 4)
    return Fail(w + ": padded matrix accessors are not supported");
  const uint64_t count = a.count;
  if (count > uint64_t(SIZE_MAX) / uint64_t(comps) / 8 ||
      !reader_.ChargeArray(size_t(count) * size_t(comps), sizeof(T), err_))
    return Fail(w + ": accessor too large (memory limit)");
  out->assign(size_t(count) * size_t(comps), T(0));
  const bool norm = a.normalized != 0;
  const uint64_t elem = uint64_t(comps) * uint64_t(cs);
  if (a.buffer_view >= 0 && count) {
    if (uint32_t(a.buffer_view) >= m_.buffer_views_count)
      return Fail(w + ": bufferView index out of range");
    const uint64_t stride = m_.buffer_views[a.buffer_view].byte_stride
                                ? m_.buffer_views[a.buffer_view].byte_stride
                                : elem;
    if (stride < elem) return Fail(w + ": byteStride smaller than the element");
    if (count - 1 > (UINT64_MAX - elem) / stride) return Fail(w + ": accessor range overflow");
    const uint8_t* p = nullptr;
    if (!ViewBytes(a.buffer_view, a.byte_offset, stride * (count - 1) + elem, &p)) return false;
    for (uint64_t i = 0; i < count; ++i)
      for (int c = 0; c < comps; ++c)
        (*out)[size_t(i) * comps + c] = T(Component(p + i * stride + uint64_t(c) * cs, ct, norm));
  }
  if (a.sparse.is_sparse) {
    const tg3_accessor_sparse& sp = a.sparse;
    const int ict = sp.indices.component_type;
    const int ics = tg3_component_size(ict);
    if (sp.count < 0 || uint64_t(sp.count) > count ||
        (ict != TG3_COMPONENT_TYPE_UNSIGNED_BYTE && ict != TG3_COMPONENT_TYPE_UNSIGNED_SHORT &&
         ict != TG3_COMPONENT_TYPE_UNSIGNED_INT))
      return Fail(w + ": invalid sparse accessor");
    const uint8_t *ip = nullptr, *vp = nullptr;
    const uint64_t sc = uint64_t(sp.count);
    if (sc && (!ViewBytes(sp.indices.buffer_view, sp.indices.byte_offset, sc * uint64_t(ics), &ip) ||
               !ViewBytes(sp.values.buffer_view, sp.values.byte_offset, sc * elem, &vp)))
      return false;
    for (uint64_t k = 0; k < sc; ++k) {
      const uint64_t idx = uint64_t(Component(ip + k * ics, ict, false));
      if (idx >= count) return Fail(w + ": sparse index out of range");
      for (int c = 0; c < comps; ++c)
        (*out)[size_t(idx) * comps + c] = T(Component(vp + k * elem + uint64_t(c) * cs, ct, norm));
    }
  }
  if (!integral)
    for (const T& v : *out)
      if (!std::isfinite(double(v))) return Fail(w + ": non-finite accessor value");
  *comps_out = size_t(comps);
  return true;
}

const tg3_str_int_pair* FindAttr(const tg3_str_int_pair* attrs, uint32_t n, const char* name) {
  for (uint32_t i = 0; i < n; ++i)
    if (Eq(attrs[i].key, name)) return &attrs[i];
  return nullptr;
}

bool Importer::ReadPrimitive(const tg3_primitive& p, const std::string& where, PrimData* d,
                             bool* skip) {
  *skip = false;
  const int mode = p.mode < 0 ? TG3_MODE_TRIANGLES : p.mode;
  if (mode != TG3_MODE_TRIANGLES && mode != TG3_MODE_TRIANGLE_STRIP &&
      mode != TG3_MODE_TRIANGLE_FAN) {
    *skip = true;
    static const char* const kModes[] = {"POINTS", "LINES", "LINE_LOOP", "LINE_STRIP"};
    const std::string name = mode >= 0 && mode < 4 ? kModes[mode] : std::to_string(mode);
    return reader_.Unsupported("glTF primitive mode " + name + " is not imported (" + where + ")",
                               "gltf.unsupported_primitive_mode", "primitive_mode", source_, 0,
                               Json{{"mode", mode}, {"primitive", where}}.dump(), "json") ||
           Fail(reader_.failure);
  }
  const auto* pos = FindAttr(p.attributes, p.attributes_count, "POSITION");
  if (!pos) {
    *skip = true;
    reader_.Warn("glTF primitive without POSITION skipped (" + where + ")", "gltf.no_position");
    return true;
  }
  size_t comps = 0;
  if (!ReadFloats(pos->value, &d->points, &comps, "POSITION")) return false;
  if (comps != 3) return Fail("POSITION must be VEC3");
  const size_t np = d->points.size() / 3;
  if (np > size_t(INT32_MAX)) return Fail("too many vertices");
  std::vector<uint32_t> src;
  if (p.indices >= 0) {
    if (!ReadAccessor(p.indices, &src, &comps, true, "indices")) return false;
    if (comps != 1) return Fail("indices must be SCALAR");
  } else {
    if (!reader_.ChargeArray(np, 4, err_)) return Fail("memory limit");
    src.resize(np);
    for (size_t i = 0; i < np; ++i) src[i] = uint32_t(i);
  }
  for (uint32_t v : src)
    if (v >= np) return Fail("vertex index out of range (" + where + ")");
  if (!reader_.ChargeArray(src.size(), 3 * 4, err_)) return Fail("memory limit");
  auto tri = [&](uint32_t a, uint32_t b, uint32_t c) {
    d->indices.insert(d->indices.end(), {int32_t(a), int32_t(b), int32_t(c)});
  };
  if (mode == TG3_MODE_TRIANGLES) {
    if (src.size() % 3)
      reader_.Warn("glTF triangle list length is not a multiple of 3 (" + where + ")",
                   "gltf.partial_triangle");
    for (size_t i = 0; i + 2 < src.size(); i += 3) tri(src[i], src[i + 1], src[i + 2]);
  } else if (mode == TG3_MODE_TRIANGLE_STRIP) {
    for (size_t i = 0; i + 2 < src.size(); ++i)
      if (i % 2) tri(src[i + 1], src[i], src[i + 2]);
      else tri(src[i], src[i + 1], src[i + 2]);
  } else {
    for (size_t i = 1; i + 1 < src.size(); ++i) tri(src[i], src[i + 1], src[0]);
  }
  if (const auto* n = FindAttr(p.attributes, p.attributes_count, "NORMAL")) {
    if (!ReadFloats(n->value, &d->normals, &comps, "NORMAL")) return false;
    if (comps != 3 || d->normals.size() != d->points.size()) d->normals.clear();
  }
  if (const auto* t = FindAttr(p.attributes, p.attributes_count, "TANGENT")) {
    if (!ReadFloats(t->value, &d->tangents, &comps, "TANGENT")) return false;
    if (comps != 4 || d->tangents.size() != 4 * np) {
      reader_.Warn("glTF TANGENT must be VEC4 per vertex (" + where + "); dropped",
                   "gltf.tangent");
      d->tangents.clear();
    } else {
      // The handedness sign is +1 or -1; anything else is snapped.
      for (size_t i = 3; i < d->tangents.size(); i += 4)
        d->tangents[i] = d->tangents[i] < 0 ? -1.0f : 1.0f;
    }
  }
  for (int set = 0;; ++set) {
    const std::string name = "TEXCOORD_" + std::to_string(set);
    const auto* uv = FindAttr(p.attributes, p.attributes_count, name.c_str());
    if (!uv) break;
    std::vector<float> st;
    if (!ReadFloats(uv->value, &st, &comps, name.c_str())) return false;
    if (comps != 2 || st.size() != 2 * np) return Fail(name + " must be VEC2 per vertex");
    for (size_t i = 1; i < st.size(); i += 2) st[i] = 1.0f - st[i];  // glTF V runs down
    d->uvs.push_back(std::move(st));
  }
  if (const auto* c = FindAttr(p.attributes, p.attributes_count, "COLOR_0")) {
    if (!ReadFloats(c->value, &d->colors, &comps, "COLOR_0")) return false;
    if ((comps == 3 || comps == 4) && d->colors.size() == comps * np) d->color_comps = int(comps);
    else d->colors.clear();
  }
  for (int set = 0;; ++set) {
    const std::string jn = "JOINTS_" + std::to_string(set), wn = "WEIGHTS_" + std::to_string(set);
    const auto* j = FindAttr(p.attributes, p.attributes_count, jn.c_str());
    const auto* wt = FindAttr(p.attributes, p.attributes_count, wn.c_str());
    if (!j || !wt) break;
    std::vector<uint32_t> ji;
    std::vector<float> jw;
    size_t jc = 0, wc = 0;
    if (!ReadAccessor(j->value, &ji, &jc, true, jn.c_str()) ||
        !ReadFloats(wt->value, &jw, &wc, wn.c_str()))
      return false;
    if (jc != 4 || wc != 4 || ji.size() != 4 * np || jw.size() != 4 * np)
      return Fail(jn + "/" + wn + " must be VEC4 per vertex");
    // Interleave this set's 4 influences after the previous sets'.
    const int prev = d->influences;
    std::vector<int32_t> joints(np * size_t(prev + 4));
    std::vector<float> weights(np * size_t(prev + 4));
    for (size_t v = 0; v < np; ++v) {
      for (int k = 0; k < prev; ++k) {
        joints[v * (prev + 4) + k] = d->joints[v * prev + k];
        weights[v * (prev + 4) + k] = d->weights[v * prev + k];
      }
      for (int k = 0; k < 4; ++k) {
        joints[v * (prev + 4) + prev + k] = int32_t(std::min<uint32_t>(ji[v * 4 + k], INT32_MAX));
        weights[v * (prev + 4) + prev + k] = jw[v * 4 + k];
      }
    }
    d->joints = std::move(joints);
    d->weights = std::move(weights);
    d->influences = prev + 4;
  }
  bool morph_tangents = false;
  for (uint32_t t = 0; t < p.targets_count; ++t) {
    std::vector<float> offsets, normals;
    const uint32_t na = p.target_attribute_counts ? p.target_attribute_counts[t] : 0;
    const auto* tp = na ? FindAttr(p.targets[t], na, "POSITION") : nullptr;
    if (tp) {
      if (!ReadFloats(tp->value, &offsets, &comps, "morph target POSITION")) return false;
      if (comps != 3 || offsets.size() != d->points.size())
        return Fail("morph target POSITION must match POSITION");
    } else {
      offsets.assign(d->points.size(), 0.0f);
    }
    // Normal deltas apply to the mesh normals: ignored when the mesh has none.
    const auto* tn = na ? FindAttr(p.targets[t], na, "NORMAL") : nullptr;
    if (tn && !d->normals.empty()) {
      if (!ReadFloats(tn->value, &normals, &comps, "morph target NORMAL")) return false;
      if (comps != 3 || normals.size() != d->points.size())
        return Fail("morph target NORMAL must match POSITION");
    }
    morph_tangents |= na && FindAttr(p.targets[t], na, "TANGENT") != nullptr;
    d->targets.push_back(std::move(offsets));
    d->target_normals.push_back(std::move(normals));
  }
  if (const tg3_value* mv = Extension(p.ext, "KHR_materials_variants")) {
    const tg3_value* maps = Member(mv, "mappings");
    if (maps && maps->type == TG3_VALUE_ARRAY && !variant_names_.empty()) {
      d->variant_materials.assign(variant_names_.size(), -1);
      for (uint32_t i = 0; i < maps->array_count; ++i) {
        double mat = -1;
        const tg3_value* vs = Member(&maps->array_data[i], "variants");
        if (!Number(Member(&maps->array_data[i], "material"), &mat) || mat < 0 ||
            mat >= double(m_.materials_count) || !vs || vs->type != TG3_VALUE_ARRAY) {
          reader_.Warn("glTF KHR_materials_variants mapping " + std::to_string(i) + " is invalid (" +
                           where + ")",
                       "gltf.material_variants");
          continue;
        }
        for (uint32_t k = 0; k < vs->array_count; ++k) {
          double v = -1;
          if (Number(&vs->array_data[k], &v) && v >= 0 && v < double(variant_names_.size()))
            d->variant_materials[size_t(v)] = int(mat);
          else
            reader_.Warn("glTF KHR_materials_variants variant index out of range (" + where + ")",
                         "gltf.material_variants");
        }
      }
    }
  }
  if (morph_tangents)
    reader_.Warn("glTF morph target TANGENT deltas are not imported (UsdSkelBlendShape has no "
                 "tangent offsets; " + where + ")",
                 "gltf.morph_tangents");
  return true;
}

bool Importer::ImageAsset(int image, std::string* path) {
  auto cached = image_paths_.find(image);
  if (cached != image_paths_.end()) {
    *path = cached->second;
    return !path->empty();
  }
  image_paths_[image] = "";
  if (image < 0 || uint32_t(image) >= m_.images_count) {
    reader_.Warn("glTF texture source out of range", "gltf.texture_unresolved");
    return false;
  }
  const tg3_image& im = m_.images[image];
  const std::string uri = Str(im.uri);
  std::string mime = Str(im.mime_type);
  if (!uri.empty() && !IsDataURI(uri)) {
    ia::AssetBytes bytes;
    std::string resolved, why;
    std::string confined;
    if (!ConfineURI(PercentDecode(uri), reader_.options, &confined, &why) ||
        !reader_.ReadTexture(confined, source_, &bytes, &resolved, &why)) {
      if (!reader_.failure.empty()) return false;
      reader_.Warn("glTF image '" + uri + "': " + why, "gltf.texture_unresolved");
      return false;
    }
    assets->by_identifier[resolved] = bytes;
    *path = image_paths_[image] = resolved;
    ++texture_count;
    return true;
  }
  auto data = std::make_shared<std::vector<uint8_t>>();
  if (!uri.empty()) {
    if (!reader_.ChargeArray(uri.size(), 1, err_)) return false;
    if (!DecodeDataURI(uri, &mime, data.get())) {
      reader_.Warn("glTF image " + std::to_string(image) + ": unsupported data URI",
                   "gltf.texture_unresolved");
      return false;
    }
  } else if (im.buffer_view >= 0) {
    if (uint32_t(im.buffer_view) >= m_.buffer_views_count) return Fail("image bufferView out of range");
    const uint8_t* p = nullptr;
    const uint64_t n = m_.buffer_views[im.buffer_view].byte_length;
    if (!ViewBytes(im.buffer_view, 0, n, &p)) return false;
    if (!reader_.ChargeArray(size_t(n), 1, err_)) return false;
    data->assign(p, p + n);
  } else {
    reader_.Warn("glTF image " + std::to_string(image) + " has no uri or bufferView",
                 "gltf.texture_unresolved");
    return false;
  }
  // Embedded images become generated assets beside the layer:
  // textures/<source stem>_<image name or index>.<ext>.
  std::string stem = source_;
  const size_t slash = stem.find_last_of("/\\[:");
  if (slash != std::string::npos) stem = stem.substr(slash + 1);
  if (!stem.empty() && stem.back() == ']') stem.pop_back();
  const size_t dot = stem.rfind('.');
  if (dot != std::string::npos) stem.resize(dot);
  const std::string base = "textures/" + Identifier(stem, "gltf") + "_" +
                           Identifier(Str(im.name), "image" + std::to_string(image));
  const std::string ext = "." + MimeExtension(mime, uri);
  std::string name = base + ext;
  for (int k = 2; !generated_names_.insert(name).second; ++k)
    name = base + "_" + std::to_string(k) + ext;
  assets->by_identifier[name] = data;
  assets->generated.insert(name);
  if (reader_.options.report)
    reader_.options.report->retained_texture_bytes += data->size();
  *path = image_paths_[image] = name;
  ++texture_count;
  return true;
}

// UsdUVTexture (+ UsdPrimvarReader_float2, + UsdTransform2d for
// KHR_texture_transform) for a textureInfo; returns the texture shader path.
std::string Importer::TextureNode(const std::string& mat_path, const std::string& name,
                                  int texture, int tex_coord, const tg3_extras_ext& ext, bool srgb,
                                  const float scale[4], const float bias[4]) {
  if (texture < 0 || uint32_t(texture) >= m_.textures_count) {
    reader_.Warn("glTF material texture index out of range", "gltf.texture_unresolved");
    return {};
  }
  const tg3_texture& tex = m_.textures[texture];
  std::string file;
  // KHR_texture_basisu (KTX2) / EXT_texture_webp: the image is kept as an
  // asset file, never decoded. A core (PNG/JPEG) source given beside it is
  // preferred as the widely readable fallback.
  int source = tex.source;
  for (const char* name : {"KHR_texture_basisu", "EXT_texture_webp"}) {
    double ext_source = -1;
    if (!Number(Member(Extension(tex.ext, name), "source"), &ext_source) || ext_source < 0 ||
        ext_source >= double(m_.images_count))
      continue;
    if (tex.source >= 0) {
      reader_.Warn("glTF texture " + std::to_string(texture) + ": " + name +
                       " image not used, bound the PNG/JPEG fallback source",
                   "gltf.texture_fallback");
      if (reader_.options.report) reader_.options.report->Feature(name, "approximated", source_);
    } else {
      source = int(ext_source);
      reader_.Warn("glTF texture " + std::to_string(texture) + ": " + name +
                       " image bound as is (not decoded; renderers need " +
                       (name[0] == 'K' ? "KTX2/Basis" : "WebP") + " support)",
                   "gltf.texture_compressed");
      if (reader_.options.report) reader_.options.report->Feature(name, "imported", source_);
    }
    break;
  }
  if (source < 0) {
    reader_.Warn("glTF texture " + std::to_string(texture) + " has no image source",
                 "gltf.texture_unresolved");
    return {};
  }
  if (!ImageAsset(source, &file)) return {};
  const tg3_value* xf = Extension(ext, "KHR_texture_transform");
  double tc = tex_coord;
  if (xf) Number(Member(xf, "texCoord"), &tc);
  const std::string varname = tc >= 1 ? "st" + std::to_string(int(tc)) : "st";
  const std::string uv_path = mat_path + "/" + name + "_uv";
  PrimSpec* uv = Define(layer_, uv_path, "Shader");
  if (!uv) return {};
  SetToken(uv, "info:id", "UsdPrimvarReader_float2", true);
  Set(uv, "inputs:varname", Value(varname), "string");
  Declare(uv, "outputs:result", TypeId::Float2, "float2");
  std::string st = uv_path + ".outputs:result";
  if (xf) {
    // glTF: uv' = T R S uv in V-down space; with st = (u, 1 - v) this is
    // st' = R(theta) S st + (tx + sin(theta) sy, 1 - ty - cos(theta) sy).
    double off[2] = {0, 0}, sc[2] = {1, 1}, rot = 0;
    Numbers(Member(xf, "offset"), off, 2);
    Numbers(Member(xf, "scale"), sc, 2);
    Number(Member(xf, "rotation"), &rot);
    const std::string xf_path = mat_path + "/" + name + "_transform";
    PrimSpec* x = Define(layer_, xf_path, "Shader");
    if (!x) return {};
    SetToken(x, "info:id", "UsdTransform2d", true);
    Connect(x, "inputs:in", TypeId::Float2, "float2", st);
    Set(x, "inputs:scale", Value::MakeFloat2(float(sc[0]), float(sc[1])), "float2");
    Set(x, "inputs:rotation", Value(float(rot * 180.0 / kPi)), "float");
    Set(x, "inputs:translation",
        Value::MakeFloat2(float(off[0] + std::sin(rot) * sc[1]),
                          float(1.0 - off[1] - std::cos(rot) * sc[1])),
        "float2");
    Declare(x, "outputs:result", TypeId::Float2, "float2");
    st = xf_path + ".outputs:result";
  }
  const std::string tex_path = mat_path + "/" + name;
  PrimSpec* t = Define(layer_, tex_path, "Shader");
  if (!t) return {};
  SetToken(t, "info:id", "UsdUVTexture", true);
  Set(t, "inputs:file", Value::MakeAssetPath(file), "asset");
  Connect(t, "inputs:st", TypeId::Float2, "float2", st);
  std::string wrap[2] = {"repeat", "repeat"};
  if (tex.sampler >= 0 && uint32_t(tex.sampler) < m_.samplers_count) {
    const int modes[2] = {m_.samplers[tex.sampler].wrap_s, m_.samplers[tex.sampler].wrap_t};
    for (int k = 0; k < 2; ++k)
      wrap[k] = modes[k] == TG3_TEXTURE_WRAP_CLAMP_TO_EDGE   ? "clamp"
                : modes[k] == TG3_TEXTURE_WRAP_MIRRORED_REPEAT ? "mirror"
                                                               : "repeat";
  }
  SetToken(t, "inputs:wrapS", wrap[0]);
  SetToken(t, "inputs:wrapT", wrap[1]);
  SetToken(t, "inputs:sourceColorSpace", srgb ? "sRGB" : "raw");
  if (scale && (scale[0] != 1 || scale[1] != 1 || scale[2] != 1 || scale[3] != 1))
    Set(t, "inputs:scale", Value::MakeFloat4(scale[0], scale[1], scale[2], scale[3]), "float4");
  if (bias && (bias[0] != 0 || bias[1] != 0 || bias[2] != 0 || bias[3] != 0))
    Set(t, "inputs:bias", Value::MakeFloat4(bias[0], bias[1], bias[2], bias[3]), "float4");
  for (const char* o : {"r", "g", "b", "a"}) Declare(t, std::string("outputs:") + o, TypeId::Float, "float");
  Declare(t, "outputs:rgb", TypeId::Float3, "float3");
  return tex_path;
}

bool Importer::AuthorMaterial(int index, const std::string& path) {
  const tg3_material& mt = m_.materials[index];
  PrimSpec* mat = Define(layer_, path, "Material");
  if (!mat) return Fail("cannot define material " + path);
  if (!Str(mt.name).empty()) mat->meta().displayName() = Str(mt.name);
  const std::string ps_path = path + "/PreviewSurface";
  Connect(mat, "outputs:surface", TypeId::Token, "token", ps_path + ".outputs:surface");
  if (!Define(layer_, ps_path, "Shader")) return Fail("cannot define shader");
  const auto& pbr = mt.pbr_metallic_roughness;
  const double* bc = pbr.base_color_factor;
  const std::string alpha = Str(mt.alpha_mode);
  const bool opaque = alpha != "MASK" && alpha != "BLEND";
  // Texture shaders first: defining prims may move earlier PrimSpecs.
  const float bc_scale[4] = {float(bc[0]), float(bc[1]), float(bc[2]), float(bc[3])};
  const std::string base_tex =
      pbr.base_color_texture.index >= 0
          ? TextureNode(path, "baseColorTexture", pbr.base_color_texture.index,
                        pbr.base_color_texture.tex_coord, pbr.base_color_texture.ext, true,
                        bc_scale, nullptr)
          : std::string();
  // metallicRoughness: roughness in G, metallic in B.
  const float mr_scale[4] = {1, float(pbr.roughness_factor), float(pbr.metallic_factor), 1};
  const std::string mr_tex =
      pbr.metallic_roughness_texture.index >= 0
          ? TextureNode(path, "metallicRoughnessTexture", pbr.metallic_roughness_texture.index,
                        pbr.metallic_roughness_texture.tex_coord,
                        pbr.metallic_roughness_texture.ext, false, mr_scale, nullptr)
          : std::string();
  const float ns = float(mt.normal_texture.scale);
  const float n_scale[4] = {2 * ns, 2 * ns, 2, 1}, n_bias[4] = {-ns, -ns, -1, 0};
  const std::string normal_tex =
      mt.normal_texture.index >= 0
          ? TextureNode(path, "normalTexture", mt.normal_texture.index, mt.normal_texture.tex_coord,
                        mt.normal_texture.ext, false, n_scale, n_bias)
          : std::string();
  // occlusion = 1 + strength * (R - 1)
  const float os = float(mt.occlusion_texture.strength);
  const float o_scale[4] = {os, os, os, 1}, o_bias[4] = {1 - os, 1 - os, 1 - os, 0};
  const std::string occ_tex =
      mt.occlusion_texture.index >= 0
          ? TextureNode(path, "occlusionTexture", mt.occlusion_texture.index,
                        mt.occlusion_texture.tex_coord, mt.occlusion_texture.ext, false, o_scale,
                        o_bias)
          : std::string();
  double strength = 1.0;
  Number(Member(Extension(mt.ext, "KHR_materials_emissive_strength"), "emissiveStrength"),
         &strength);
  const float em[4] = {float(mt.emissive_factor[0] * strength),
                       float(mt.emissive_factor[1] * strength),
                       float(mt.emissive_factor[2] * strength), 1};
  const std::string em_tex =
      mt.emissive_texture.index >= 0
          ? TextureNode(path, "emissiveTexture", mt.emissive_texture.index,
                        mt.emissive_texture.tex_coord, mt.emissive_texture.ext, true, em, nullptr)
          : std::string();
  if (!reader_.failure.empty()) return Fail(reader_.failure);
  PrimSpec* ps = layer_->prim_at_path_mutable(ps_path);
  SetToken(ps, "info:id", "UsdPreviewSurface", true);
  if (!base_tex.empty())
    Connect(ps, "inputs:diffuseColor", TypeId::Color3f, "color3f", base_tex + ".outputs:rgb");
  else
    Set(ps, "inputs:diffuseColor", Value::MakeColor3f(float(bc[0]), float(bc[1]), float(bc[2])),
        "color3f");
  if (!opaque) {
    if (!base_tex.empty())
      Connect(ps, "inputs:opacity", TypeId::Float, "float", base_tex + ".outputs:a");
    else
      Set(ps, "inputs:opacity", Value(float(bc[3])), "float");
    if (alpha == "MASK")
      Set(ps, "inputs:opacityThreshold", Value(float(mt.alpha_cutoff)), "float");
  }
  if (!mr_tex.empty()) {
    Connect(ps, "inputs:roughness", TypeId::Float, "float", mr_tex + ".outputs:g");
    Connect(ps, "inputs:metallic", TypeId::Float, "float", mr_tex + ".outputs:b");
  } else {
    Set(ps, "inputs:roughness", Value(float(pbr.roughness_factor)), "float");
    Set(ps, "inputs:metallic", Value(float(pbr.metallic_factor)), "float");
  }
  if (!normal_tex.empty())
    Connect(ps, "inputs:normal", TypeId::Normal3f, "normal3f", normal_tex + ".outputs:rgb");
  if (!occ_tex.empty())
    Connect(ps, "inputs:occlusion", TypeId::Float, "float", occ_tex + ".outputs:r");
  if (!em_tex.empty())
    Connect(ps, "inputs:emissiveColor", TypeId::Color3f, "color3f", em_tex + ".outputs:rgb");
  else if (em[0] != 0 || em[1] != 0 || em[2] != 0)
    Set(ps, "inputs:emissiveColor", Value::MakeColor3f(em[0], em[1], em[2]), "color3f");
  double ior = 0;
  if (Number(Member(Extension(mt.ext, "KHR_materials_ior"), "ior"), &ior))
    Set(ps, "inputs:ior", Value(float(ior)), "float");
  if (const tg3_value* cc = Extension(mt.ext, "KHR_materials_clearcoat")) {
    double f = 0, r = 0;
    if (Number(Member(cc, "clearcoatFactor"), &f)) Set(ps, "inputs:clearcoat", Value(float(f)), "float");
    if (Number(Member(cc, "clearcoatRoughnessFactor"), &r))
      Set(ps, "inputs:clearcoatRoughness", Value(float(r)), "float");
    if (Member(cc, "clearcoatTexture") || Member(cc, "clearcoatRoughnessTexture") ||
        Member(cc, "clearcoatNormalTexture"))
      reader_.Warn("glTF material '" + Str(mt.name) +
                       "': KHR_materials_clearcoat textures are not imported (factors only)",
                   "gltf.clearcoat_texture");
  }
  Declare(ps, "outputs:surface", TypeId::Token, "token");
  return true;
}

void Importer::NodeLocal(int node, double time, NodeTRS* out) const {
  const tg3_node& n = m_.nodes[node];
  if (n.has_matrix) {
    Mat mat;
    std::copy(n.matrix, n.matrix + 16, mat.begin());
    float t[3], q[4], s[3];
    skel::Decompose(mat, t, q, s);
    for (int k = 0; k < 3; ++k) out->t[k] = t[k], out->s[k] = s[k];
    out->r[0] = q[1], out->r[1] = q[2], out->r[2] = q[3], out->r[3] = q[0];
  } else {
    std::copy(n.translation, n.translation + 3, out->t);
    std::copy(n.rotation, n.rotation + 4, out->r);
    std::copy(n.scale, n.scale + 3, out->s);
  }
  if (time < 0 || size_t(node) >= node_channels_.size()) return;
  for (int ci : node_channels_[size_t(node)]) {
    const Channel& c = channels_[size_t(ci)];
    float v[4];
    if (c.path > 2) continue;
    c.Eval(time, v);
    double* dst = c.path == 0 ? out->t : c.path == 1 ? out->r : out->s;
    for (size_t k = 0; k < c.comps; ++k) dst[k] = v[k];
  }
}

// xformOps of a node: a static matrix as xformOp:transform, otherwise
// translate / orient / scale (time-sampled when animated).
bool Importer::AuthorNodeXform(int node, PrimSpec* p) {
  const tg3_node& n = m_.nodes[node];
  bool animated[3] = {false, false, false};
  if (size_t(node) < node_channels_.size())
    for (int ci : node_channels_[size_t(node)])
      if (channels_[size_t(ci)].path <= 2) animated[channels_[size_t(ci)].path] = true;
  const bool any_anim = animated[0] || animated[1] || animated[2];
  if (n.has_matrix && !any_anim) {
    Mat id = skel::Identity();
    if (!std::equal(n.matrix, n.matrix + 16, id.begin())) {
      Set(p, "xformOp:transform", Value::MakeMatrix4d(n.matrix), "matrix4d");
      Set(p, "xformOpOrder", Value::MakeTokenArray({std::string("xformOp:transform")}), "token[]",
          true);
    }
    return true;
  }
  NodeTRS rest;
  NodeLocal(node, -1, &rest);
  std::vector<std::string> order;
  std::vector<double> tc;
  for (double t : times_) tc.push_back(t * kFps);
  if (animated[0]) {
    if (!reader_.ChargeArray(times_.size(), 64, err_)) return Fail("memory limit");
    Samples(p, "xformOp:translate", TypeId::Double3, "double3", tc, [&](size_t k) {
      NodeTRS s;
      NodeLocal(node, times_[k], &s);
      return Value::MakeDouble3(s.t[0], s.t[1], s.t[2]);
    });
  } else if (rest.t[0] != 0 || rest.t[1] != 0 || rest.t[2] != 0) {
    Set(p, "xformOp:translate", Value::MakeDouble3(rest.t[0], rest.t[1], rest.t[2]), "double3");
  }
  if (animated[0] || rest.t[0] != 0 || rest.t[1] != 0 || rest.t[2] != 0)
    order.push_back("xformOp:translate");
  if (animated[1]) {
    if (!reader_.ChargeArray(times_.size(), 64, err_)) return Fail("memory limit");
    Samples(p, "xformOp:orient", TypeId::Quatf, "quatf", tc, [&](size_t k) {
      NodeTRS s;
      NodeLocal(node, times_[k], &s);
      return Value::MakeQuatf(float(s.r[3]), float(s.r[0]), float(s.r[1]), float(s.r[2]));
    });
  } else if (rest.r[0] != 0 || rest.r[1] != 0 || rest.r[2] != 0 || rest.r[3] != 1) {
    Set(p, "xformOp:orient",
        Value::MakeQuatf(float(rest.r[3]), float(rest.r[0]), float(rest.r[1]), float(rest.r[2])),
        "quatf");
  }
  if (animated[1] || rest.r[0] != 0 || rest.r[1] != 0 || rest.r[2] != 0 || rest.r[3] != 1)
    order.push_back("xformOp:orient");
  if (animated[2]) {
    if (!reader_.ChargeArray(times_.size(), 64, err_)) return Fail("memory limit");
    Samples(p, "xformOp:scale", TypeId::Float3, "float3", tc, [&](size_t k) {
      NodeTRS s;
      NodeLocal(node, times_[k], &s);
      return Value::MakeFloat3(float(s.s[0]), float(s.s[1]), float(s.s[2]));
    });
  } else if (rest.s[0] != 1 || rest.s[1] != 1 || rest.s[2] != 1) {
    Set(p, "xformOp:scale",
        Value::MakeFloat3(float(rest.s[0]), float(rest.s[1]), float(rest.s[2])), "float3");
  }
  if (animated[2] || rest.s[0] != 1 || rest.s[1] != 1 || rest.s[2] != 1)
    order.push_back("xformOp:scale");
  if (!order.empty()) Set(p, "xformOpOrder", Value::MakeTokenArray(order), "token[]", true);
  return true;
}

void Importer::AuthorCamera(int camera, const std::string& path) {
  const tg3_camera& c = m_.cameras[camera];
  PrimSpec* p = Define(layer_, path, "Camera");
  if (!p) return;
  if (!Str(c.name).empty()) p->meta().displayName() = Str(c.name);
  const bool ortho = Eq(c.type, "orthographic");
  SetToken(p, "projection", ortho ? "orthographic" : "perspective");
  double znear = ortho ? c.orthographic.znear : c.perspective.znear;
  double zfar = ortho ? c.orthographic.zfar : c.perspective.zfar;
  if (!(zfar > znear)) zfar = 1e6;  // perspective zfar absent: infinite
  Set(p, "clippingRange", Value::MakeFloat2(float(znear), float(zfar)), "float2");
  if (ortho) {
    // Orthographic apertures are in tenths of a scene unit.
    Set(p, "horizontalAperture", Value(float(20 * c.orthographic.xmag)), "float");
    Set(p, "verticalAperture", Value(float(20 * c.orthographic.ymag)), "float");
  } else {
    const float va = 20.955f;
    const double yfov = c.perspective.yfov > 0 ? c.perspective.yfov : 0.8;
    const double aspect = c.perspective.aspect_ratio > 0 ? c.perspective.aspect_ratio : 1.0;
    Set(p, "verticalAperture", Value(va), "float");
    Set(p, "horizontalAperture", Value(float(va * aspect)), "float");
    Set(p, "focalLength", Value(float(va / 2 / std::tan(yfov / 2))), "float");
  }
}

// glTF KHR_lights_punctual is photometric: point and spot lights give their
// luminous intensity I in candela, directional lights their illuminance E in
// lux. UsdLux lights emit luminance (nits) = inputs:intensity *
// 2^inputs:exposure:
//  - point / spot: a SphereLight of radius kLightRadius (treatAsPoint) with
//    luminance L whose luminous intensity matches: I = L * pi * r^2, so
//    L = I / (pi r^2). Spot cones do not renormalize (no ShapingAPI focus).
//  - directional: a DistantLight (angle 0) with L = E, inputs:normalize on
//    so that the illuminance does not depend on the angular size.
// L is split as intensity * 2^exposure with an integer exposure >= 0 and
// intensity in [1, 2) (exposure 0 below 1). The glTF values are kept as
// gltf:intensity / gltf:intensityUnit for reference.
constexpr double kLightRadius = 0.05;  // scene units (meters)
void LightIntensity(double luminance, float* intensity, float* exposure) {
  double e = 0;
  if (luminance >= 2 && std::isfinite(luminance)) e = std::floor(std::log2(luminance));
  *exposure = float(e);
  *intensity = float(luminance / std::exp2(e));
}

void Importer::AuthorLight(int light, const std::string& path) {
  const tg3_light& l = m_.lights[light];
  const bool directional = Eq(l.type, "directional"), spot = Eq(l.type, "spot");
  PrimSpec* p = Define(layer_, path, directional ? "DistantLight" : "SphereLight");
  if (!p) return;
  if (!Str(l.name).empty()) p->meta().displayName() = Str(l.name);
  const double raw = std::isfinite(l.intensity) && l.intensity > 0 ? l.intensity : 0.0;
  const double luminance = directional ? raw : raw / (kPi * kLightRadius * kLightRadius);
  float intensity = 0, exposure = 0;
  LightIntensity(luminance, &intensity, &exposure);
  Set(p, "inputs:intensity", Value(intensity), "float");
  Set(p, "inputs:exposure", Value(exposure), "float");
  Set(p, "inputs:color", Value::MakeColor3f(float(l.color[0]), float(l.color[1]), float(l.color[2])),
      "color3f");
  SetCustom(p, "gltf:intensity", Value(float(raw)), "float");
  SetCustom(p, "gltf:intensityUnit", Value(std::string(directional ? "lux" : "candela")), "string");
  if (directional) {
    Set(p, "inputs:angle", Value(0.0f), "float");
    Set(p, "inputs:normalize", Value(true), "bool");
  } else {
    Set(p, "treatAsPoint", Value(true), "bool");
    Set(p, "inputs:radius", Value(float(kLightRadius)), "float");
  }
  if (l.range > 0)  // no UsdLux equivalent of the attenuation cutoff
    SetCustom(p, "gltf:range", Value(float(l.range)), "float");
  if (spot) {
    API(p, "ShapingAPI");
    const double outer = l.spot.outer_cone_angle, inner = l.spot.inner_cone_angle;
    Set(p, "inputs:shaping:cone:angle", Value(float(outer * 180.0 / kPi)), "float");
    Set(p, "inputs:shaping:cone:softness",
        Value(float(outer > 0 ? std::max(0.0, (outer - inner) / outer) : 0.0)), "float");
  }
}

bool Importer::AuthorMesh(const std::string& path, PrimData& d, int material,
                          const SkelInfo* skin, int node, size_t prim_index) {
  (void)prim_index;
  PrimSpec* p = Define(layer_, path, "Mesh");
  if (!p) return Fail("cannot define mesh " + path);
  ++mesh_prims;
  const size_t np = d.points.size() / 3;
  Set(p, "points", Value::MakeFloatCompArray(d.points, TypeId::Point3f, 3), "point3f[]");
  Set(p, "faceVertexCounts",
      Value::MakeIntArray(std::vector<int32_t>(d.indices.size() / 3, 3)), "int[]");
  Set(p, "faceVertexIndices", Value::MakeIntArray(d.indices), "int[]");
  SetToken(p, "subdivisionScheme", "none", true);
  if (np) {
    float lo[3] = {d.points[0], d.points[1], d.points[2]}, hi[3] = {lo[0], lo[1], lo[2]};
    for (size_t i = 0; i < np; ++i)
      for (int k = 0; k < 3; ++k) {
        lo[k] = std::min(lo[k], d.points[3 * i + size_t(k)]);
        hi[k] = std::max(hi[k], d.points[3 * i + size_t(k)]);
      }
    Set(p, "extent", Value::MakeFloatCompArray({lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]},
                                               TypeId::Float3, 3),
        "float3[]");
  }
  if (!d.normals.empty()) {
    Set(p, "normals", Value::MakeFloatCompArray(d.normals, TypeId::Normal3f, 3), "normal3f[]");
    Interpolation(p, "normals", "vertex");
  }
  if (!d.tangents.empty()) {
    // float4 as in glTF: xyz tangent, w the bitangent sign
    // (bitangent = w * cross(normal, tangent)).
    Set(p, "primvars:tangents", Value::MakeFloatCompArray(d.tangents, TypeId::Float4, 4),
        "float4[]");
    Interpolation(p, "primvars:tangents", "vertex");
  }
  for (size_t s = 0; s < d.uvs.size(); ++s) {
    const std::string name = s ? "primvars:st" + std::to_string(s) : "primvars:st";
    Set(p, name, Value::MakeFloatCompArray(d.uvs[s], TypeId::Texcoord2f, 2), "texCoord2f[]");
    Interpolation(p, name, "vertex");
  }
  if (d.color_comps) {
    std::vector<float> rgb, a;
    rgb.reserve(np * 3);
    for (size_t i = 0; i < np; ++i) {
      for (int k = 0; k < 3; ++k) rgb.push_back(d.colors[i * size_t(d.color_comps) + size_t(k)]);
      if (d.color_comps == 4) a.push_back(d.colors[i * 4 + 3]);
    }
    Set(p, "primvars:displayColor", Value::MakeFloatCompArray(rgb, TypeId::Color3f, 3),
        "color3f[]");
    Interpolation(p, "primvars:displayColor", "vertex");
    if (!a.empty()) {
      Set(p, "primvars:displayOpacity", Value::MakeFloatArray(a), "float[]");
      Interpolation(p, "primvars:displayOpacity", "vertex");
    }
  }
  auto material_path = [&](int mi) {
    return mi >= 0 && size_t(mi) < material_paths_.size() ? material_paths_[size_t(mi)]
                                                          : std::string();
  };
  if (!d.variant_materials.empty()) {
    // KHR_materials_variants: the binding lives only in the variants (a
    // local opinion would be stronger than any variant). "<default>" binds
    // the primitive's own material, as glTF does with no variant active.
    API(p, "MaterialBindingAPI");
    PrimVariantSetData set;
    set.name = "materialVariant";
    set.selected = variant_default_;
    for (size_t v = 0; v <= variant_names_.size(); ++v) {
      PrimVariantData opt;
      const int mi = v < variant_names_.size() && d.variant_materials[v] >= 0
                         ? d.variant_materials[v]
                         : material;
      opt.name = v < variant_names_.size() ? variant_names_[v] : variant_default_;
      const std::string mp = material_path(mi);
      if (!mp.empty()) opt.relationships["material:binding"] = {Path(mp)};
      set.variants.push_back(std::move(opt));
    }
    p->meta().variantSets().push_back(std::move(set));
    p->meta().variantSelections().emplace_back("materialVariant", variant_default_);
    p->meta().setVariantSelectionsAuthored();
    ++variant_meshes;
    if (material >= 0 && size_t(material) < material_paths_.size() &&
        m_.materials[material].double_sided)
      Set(p, "doubleSided", Value(true), "bool", true);
  } else if (material >= 0 && size_t(material) < material_paths_.size()) {
    API(p, "MaterialBindingAPI");
    p->set_relationship_targets("material:binding", {Path(material_paths_[size_t(material)])});
    if (m_.materials[material].double_sided) Set(p, "doubleSided", Value(true), "bool", true);
  }
  if (skin && skin->skin >= 0 && d.influences > 0) {
    const size_t nj = skin->remap.size();
    std::vector<int32_t> ji(d.joints.size());
    std::vector<float> jw(d.weights);
    bool dropped = false;
    for (size_t i = 0; i < ji.size(); ++i) {
      if (size_t(d.joints[i]) < nj) {
        ji[i] = skin->remap[size_t(d.joints[i])];
      } else {
        ji[i] = 0;
        dropped |= jw[i] != 0;
        jw[i] = 0;
      }
    }
    if (dropped)
      reader_.Warn("glTF skin joint index out of range on " + path + " (weight dropped)",
                   "gltf.joint_index");
    const size_t inf = size_t(d.influences);
    for (size_t v = 0; v < np; ++v) {  // UsdSkel expects normalized weights
      float sum = 0;
      for (size_t k = 0; k < inf; ++k) sum += std::max(0.0f, jw[v * inf + k]);
      for (size_t k = 0; k < inf; ++k)
        jw[v * inf + k] = sum > 0 ? std::max(0.0f, jw[v * inf + k]) / sum : 0.0f;
    }
    skel::BindMesh(p, skin->path);
    Set(p, "primvars:skel:jointIndices", Value::MakeIntArray(ji), "int[]");
    Set(p, "primvars:skel:jointWeights", Value::MakeFloatArray(jw), "float[]");
    Interpolation(p, "primvars:skel:jointIndices", "vertex", d.influences);
    Interpolation(p, "primvars:skel:jointWeights", "vertex", d.influences);
    const double ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    Set(p, "primvars:skel:geomBindTransform", Value::MakeMatrix4d(ident), "matrix4d");
  }
  if (skin && !d.targets.empty()) {
    skel::BindMesh(p, skin->path);
    std::vector<skel::BlendShape> shapes;
    UniqueNames prims;
    for (const auto& b : skin->blends) {
      if (b.node != node || b.target >= d.targets.size()) continue;
      skel::BlendShape s;
      s.name = b.token;
      s.prim = prims.Get(b.token, "shape");
      const auto& off = d.targets[b.target];
      const auto& nrm = d.target_normals[b.target];
      for (size_t v = 0; v < np; ++v) {
        const bool moved = off[3 * v] != 0 || off[3 * v + 1] != 0 || off[3 * v + 2] != 0;
        const bool turned =
            !nrm.empty() && (nrm[3 * v] != 0 || nrm[3 * v + 1] != 0 || nrm[3 * v + 2] != 0);
        if (!moved && !turned) continue;
        s.point_indices.push_back(int32_t(v));
        s.offsets.insert(s.offsets.end(), {off[3 * v], off[3 * v + 1], off[3 * v + 2]});
        if (!nrm.empty())
          s.normal_offsets.insert(s.normal_offsets.end(), {nrm[3 * v], nrm[3 * v + 1], nrm[3 * v + 2]});
      }
      shapes.push_back(std::move(s));
    }
    if (!shapes.empty() && !skel::AuthorBlendShapes(layer_, path, shapes, err_)) return false;
  }
  return true;
}

bool Importer::BuildSkin(int skin_index, const std::string& path, SkelInfo* out) {
  const tg3_skin& sk = m_.skins[skin_index];
  out->path = path;
  out->skin = skin_index;
  const size_t nj = sk.joints_count;
  std::map<int, size_t> joint_of;  // node -> glTF skin joint index
  for (size_t j = 0; j < nj; ++j) {
    const int node = sk.joints[j];
    if (node < 0 || uint32_t(node) >= m_.nodes_count) return Fail("skin joint out of range");
    if (!joint_of.emplace(node, j).second) return Fail("skin lists a joint twice");
  }
  // Parent joint: nearest ancestor in the skin. USD joints are ordered by
  // depth so that parents come first.
  std::vector<int> gparent(nj, -1), depth(nj, 0);
  for (size_t j = 0; j < nj; ++j) {
    for (int a = parent_[size_t(sk.joints[j])]; a >= 0; a = parent_[size_t(a)]) {
      auto it = joint_of.find(a);
      if (it != joint_of.end()) {
        if (gparent[j] < 0) gparent[j] = int(it->second);
        ++depth[j];
      }
    }
  }
  std::vector<size_t> ord(nj);
  for (size_t j = 0; j < nj; ++j) ord[j] = j;
  std::stable_sort(ord.begin(), ord.end(), [&](size_t a, size_t b) { return depth[a] < depth[b]; });
  out->remap.assign(nj, 0);
  for (size_t k = 0; k < nj; ++k) out->remap[ord[k]] = int(k);
  std::vector<float> ibm;
  size_t comps = 0;
  if (sk.inverse_bind_matrices >= 0) {
    if (!ReadFloats(sk.inverse_bind_matrices, &ibm, &comps, "inverseBindMatrices")) return false;
    if (comps != 16 || ibm.size() < 16 * nj) return Fail("inverseBindMatrices must be MAT4 per joint");
  }
  std::vector<Mat> worlds;
  for (size_t k = 0; k < nj; ++k) {
    const size_t j = ord[k];
    const int node = sk.joints[j];
    out->nodes.push_back(node);
    const std::string name = Str(m_.nodes[node].name);
    out->skeleton.names.push_back(name.empty() ? "joint" + std::to_string(node) : name);
    out->skeleton.parent.push_back(gparent[j] < 0 ? -1 : out->remap[size_t(gparent[j])]);
    // glTF matrices are column-major: the same 16 numbers as a USD row-vector matrix.
    Mat bind = skel::Identity();
    if (!ibm.empty()) {
      Mat inv;
      std::copy(ibm.begin() + long(16 * j), ibm.begin() + long(16 * j + 16), inv.begin());
      if (!skel::Invert(inv, &bind)) {
        reader_.Warn("glTF skin '" + Str(sk.name) + "': singular inverse bind matrix",
                     "gltf.singular_bind");
        bind = world_[size_t(node)];
      }
    }
    out->skeleton.bind.push_back(bind);
    worlds.push_back(world_[size_t(node)]);
  }
  for (size_t k = 0; k < nj; ++k) {
    const int pj = out->skeleton.parent[k];
    if (pj < 0) {
      out->skeleton.rest.push_back(worlds[k]);
      continue;
    }
    Mat inv;
    if (!skel::Invert(worlds[size_t(pj)], &inv)) inv = skel::Identity();
    out->skeleton.rest.push_back(skel::Mul(worlds[k], inv));
  }
  return true;
}

// Joint transforms (relative to the parent joint) and blend shape weights
// of `sk` under the loaded animation, at times_. `animated` tells whether
// the animation moves a joint or a weight of this skeleton.
bool Importer::SampleSkeleton(const SkelInfo& sk, skel::Animation* anim, bool* animated) {
  std::set<int> affecting;  // nodes whose animation moves a joint
  for (int j : sk.nodes)
    for (int a = j; a >= 0; a = parent_[size_t(a)]) affecting.insert(a);
  bool joint_anim = false, weight_anim = false;
  for (const Channel& c : channels_) {
    if (c.path <= 2 && affecting.count(c.node)) joint_anim = true;
    if (c.path == 3)
      for (const auto& b : sk.blends) weight_anim |= b.node == c.node;
  }
  anim->fps = kFps;
  for (const auto& b : sk.blends) {
    anim->blend_shapes.push_back(b.token);
    anim->blend_default.push_back(b.weight);
  }
  *animated = (joint_anim || weight_anim) && !times_.empty();
  if (!*animated) return true;
  const size_t nj = sk.nodes.size();
  if (!reader_.ChargeArray(times_.size(), 40 * nj + 4 * sk.blends.size() + 64, err_))
    return Fail("memory limit");
  for (double t : times_) anim->times.push_back(t * kFps);
  std::vector<Mat> worlds(m_.nodes_count);
  for (size_t k = 0; k < times_.size(); ++k) {
    if (nj) {
      for (int n : order_) {
        if (!affecting.count(n)) continue;
        NodeTRS s;
        NodeLocal(n, times_[k], &s);
        Mat local = TRS(s.t, s.r, s.s);
        worlds[size_t(n)] = parent_[size_t(n)] >= 0
                                ? skel::Mul(local, worlds[size_t(parent_[size_t(n)])])
                                : local;
      }
    }
    std::vector<float> t(3 * nj), r(4 * nj), s(3 * nj);
    for (size_t j = 0; j < nj; ++j) {
      Mat local = worlds[size_t(sk.nodes[j])];
      const int pj = sk.skeleton.parent[j];
      if (pj >= 0) {
        Mat inv;
        if (!skel::Invert(worlds[size_t(sk.nodes[size_t(pj)])], &inv)) inv = skel::Identity();
        local = skel::Mul(local, inv);
      }
      skel::Decompose(local, &t[3 * j], &r[4 * j], &s[3 * j]);
    }
    anim->translations.push_back(std::move(t));
    anim->rotations.push_back(std::move(r));
    anim->scales.push_back(std::move(s));
    if (weight_anim) {
      std::vector<float> w;
      for (const auto& b : sk.blends) {
        float v = b.weight;
        for (int ci : node_channels_[size_t(b.node)]) {
          const Channel& c = channels_[size_t(ci)];
          if (c.path != 3 || b.target >= c.comps) continue;
          std::vector<float> all(c.comps);
          c.Eval(times_[k], all.data());
          v = all[b.target];
        }
        w.push_back(v);
      }
      anim->blend_weights.push_back(std::move(w));
    }
  }
  return Proceed("convert");
}

// Load animation `index` into channels_ / times_ / node_channels_ (replacing
// the previous one).
bool Importer::LoadAnimation(uint32_t index) {
  node_channels_.assign(m_.nodes_count, {});
  channels_.clear();
  times_.clear();
  if (index >= m_.animations_count) return true;
  const tg3_animation& an = m_.animations[index];
  bool approximated = false;
  std::set<float> keys;
  for (uint32_t i = 0; i < an.channels_count; ++i) {
    const tg3_animation_channel& ch = an.channels[i];
    if (ch.target.node < 0 || uint32_t(ch.target.node) >= m_.nodes_count) continue;
    if (ch.sampler < 0 || uint32_t(ch.sampler) >= an.samplers_count)
      return Fail("animation channel sampler out of range");
    Channel c;
    c.node = ch.target.node;
    if (Eq(ch.target.path, "translation")) c.path = 0;
    else if (Eq(ch.target.path, "rotation")) c.path = 1;
    else if (Eq(ch.target.path, "scale")) c.path = 2;
    else if (Eq(ch.target.path, "weights")) c.path = 3;
    else {
      reader_.Warn("glTF animation path '" + Str(ch.target.path) + "' is not imported",
                   "gltf.animation_path");
      continue;
    }
    const tg3_animation_sampler& s = an.samplers[ch.sampler];
    c.interp = Eq(s.interpolation, "STEP") ? 1 : Eq(s.interpolation, "CUBICSPLINE") ? 2 : 0;
    size_t tc = 0, vc = 0;
    if (!ReadFloats(s.input, &c.times, &tc, "animation input") ||
        !ReadFloats(s.output, &c.values, &vc, "animation output"))
      return false;
    if (tc != 1 || c.times.empty()) continue;
    for (size_t k = 1; k < c.times.size(); ++k)
      if (c.times[k] < c.times[k - 1]) return Fail("animation input times are not increasing");
    const size_t keys_n = c.times.size() * (c.interp == 2 ? 3 : 1);
    if (c.path == 3) {
      if (c.values.size() % keys_n) return Fail("animation weights output size mismatch");
      c.comps = c.values.size() / keys_n;
    } else {
      c.comps = c.path == 1 ? 4 : 3;
      if (vc != c.comps || c.values.size() != keys_n * c.comps)
        return Fail("animation output size mismatch");
    }
    approximated |= c.interp != 0;
    for (float t : c.times) keys.insert(t);
    node_channels_[size_t(c.node)].push_back(int(channels_.size()));
    channels_.push_back(std::move(c));
  }
  if (keys.empty()) return true;
  if (approximated && reader_.options.report)
    reader_.options.report->Feature("animation_interpolation", "approximated", source_);
  // Keyframe times plus a kFps grid between them (STEP/CUBICSPLINE and
  // rotations between sparse keys are resampled).
  const double t0 = *keys.begin(), t1 = *keys.rbegin();
  std::vector<double> times(keys.begin(), keys.end());
  for (double f = std::ceil(t0 * kFps - 1e-6); f <= t1 * kFps + 1e-6 && times.size() < 2000000;
       f += 1)
    times.push_back(f / kFps);
  // Keys stored as float seconds land within rounding of a frame: snap them
  // so that time codes are exact frames.
  for (double& t : times) {
    const double frame = std::round(t * kFps);
    if (std::fabs(t * kFps - frame) < 1e-3) t = frame / kFps;
  }
  std::sort(times.begin(), times.end());
  for (double t : times)
    if (times_.empty() || std::fabs(t - times_.back()) * kFps > 1e-4) times_.push_back(t);
  const double nodes = double(std::max<uint32_t>(m_.nodes_count, 1));
  const size_t limit = size_t(std::min(100000.0, std::max(2.0, 2e8 / nodes)));
  if (times_.size() > limit) {
    reader_.Warn("glTF animation resampled to " + std::to_string(limit) + " samples",
                 "gltf.animation_truncated");
    std::vector<double> kept;
    for (size_t k = 0; k < limit; ++k)
      kept.push_back(times_[k * (times_.size() - 1) / (limit - 1)]);
    times_ = std::move(kept);
  }
  return reader_.ChargeArray(times_.size(), 8, err_) || Fail("memory limit");
}

bool Importer::Run() {
  const uint32_t nn = m_.nodes_count;
  // Hierarchy: one parent per node, no cycles.
  parent_.assign(nn, -1);
  for (uint32_t i = 0; i < nn; ++i)
    for (uint32_t c = 0; c < m_.nodes[i].children_count; ++c) {
      const int child = m_.nodes[i].children[c];
      if (child < 0 || uint32_t(child) >= nn) return Fail("node child out of range");
      if (parent_[size_t(child)] >= 0 || child == int(i))
        return Fail("node " + std::to_string(child) + " has more than one parent");
      parent_[size_t(child)] = int(i);
    }
  {
    std::vector<int> state(nn, 0);  // 0 new, 1 on path, 2 done
    for (uint32_t i = 0; i < nn; ++i) {
      std::vector<int> chain;
      int n = int(i);
      while (n >= 0 && state[size_t(n)] == 0) {
        state[size_t(n)] = 1;
        chain.push_back(n);
        n = parent_[size_t(n)];
      }
      if (n >= 0 && state[size_t(n)] == 1) return Fail("node hierarchy has a cycle");
      for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        state[size_t(*it)] = 2;
        order_.push_back(*it);  // parents first
      }
    }
  }
  if (!reader_.ChargeArray(nn, sizeof(Mat) + 64, err_)) return Fail("memory limit");
  world_.assign(nn, skel::Identity());
  for (int n : order_) {
    NodeTRS s;
    NodeLocal(n, -1, &s);
    Mat local = TRS(s.t, s.r, s.s);
    if (m_.nodes[n].has_matrix) std::copy(m_.nodes[n].matrix, m_.nodes[n].matrix + 16, local.begin());
    world_[size_t(n)] = parent_[size_t(n)] >= 0 ? skel::Mul(local, world_[size_t(parent_[size_t(n)])])
                                                : local;
  }
  if (!LoadAnimation(0)) return false;

  // Scene roots: the default scene (or the first), else every parentless node.
  std::vector<int> roots;
  const int scene = m_.default_scene >= 0 ? m_.default_scene : (m_.scenes_count ? 0 : -1);
  if (scene >= 0 && uint32_t(scene) < m_.scenes_count) {
    for (uint32_t i = 0; i < m_.scenes[scene].nodes_count; ++i) {
      const int n = m_.scenes[scene].nodes[i];
      if (n < 0 || uint32_t(n) >= nn) return Fail("scene node out of range");
      if (parent_[size_t(n)] < 0) roots.push_back(n);
    }
    // Other scenes are listed (name and root nodes) in the report: a USD
    // layer has one stage, the default scene's.
    for (uint32_t k = 0; k < m_.scenes_count; ++k) {
      if (int(k) == scene) continue;
      Json nodes = Json::array();
      for (uint32_t i = 0; i < m_.scenes[k].nodes_count; ++i)
        nodes.push_back(int64_t(m_.scenes[k].nodes[i]));
      const std::string label = Str(m_.scenes[k].name);
      if (!reader_.Unsupported("glTF scene " + std::to_string(k) + " ('" + label +
                                   "') is not imported; the layer holds the default scene " +
                                   std::to_string(scene),
                               "gltf.extra_scenes", "scenes", source_, 0,
                               Json{{"scene", uint64_t(k)}, {"name", label}, {"nodes", nodes}}.dump(),
                               "json"))
        return Fail(reader_.failure);
    }
  } else {
    for (uint32_t i = 0; i < nn; ++i)
      if (parent_[i] < 0) roots.push_back(int(i));
  }
  // Nodes of the scene, parents first.
  std::vector<int> scene_nodes;
  std::vector<char> in_scene(nn, 0);
  for (int r : roots) {
    std::vector<int> stack{r};
    while (!stack.empty()) {
      const int n = stack.back();
      stack.pop_back();
      if (in_scene[size_t(n)]) continue;
      in_scene[size_t(n)] = 1;
      scene_nodes.push_back(n);
      for (uint32_t c = m_.nodes[n].children_count; c-- > 0;) stack.push_back(m_.nodes[n].children[c]);
    }
  }
  // Skeletons: one per skin used by a scene mesh node; unskinned morphed
  // meshes share a joint-less one.
  std::map<int, size_t> skel_of_skin;
  std::vector<SkelInfo> skels;
  int morph_skel = -1;
  std::set<std::string> tokens;
  UniqueNames skel_names;
  for (int n : scene_nodes) {
    const tg3_node& node = m_.nodes[n];
    if (node.mesh < 0 || uint32_t(node.mesh) >= m_.meshes_count) continue;
    const tg3_mesh& mesh = m_.meshes[node.mesh];
    size_t targets = 0;
    for (uint32_t k = 0; k < mesh.primitives_count; ++k)
      targets = std::max<size_t>(targets, mesh.primitives[k].targets_count);
    int si = -1;
    if (node.skin >= 0 && uint32_t(node.skin) < m_.skins_count) {
      auto it = skel_of_skin.find(node.skin);
      if (it == skel_of_skin.end()) {
        SkelInfo info;
        const std::string name = Str(m_.skins[node.skin].name);
        if (!BuildSkin(node.skin, "/World/Skeletons/" +
                                      skel_names.Get(name, "skin" + std::to_string(node.skin)),
                       &info))
          return false;
        it = skel_of_skin.emplace(node.skin, skels.size()).first;
        skels.push_back(std::move(info));
      }
      si = int(it->second);
    } else if (node.skin >= 0) {
      return Fail("node skin out of range");
    } else if (targets) {
      if (morph_skel < 0) {
        morph_skel = int(skels.size());
        SkelInfo info;
        info.path = "/World/Skeletons/" + skel_names.Get("Morph", "Morph");
        skels.push_back(std::move(info));
      }
      si = morph_skel;
    }
    if (si < 0 || !targets) continue;
    // Channel tokens: mesh extras.targetNames when given, unique in the scene.
    std::vector<std::string> names(targets);
    if (mesh.ext.extras) {
      const tg3_value* tn = Member(mesh.ext.extras, "targetNames");
      for (uint32_t k = 0; tn && tn->type == TG3_VALUE_ARRAY && k < tn->array_count && k < targets; ++k)
        if (tn->array_data[k].type == TG3_VALUE_STRING) names[k] = Str(tn->array_data[k].string_val);
    }
    for (size_t k = 0; k < targets; ++k) {
      const std::string base = Identifier(names[k], "target" + std::to_string(k));
      std::string token = base;
      for (int s = 2; tokens.count(token); ++s) token = base + "_" + std::to_string(s);
      tokens.insert(token);
      float w = 0;
      if (k < node.weights_count) w = float(node.weights[k]);
      else if (k < mesh.weights_count) w = float(mesh.weights[k]);
      skels[size_t(si)].blends.push_back({n, k, token, w});
    }
  }
  const bool skinned = !skels.empty();

  if (!Proceed("convert")) return false;
  layer_->meta().defaultPrim = "World";
  layer_->meta().defaultPrim_set = true;
  const bool zup = reader_.options.up_axis_explicit && reader_.options.up_axis == "Z";
  layer_->meta().upAxis = zup ? "Z" : "Y";
  layer_->meta().upAxis_set = true;
  layer_->meta().metersPerUnit = 1.0;
  layer_->meta().metersPerUnit_set = true;
  layer_->reserve(8 + scene_nodes.size() * 4 + m_.materials_count * 12 + skels.size() * 2);
  PrimSpec* world = Define(layer_, "/World", skinned ? "SkelRoot" : "Xform");
  if (!world) return Fail("cannot define /World");
  world->meta().kind() = "component";
  if (zup) {  // glTF is Y-up: +90 degrees about X maps +Y to +Z
    Set(world, "xformOp:rotateX", Value(90.0f), "float");
    Set(world, "xformOpOrder", Value::MakeTokenArray({std::string("xformOp:rotateX")}), "token[]",
        true);
  }
  UniqueNames& top = children_["/World"];
  top.used.insert("Materials");
  top.used.insert("Prototypes");
  top.used.insert("Skeletons");
  top.used.insert("Skinned");

  // KHR_materials_variants: the document's variant names, as variant
  // identifiers (unique), plus a name for "no variant" (default materials).
  if (const tg3_value* mv = Extension(m_.ext, "KHR_materials_variants")) {
    const tg3_value* list = Member(mv, "variants");
    UniqueNames names;
    names.used.insert("default");
    for (uint32_t i = 0; list && list->type == TG3_VALUE_ARRAY && i < list->array_count; ++i) {
      const tg3_value* nm = Member(&list->array_data[i], "name");
      variant_names_.push_back(names.Get(
          nm && nm->type == TG3_VALUE_STRING ? Str(nm->string_val) : std::string(),
          "variant" + std::to_string(i)));
    }
    names.used.erase("default");
    variant_default_ = names.Get("default", "default");
  }
  // Materials.
  {
    UniqueNames names;
    for (uint32_t i = 0; i < m_.materials_count; ++i) {
      const std::string path =
          "/World/Materials/" + names.Get(Str(m_.materials[i].name), "material" + std::to_string(i));
      material_paths_.push_back(path);
      if (!AuthorMaterial(int(i), path)) return false;
      ++material_count;
    }
  }
  // Meshes used by several unskinned scene nodes are authored once, as a
  // prototype under the abstract (class) /World/Prototypes, and each node
  // gets an instanceable prim with an internal reference to it. Meshes with
  // morph targets stay per node (their blend shape weights and skeleton
  // binding are per node).
  std::map<int, int> mesh_users;
  for (int n : scene_nodes) {
    const tg3_node& node = m_.nodes[n];
    if (node.mesh < 0 || uint32_t(node.mesh) >= m_.meshes_count || node.skin >= 0) continue;
    const tg3_mesh& mesh = m_.meshes[node.mesh];
    bool morphed = false;
    for (uint32_t k = 0; k < mesh.primitives_count; ++k) morphed |= mesh.primitives[k].targets_count > 0;
    if (!morphed) ++mesh_users[node.mesh];
  }
  std::map<int, std::string> prototypes;  // mesh -> prototype path
  UniqueNames prototype_names;
  size_t instances = 0;
  // Mesh prims of `mesh`'s primitives under `parent` (names unique there).
  auto author_primitives = [&](int mesh_index, const std::string& parent, const std::string& label,
                               const SkelInfo* sk, int n) {
    const tg3_mesh& mesh = m_.meshes[mesh_index];
    for (uint32_t k = 0; k < mesh.primitives_count; ++k) {
      PrimData d;
      bool skip = false;
      const std::string where = "mesh " + std::to_string(mesh_index) + " primitive " + std::to_string(k);
      if (!ReadPrimitive(mesh.primitives[k], where, &d, &skip)) return false;
      if (skip) continue;
      const std::string name = children_[parent].Get(
          mesh.primitives_count > 1 ? label + "_" + std::to_string(k) : label, "mesh");
      if (!AuthorMesh(parent + "/" + name, d, mesh.primitives[k].material, sk, n, k)) return false;
    }
    return true;
  };
  // Node hierarchy and attachments.
  node_path_.assign(nn, std::string());
  std::vector<std::pair<int, std::string>> skinned_nodes;
  for (int r : roots)
    node_path_[size_t(r)] = "/World/" + top.Get(Str(m_.nodes[r].name), "node" + std::to_string(r));
  for (int n : scene_nodes) {
    const tg3_node& node = m_.nodes[n];
    const std::string label = Str(node.name);
    const std::string path = node_path_[size_t(n)];
    // Child nodes claim their names before the attachments do.
    for (uint32_t c = 0; c < node.children_count; ++c) {
      const int child = node.children[c];
      node_path_[size_t(child)] =
          path + "/" + children_[path].Get(Str(m_.nodes[child].name), "node" + std::to_string(child));
    }
    PrimSpec* p = Define(layer_, path, "Xform");
    if (!p) return Fail("cannot define node " + path);
    if (!label.empty() && Identifier(label, "") != path.substr(path.rfind('/') + 1))
      p->meta().displayName() = label;
    if (!AuthorNodeXform(n, p)) return false;
    if (node.camera >= 0 && uint32_t(node.camera) < m_.cameras_count)
      AuthorCamera(node.camera, path + "/" + children_[path].Get(Str(m_.cameras[node.camera].name), "camera"));
    if (node.light >= 0 && uint32_t(node.light) < m_.lights_count)
      AuthorLight(node.light, path + "/" + children_[path].Get(Str(m_.lights[node.light].name), "light"));
    if (node.mesh < 0) continue;
    if (uint32_t(node.mesh) >= m_.meshes_count) return Fail("node mesh out of range");
    if (node.skin >= 0) {
      skinned_nodes.emplace_back(n, label);
      continue;
    }
    const tg3_mesh& mesh = m_.meshes[node.mesh];
    const SkelInfo* sk = morph_skel >= 0 ? &skels[size_t(morph_skel)] : nullptr;
    const std::string mesh_label = Str(mesh.name).empty() ? "mesh" : Str(mesh.name);
    if (mesh_users[node.mesh] > 1) {
      auto proto = prototypes.find(node.mesh);
      if (proto == prototypes.end()) {
        if (layer_->define_prim_at_path("/World/Prototypes", "Scope", PrimSpecifier::Class) ==
            UINT32_MAX)
          return Fail("cannot define /World/Prototypes");
        const std::string pp = "/World/Prototypes/" +
                               prototype_names.Get(mesh_label, "mesh" + std::to_string(node.mesh));
        if (!Define(layer_, pp, "Xform")) return Fail("cannot define " + pp);
        if (!author_primitives(node.mesh, pp, mesh_label, nullptr, n)) return false;
        proto = prototypes.emplace(node.mesh, pp).first;
      }
      const std::string ip = path + "/" + children_[path].Get(mesh_label, "mesh");
      PrimSpec* inst = Define(layer_, ip, "Xform");
      if (!inst) return Fail("cannot define " + ip);
      inst->meta().references = std::vector<std::string>{"<" + proto->second + ">"};
      ArcListOp& arc = inst->meta().ensure_arc_edits().references;
      arc = ArcListOp();
      arc.authored = true;
      inst->meta().instanceable = true;
      inst->meta().instanceable_authored = true;
      ++instances;
    } else if (!author_primitives(node.mesh, path, mesh_label, sk, n)) {
      return false;
    }
    if (!Proceed("convert")) return false;
  }
  // Skinned meshes: glTF ignores the mesh node's transform (joints place the
  // vertices), so they live under /World/Skinned with the skeletons at the
  // identity.
  for (const auto& sn : skinned_nodes) {
    const tg3_node& node = m_.nodes[sn.first];
    const tg3_mesh& mesh = m_.meshes[node.mesh];
    const SkelInfo& sk = skels[skel_of_skin[node.skin]];
    const std::string base = "/World/Skinned";
    const std::string label = sn.second.empty() ? Str(mesh.name) : sn.second;
    for (uint32_t k = 0; k < mesh.primitives_count; ++k) {
      PrimData d;
      bool skip = false;
      const std::string where = "mesh " + std::to_string(node.mesh) + " primitive " + std::to_string(k);
      if (!ReadPrimitive(mesh.primitives[k], where, &d, &skip)) return false;
      if (skip) continue;
      const std::string name = children_[base].Get(
          mesh.primitives_count > 1 ? label + "_" + std::to_string(k) : label, "mesh");
      if (!Define(layer_, base, "Scope")) return Fail("cannot define " + base);
      if (!AuthorMesh(base + "/" + name, d, mesh.primitives[k].material, &sk, sn.first, k))
        return false;
    }
  }
  // Skeletons and their animation (joints sampled at times_).
  std::vector<double> tc;
  for (double t : times_) tc.push_back(t * kFps);
  const size_t primary_samples = times_.size();
  for (SkelInfo& sk : skels) {
    skel::Animation anim;
    bool animated = false;
    if (!SampleSkeleton(sk, &anim, &animated)) return false;
    const bool has_anim = animated || !anim.blend_shapes.empty();
    if (!skel::AuthorSkeleton(layer_, sk.path, sk.skeleton, has_anim ? &anim : nullptr, err_))
      return false;
  }
  // Further animations: each becomes one more SkelAnimation beside the bound
  // Anim of every skeleton it moves (point skel:animationSource at it to
  // play it). Their node (non-joint) transforms cannot be layered on the
  // xformOps and are reported.
  std::map<std::string, UniqueNames> anim_names;
  size_t extra_clips = 0;
  for (uint32_t ai = 1; ai < m_.animations_count; ++ai) {
    if (!LoadAnimation(ai)) return false;
    const std::string label = Str(m_.animations[ai].name);
    std::set<int> moved;  // nodes with TRS channels
    for (const Channel& c : channels_)
      if (c.path <= 2) moved.insert(c.node);
    std::set<int> covered;
    Json clips = Json::array();
    for (SkelInfo& sk : skels) {
      skel::Animation anim;
      bool animated = false;
      if (!SampleSkeleton(sk, &anim, &animated)) return false;
      for (int j : sk.nodes)
        for (int a = j; a >= 0; a = parent_[size_t(a)]) covered.insert(a);
      if (!animated) continue;
      UniqueNames& names = anim_names[sk.path];
      names.used.insert("Anim");
      const std::string path = sk.path + "/" + names.Get(label, "Anim" + std::to_string(ai));
      if (!skel::AuthorSkelAnimation(layer_, path, sk.skeleton, anim, err_)) return false;
      if (!label.empty()) {
        PrimSpec* a = layer_->prim_at_path_mutable(path);
        if (a && label != path.substr(path.rfind('/') + 1))
          a->meta().displayName() = label;
      }
      clips.push_back(path);
      ++extra_clips;
    }
    size_t lost = 0;
    for (int n : moved) lost += covered.count(n) ? 0 : 1;
    if (lost || clips.empty()) {
      if (!reader_.Unsupported(
              "glTF animation " + std::to_string(ai) + " ('" + label + "'): " +
                  (clips.empty() ? std::string("not imported")
                                 : "node transforms not imported (" + std::to_string(lost) +
                                       " nodes); joints and weights imported as SkelAnimation") +
                  "; only the first animation drives the xformOps",
              "gltf.extra_animations", "animations", source_, 0,
              Json{{"animation", uint64_t(ai)}, {"name", label}, {"nodes", uint64_t(lost)},
                   {"clips", clips}}
                  .dump(),
              "json", !clips.empty()))
        return Fail(reader_.failure);
    } else if (reader_.options.report) {
      reader_.options.report->Feature("animations", "imported", source_);
    }
  }
  if (!tc.empty()) {
    auto& meta = layer_->meta();
    meta.timeCodesPerSecond = kFps;
    meta.timeCodesPerSecond_set = true;
    meta.startTimeCode = tc.front();
    meta.startTimeCode_set = true;
    meta.endTimeCode = tc.back();
    meta.endTimeCode_set = true;
  }
  if (auto* report = reader_.options.report.get()) {
    report->counts["nodes"] = uint64_t(scene_nodes.size());
    report->counts["meshes"] = uint64_t(mesh_prims);
    report->counts["materials"] = uint64_t(material_count);
    report->counts["textures"] = uint64_t(texture_count);
    report->counts["skeletons"] = uint64_t(skels.size());
    report->counts["instances"] = uint64_t(instances);
    report->counts["prototypes"] = uint64_t(prototypes.size());
    if (!variant_names_.empty()) {
      report->counts["material_variants"] = uint64_t(variant_names_.size());
      report->counts["material_variant_meshes"] = uint64_t(variant_meshes);
    }
    report->counts["animation_samples"] = uint64_t(primary_samples);
    report->counts["animations"] = uint64_t(m_.animations_count);
    report->counts["scenes"] = uint64_t(m_.scenes_count);
    report->counts["animation_clips"] = uint64_t(extra_clips);
  }
  return true;
}

// tinygltf allocations are charged to the importer's memory budget.
void* TgAlloc(size_t n, void* ud) {
  auto* r = static_cast<ia::Reader*>(ud);
  std::string why;
  if (!r->Charge(n, &why)) return nullptr;
  void* p = std::malloc(n ? n : 1);
  if (!p) r->bytes -= n;
  return p;
}
void* TgRealloc(void* p, size_t old_size, size_t n, void* ud) {
  auto* r = static_cast<ia::Reader*>(ud);
  std::string why;
  if (n > old_size && !r->Charge(n - old_size, &why)) return nullptr;
  void* q = std::realloc(p, n ? n : 1);
  if (!q) {
    if (n > old_size) r->bytes -= n - old_size;
    return nullptr;
  }
  if (n < old_size) r->bytes -= std::min(r->bytes, old_size - n);
  return q;
}
void TgFree(void* p, size_t n, void* ud) {
  auto* r = static_cast<ia::Reader*>(ud);
  std::free(p);
  r->bytes -= std::min(r->bytes, n);
  r->reported_bytes = std::min(r->reported_bytes, r->bytes);
}
struct TgFs {
  ia::Reader* reader;
  std::string anchor, error;
};
// External buffers: the URI (tinygltf already rejected absolute paths) is
// percent-decoded, confined to the .gltf directory and read through the
// importer's hooks.
int32_t TgReadFile(uint8_t** out, uint64_t* size, const char* path, uint32_t len, void* ud) {
  auto* fs = static_cast<TgFs*>(ud);
  std::vector<uint8_t> bytes;
  std::string resolved, why;
  std::string confined;
  if (!ConfineURI(PercentDecode(std::string(path, len)), fs->reader->options, &confined, &why) ||
      !fs->reader->Read(confined, fs->anchor, &bytes, &resolved, &why)) {
    fs->error = why;
    return 0;
  }
  *out = static_cast<uint8_t*>(std::malloc(bytes.empty() ? 1 : bytes.size()));
  if (!*out) return 0;
  if (!bytes.empty()) std::memcpy(*out, bytes.data(), bytes.size());
  *size = bytes.size();
  return 1;
}
void TgFreeFile(uint8_t* data, uint64_t size, void* ud) {
  auto* r = static_cast<TgFs*>(ud)->reader;
  std::free(data);
  // The arena holds its own copy: release the read's charge.
  r->bytes -= std::min<size_t>(r->bytes, size_t(size));
  r->reported_bytes = std::min(r->reported_bytes, r->bytes);
}
}  // namespace

bool IsGLBData(const uint8_t* data, size_t size) {
  return data && size >= 4 && std::memcmp(data, "glTF", 4) == 0;
}

bool IsGLTFIdentifier(const std::string& identifier) {
  std::string s = identifier;
  if (!s.empty() && s.back() == ']') s.pop_back();
  const size_t dot = s.rfind('.');
  if (dot == std::string::npos) return false;
  std::string ext = s.substr(dot + 1);
  for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
  return ext == "gltf" || ext == "glb";
}

std::shared_ptr<Layer> LoadGLTFLayerFromMemory(const std::string& source, const uint8_t* data,
                                               size_t size,
                                               const tydra::import_asset::Options& options,
                                               std::string* warn, std::string* err) {
  auto effective = options;
  ia::ImportSession session(&effective, source, "gltf", err);
  effective.report->format = "gltf";
  effective.report->input_bytes = size;
  if ((!data && size) || size > options.max_input || size > options.max_memory) {
    if (err) *err = !data && size ? "Null glTF data" : "glTF input limit exceeded";
    return nullptr;
  }
  if (effective.up_axis != "Y" && effective.up_axis != "Z") {
    if (err) *err = "up_axis must be Z or Y";
    return nullptr;
  }
  ia::Reader reader(effective);
  reader.root_source = source;
  reader.allow_unanchored = !source.empty();
  if (!reader.Charge(size, err)) return nullptr;
  if (effective.progress && !effective.progress("parse", reader.bytes, effective.max_memory)) {
    if (err) *err = "Import cancelled";
    return nullptr;
  }
  tg3_parse_options opts;
  tg3_parse_options_init(&opts);
  opts.images_as_is = 1;
  opts.borrow_input_buffers = 1;  // `data` outlives the model
  opts.memory.memory_budget = effective.max_memory;
  opts.memory.allocator.alloc = TgAlloc;
  opts.memory.allocator.realloc = TgRealloc;
  opts.memory.allocator.free = TgFree;
  opts.memory.allocator.user_data = &reader;
  TgFs fs{&reader, source, {}};
  opts.fs.read_file = TgReadFile;
  opts.fs.free_file = TgFreeFile;
  opts.fs.user_data = &fs;
  opts.max_external_file_size = effective.max_input;
  opts.allow_parent_uri_segments = 1;  // confined by ConfineURI (TgReadFile)
  struct Model {
    tg3_model model{};
    tg3_error_stack errors{};
    Model() { tg3_error_stack_init(&errors); }
    ~Model() {
      tg3_error_stack_free(&errors);  // messages live in the model arena: free first
      tg3_model_free(&model);
    }
  } parsed;
  const tg3_error_code code =
      IsGLBData(data, size)
          ? tg3_parse_glb(&parsed.model, &parsed.errors, data, size, nullptr, 0, &opts)
          : tg3_parse(&parsed.model, &parsed.errors, data, size, nullptr, 0, &opts);
  std::string first_error;
  for (uint32_t i = 0; i < parsed.errors.count; ++i) {
    const tg3_error_entry& e = parsed.errors.entries[i];
    std::string msg = e.message ? e.message : "error";
    if (e.json_path) msg += std::string(" (") + e.json_path + ")";
    if (e.severity == TG3_SEVERITY_ERROR) {
      if (e.code == TG3_ERR_OUT_OF_MEMORY) first_error = "memory budget exceeded (import memory limit)";
      else if (first_error.empty()) first_error = msg;
    } else {
      reader.Warn("glTF: " + msg, "gltf.parse_warning");
    }
  }
  if (code != TG3_OK || parsed.errors.has_error) {
    if (err) {
      if (!reader.failure.empty()) *err = reader.failure;
      else if (!fs.error.empty()) *err = "glTF: " + fs.error;
      else *err = "glTF: " + (first_error.empty() ? "parse error " + std::to_string(int(code)) : first_error);
    }
    if (effective.report)
      effective.report->Diagnostic("error", "gltf.parse_error", err ? *err : first_error, source);
    return nullptr;
  }
  const tg3_model& m = parsed.model;
  // Extensions: required ones the importer cannot map make the result wrong.
  for (uint32_t i = 0; i < m.extensions_required_count; ++i) {
    const std::string name = Str(m.extensions_required[i]);
    if (Supported(name)) continue;
    if (effective.report) {
      effective.report->Feature("extension", "rejected", source);
      effective.report->Diagnostic("error", "gltf.unsupported_extension",
                                   "Required glTF extension " + name + " is not supported", source);
    }
    if (err) *err = "glTF: required extension " + name + " is not supported";
    return nullptr;
  }
  for (uint32_t i = 0; i < m.extensions_used_count; ++i) {
    const std::string name = Str(m.extensions_used[i]);
    if (Supported(name)) continue;
    if (!reader.Unsupported("glTF extension " + name + " is not imported",
                            "gltf.unsupported_extension", name.c_str(), source, 0,
                            Json{{"extension", name}}.dump(), "json")) {
      if (err) *err = reader.failure;
      return nullptr;
    }
  }
  auto layer = std::make_shared<Layer>();
  Importer importer(reader, m, source, layer.get(), err);
  if (!importer.Run()) {
    if (err && err->empty()) *err = reader.failure.empty() ? "glTF import failed" : reader.failure;
    return nullptr;
  }
  if (!importer.assets->by_identifier.empty()) layer->meta().imported_assets = importer.assets;
  if (!reader.preserved.empty()) {
    layer->meta().customLayerData = Value::MakeDictionary();
    layer->meta().customLayerData.as_dictionary()->set("lightusdImportUnsupported",
                                                       Value(reader.preserved.dump()));
    layer->meta().customLayerData_set = true;
  }
  if (warn) *warn += reader.warnings;
  session.Succeed();
  return layer;
}

std::shared_ptr<Layer> LoadGLTFLayerFromFile(const std::string& source,
                                             const tydra::import_asset::Options& options,
                                             std::string* warn, std::string* err) {
  auto effective = options;
  ia::ImportSession session(&effective, source, "gltf", err);
  ia::Reader reader(effective);
  // Mapped (not copied) when no resolver hooks are set.
  ia::MappedAsset asset;
  std::string resolved;
  if (!reader.Map(source, "", &asset, &resolved, err)) return nullptr;
  auto layer = LoadGLTFLayerFromMemory(resolved, asset.data(), asset.size(), effective, warn, err);
  if (layer) session.Succeed();
  return layer;
}

}  // namespace lightusd
