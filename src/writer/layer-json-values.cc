// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#include "writer/layer-json-internal.hh"
#include "types/type-info.hh"
#include "types/value.hh"
#include <cmath>
#include <utility>
namespace tn = lightusd;
#include "parser/lexer.hh"
#include "parser/value-parser.hh"
#include "writer/value-printer.hh"

namespace lightusd {
namespace layer_json_detail {
bool ParseLayerJSONValue(const minijson::Value& encoded,
                         const std::string& type_name, tn::Value* out,
                         bool* is_array, std::string* error) {
  if (!encoded.is_string() || !out || !is_array) {
    if (error) *error = "Layer JSON attribute value must be canonical USD text";
    return false;
  }
  bool array = false;
  const tn::TypeId type = tn::ParseTypeName(type_name, array);
  if (type == tn::TypeId::Invalid) {
    if (error) *error = "Unsupported Layer JSON attribute type: " + type_name;
    return false;
  }
  const std::string text = encoded.get_string();
  tn::Lexer lexer(text.data(), text.size());
  tn::ParseResult parsed = array ? tn::ParseArrayValue(lexer, type)
                                 : tn::ParseValue(lexer, type);
  if (!parsed.success || lexer.peek().type != tn::TokenType::Eof) {
    if (error) *error = parsed.error.empty()
        ? "Trailing tokens in Layer JSON attribute value" : parsed.error;
    return false;
  }
  *out = std::move(parsed.value);
  *is_array = array;
  return true;
}

bool FormatJSONMetadataUSDValue(const minijson::Value& encoded, bool tuple,
                                std::string* out) {
  if (!out) return false;
  if (encoded.is_array()) {
    out->push_back(tuple ? '(' : '[');
    bool first = true;
    for (const minijson::Value& item : encoded) {
      if (!first) out->append(", ");
      first = false;
      if (!FormatJSONMetadataUSDValue(item, tuple, out)) return false;
    }
    out->push_back(tuple ? ')' : ']');
    return true;
  }
  if (encoded.is_object()) return false;
  out->append(encoded.dump());
  return true;
}

namespace {
bool IsStringBacked(tn::TypeId type) {
  return type == tn::TypeId::String || type == tn::TypeId::Token ||
         type == tn::TypeId::AssetPath || type == tn::TypeId::PathExpression;
}

bool IsIntegerType(tn::TypeId type) {
  return type == tn::TypeId::Int || type == tn::TypeId::UInt ||
         type == tn::TypeId::Int64 || type == tn::TypeId::UInt64 ||
         type == tn::TypeId::UChar;
}

// The payload of a typed record (or of a scalar with a type hint), read as
// `type`. Text goes into the value directly: JSON and USD escapes differ.
bool ParseTypedPayload(const minijson::Value& payload, tn::TypeId type,
                       bool is_array, tn::Value* out) {
  if (IsStringBacked(type)) {
    if (!is_array) {
      if (!payload.is_string()) return false;
      *out = tn::Value::MakeStringLike(payload.get_string(), type);
      return true;
    }
    if (!payload.is_array()) return false;
    std::vector<std::string> items;
    items.reserve(payload.size());
    for (const minijson::Value& item : payload) {
      if (!item.is_string()) return false;
      items.push_back(item.get_string());
    }
    *out = tn::Value::MakeStringLikeArray(items, type);
    return true;
  }
  std::string text;
  const bool compound = tn::GetComponentCount(type) > 1;
  if (is_array) {
    if (!payload.is_array()) return false;
    text.push_back('[');
    bool first = true;
    for (const minijson::Value& item : payload) {
      if (!first) text.append(", ");
      first = false;
      if (!FormatJSONMetadataUSDValue(item, compound, &text)) return false;
    }
    text.push_back(']');
  } else if (!FormatJSONMetadataUSDValue(payload, compound, &text)) {
    return false;
  }
  tn::Lexer lexer(text.data(), text.size());
  tn::ParseResult parsed = is_array ? tn::ParseArrayValue(lexer, type)
                                    : tn::ParseValue(lexer, type);
  if (!parsed.success || lexer.peek().type != tn::TokenType::Eof) return false;
  *out = std::move(parsed.value);
  return true;
}
}  // namespace

bool ParseLayerJSONMetadataValue(const minijson::Value& encoded,
                                tn::Value* out, size_t depth,
                                size_t* value_count,
                                const minijson::Value* types) {
  if (!out || !value_count || depth > 64 || ++*value_count > 1000000)
    return false;
  // A type hint applies while the value still fits it; an edited value falls
  // back to its plain JSON meaning.
  if (types && types->is_string() &&
      (encoded.is_number() || encoded.is_string())) {
    bool hint_array = false;
    const tn::TypeId hint = tn::ParseTypeName(types->get_string(), hint_array);
    if (hint != tn::TypeId::Invalid && !hint_array &&
        IsStringBacked(hint) == encoded.is_string() &&
        ParseTypedPayload(encoded, hint, false, out) &&
        // USD parsing would truncate a fraction or an out-of-range integer.
        (!IsIntegerType(hint) || ValueJSON(*out).dump() == encoded.dump()))
      return true;
  }
  if (encoded.is_boolean()) {
    *out = tn::Value(encoded.get_bool());
    return true;
  }
  if (encoded.is_number_integer()) {
    if (encoded.is_number_unsigned())
      *out = tn::Value(encoded.get_uint64());
    else
      *out = tn::Value(encoded.get_int64());
    return true;
  }
  if (encoded.is_number()) {
    *out = tn::Value(encoded.get_double());
    return true;
  }
  if (encoded.is_string()) {
    *out = tn::Value(encoded.get_string());
    return true;
  }
  if (encoded.is_object() && encoded["type"].is_string() &&
      encoded.contains("value")) {
    const std::string type_name = encoded["type"].get_string();
    bool is_array = false;
    const tn::TypeId type = tn::ParseTypeName(type_name, is_array);
    if (type == tn::TypeId::Invalid) return false;
    // Legacy typed asset metadata uses an object payload. The core Value
    // stores the authored path; resolvedPath is a transient resolver hint.
    if (type == tn::TypeId::AssetPath && !is_array) {
      const minijson::Value& asset = encoded["value"];
      if (!asset.is_object() ||
          (asset.contains("assetPath") && !asset["assetPath"].is_string()) ||
          (asset.contains("resolvedPath") && !asset["resolvedPath"].is_string()))
        return false;
      *out = tn::Value::MakeAssetPath(asset["assetPath"].is_string()
          ? asset["assetPath"].get_string() : std::string());
      return true;
    }
    if (type == tn::TypeId::Dictionary && !is_array) {
      const minijson::Value& members = encoded["value"];
      if (!members.is_object()) return false;
      tn::Dict dict;
      const auto* items = members.object_items();
      if (!items) return false;
      for (const auto& member : *items) {
        if (!member.value().is_object() ||
            !member.value()["type"].is_string() ||
            !member.value().contains("value")) return false;
        tn::Value child;
        if (!ParseLayerJSONMetadataValue(member.value(), &child, depth + 1,
                                         value_count)) return false;
        dict.set(member.key, std::move(child));
      }
      dict.set_typed_json_wrapper(true);
      *out = tn::Value::MakeDictionary(std::move(dict));
      return true;
    }
    // Canonical USD text accompanies payloads that JSON cannot express.
    if (encoded["text"].is_string()) {
      bool text_array = false;
      return ParseLayerJSONValue(encoded["text"], type_name, out, &text_array,
                                 nullptr);
    }
    return ParseTypedPayload(encoded["value"], type, is_array, out);
  }
  if (!encoded.is_object()) return false;
  tn::Dict dict;
  const auto* items = encoded.object_items();
  if (!items) return false;
  for (const auto& item : *items) {
    tn::Value value;
    const minijson::Value* member_types =
        types && types->is_object() ? types->find(item.key) : nullptr;
    if (!ParseLayerJSONMetadataValue(item.value(), &value, depth + 1,
                                     value_count, member_types)) return false;
    dict.set(item.key, std::move(value));
  }
  *out = tn::Value::MakeDictionary(std::move(dict));
  return true;
}

minijson::Value LayerMetadataPayloadJSON(tn::ValueView value) {
  minijson::Value flat = ValueJSON(value);
  if (flat.is_null() && !value.is_array()) {
    if (value.type_id() == tn::TypeId::Half) {
      float number = 0.0f;
      if (value.to_float(&number))
        return std::isfinite(number) ? minijson::Value(number)
                                     : minijson::Value();
    }
    const float* floats = nullptr;
    const double* doubles = nullptr;
    const int32_t* ints = nullptr;
    const uint32_t* uints = nullptr;
    float half_lanes[4] = {};
    switch (value.type_id()) {
      case tn::TypeId::Int2: ints = value.as_int2(); break;
      case tn::TypeId::Int3: ints = value.as_int3(); break;
      case tn::TypeId::Int4: ints = value.as_int4(); break;
      case tn::TypeId::UInt2:
      case tn::TypeId::UInt3:
      case tn::TypeId::UInt4:
        uints = static_cast<const uint32_t*>(value.raw_data()); break;
      case tn::TypeId::Texcoord3f:
        floats = static_cast<const float*>(value.raw_data()); break;
      case tn::TypeId::Texcoord3d:
        doubles = static_cast<const double*>(value.raw_data()); break;
      case tn::TypeId::Half2:
      case tn::TypeId::Texcoord2h:
        if (value.to_float2(half_lanes)) floats = half_lanes;
        break;
      case tn::TypeId::Half3:
      case tn::TypeId::Point3h:
      case tn::TypeId::Vector3h:
      case tn::TypeId::Normal3h:
      case tn::TypeId::Color3h:
      case tn::TypeId::Texcoord3h:
        if (value.to_float3(half_lanes)) floats = half_lanes;
        break;
      case tn::TypeId::Half4:
      case tn::TypeId::Color4h:
      case tn::TypeId::Quath:
        if (value.to_float4(half_lanes)) floats = half_lanes;
        break;
      case tn::TypeId::Matrix2f: floats = value.as_matrix2f(); break;
      case tn::TypeId::Matrix3f: floats = value.as_matrix3f(); break;
      case tn::TypeId::Matrix2d: doubles = value.as_matrix2d(); break;
      case tn::TypeId::Matrix3d: doubles = value.as_matrix3d(); break;
      default: break;
    }
    if (floats || doubles || ints || uints) {
      flat = minijson::Value::array();
      for (size_t i = 0; i < tn::GetComponentCount(value.type_id()); ++i) {
        if (ints) {
          flat.push_back(ints[i]);
        } else if (uints) {
          flat.push_back(uints[i]);
        } else {
          const double number = floats ? floats[i] : doubles[i];
          flat.push_back(std::isfinite(number)
              ? minijson::Value(number) : minijson::Value());
        }
      }
    }
  }
  if (!flat.is_array()) return flat;
  const size_t components = tn::GetComponentCount(value.type_id());
  if (components <= 1) return flat;
  const size_t count = value.is_array() ? value.array_size() : 1;
  if (count > flat.size() / components ||
      count * components != flat.size()) return flat;
  size_t matrix_width = 0;
  switch (value.type_id()) {
    case tn::TypeId::Matrix2f: case tn::TypeId::Matrix2d:
      matrix_width = 2; break;
    case tn::TypeId::Matrix3f: case tn::TypeId::Matrix3d:
      matrix_width = 3; break;
    case tn::TypeId::Matrix4f: case tn::TypeId::Matrix4d:
    case tn::TypeId::Frame4d:
      matrix_width = 4; break;
    default: break;
  }
  if (!value.is_array() && !matrix_width) return flat;
  minijson::Value grouped = minijson::Value::array();
  for (size_t item = 0; item < count; ++item) {
    minijson::Value element = minijson::Value::array();
    if (matrix_width) {
      for (size_t row = 0; row < matrix_width; ++row) {
        minijson::Value cells = minijson::Value::array();
        for (size_t column = 0; column < matrix_width; ++column)
          cells.push_back(flat[item * components + row * matrix_width + column]);
        element.push_back(std::move(cells));
      }
    } else {
      for (size_t component = 0; component < components; ++component)
        element.push_back(flat[item * components + component]);
    }
    grouped.push_back(std::move(element));
  }
  return value.is_array() ? grouped : grouped[0];
}

namespace {
constexpr size_t kMaxMetadataDepth = 64;  // the importer's limit

bool ContainsNull(const minijson::Value& value) {
  if (value.is_null()) return true;
  if (!value.is_array()) return false;
  for (const minijson::Value& item : value) {
    if (ContainsNull(item)) return true;  // at most matrix rows deep
  }
  return false;
}

bool FailMetadata(const char* message, std::string* error) {
  if (error) *error = message;
  return false;
}

// Does the plain JSON form of a scalar read back as another USD type?
bool NeedsTypeHint(tn::ValueView value) {
  switch (value.type_id()) {
    case tn::TypeId::Bool:
    case tn::TypeId::String:
    case tn::TypeId::UInt64:
      return false;
    case tn::TypeId::Int64:
      return !value.as_int64() || *value.as_int64() >= 0;
    case tn::TypeId::Double:
      return !value.as_double() ||
             std::floor(*value.as_double()) == *value.as_double();
    default:
      return true;
  }
}

bool EncodeTypedMetadata(tn::ValueView value, size_t depth,
                         minijson::Value* out, std::string* error) {
  if (depth > kMaxMetadataDepth)
    return FailMetadata("metadata dictionary nesting is too deep", error);
  const std::string type_name =
      tn::PrintTypeName(value.type_id(), value.is_array());
  *out = minijson::Value::object();
  (*out)["type"] = type_name;
  if (auto dict = value.as_dictionary()) {
    minijson::Value members = minijson::Value::object();
    for (const auto& entry : dict->entries()) {
      if (!EncodeTypedMetadata(entry.second, depth + 1, &members[entry.first],
                               error)) return false;
    }
    (*out)["value"] = std::move(members);
    return true;
  }
  if (auto asset = value.as_asset_path()) {
    minijson::Value path = minijson::Value::object();
    path["assetPath"] = *asset;
    path["resolvedPath"] = "";
    (*out)["value"] = std::move(path);
    return true;
  }
  minijson::Value payload = LayerMetadataPayloadJSON(value);
  if (ContainsNull(payload)) {
    // Non-finite numbers are null in JSON; state the value as USD text too.
    const std::string text = tn::PrintValue(value);
    tn::Value parsed;
    bool parsed_array = false;
    if (value.is_empty() || value.is_block() ||
        !ParseLayerJSONValue(text, type_name, &parsed, &parsed_array, nullptr) ||
        parsed.type_id() != value.type_id() || parsed_array != value.is_array())
      return FailMetadata(("no encoding for a metadata value of type '" +
                           type_name + "'").c_str(), error);
    (*out)["text"] = text;
  }
  (*out)["value"] = std::move(payload);
  return true;
}

bool EncodeMetadata(tn::ValueView value, size_t depth, minijson::Value* out,
                    minijson::Value* types, std::string* error) {
  if (depth > kMaxMetadataDepth)
    return FailMetadata("metadata dictionary nesting is too deep", error);
  *types = minijson::Value();
  if (auto dictionary = value.as_dictionary()) {
    // A plain object holding both keys would read back as a typed record.
    if (dictionary->typed_json_wrapper() ||
        (dictionary->find("type") && dictionary->find("value")))
      return EncodeTypedMetadata(value, depth, out, error);
    *out = minijson::Value::object();
    for (const auto& entry : dictionary->entries()) {
      minijson::Value member_types;
      if (!EncodeMetadata(entry.second, depth + 1, &(*out)[entry.first],
                          &member_types, error)) return false;
      if (!member_types.is_null())
        (*types)[entry.first] = std::move(member_types);
    }
    return true;
  }
  if (!value.is_array() && tn::GetComponentCount(value.type_id()) <= 1 &&
      value.type_id() != tn::TypeId::TimeCode &&
      value.type_id() != tn::TypeId::Half) {
    *out = ValueJSON(value);
    if (!out->is_null()) {
      if (NeedsTypeHint(value))
        *types = tn::PrintTypeName(value.type_id(), false);
      return true;
    }
  }
  return EncodeTypedMetadata(value, depth, out, error);
}
}  // namespace

bool EncodeLayerMetadataValue(tn::ValueView value, minijson::Value* out,
                              minijson::Value* types, std::string* error) {
  return EncodeMetadata(value, 0, out, types, error);
}

bool EncodeLayerTypedValue(tn::ValueView value, minijson::Value* out,
                           std::string* error) {
  return EncodeTypedMetadata(value, 0, out, error);
}

size_t MetadataValueEntryCount(tn::ValueView value) {
  size_t count = 1;
  std::vector<tn::ValueView> pending{value};
  while (!pending.empty()) {
    const tn::ValueView current = pending.back();
    pending.pop_back();
    if (auto dict = current->as_dictionary()) {
      if (dict->size() > 1000000 - count) return SIZE_MAX;
      count += dict->size();
      for (const auto& item : dict->entries()) pending.push_back(item.second);
    } else if (current->is_array()) {
      if (current->array_size() > 1000000 - count) return SIZE_MAX;
      count += current->array_size();
    }
  }
  return count;
}

}  // namespace layer_json_detail

}  // namespace lightusd
