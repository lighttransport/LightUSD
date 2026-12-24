// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#include "binding-core-layer.hh"
#include "binding-core-layer-json-internal.hh"
#include "c-stage-bridge.hh"
#include "layer/layer.hh"
#include "layer/prim-spec.hh"
#include "layer/arc-reference.hh"
#include "layer/int64-listop.hh"
#include "layer/listop-field-table.hh"
#include "types/type-info.hh"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>
namespace tn = lightusd;
#include "core/security-policy.hh"
#include "parser/lexer.hh"
#include "parser/value-parser.hh"
#include "parser/ascii-parser.hh"
#include "writer/dtoa.hh"
#include "writer/value-printer.hh"
#include <string_view>

namespace lightusd {
namespace web_core {
using namespace layer_json_detail;
namespace {
bool ValidateLayerJSONTables(const minijson::Value& root, std::string* error) {
  const auto fail = [error](const char* message) {
    if (error) *error = message;
    return false;
  };
  const auto size_field = [](const minijson::Value& value) {
    size_t unused = 0;
    return value.as_size_t(&unused);
  };
  const minijson::Value& buffers = root["buffers"];
  if (root.contains("buffers")) {
    if (!buffers.is_array()) return fail("Buffers must be an array");
    constexpr std::string_view kPrefix =
        "data:application/octet-stream;base64,";
    for (const minijson::Value& buffer : buffers) {
      if (!buffer.is_object() || !buffer.contains("byteLength") ||
          !buffer.contains("uri")) return fail("Invalid buffer object");
      if (!size_field(buffer["byteLength"]))
        return fail("buffer.byteLength must be a non-negative integer");
      if (!buffer["uri"].is_string())
        return fail("buffer.uri must be a string");
      const std::string& uri = buffer["uri"].get_string();
      if (uri.compare(0, kPrefix.size(), kPrefix) != 0)
        return fail("External buffer URI requires a JSON asset resolver");
      const size_t encoded_size = uri.size() - kPrefix.size();
      size_t byte_length = 0;
      buffer["byteLength"].as_size_t(&byte_length);
      if (encoded_size > security_policy::kJSONMaxBase64InputChars)
        return fail("Embedded base64 buffer is too large");
      if (byte_length > security_policy::kJSONMaxDecodedBytes)
        return fail("Embedded buffer byteLength exceeds limit");
      if (encoded_size % 4 != 0)
        return fail("Invalid base64 buffer encoding");
      const std::string_view encoded(uri.data() + kPrefix.size(), encoded_size);
      const size_t padding = encoded_size && encoded.back() == '='
          ? (encoded_size > 1 && encoded[encoded_size - 2] == '=' ? 2 : 1) : 0;
      const size_t decoded_size = (encoded_size / 4) * 3 - padding;
      if (decoded_size != byte_length) return fail("Buffer size mismatch");
      for (size_t i = 0; i < encoded_size; ++i) {
        const char c = encoded[i];
        const bool alphabet = (c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '+' || c == '/';
        if (!alphabet && !(c == '=' && i >= encoded_size - padding))
          return fail("Invalid base64 buffer encoding");
      }
    }
  }
  const minijson::Value& views = root["bufferViews"];
  if (root.contains("bufferViews")) {
    if (!views.is_array()) return fail("BufferViews must be an array");
    for (const minijson::Value& view : views) {
      if (!view.is_object() || !view.contains("buffer") ||
          !view.contains("byteOffset") || !view.contains("byteLength"))
        return fail("Invalid bufferView object");
      for (const char* key : {"buffer", "byteOffset", "byteLength"}) {
        if (!size_field(view[key]))
          return fail("Invalid bufferView non-negative integer field");
      }
      if (view.contains("byteStride") && !size_field(view["byteStride"]))
        return fail("Invalid bufferView byteStride");
    }
  }
  const minijson::Value& accessors = root["accessors"];
  if (root.contains("accessors")) {
    if (!accessors.is_array()) return fail("Accessors must be an array");
    for (const minijson::Value& accessor : accessors) {
      if (!accessor.is_object() || !accessor.contains("bufferView") ||
          !accessor.contains("componentType") || !accessor.contains("count") ||
          !accessor.contains("type")) return fail("Invalid accessor object");
      if (!size_field(accessor["bufferView"]) ||
          !size_field(accessor["count"]) ||
          (accessor.contains("byteOffset") &&
           !size_field(accessor["byteOffset"])))
        return fail("Invalid accessor non-negative integer field");
      if (!accessor["componentType"].is_string() ||
          !accessor["type"].is_string())
        return fail("accessor.componentType and accessor.type must be strings");
    }
  }
  return true;
}

// A metadata dictionary and its optional `<key>Types` hints.
bool ParseDictionaryField(const minijson::Value& record, const std::string& key,
                          tn::Value* out) {
  const minijson::Value& field = record[key];
  size_t value_count = 0;
  tn::Value parsed;
  if (!field.is_object() ||
      !ParseLayerJSONMetadataValue(field, &parsed, 0, &value_count,
                                   record.find(key + "Types")) ||
      !parsed.as_dictionary()) return false;
  *out = std::move(parsed);
  return true;
}

bool ParseStringArray(const minijson::Value& encoded,
                      std::vector<std::string>* out) {
  if (!encoded.is_array()) return false;
  out->clear();
  for (const minijson::Value& item : encoded) {
    if (!item.is_string()) return false;
    out->push_back(item.get_string());
  }
  return true;
}

template <class Ops>
std::vector<std::string>* ListEditItems(const std::string& op, Ops* edits) {
  return op == "add" ? &edits->added
      : op == "prepend" ? &edits->prepended
      : op == "append" ? &edits->appended
      : op == "delete" ? &edits->deleted
      : op == "order" ? &edits->ordered : nullptr;
}

// `[{op, items}]` string list edits, as written by the exporter.
bool ParseStringListOps(const minijson::Value& operations,
                        tn::StringListOps* edits) {
  if (!operations.is_array() || operations.size() == 0) return false;
  for (const minijson::Value& operation : operations) {
    std::vector<std::string> items;
    if (!operation.is_object() || !operation["op"].is_string() ||
        !ParseStringArray(operation["items"], &items)) return false;
    const std::string op = operation["op"].get_string();
    const bool is_explicit = op.empty() || op == "resetToExplicit";
    if (is_explicit || edits->is_explicit) *edits = tn::StringListOps();
    edits->authored = true;
    edits->is_explicit = is_explicit;
    std::vector<std::string>* list =
        is_explicit ? &edits->explicit_items : ListEditItems(op, edits);
    if (!list) return false;
    list->insert(list->end(), items.begin(), items.end());
  }
  return true;
}

// `unregisteredMetas` and `extensionFields` of a layer, prim or property.
bool ParseUnknownMetadata(
    const minijson::Value& record,
    std::vector<std::pair<std::string, std::string>>* raw,
    std::vector<tn::DecodedExtensionField>* fields, std::string* error) {
  const auto fail = [error](const char* message) {
    if (error) *error = message;
    return false;
  };
  const minijson::Value& unregistered = record["unregisteredMetas"];
  if (!unregistered.is_null()) {
    if (!unregistered.is_object())
      return fail("Layer JSON unregisteredMetas must be an object");
    for (const auto& entry : *unregistered.object_items()) {
      if (!entry.value().is_string())
        return fail("Unregistered Layer JSON metadata must be strings");
      raw->emplace_back(entry.key, entry.value().get_string());
    }
  }
  const minijson::Value& extensions = record["extensionFields"];
  if (extensions.is_null()) return true;
  if (!extensions.is_array())
    return fail("Layer JSON extensionFields must be an array");
  for (const minijson::Value& item : extensions) {
    if (!item.is_object() || !item["name"].is_string() ||
        item["name"].get_string().empty())
      return fail("Invalid Layer JSON extension field");
    tn::DecodedExtensionField field;
    field.name = item["name"].get_string();
    field.unregistered =
        item["unregistered"].is_boolean() && item["unregistered"].get_bool();
    if (item["source"].is_string())
      field.unregistered_source = item["source"].get_string();
    const minijson::Value& list_ops = item["int64ListOps"];
    if (!list_ops.is_null()) {
      if (!list_ops.is_array() || list_ops.size() == 0)
        return fail("Invalid Layer JSON int64 list edits");
      auto stack = std::make_shared<tn::Int64ListOpStack>();
      for (const minijson::Value& encoded_op : list_ops) {
        uint64_t bits = 0;
        const minijson::Value& lists = encoded_op["lists"];
        tn::Int64ListOp op;
        if (!encoded_op["bits"].as_uint64(&bits) || bits > 0x7f ||
            !lists.is_array() || lists.size() != op.items.size())
          return fail("Invalid Layer JSON int64 list edits");
        op.bits = static_cast<uint8_t>(bits);
        for (size_t i = 0; i < op.items.size(); ++i) {
          const minijson::Value& list = lists[i];
          if (list.is_null() && !(op.bits & tn::kInt64ListOpBits[i])) continue;
          if (!list.is_array())
            return fail("Invalid Layer JSON int64 list edits");
          std::vector<int64_t> values;
          for (const minijson::Value& number : list) {
            int64_t value = 0;
            if (!number.as_int64(&value))
              return fail("Invalid Layer JSON int64 list edits");
            values.push_back(value);
          }
          op.items[i] = tn::Value::MakeInt64Array(
              tn::ValueArrayView<const int64_t>(values.data(), values.size()));
        }
        stack->ops.push_back(std::move(op));
      }
      field.value = tn::ApplyInt64ListOps(*stack);
      field.int64_list_op = std::move(stack);
    } else if (!item["value"].is_null()) {
      size_t value_count = 0;
      const minijson::Value& value = item["value"];
      if (!value.is_object() || !value["type"].is_string() ||
          !value.contains("value") ||
          !ParseLayerJSONMetadataValue(value, &field.value, 0, &value_count))
        return fail("Invalid Layer JSON extension field value");
    }
    fields->push_back(std::move(field));
  }
  return true;
}

// The prim-level `metas` object: metadata other than arcs and variants.
bool ParsePrimMetadata(const minijson::Value& metas, tn::PrimMetadata* meta,
                       std::string* error) {
  const auto fail = [error](const char* message) {
    if (error) *error = message;
    return false;
  };
  if (metas.is_null()) return true;
  if (!metas.is_object()) return fail("Layer JSON prim metas must be an object");
  const auto read_bool = [&](const char* key, bool* out, bool* authored) {
    const minijson::Value& field = metas[key];
    if (field.is_null()) return true;
    if (!field.is_boolean()) return false;
    *out = field.get_bool();
    *authored = true;
    return true;
  };
  if (!read_bool("active", &meta->active, &meta->active_authored) ||
      !read_bool("hidden", &meta->hidden, &meta->hidden_authored) ||
      !read_bool("instanceable", &meta->instanceable,
                 &meta->instanceable_authored))
    return fail("Invalid Layer JSON prim boolean metadata");
  for (const char* key : {"kind", "doc", "comment", "displayName", "permission"}) {
    if (!metas[key].is_null() && !metas[key].is_string())
      return fail("Invalid Layer JSON prim string metadata");
  }
  if (metas["kind"].is_string()) {
    meta->kind() = metas["kind"].get_string();
    meta->setKindAuthored();
  }
  if (metas["doc"].is_string()) {
    meta->doc() = metas["doc"].get_string();
    meta->set_doc_authored();
  }
  if (metas["comment"].is_string()) {
    meta->comment() = metas["comment"].get_string();
    meta->set_comment_authored();
  }
  if (metas["displayName"].is_string()) {
    meta->displayName() = metas["displayName"].get_string();
    meta->setDisplayNameAuthored();
  }
  if (metas["permission"].is_string()) {
    // Printed as a bare token in USDA.
    const std::string permission = metas["permission"].get_string();
    if (permission != "public" && permission != "private")
      return fail("Invalid Layer JSON prim permission");
    meta->permission() = permission;
  }
  if (!metas["displayGroupOrder"].is_null()) {
    if (!ParseStringArray(metas["displayGroupOrder"],
                          &meta->editDisplayGroupOrder()))
      return fail("Invalid Layer JSON displayGroupOrder");
    meta->setDisplayGroupOrderAuthored();
  }
  if (!metas["primOrder"].is_null()) {
    if (!ParseStringArray(metas["primOrder"], &meta->editPrimOrder()))
      return fail("Invalid Layer JSON primOrder");
    meta->setPrimOrderAuthored();
  }
  if (!metas["propertyOrder"].is_null()) {
    if (!ParseStringArray(metas["propertyOrder"], &meta->editPropertyOrder()))
      return fail("Invalid Layer JSON propertyOrder");
    meta->setPropertyOrderAuthored();
  }
  if (!metas["apiSchemas"].is_null()) {
    tn::StringListOps edits;
    if (!ParseStringListOps(metas["apiSchemas"], &edits))
      return fail("Invalid Layer JSON apiSchemas list edits");
    if (!edits.is_explicit) {
      meta->apiSchemasQualifier() = !edits.prepended.empty() ? "prepend"
          : !edits.appended.empty() || !edits.added.empty() ? "append"
          : !edits.deleted.empty() ? "delete" : "prepend";
    }
    meta->apiSchemas() = tn::ApplyStringListOp(edits, {});
    meta->apiSchemaEdits() = std::move(edits);
    meta->setApiSchemasAuthored();
  }
  if (!metas["clipSets"].is_null() &&
      !ParseStringListOps(metas["clipSets"], &meta->clipSetEdits()))
    return fail("Invalid Layer JSON clipSets list edits");
  const minijson::Value& relocates = metas["relocates"];
  if (!relocates.is_null()) {
    if (!relocates.is_array())
      return fail("Layer JSON relocates must be an array");
    for (const minijson::Value& relocate : relocates) {
      if (!relocate.is_object() || !relocate["source"].is_string() ||
          !relocate["target"].is_string())
        return fail("Invalid Layer JSON relocation record");
      meta->relocates().emplace_back(relocate["source"].get_string(),
                                     relocate["target"].get_string());
    }
    meta->setRelocatesAuthored();
  }
  if (!metas["customData"].is_null()) {
    if (!ParseDictionaryField(metas, "customData", &meta->customData()))
      return fail("Invalid Layer JSON prim customData");
    meta->setCustomDataAuthored();
  }
  if (!metas["assetInfo"].is_null()) {
    if (!ParseDictionaryField(metas, "assetInfo", &meta->assetInfo()))
      return fail("Invalid Layer JSON prim assetInfo");
    meta->setAssetInfoAuthored();
  }
  if (!metas["sdrMetadata"].is_null()) {
    if (!ParseDictionaryField(metas, "sdrMetadata", &meta->sdrMetadata()))
      return fail("Invalid Layer JSON prim sdrMetadata");
    meta->setSdrMetadataAuthored();
  }
  if (!metas["clips"].is_null()) {
    if (!ParseDictionaryField(metas, "clips", &meta->clips()))
      return fail("Invalid Layer JSON prim clips");
    meta->setClipsAuthored();
  }
  if (metas["unregisteredMetas"].is_null() && metas["extensionFields"].is_null())
    return true;
  return ParseUnknownMetadata(metas, &meta->unknownMeta(),
                              &meta->unknownFields(), error);
}

// Spline text is stored and written as is: require one balanced `{...}`.
bool IsSplineText(const std::string& text) {
  tn::Lexer lexer(text.data(), text.size());
  size_t depth = 0;
  while (true) {
    const tn::TokenType type = lexer.next().type;
    if (type == tn::TokenType::OpenBrace) ++depth;
    else if (type == tn::TokenType::Eof || type == tn::TokenType::Invalid ||
             depth == 0) return false;
    else if (type == tn::TokenType::CloseBrace && --depth == 0)
      return lexer.peek().type == tn::TokenType::Eof;
  }
}

// An identifier with an optional `[]`: type names are written to USDA as is.
bool IsTypeNameText(const std::string& text) {
  size_t size = text.size();
  if (size > 2 && text.compare(size - 2, 2, "[]") == 0) size -= 2;
  if (size == 0 || (text[0] >= '0' && text[0] <= '9')) return false;
  return std::all_of(text.begin(), text.begin() + static_cast<ptrdiff_t>(size),
      [](char c) {
        return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9');
      });
}

// Every operation of a relationship or connection edit. `apply` receives each
// one to update the effective targets, in the exporter's order.
template <class Apply>
bool ParseTargetEdits(const minijson::Value& operations, tn::ArcListOp* edit,
                      const Apply& apply) {
  if (!operations.is_array() || operations.size() == 0) return false;
  *edit = tn::ArcListOp();
  edit->authored = true;
  edit->is_explicit = false;
  for (const minijson::Value& operation : operations) {
    std::vector<std::string> items;
    if (!operation.is_object() || !operation["op"].is_string() ||
        !ParseStringArray(operation["items"], &items)) return false;
    const std::string op = operation["op"].get_string();
    std::vector<std::string>* list = ListEditItems(op, edit);
    if (!list) return false;
    std::vector<tn::Path> targets;
    for (const std::string& item : items) {
      tn::Path path(item);
      if (!path.is_valid()) return false;
      list->push_back(path.str());
      targets.push_back(std::move(path));
    }
    using Op = tn::PrimSpec::RelationshipListOp;
    apply(targets, op == "add" ? Op::Add : op == "prepend" ? Op::Prepend
        : op == "append" ? Op::Append : op == "delete" ? Op::Delete
        : Op::Reorder);
  }
  return true;
}

// Metadata shared by attributes and relationships.
bool ParsePropertyMetadata(const minijson::Value& metadata, tn::PropMeta* out_meta,
                           std::string* error) {
  if (!metadata.is_object()) {
    if (error) *error = "Layer JSON property metadata must be an object";
    return false;
  }
  tn::PropMeta& meta = *out_meta;
  const auto copy_string = [&](const char* key, uint32_t flag,
                               std::string* out, bool canonical = false) {
    const minijson::Value& field = metadata[key];
    if (field.is_null()) return true;
    if (!field.is_string()) return false;
    if (canonical && !field.get_string().empty() &&
        field.get_string().front() == '"') {
      tn::Value parsed;
      bool parsed_array = false;
      if (!ParseLayerJSONValue(field, "string", &parsed,
                               &parsed_array, nullptr)) return false;
      auto text = parsed.as_string();
      if (!text) return false;
      *out = *text;
    } else {
      *out = field.get_string();
    }
    meta.authored |= flag;
    return true;
  };
  if (!copy_string("interpolation", tn::PropMeta::kInterpolation, &meta.interpolation, true) ||
      !copy_string("colorSpace", tn::PropMeta::kColorSpace, &meta.colorSpace, true) ||
      !copy_string("displayName", tn::PropMeta::kDisplayName, &meta.displayName, true) ||
      !copy_string("displayGroup", tn::PropMeta::kDisplayGroup, &meta.displayGroup, true) ||
      !copy_string("documentation", tn::PropMeta::kDoc, &meta.doc, true) ||
      !copy_string("doc", tn::PropMeta::kDoc, &meta.doc, true) ||
      !copy_string("comment", tn::PropMeta::kComment, &meta.comment, true) ||
      !copy_string("renderType", tn::PropMeta::kRenderType, &meta.renderType, true) ||
      !copy_string("connectability", tn::PropMeta::kConnectability, &meta.connectability, true) ||
      !copy_string("outputName", tn::PropMeta::kOutputName, &meta.outputName, true) ||
      !copy_string("bindMaterialAs", tn::PropMeta::kBindMaterialAs, &meta.bindMaterialAs, true) ||
      !copy_string("kind", tn::PropMeta::kKind, &meta.kind, true) ||
      !copy_string("permission", tn::PropMeta::kPermission, &meta.permission, true)) {
    if (error) *error = "Invalid Layer JSON string metadata";
    return false;
  }
  const auto copy_bool = [&](const char* key, uint32_t flag, bool* out) {
    const minijson::Value& field = metadata[key];
    if (field.is_null()) return true;
    if (field.is_boolean()) *out = field.get_bool();
    else if (field.is_string() &&
             (field.get_string() == "0" || field.get_string() == "1"))
      *out = field.get_string() == "1";
    else return false;
    meta.authored |= flag;
    return true;
  };
  if (!copy_bool("hidden", tn::PropMeta::kHidden, &meta.hidden)) {
    if (error) *error = "Invalid Layer JSON boolean metadata";
    return false;
  }
  const auto read_int = [&](const char* key, int32_t* out) {
    const minijson::Value& field = metadata[key];
    if (field.is_number_integer()) {
      *out = field.get_int();
      return true;
    }
    if (!field.is_string()) return false;
    tn::Value parsed;
    bool parsed_array = false;
    if (!ParseLayerJSONValue(field, "int", &parsed, &parsed_array, nullptr) ||
        !parsed.as_int()) return false;
    *out = *parsed.as_int();
    return true;
  };
  if (!metadata["elementSize"].is_null()) {
    if (!read_int("elementSize", &meta.elementSize)) {
      if (error) *error = "Invalid Layer JSON elementSize";
      return false;
    }
    meta.authored |= tn::PropMeta::kElementSize;
  }
  if (!metadata["weight"].is_null()) {
    const minijson::Value& field = metadata["weight"];
    if (field.is_number()) meta.weight = field.get_double();
    else if (field.is_string()) {
      tn::Value parsed;
      bool parsed_array = false;
      if (!ParseLayerJSONValue(field, "double", &parsed,
                               &parsed_array, nullptr) || !parsed.as_double()) {
        if (error) *error = "Invalid Layer JSON weight";
        return false;
      }
      meta.weight = *parsed.as_double();
    } else {
      if (error) *error = "Invalid Layer JSON weight";
      return false;
    }
    meta.authored |= tn::PropMeta::kWeight;
  }
  if (!metadata["unauthoredValuesIndex"].is_null()) {
    if (!read_int("unauthoredValuesIndex", &meta.unauthoredValuesIndex)) {
      if (error) *error = "Invalid Layer JSON unauthoredValuesIndex";
      return false;
    }
    meta.authored |= tn::PropMeta::kUnauthoredIdx;
  }
  const minijson::Value& allowed_tokens = metadata["allowedTokens"];
  if (!allowed_tokens.is_null()) {
    if (!allowed_tokens.is_array()) {
      if (error) *error = "Layer JSON allowedTokens must be an array";
      return false;
    }
    for (const minijson::Value& token : allowed_tokens) {
      if (!token.is_string()) {
        if (error) *error = "Layer JSON allowedTokens must contain strings";
        return false;
      }
      meta.allowedTokens.push_back(token.get_string());
    }
    meta.authored |= tn::PropMeta::kAllowedTokens;
  }
  const auto copy_dictionary = [&](const char* key, uint32_t flag,
                                   tn::Value* out) {
    const minijson::Value& field = metadata[key];
    if (field.is_null()) return true;
    if (!ParseDictionaryField(metadata, key, out)) return false;
    meta.authored |= flag;
    return true;
  };
  if (!copy_dictionary("customData", tn::PropMeta::kCustomData,
                       &meta.customData) ||
      !copy_dictionary("assetInfo", tn::PropMeta::kAssetInfo,
                       &meta.assetInfo) ||
      !copy_dictionary("sdrMetadata", tn::PropMeta::kSdrMetadata,
                       &meta.sdrMetadata)) {
    if (error) *error = "Invalid Layer JSON property dictionary metadata";
    return false;
  }
  if (!ParseUnknownMetadata(metadata, &meta.unknownMeta, &meta.unknownFields,
                            error)) return false;
  if (!meta.unknownMeta.empty() || !meta.unknownFields.empty())
    meta.authored |= tn::PropMeta::kUnknownMeta;
  return true;
}

// Opens the prim (or the root of a variant option) and reads its own opinions,
// leaving it open. Children and variant contents are up to the caller.
bool ParseLayerJSONPrim(const minijson::Value& encoded, tn::LayerBuilder* builder,
                        const char* root_name, size_t* prim_count,
                        size_t prim_limit, std::string* error) {
  if (!encoded.is_object() || !builder || !prim_count ||
      ++*prim_count > prim_limit) {
    if (error) *error = "Invalid Layer JSON prim or nesting/count limit exceeded";
    return false;
  }
  if (!encoded["name"].is_string() || !encoded["typeName"].is_string() ||
      !encoded["specifier"].is_string()) {
    if (error) *error = "Layer JSON prim requires name, typeName and specifier";
    return false;
  }
  const std::string name = encoded["name"].get_string();
  const std::string type_name = encoded["typeName"].get_string();
  const std::string specifier_text = encoded["specifier"].get_string();
  tn::PrimSpecifier specifier;
  if (specifier_text == "def") specifier = tn::PrimSpecifier::Def;
  else if (specifier_text == "over") specifier = tn::PrimSpecifier::Over;
  else if (specifier_text == "class") specifier = tn::PrimSpecifier::Class;
  else {
    if (error) *error = "Invalid Layer JSON prim specifier";
    return false;
  }
  if (name.empty() || builder->begin_prim(root_name ? root_name : name, type_name,
                                          specifier) == UINT32_MAX) {
    if (error) *error = "Invalid Layer JSON prim name or hierarchy";
    return false;
  }
  tn::PrimSpec* prim = builder->current();
  if (!ParsePrimMetadata(encoded["metas"], &prim->meta(), error)) {
    builder->end_prim();
    return false;
  }
  const auto parse_path_ops = [&](const char* field,
                                  std::vector<std::string>* effective,
                                  tn::ArcListOp* edit,
                                  bool structured = false) {
    const minijson::Value& operations = encoded[field];
    if (operations.is_null()) return true;
    if (!effective || !edit || !operations.is_array() || operations.size() == 0) {
      if (error) *error = std::string("Invalid Layer JSON ") + field + " list edits";
      return false;
    }
    for (const minijson::Value& operation : operations) {
      if (!operation.is_object() || !operation["op"].is_string() ||
          !operation["items"].is_array()) {
        if (error) *error = std::string("Invalid Layer JSON ") + field + " operation";
        return false;
      }
      const std::string qualifier = operation["op"].get_string();
      std::vector<std::string> items;
      for (const minijson::Value& encoded_path : operation["items"]) {
        if (structured) {
          if (!encoded_path.is_object() ||
              !encoded_path["assetPath"].is_string() ||
              !encoded_path["primPath"].is_string()) {
            if (error) *error = std::string("Unsupported Layer JSON ") + field + " target";
            return false;
          }
          const std::string asset = encoded_path["assetPath"].get_string();
          const std::string encoded_prim = encoded_path["primPath"].get_string();
          const std::string path = encoded_prim == "#INVALID#" ? "" : encoded_prim;
          // `<>` targets the default prim of the referencing layer.
          const bool self_reference = asset.empty() && encoded_prim == "#INVALID#";
          if ((asset.empty() && path.empty() && !self_reference) ||
              (!path.empty() && !tn::Path(path).is_valid())) {
            if (error) *error = std::string("Invalid Layer JSON ") + field + " target";
            return false;
          }
          std::string arc = asset.empty() ? "" : "@" + asset + "@";
          if (!path.empty() || self_reference) arc += "<" + path + ">";
          if (!encoded_path["offset"].is_null() || !encoded_path["scale"].is_null()) {
            const minijson::Value& encoded_offset = encoded_path["offset"];
            const minijson::Value& encoded_scale = encoded_path["scale"];
            if (!encoded_offset.is_number() || !encoded_scale.is_number() ||
                !std::isfinite(encoded_offset.get_double()) ||
                !std::isfinite(encoded_scale.get_double())) {
              if (error) *error = std::string("Invalid Layer JSON ") + field + " offset";
              return false;
            }
            arc += "?layerOffset=" + tn::dtos(encoded_offset.get_double()) +
                   ":" + tn::dtos(encoded_scale.get_double());
          }
          if (encoded_path.contains("customData")) {
            tn::Value custom_data;
            if (std::strcmp(field, "references") != 0 ||
                !ParseDictionaryField(encoded_path, "customData",
                                      &custom_data)) {
              if (error) *error = "Invalid Layer JSON reference customData";
              return false;
            }
            if (!custom_data.as_dictionary()->empty()) {
              tn::PrintOptions options;
              options.float_precision = 9;
              options.double_precision = 17;
              options.sort_dictionary_keys = true;
              arc.push_back('\x1f');
              arc += tn::PrintValue(custom_data, options);
            }
          }
          items.push_back(std::move(arc));
          continue;
        }
        if (!encoded_path.is_string() ||
            !tn::Path(encoded_path.get_string()).is_valid()) {
          if (error) *error = std::string("Invalid Layer JSON ") + field + " path";
          return false;
        }
        items.push_back("<" + encoded_path.get_string() + ">");
      }
      if (qualifier.empty() || qualifier == "resetToExplicit") {
        *edit = tn::ArcListOp();
        edit->authored = true;
        *effective = std::move(items);
      } else {
        edit->authored = true;
        edit->is_explicit = false;
        std::vector<std::string>* sublist = qualifier == "add" ? &edit->added
            : qualifier == "prepend" ? &edit->prepended
            : qualifier == "append" ? &edit->appended
            : qualifier == "delete" ? &edit->deleted
            : qualifier == "order" ? &edit->ordered : nullptr;
        if (!sublist) {
          if (error) *error = std::string("Unsupported Layer JSON ") + field + " operation";
          return false;
        }
        sublist->insert(sublist->end(), items.begin(), items.end());
        if (qualifier == "prepend") {
          effective->insert(effective->begin(), items.begin(), items.end());
        } else if (qualifier == "add" || qualifier == "append") {
          effective->insert(effective->end(), items.begin(), items.end());
        } else if (qualifier == "delete") {
          effective->erase(std::remove_if(effective->begin(), effective->end(),
              [&](const std::string& path) {
                return std::find(items.begin(), items.end(), path) != items.end();
              }), effective->end());
        } else {
          std::vector<std::string> reordered;
          for (const std::string& path : items) {
            if (std::find(effective->begin(), effective->end(), path) != effective->end() &&
                std::find(reordered.begin(), reordered.end(), path) == reordered.end())
              reordered.push_back(path);
          }
          for (const std::string& path : *effective) {
            if (std::find(reordered.begin(), reordered.end(), path) == reordered.end())
              reordered.push_back(path);
          }
          *effective = std::move(reordered);
        }
      }
    }
    return true;
  };
  if (!encoded["inherits"].is_null() || !encoded["specializes"].is_null() ||
      !encoded["references"].is_null() || !encoded["payloads"].is_null()) {
    tn::ArcListOps& edits = prim->meta().ensure_arc_edits();
    if (!parse_path_ops("inherits", &prim->meta().inherits.mut(), &edits.inherits) ||
        !parse_path_ops("specializes", &prim->meta().specializes.mut(),
                        &edits.specializes) ||
        !parse_path_ops("references", &prim->meta().references.mut(),
                        &edits.references, true) ||
        !parse_path_ops("payloads", &prim->meta().payloads.mut(),
                        &edits.payloads, true)) {
      builder->end_prim();
      return false;
    }
  }
  const minijson::Value& encoded_sets = encoded["variantSets"];
  if (!encoded_sets.is_null()) {
    if (!encoded_sets.is_array() || encoded_sets.size() == 0) {
      if (error) *error = "Invalid Layer JSON variantSets list edits";
      builder->end_prim();
      return false;
    }
    tn::StringListOps& edits = prim->meta().variantSetNameEdits();
    for (const minijson::Value& operation : encoded_sets) {
      if (!operation.is_object() || !operation["op"].is_string() ||
          !operation["items"].is_array()) {
        if (error) *error = "Invalid Layer JSON variantSets operation";
        builder->end_prim();
        return false;
      }
      std::vector<std::string> names;
      for (const minijson::Value& item : operation["items"]) {
        if (!item.is_string() || item.get_string().empty()) {
          if (error) *error = "Invalid Layer JSON variant set name";
          builder->end_prim();
          return false;
        }
        names.push_back(item.get_string());
      }
      const std::string op = operation["op"].get_string();
      if (op.empty() || op == "resetToExplicit") {
        edits = tn::StringListOps();
        edits.authored = true;
        edits.is_explicit = true;
        edits.explicit_items = std::move(names);
      } else {
        if (edits.is_explicit) {
          edits = tn::StringListOps();
        }
        edits.authored = true;
        edits.is_explicit = false;
        std::vector<std::string>* target = op == "add" ? &edits.added
            : op == "prepend" ? &edits.prepended
            : op == "append" ? &edits.appended
            : op == "delete" ? &edits.deleted
            : op == "order" ? &edits.ordered : nullptr;
        if (!target) {
          if (error) *error = "Unsupported Layer JSON variantSets operation";
          builder->end_prim();
          return false;
        }
        target->insert(target->end(), names.begin(), names.end());
      }
    }
    std::vector<std::string> names = edits.is_explicit
        ? edits.explicit_items : edits.added;
    if (!edits.is_explicit) {
      names.insert(names.begin(), edits.prepended.begin(), edits.prepended.end());
      names.insert(names.end(), edits.appended.begin(), edits.appended.end());
      std::vector<std::string> ordered;
      for (const std::string& name : edits.ordered) {
        auto it = std::find(names.begin(), names.end(), name);
        if (it != names.end()) {
          ordered.push_back(*it);
          names.erase(it);
        }
      }
      ordered.insert(ordered.end(), names.begin(), names.end());
      names = std::move(ordered);
    }
    for (const std::string& name : names) {
      tn::PrimVariantSetData set;
      set.name = name;
      prim->meta().variantSets().push_back(std::move(set));
    }
  }
  const minijson::Value& set_options = encoded["variantSetOptions"];
  if (!set_options.is_null()) {
    // The caller fills in the options; sets without a declaration start here.
    bool valid = set_options.is_array();
    for (const minijson::Value& item : set_options) {
      valid = valid && item.is_object() && item["name"].is_string() &&
              !item["name"].get_string().empty() && item["options"].is_array();
      if (!valid) break;
      const std::string set_name = item["name"].get_string();
      auto& sets = prim->meta().variantSets();
      if (std::none_of(sets.begin(), sets.end(),
              [&](const tn::PrimVariantSetData& set) { return set.name == set_name; })) {
        sets.emplace_back();
        sets.back().name = set_name;
      }
    }
    if (!valid) {
      if (error) *error = "Invalid Layer JSON variantSetOptions";
      builder->end_prim();
      return false;
    }
  }
  const minijson::Value& encoded_variants = encoded["variants"];
  if (!encoded_variants.is_null()) {
    if (!encoded_variants.is_object()) {
      if (error) *error = "Invalid Layer JSON variants selection map";
      builder->end_prim();
      return false;
    }
    prim->meta().setVariantSelectionsAuthored();
    if (const auto* items = encoded_variants.object_items()) {
      for (const auto& item : *items) {
        if (item.key.empty() || !item.value().is_string()) {
          if (error) *error = "Invalid Layer JSON variant selection";
          builder->end_prim();
          return false;
        }
        const std::string selected = item.value().get_string();
        prim->meta().variantSelections().emplace_back(item.key, selected);
        if (prim->meta().variantSelection.empty())
          prim->meta().variantSelection = item.key + "=" + selected;
        for (tn::PrimVariantSetData& set : prim->meta().variantSets()) {
          if (set.name == item.key) set.selected = selected;
        }
      }
    }
  }
  const minijson::Value& properties = encoded["properties"];
  if (!properties.is_null() && !properties.is_object()) {
    if (error) *error = "Layer JSON properties must be an object";
    builder->end_prim();
    return false;
  }
  const auto parse_spline = [&](const minijson::Value& spline,
                                const std::string& prop_name) {
    if (spline.is_null()) return true;
    if (!spline.is_string() || !IsSplineText(spline.get_string())) {
      if (error) *error = "Invalid Layer JSON spline";
      return false;
    }
    prim->set_spline_source(prop_name, spline.get_string());
    return true;
  };
  if (const auto* items = properties.object_items()) {
    for (const auto& item : *items) {
      const std::string& prop_name = item.key;
      const minijson::Value& prop = item.value();
      if (!prop.is_object() || !prop["propertyType"].is_string()) {
        if (error) *error = "Invalid Layer JSON property record";
        builder->end_prim();
        return false;
      }
      const std::string property_type = prop["propertyType"].get_string();
      const bool custom = prop["isCustom"].is_boolean() && prop["isCustom"].get_bool();
      const minijson::Value& encoded_qualifier = prop["listEditQual"];
      const std::string list_qualifier = encoded_qualifier.is_string()
          ? encoded_qualifier.get_string() : "resetToExplicit";
      if (list_qualifier != "resetToExplicit" && list_qualifier != "add" &&
          list_qualifier != "append" && list_qualifier != "prepend" &&
          list_qualifier != "delete" && list_qualifier != "order") {
        if (error) *error = "Unsupported Layer JSON property list edit";
        builder->end_prim();
        return false;
      }
      if (property_type == "relationship" ||
          property_type == "noTargetsRelationship") {
        const minijson::Value& relation = prop["relationship"];
        if (!relation.is_object() || !relation["valueType"].is_string()) {
          if (error) *error = "Unsupported Layer JSON relationship record";
          builder->end_prim();
          return false;
        }
        std::vector<tn::Path> targets;
        const std::string value_type = relation["valueType"].get_string();
        const bool blocked = value_type == "valueBlock";
        if (property_type == "noTargetsRelationship" &&
            value_type != "defineOnly") {
          if (error) *error = "Invalid Layer JSON declared relationship";
          builder->end_prim();
          return false;
        }
        if (relation["listEditQual"].is_string() &&
            relation["listEditQual"].get_string() != list_qualifier) {
          if (error) *error = "Conflicting Layer JSON relationship list qualifiers";
          builder->end_prim();
          return false;
        }
        const auto add_target = [&](const minijson::Value& path_value) {
          if (!path_value.is_string()) return false;
          tn::Path path(path_value.get_string());
          if (!path.is_valid()) return false;
          targets.push_back(std::move(path));
          return true;
        };
        if (value_type == "path") {
          if (!add_target(relation["target"])) {
            if (error) *error = "Invalid Layer JSON relationship target";
            builder->end_prim();
            return false;
          }
        } else if (value_type == "pathVector") {
          if (!relation["targets"].is_array()) {
            if (error) *error = "Invalid Layer JSON relationship target list";
            builder->end_prim();
            return false;
          }
          for (const minijson::Value& target : relation["targets"]) {
            if (!add_target(target)) {
              if (error) *error = "Invalid Layer JSON relationship target";
              builder->end_prim();
              return false;
            }
          }
        } else if (value_type != "defineOnly" && !blocked) {
          if (error) *error = "Unsupported Layer JSON relationship value type";
          builder->end_prim();
          return false;
        }
        const bool explicit_empty = targets.empty() &&
            (blocked || value_type == "pathVector");
        prim->set_relationship_targets(prop_name, {});
        const auto apply = [&](const std::vector<tn::Path>& items,
                               tn::PrimSpec::RelationshipListOp op) {
          prim->apply_relationship_list_op(prop_name, items, op);
        };
        if (!relation["listEdits"].is_null()) {
          if (!ParseTargetEdits(relation["listEdits"],
                                &prim->ensure_relationship_edit(prop_name),
                                apply)) {
            if (error) *error = "Invalid Layer JSON relationship list edits";
            builder->end_prim();
            return false;
          }
        } else if (explicit_empty) {
          tn::ArcListOp& edit = prim->ensure_relationship_edit(prop_name);
          edit.authored = true;
          edit.is_explicit = true;
          edit.is_value_block = blocked;
        } else if (list_qualifier != "resetToExplicit") {
          tn::ArcListOp& edit = prim->ensure_relationship_edit(prop_name);
          edit = tn::ArcListOp();
          edit.authored = true;
          edit.is_explicit = false;
          std::vector<std::string>* operation =
              ListEditItems(list_qualifier, &edit);
          for (const tn::Path& target : targets)
            operation->push_back(target.str());
          using Op = tn::PrimSpec::RelationshipListOp;
          apply(targets, list_qualifier == "add" ? Op::Add
              : list_qualifier == "append" ? Op::Append
              : list_qualifier == "prepend" ? Op::Prepend
              : list_qualifier == "delete" ? Op::Delete : Op::Reorder);
        } else {
          prim->set_relationship_targets(prop_name, std::move(targets));
        }
        uint16_t rel_flags = custom ? tn::PropSlot::kFlagCustom : 0;
        if (relation["variability"].is_string() &&
            relation["variability"].get_string() == "varying")
          rel_flags |= tn::PropSlot::kFlagVariabilityAuthored |
                       tn::PropSlot::kFlagVarying;
        prim->set_relationship_flags(prop_name, rel_flags);
        const minijson::Value& rel_metadata = relation["metadata"];
        if (!rel_metadata.is_null() &&
            !ParsePropertyMetadata(rel_metadata,
                &prim->ensure_property_meta(prop_name), error)) {
          builder->end_prim();
          return false;
        }
        if (relation["default"].is_string()) {
          tn::PropMeta& meta = prim->ensure_property_meta(prop_name);
          meta.relDefault = relation["default"].get_string();
          meta.authored |= tn::PropMeta::kRelDefault;
        }
        continue;
      }
      if (property_type == "emptyAttribute") {
        if (!prop["typeName"].is_string()) {
          if (error) *error = "Invalid Layer JSON empty attribute type";
          builder->end_prim();
          return false;
        }
        const std::string attr_type = prop["typeName"].get_string();
        bool is_array = false;
        const tn::TypeId type = tn::ParseTypeName(attr_type, is_array);
        // A declaration may name an extension type; there is no value to read.
        if (type == tn::TypeId::Invalid && !IsTypeNameText(attr_type)) {
          if (error) *error = "Unsupported Layer JSON empty attribute type";
          builder->end_prim();
          return false;
        }
        const tn::PropNameId name_id = tn::GetPropNameTable().intern(prop_name);
        const bool uniform = prop["variability"].is_string() &&
                             prop["variability"].get_string() == "uniform";
        prim->add_property_slot(name_id, type,
            static_cast<uint16_t>((custom ? tn::PropSlot::kFlagCustom : 0) |
                (uniform ? tn::PropSlot::kFlagUniform : 0) |
                (is_array ? tn::PropSlot::kFlagArray : 0)));
        prim->set_property_type_name(prop_name, attr_type);
        if (prop["timeSamples"].is_array())
          prim->mark_property_time_sampled(name_id);
        if ((!prop["metadata"].is_null() &&
             !ParsePropertyMetadata(prop["metadata"],
                 &prim->ensure_property_meta(prop_name), error)) ||
            !parse_spline(prop["spline"], prop_name)) {
          builder->end_prim();
          return false;
        }
        continue;
      }
      if (property_type != "attribute" && property_type != "connection") {
        if (error) *error = "Unsupported Layer JSON property type: " + property_type;
        builder->end_prim();
        return false;
      }
      const minijson::Value& attribute = prop["attribute"];
      if (!attribute.is_object() || !attribute["typeName"].is_string()) {
        if (error) *error = "Invalid Layer JSON attribute record";
        builder->end_prim();
        return false;
      }
      const std::string attr_type = attribute["typeName"].get_string();
      bool is_array = false;
      const tn::TypeId type = tn::ParseTypeName(attr_type, is_array);
      uint16_t flags = custom ? tn::PropSlot::kFlagCustom : 0;
      if (is_array) flags |= tn::PropSlot::kFlagArray;
      if (attribute["variability"].is_string() &&
          attribute["variability"].get_string() == "uniform")
        flags |= tn::PropSlot::kFlagUniform;
      const bool has_value = attribute["hasValue"].is_boolean() &&
                             attribute["hasValue"].get_bool() &&
                             attribute["value"].is_string();
      const bool blocked_value = attribute["valueType"].is_string() &&
                                 attribute["valueType"].get_string() == "blocked";
      const bool has_samples = attribute["hasTimeSamples"].is_boolean() &&
                               attribute["hasTimeSamples"].get_bool();
      // Connections and blocks do not need a type that has a value codec.
      if (type == tn::TypeId::Invalid &&
          (has_value || has_samples || !IsTypeNameText(attr_type))) {
        if (error) *error = "Unsupported Layer JSON attribute type: " + attr_type;
        builder->end_prim();
        return false;
      }
      std::string edit_text;
      tn::ArrayEditData edit_data;
      bool array_edit = false;
      if (has_value && is_array && !blocked_value) {
        const std::string text = attribute["value"].get_string();
        tn::Lexer lexer(text.data(), text.size());
        const tn::Token& head = lexer.peek();
        if (head.type == tn::TokenType::Identifier && head.value == "edit") {
          std::string edit_error;
          if (!tn::ParseArrayEditText(lexer, type, &edit_text, &edit_data,
                                      &edit_error) ||
              lexer.peek().type != tn::TokenType::Eof) {
            if (error) *error = edit_error.empty()
                ? "Trailing tokens in Layer JSON array edit" : edit_error;
            builder->end_prim();
            return false;
          }
          array_edit = true;
        }
      }
      tn::Value value;
      bool parsed_array = false;
      if (has_value && !array_edit &&
          !ParseLayerJSONValue(attribute["value"], attr_type,
                                             &value, &parsed_array, error)) {
        builder->end_prim();
        return false;
      }
      if (blocked_value) {
        builder->add_property(prop_name, tn::Value::MakeBlock(), flags);
      } else if (array_edit) {
        const tn::PropNameId name_id = tn::GetPropNameTable().intern(prop_name);
        prim->add_property_slot(name_id, type, flags);
        prim->set_raw_default_source(prop_name, std::move(edit_text));
        prim->set_array_edit(prop_name, std::move(edit_data));
        if (has_samples) prim->mark_property_time_sampled(name_id);
      } else if (has_value) {
        builder->add_property(prop_name, std::move(value), flags);
      } else {
        const tn::PropNameId name_id = tn::GetPropNameTable().intern(prop_name);
        prim->add_property_slot(name_id, type, flags);
        if (has_samples) prim->mark_property_time_sampled(name_id);
      }
      // "unknown" is the exporter's name for a block without a declared type.
      if (type != tn::TypeId::Invalid || attr_type != "unknown")
        prim->set_property_type_name(prop_name, attr_type);
      if (property_type == "connection") {
        std::vector<tn::Path> targets;
        if (attribute["connection"].is_string()) {
          tn::Path target(attribute["connection"].get_string());
          if (!target.is_valid()) {
            if (error) *error = "Invalid Layer JSON connection target";
            builder->end_prim();
            return false;
          }
          targets.push_back(std::move(target));
        } else if (attribute["connections"].is_array()) {
          for (const minijson::Value& encoded_target : attribute["connections"]) {
            if (!encoded_target.is_string()) {
              if (error) *error = "Invalid Layer JSON connection target list";
              builder->end_prim();
              return false;
            }
            tn::Path target(encoded_target.get_string());
            if (!target.is_valid()) {
              if (error) *error = "Invalid Layer JSON connection target";
              builder->end_prim();
              return false;
            }
            targets.push_back(std::move(target));
          }
        }
        // Legacy exports an attribute authoring both a value and `.connect`
        // as a targetless "connection" record carrying only the value.
        const minijson::Value& edits = attribute["connectionEdits"];
        const bool connection_block =
            attribute["connectionBlocked"].is_boolean() &&
            attribute["connectionBlocked"].get_bool();
        if (!edits.is_null()) {
          prim->set_connection_targets(prop_name, {});
          if (!ParseTargetEdits(edits, &prim->ensure_connection_edit(prop_name),
                  [&](const std::vector<tn::Path>& items,
                      tn::PrimSpec::RelationshipListOp op) {
                    prim->apply_connection_list_op(prop_name, items, op);
                  })) {
            if (error) *error = "Invalid Layer JSON connection list edits";
            builder->end_prim();
            return false;
          }
        } else if (targets.empty() && connection_block) {
          prim->set_connection_block(prop_name);
          tn::ArcListOp& edit = prim->ensure_connection_edit(prop_name);
          edit.authored = true;
          edit.is_explicit = true;
        } else if (targets.empty() && !has_value && !blocked_value &&
                   !has_samples) {
          if (error) *error = "Layer JSON connection has no targets";
          builder->end_prim();
          return false;
        }
        if (edits.is_null() && !targets.empty())
          prim->set_connection_targets(prop_name, std::move(targets));
      }
      const minijson::Value& metadata = attribute["metadata"];
      if (!metadata.is_null()) {
        if (!ParsePropertyMetadata(metadata,
                                   &prim->ensure_property_meta(prop_name),
                                   error)) {
          builder->end_prim();
          return false;
        }
      }
      if (!parse_spline(attribute["spline"], prop_name)) {
        builder->end_prim();
        return false;
      }
      if (!has_samples && attribute["timeSamples"].is_array())
        prim->mark_property_time_sampled(
            tn::GetPropNameTable().intern(prop_name));
      if (has_samples) {
        const minijson::Value& samples = attribute["timeSamples"];
        if (!samples.is_array()) {
          if (error) *error = "Layer JSON timeSamples must be an array";
          builder->end_prim();
          return false;
        }
        for (const minijson::Value& sample : samples) {
          const bool sample_blocked = sample.is_object() &&
              sample["blocked"].is_boolean() && sample["blocked"].get_bool();
          if (!sample.is_object() || !sample["time"].is_number() ||
              (!sample_blocked && !sample["value"].is_string())) {
            if (error) *error = "Unsupported Layer JSON time sample";
            builder->end_prim();
            return false;
          }
          tn::Value sample_value;
          bool sample_array = false;
          if (sample_blocked) sample_value = tn::Value::MakeBlock();
          else if (!ParseLayerJSONValue(sample["value"], attr_type,
                                        &sample_value, &sample_array, error)) {
            builder->end_prim();
            return false;
          }
          builder->add_time_sample(prop_name, sample["time"].get_double(),
                                   std::move(sample_value));
        }
      }
    }
  }
  return true;
}

// Moves the opinions of a finished option root into the option itself, where
// the USDA parser puts them. What stays on `root` needs a content layer.
void LiftVariantOption(tn::PrimSpec* root, tn::PrimVariantData* out) {
  tn::PrimMetadata& meta = root->meta();
  out->authoredPropertyNames = root->authored_property_names();
  if (meta.active_authored) {
    out->active = std::exchange(meta.active, true);
    out->active_authored = std::exchange(meta.active_authored, false);
  }
  if (meta.hidden_authored) {
    out->hidden = std::exchange(meta.hidden, false);
    out->hidden_authored = std::exchange(meta.hidden_authored, false);
  }
  out->references = meta.references.get();
  out->payloads = meta.payloads.get();
  out->inherits = meta.inherits.get();
  out->specializes = meta.specializes.get();
  meta.references.clear();
  meta.payloads.clear();
  meta.inherits.clear();
  meta.specializes.clear();
  if (meta.arc_edits()) {
    out->arc_edits = std::make_shared<const tn::ArcListOps>(*meta.arc_edits());
    meta.clear_arc_edits();
  }
  if (meta.has_ext()) {
    if (!meta.doc().empty()) {
      out->doc = std::exchange(meta.doc(), std::string());
      meta.set_doc_authored(false);
    }
    if (!meta.kind().empty()) {
      out->kind = std::exchange(meta.kind(), std::string());
      meta.setKindAuthored(false);
    }
    out->variantSelections = std::move(meta.variantSelections());
    meta.variantSelections().clear();
    meta.setVariantSelectionsAuthored(false);
    meta.variantSelection.clear();
    // Nested sets are the ones with contents; the rest is only the edit.
    for (tn::PrimVariantSetData& set : meta.variantSets()) {
      if (!set.variants.empty()) out->variantSets.push_back(std::move(set));
    }
    meta.variantSets().clear();
    out->variantSetNameEdits =
        std::exchange(meta.variantSetNameEdits(), tn::StringListOps());
    out->unknownMeta = std::move(meta.unknownMeta());
    out->unknownFields = std::move(meta.unknownFields());
    meta.unknownMeta().clear();
    meta.unknownFields().clear();
    meta.trim_ext();
  }
  const std::vector<tn::PropSlot> slots = root->properties().slots();
  for (const tn::PropSlot& slot : slots) {
    const tn::Value* value = root->property_value(slot.name_id);
    const std::string* declared = root->property_type_name(slot.name_id);
    if (!value || (value->is_block() && declared) || slot.is_time_sampled() ||
        root->property_meta(slot.name_id) || root->connection(slot.name_id) ||
        root->connection_edit(slot.name_id) ||
        root->spline_source(slot.name_id) ||
        (declared && *declared !=
             tn::PrintTypeName(value->type_id(), value->is_array())))
      continue;
    const std::string name(tn::GetPropNameTable().get(slot.name_id));
    out->properties.emplace_back(name, *value, slot.flags);
    root->remove_property(slot.name_id);
  }
  for (const std::string& name : root->relationship_names()) {
    const auto* targets = root->relationship(name);
    if (!targets || targets->empty() || root->property_meta(name) ||
        root->relationship_edits().count(name)) continue;
    out->relationships[name] = *targets;
    if (const uint16_t flags = root->relationship_flags(name))
      out->relationshipFlags[name] = flags;
    root->remove_relationship(name);
  }
}

// A prim subtree with its variant contents, walked with an explicit stack. The
// body of each option is built in a layer of its own under "/__self__".
bool ParseLayerJSONPrimTree(const minijson::Value& root, tn::LayerBuilder* builder,
                            size_t* prim_count, size_t prim_limit,
                            std::string* error) {
  struct Frame {
    const minijson::Value* encoded = nullptr;
    tn::LayerBuilder* builder = nullptr;
    // Variant options only.
    std::unique_ptr<tn::Layer> layer;
    std::unique_ptr<tn::LayerBuilder> layer_builder;
    std::string set_name;
    size_t set_index = 0, option_index = 0, child_index = 0;
  };
  std::vector<Frame> stack;
  const auto fail = [error](const char* message) {
    if (error) *error = message;
    return false;
  };
  const auto open = [&](Frame frame) {
    if (stack.size() > 1024)
      return fail("Invalid Layer JSON prim or nesting/count limit exceeded");
    if (!ParseLayerJSONPrim(*frame.encoded, frame.builder,
                            frame.layer ? "__self__" : nullptr, prim_count,
                            prim_limit, error)) return false;
    const minijson::Value& children = (*frame.encoded)["children"];
    if (!children.is_null() && !children.is_object())
      return fail("Layer JSON children must be an object");
    stack.push_back(std::move(frame));
    return true;
  };
  Frame first;
  first.encoded = &root;
  first.builder = builder;
  if (!open(std::move(first))) return false;
  while (!stack.empty()) {
    Frame& frame = stack.back();
    const minijson::Value& sets = (*frame.encoded)["variantSetOptions"];
    if (frame.set_index < sets.size()) {
      const minijson::Value& set = sets[frame.set_index];
      const minijson::Value& options = set["options"];
      if (frame.option_index >= options.size()) {
        frame.option_index = 0;
        ++frame.set_index;
        continue;
      }
      Frame option;
      option.encoded = &options[frame.option_index++];
      option.layer = std::make_unique<tn::Layer>();
      option.layer_builder = std::make_unique<tn::LayerBuilder>(*option.layer);
      option.builder = option.layer_builder.get();
      option.set_name = set["name"].get_string();
      if (!open(std::move(option))) return false;
      continue;
    }
    const auto* children = (*frame.encoded)["children"].object_items();
    if (children && frame.child_index < children->size()) {
      const auto& child = (*children)[frame.child_index++];
      if (child.key != child.value()["name"].get_string())
        return fail("Layer JSON child prim key must match its name");
      Frame next;
      next.encoded = &child.value();
      next.builder = frame.builder;
      if (!open(std::move(next))) return false;
      continue;
    }
    if (!frame.layer) {
      frame.builder->end_prim();
      stack.pop_back();
      continue;
    }
    tn::PrimVariantData data;
    data.name = (*frame.encoded)["name"].get_string();
    tn::PrimSpec* self = frame.builder->current();
    LiftVariantOption(self, &data);
    const bool has_content = self->child_count() != 0 ||
        !self->type_name().empty() || !self->properties().slots().empty() ||
        !self->relationship_names().empty() || self->meta().has_ext() ||
        self->meta().instanceable_authored;
    frame.builder->end_prim();
    frame.builder->finalize();
    if (has_content) data.content = std::shared_ptr<tn::Layer>(std::move(frame.layer));
    const std::string set_name = std::move(frame.set_name);
    stack.pop_back();
    for (tn::PrimVariantSetData& set :
         stack.back().builder->current()->meta().variantSets()) {
      if (set.name != set_name) continue;
      set.variants.push_back(std::move(data));
      break;
    }
  }
  return true;
}

}  // namespace

int32_t LayerDocument::loadJSON(const uint8_t* bytes, uint32_t size) {
  constexpr size_t kJSONWorkingLimit = size_t{1} << 30;
  if (!bytes || !size) return failJSON_("Layer JSON input is empty");
  if (size > kMaxLayerJSONBytes || size > kJSONWorkingLimit / 8)
    return failJSON_("Layer JSON input exceeds its 1 GiB working budget");
  minijson::Value root;
  minijson::Error parse_error;
  minijson::ParseOptions parse_options;
  parse_options.max_depth = 1024;
  if (!minijson::Parse(reinterpret_cast<const char*>(bytes), size,
                       &root, &parse_error, parse_options)) {
    const std::string message = "Failed to parse Layer JSON: " + parse_error.message;
    return failJSON_(message.c_str());
  }
  if (!root.is_object() ||
      (root.contains("typeName") &&
       (!root["typeName"].is_string() ||
        root["typeName"].get_string() != "Layer")))
    return failJSON_("Layer JSON root must be a Layer object");
  std::string table_error;
  if (!ValidateLayerJSONTables(root, &table_error))
    return failJSON_(table_error.c_str());

  tn::Layer layer;
  const minijson::Value& metadata = root["metas"];
  if (!metadata.is_null() && !metadata.is_object())
    return failJSON_("Layer JSON metas must be an object");
  if (metadata.is_object()) {
    tn::LayerMeta& meta = layer.meta();
    const auto read_string = [&](const char* key, std::string* out,
                                 bool* authored) {
      const minijson::Value& field = metadata[key];
      if (field.is_null()) return true;
      if (!field.is_string()) return false;
      *out = field.get_string();
      *authored = true;
      return true;
    };
    if (!read_string("upAxis", &meta.upAxis, &meta.upAxis_set) ||
        !read_string("defaultPrim", &meta.defaultPrim, &meta.defaultPrim_set) ||
        !read_string("doc", &meta.doc, &meta.doc_set) ||
        !read_string("comment", &meta.comment, &meta.comment_set) ||
        !read_string("owner", &meta.owner, &meta.owner_set) ||
        !read_string("colorConfiguration", &meta.colorConfiguration,
                      &meta.colorConfiguration_set) ||
        !read_string("colorManagementSystem", &meta.colorManagementSystem,
                      &meta.colorManagementSystem_set) ||
        !read_string("renderSettingsPrimPath", &meta.renderSettingsPrimPath,
                      &meta.renderSettingsPrimPath_set))
      return failJSON_("Invalid Layer JSON string metadata");
    const auto read_number = [&](const char* key, double* out, bool* authored) {
      const minijson::Value& field = metadata[key];
      if (field.is_null()) return true;
      if (!field.is_number()) return false;
      *out = field.get_double();
      *authored = true;
      return true;
    };
    if (!read_number("metersPerUnit", &meta.metersPerUnit, &meta.metersPerUnit_set) ||
        !read_number("timeCodesPerSecond", &meta.timeCodesPerSecond,
                     &meta.timeCodesPerSecond_set) ||
        !read_number("framesPerSecond", &meta.framesPerSecond,
                     &meta.framesPerSecond_set) ||
        !read_number("startTimeCode", &meta.startTimeCode, &meta.startTimeCode_set) ||
        !read_number("endTimeCode", &meta.endTimeCode, &meta.endTimeCode_set) ||
        !read_number("kilogramsPerUnit", &meta.kilogramsPerUnit,
                     &meta.kilogramsPerUnit_set))
      return failJSON_("Invalid Layer JSON numeric metadata");
    if (!metadata["autoPlay"].is_null()) {
      if (!metadata["autoPlay"].is_boolean())
        return failJSON_("Invalid Layer JSON autoPlay metadata");
      meta.autoPlay = metadata["autoPlay"].get_bool();
      meta.autoPlay_set = true;
    }
    if (!metadata["playbackMode"].is_null()) {
      if (!metadata["playbackMode"].is_string())
        return failJSON_("Invalid Layer JSON playbackMode metadata");
      meta.playbackMode = metadata["playbackMode"].get_string() == "loop"
          ? "loop" : "none";
      meta.playbackMode_set = true;
    }
    if (!metadata["hasOwnedSubLayers"].is_null()) {
      if (!metadata["hasOwnedSubLayers"].is_boolean())
        return failJSON_("Invalid Layer JSON hasOwnedSubLayers metadata");
      meta.hasOwnedSubLayers = metadata["hasOwnedSubLayers"].get_bool();
      meta.hasOwnedSubLayers_set = true;
    }
    const minijson::Value& prim_children = metadata["primChildren"];
    if (!prim_children.is_null()) {
      if (!prim_children.is_array())
        return failJSON_("Layer JSON primChildren must be an array");
      for (const minijson::Value& child : prim_children) {
        if (!child.is_string())
          return failJSON_("Layer JSON primChildren must contain strings");
        meta.rootPrimOrder.push_back(child.get_string());
      }
      meta.rootPrimOrder_set = true;
    }
    const minijson::Value& sublayers = metadata["subLayers"];
    if (!sublayers.is_null()) {
      if (!sublayers.is_array())
        return failJSON_("Layer JSON subLayers must be an array");
      for (const minijson::Value& sublayer : sublayers) {
        if (!sublayer.is_object() || !sublayer["assetPath"].is_string())
          return failJSON_("Invalid Layer JSON subLayer record");
        meta.subLayers.push_back(sublayer["assetPath"].get_string());
        double offset = 0.0, scale = 1.0;
        const minijson::Value& layer_offset = sublayer["layerOffset"];
        if (!layer_offset.is_null()) {
          if (!layer_offset.is_object() ||
              (!layer_offset["offset"].is_null() &&
               !layer_offset["offset"].is_number()) ||
              (!layer_offset["scale"].is_null() &&
               !layer_offset["scale"].is_number()))
            return failJSON_("Invalid Layer JSON subLayer offset");
          if (layer_offset["offset"].is_number())
            offset = layer_offset["offset"].get_double();
          if (layer_offset["scale"].is_number())
            scale = layer_offset["scale"].get_double();
        }
        meta.subLayerOffsets.emplace_back(offset, scale);
      }
      meta.subLayers_set = true;
    }
    const minijson::Value& relocates = metadata["layerRelocates"];
    if (!relocates.is_null()) {
      if (!relocates.is_array())
        return failJSON_("Layer JSON layerRelocates must be an array");
      for (const minijson::Value& relocate : relocates) {
        if (!relocate.is_object() || !relocate["source"].is_string() ||
            !relocate["target"].is_string())
          return failJSON_("Invalid Layer JSON relocation record");
        tn::Path source = tn::Path::Parse(relocate["source"].get_string());
        // An empty target removes the source prim.
        const std::string target_text = relocate["target"].get_string();
        tn::Path target = tn::Path::Parse(target_text);
        if (!source.is_valid() || (!target_text.empty() && !target.is_valid()))
          return failJSON_("Invalid Layer JSON relocation path");
        meta.relocates.emplace_back(
            source.str(), target_text.empty() ? std::string() : target.str());
      }
      meta.relocates_set = true;
    }
    std::string unknown_error;
    if (!ParseUnknownMetadata(metadata, &meta.unknownMeta, &meta.unknownFields,
                              &unknown_error))
      return failJSON_(unknown_error.c_str());
    const auto read_dictionary = [&](const char* key, tn::Value* value,
                                     bool* authored) {
      const minijson::Value& field = metadata[key];
      if (field.is_null()) return true;
      if (!ParseDictionaryField(metadata, key, value)) return false;
      *authored = true;
      return true;
    };
    if (!read_dictionary("customLayerData", &meta.customLayerData,
                         &meta.customLayerData_set) ||
        !read_dictionary("expressionVariables", &meta.expressionVariables,
                         &meta.expressionVariables_set))
      return failJSON_("Invalid Layer JSON dictionary metadata");
  }

  const minijson::Value& specs = root["primSpecs"];
  if (!specs.is_null() && !specs.is_object())
    return failJSON_("Layer JSON primSpecs must be an object");
  tn::LayerBuilder builder(layer);
  size_t prim_count = 0;
  if (const auto* items = specs.object_items()) {
    for (const auto& item : *items) {
      if (!item.value().is_object() || !item.value()["name"].is_string() ||
          item.key != item.value()["name"].get_string())
        return failJSON_("Layer JSON root prim key must match its name");
      std::string error;
      if (!ParseLayerJSONPrimTree(item.value(), &builder, &prim_count, 1000000,
                                  &error))
        return failJSON_(error.c_str());
    }
  }
  builder.finalize();
  const size_t layer_bytes = layer.memory_usage();
  const size_t input_bytes = size;
  if (input_bytes > kJSONWorkingLimit / 4 ||
      layer_bytes > kJSONWorkingLimit - input_bytes * 4)
    return failJSON_("Layer JSON import working set exceeds 1 GiB");
  lightusd_stage* candidate = nullptr;
  const lightusd_status create_status = lightusd_stage_create(&candidate);
  if (create_status != LIGHTUSD_OK || !candidate)
    return failJSON_("Could not allocate a Layer JSON document");
  if (!lightusd_internal::SetNativeRootLayer(candidate, std::move(layer))) {
    lightusd_stage_destroy(candidate);
    return failJSON_("Could not install the imported Layer JSON");
  }
  if (stage_) lightusd_stage_destroy(stage_);
  stage_ = candidate;
  clearExport_();
  error_.clear();
  return 0;
}

}  // namespace web_core
}  // namespace lightusd
