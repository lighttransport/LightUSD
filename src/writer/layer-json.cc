// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#include "writer/layer-json.hh"
#include "writer/layer-json-internal.hh"
#include "layer/layer.hh"
#include "layer/prim-spec.hh"
#include "layer/arc-reference.hh"
#include "layer/listop-field-table.hh"
#include "layer/int64-listop.hh"
#include "crate/variant-holders.hh"
#include "types/type-info.hh"
#include <algorithm>
#include <limits>
#include <utility>
namespace tn = lightusd;
#include "writer/value-printer.hh"
#include "parser/lexer.hh"
#include "parser/value-parser.hh"
#include "composition/composition.hh"
#include "stage/stage.hh"

namespace lightusd {
using namespace layer_json_detail;
namespace {
size_t LazyDecodedBytes(tn::ValueView value) {
  size_t bytes = 0;
  std::vector<tn::ValueView> pending{value};
  while (!pending.empty()) {
    const tn::ValueView current = pending.back();
    pending.pop_back();
    if (current->is_lazy()) {
      size_t stride = tn::GetTypeSize(current->type_id());
      if (!stride) stride = sizeof(std::string);  // string-family arrays
      const size_t count = current->array_size();
      if (count > (kMaxLayerJSONBytes / 16 - bytes) / stride) return SIZE_MAX;
      bytes += count * stride;
    }
    if (auto dict = current->as_dictionary()) {
      for (const auto& entry : dict->entries()) pending.push_back(entry.second);
    }
  }
  return bytes;
}

bool ChargeLayerJSONValue(tn::ValueView value, size_t elements,
                          size_t* estimate) {
  if (!estimate || *estimate > kMaxLayerJSONBytes || elements == SIZE_MAX)
    return false;
  const size_t strings = value.dynamic_string_memory_usage();
  const size_t lazy_bytes = LazyDecodedBytes(value);
  if (lazy_bytes == SIZE_MAX) return false;
  const size_t remaining = kMaxLayerJSONBytes - *estimate;
  if (strings > remaining || elements > (remaining - strings) / 128 ||
      lazy_bytes > (remaining - strings) / 16) return false;
  *estimate += strings + std::max(elements * 128, lazy_bytes * 16);
  return true;
}

std::string LayerJSONValueText(tn::ValueView value) {
  std::string text = tn::PrintValue(value);
  switch (value.type_id()) {
    case tn::TypeId::Matrix2f: case tn::TypeId::Matrix2d:
    case tn::TypeId::Matrix3f: case tn::TypeId::Matrix3d:
    case tn::TypeId::Matrix4f: case tn::TypeId::Matrix4d: break;
    default: return text;
  }
  std::string spaced;
  spaced.reserve(text.size() + text.size() / 8);
  for (size_t i = 0; i < text.size(); ++i) {
    spaced.push_back(text[i]);
    if (i + 1 < text.size() && ((text[i] == '(' && text[i + 1] == '(') ||
                                (text[i] == ')' && text[i + 1] == ')')))
      spaced.push_back(' ');
  }
  return spaced;
}

// Size estimate and first specific error of one export.
struct ExportContext {
  size_t estimate = 256;
  std::string error;

  bool Charge(size_t amount) {
    if (estimate > kMaxLayerJSONBytes ||
        amount > kMaxLayerJSONBytes - estimate) return false;
    estimate += amount;
    return true;
  }
  bool ChargeText(size_t bytes, size_t overhead = 0) {
    if (overhead > kMaxLayerJSONBytes ||
        bytes > (kMaxLayerJSONBytes - overhead) / 8) return false;
    return Charge(bytes * 8 + overhead);
  }
  bool Fail(const std::string& message) {
    if (error.empty()) error = "Layer JSON export: " + message;
    return false;
  }
};

// Write a dictionary field, and `<key>Types` when its plain scalars need type
// hints to read back unchanged.
bool AddDictionary(ExportContext* ctx, minijson::Value* record,
                   const std::string& key, tn::ValueView value) {
  if (value.is_empty()) {  // authored, but holding nothing
    (*record)[key] = minijson::Value::object();
    return true;
  }
  if (!ChargeLayerJSONValue(value, MetadataValueEntryCount(value),
                            &ctx->estimate)) return false;
  if (!value.as_dictionary())
    return ctx->Fail(key + ": the value is not a dictionary");
  minijson::Value encoded, types;
  std::string error;
  if (!EncodeLayerMetadataValue(value, &encoded, &types, &error))
    return ctx->Fail(key + ": " + error);
  (*record)[key] = std::move(encoded);
  if (!types.is_null()) (*record)[key + "Types"] = std::move(types);
  return true;
}

bool AddStrings(ExportContext* ctx, minijson::Value* record, const char* key,
                const std::vector<std::string>& items) {
  minijson::Value encoded = minijson::Value::array();
  for (const std::string& item : items) {
    if (!ctx->ChargeText(item.size(), 32)) return false;
    encoded.push_back(item);
  }
  (*record)[key] = std::move(encoded);
  return true;
}

bool AddListOp(ExportContext* ctx, minijson::Value* operations, const char* op,
               const std::vector<std::string>& items) {
  minijson::Value record = minijson::Value::object();
  record["op"] = op;
  if (!AddStrings(ctx, &record, "items", items)) return false;
  operations->push_back(std::move(record));
  return true;
}

// The `[{op, items}]` form of list edits that are not explicit.
template <class Ops>
bool AddListEdits(ExportContext* ctx, minijson::Value* operations,
                  const Ops& edits) {
  const std::pair<const char*, const std::vector<std::string>*> lists[] = {
      {"add", &edits.added}, {"prepend", &edits.prepended},
      {"append", &edits.appended}, {"delete", &edits.deleted},
      {"order", &edits.ordered}};
  for (const auto& list : lists) {
    if (!list.second->empty() &&
        !AddListOp(ctx, operations, list.first, *list.second)) return false;
  }
  // An authored edit without items is still an opinion.
  return operations->size() != 0 || AddListOp(ctx, operations, "prepend", {});
}

bool AddStringListOps(ExportContext* ctx, minijson::Value* record,
                      const char* key, const tn::StringListOps& edits) {
  if (!edits.authored) return true;
  minijson::Value operations = minijson::Value::array();
  if (!(edits.is_explicit
            ? AddListOp(ctx, &operations, "", edits.explicit_items)
            : AddListEdits(ctx, &operations, edits))) return false;
  (*record)[key] = std::move(operations);
  return true;
}

// Unmodeled metadata: raw source text by name, and decoded crate fields.
bool AddUnknownMetadata(
    ExportContext* ctx, minijson::Value* record,
    const std::vector<std::pair<std::string, std::string>>& raw,
    const std::vector<tn::DecodedExtensionField>& fields) {
  if (!raw.empty()) {
    minijson::Value unknown = minijson::Value::object();
    for (const auto& entry : raw) {
      if (!ctx->ChargeText(entry.first.size() + entry.second.size(), 32))
        return false;
      unknown[entry.first] = entry.second;
    }
    (*record)["unregisteredMetas"] = std::move(unknown);
  }
  if (fields.empty()) return true;
  minijson::Value encoded = minijson::Value::array();
  for (const tn::DecodedExtensionField& field : fields) {
    if (!ctx->ChargeText(field.name.size() + field.unregistered_source.size(),
                         128)) return false;
    minijson::Value item = minijson::Value::object();
    item["name"] = field.name;
    if (field.unregistered) item["unregistered"] = true;
    if (!field.unregistered_source.empty())
      item["source"] = field.unregistered_source;
    if (field.int64_list_op) {
      minijson::Value stack = minijson::Value::array();
      for (const tn::Int64ListOp& op : field.int64_list_op->ops) {
        minijson::Value encoded_op = minijson::Value::object();
        encoded_op["bits"] = static_cast<int32_t>(op.bits);
        minijson::Value lists = minijson::Value::array();
        for (const tn::Value& list : op.items) {
          if (!ChargeLayerJSONValue(list, list.array_size(), &ctx->estimate))
            return false;
          lists.push_back(list.is_array() ? ValueJSON(list) : minijson::Value());
        }
        encoded_op["lists"] = std::move(lists);
        stack.push_back(std::move(encoded_op));
      }
      item["int64ListOps"] = std::move(stack);
    } else if (!field.value.is_empty()) {
      if (!ChargeLayerJSONValue(field.value,
                                MetadataValueEntryCount(field.value),
                                &ctx->estimate)) return false;
      minijson::Value value;
      std::string error;
      if (!EncodeLayerTypedValue(field.value, &value, &error))
        return ctx->Fail(field.name + ": " + error);
      item["value"] = std::move(value);
    }
    encoded.push_back(std::move(item));
  }
  (*record)["extensionFields"] = std::move(encoded);
  return true;
}

// Prim metadata other than composition arcs and variants.
bool EncodePrimMetadata(ExportContext* ctx, const tn::PrimMetadata& meta,
                        minijson::Value* out) {
  minijson::Value metas = minijson::Value::object();
  if (!meta.active || meta.active_authored) metas["active"] = meta.active;
  if (meta.hidden || meta.hidden_authored) metas["hidden"] = meta.hidden;
  if (meta.instanceable || meta.instanceable_authored)
    metas["instanceable"] = meta.instanceable;
  const auto add_text = [&](const char* key, const std::string& text,
                            bool authored) {
    if (!authored && text.empty()) return true;
    if (!ctx->ChargeText(text.size(), 32)) return false;
    metas[key] = text;
    return true;
  };
  if (!add_text("kind", meta.kind(), meta.kindAuthored()) ||
      !add_text("doc", meta.doc(), meta.doc_authored()) ||
      !add_text("comment", meta.comment(), meta.comment_authored()) ||
      !add_text("displayName", meta.displayName(), meta.displayNameAuthored()) ||
      !add_text("permission", meta.permission(), false)) return false;
  if ((meta.displayGroupOrderAuthored() || !meta.displayGroupOrder().empty()) &&
      !AddStrings(ctx, &metas, "displayGroupOrder", meta.displayGroupOrder()))
    return false;
  if ((meta.primOrderAuthored() || !meta.primOrder().empty()) &&
      !AddStrings(ctx, &metas, "primOrder", meta.primOrder())) return false;
  if ((meta.propertyOrderAuthored() || !meta.propertyOrder().empty()) &&
      !AddStrings(ctx, &metas, "propertyOrder", meta.propertyOrder()))
    return false;
  if (!AddStringListOps(ctx, &metas, "apiSchemas",
          tn::listop_field_detail::ApiSchemasNormalizedEdits(meta)) ||
      !AddStringListOps(ctx, &metas, "clipSets", meta.clipSetEdits()))
    return false;
  if (meta.relocatesAuthored() || !meta.relocates().empty()) {
    minijson::Value relocates = minijson::Value::array();
    for (const auto& entry : meta.relocates()) {
      if (!ctx->ChargeText(entry.first.size() + entry.second.size(), 64))
        return false;
      minijson::Value item = minijson::Value::object();
      item["source"] = entry.first;
      item["target"] = entry.second;
      relocates.push_back(std::move(item));
    }
    metas["relocates"] = std::move(relocates);
  }
  const auto add_dictionary = [&](const char* key, const tn::Value& value,
                                  bool authored) {
    return (!authored && value.is_empty()) ||
           AddDictionary(ctx, &metas, key, value);
  };
  if (!add_dictionary("customData", meta.customData(),
                      meta.customDataAuthored()) ||
      !add_dictionary("assetInfo", meta.assetInfo(), meta.assetInfoAuthored()) ||
      !add_dictionary("sdrMetadata", meta.sdrMetadata(),
                      meta.sdrMetadataAuthored()) ||
      !add_dictionary("clips", meta.clips(), meta.clipsAuthored()) ||
      !AddUnknownMetadata(ctx, &metas, meta.unknownMeta(), meta.unknownFields()))
    return false;
  if (!metas.empty()) *out = std::move(metas);
  return true;
}

// Metadata shared by attributes and relationships. `out` stays null when none
// is authored.
bool EncodePropertyMetadata(ExportContext* ctx, const tn::PropMeta* meta,
                            minijson::Value* out) {
  if (!meta) return true;
  minijson::Value metadata = minijson::Value::object();
  if (meta->authored & tn::PropMeta::kInterpolation)
    metadata["interpolation"] = tn::PrintValue(tn::Value(meta->interpolation));
  if (meta->authored & tn::PropMeta::kElementSize)
    metadata["elementSize"] = std::to_string(meta->elementSize);
  if (meta->authored & tn::PropMeta::kHidden)
    metadata["hidden"] = meta->hidden ? "1" : "0";
  if (meta->authored & tn::PropMeta::kComment) {
    if (!ctx->ChargeText(meta->comment.size())) return false;
    metadata["comment"] = tn::PrintValue(tn::Value(meta->comment));
  }
  if (meta->authored & tn::PropMeta::kWeight)
    metadata["weight"] = tn::PrintValue(tn::Value(meta->weight));
  const auto add_string_meta = [&](uint32_t flag, const char* key,
                                   const std::string& text) {
    if (!(meta->authored & flag)) return true;
    if (!ctx->ChargeText(text.size())) return false;
    metadata[key] = tn::PrintValue(tn::Value(text));
    return true;
  };
  if (!add_string_meta(tn::PropMeta::kColorSpace, "colorSpace", meta->colorSpace))
    return false;
  if (meta->authored & tn::PropMeta::kDisplayName) {
    if (!ctx->ChargeText(meta->displayName.size())) return false;
    metadata["displayName"] = tn::PrintValue(tn::Value(meta->displayName));
  }
  if (meta->authored & tn::PropMeta::kDisplayGroup) {
    if (!ctx->ChargeText(meta->displayGroup.size())) return false;
    metadata["displayGroup"] = tn::PrintValue(tn::Value(meta->displayGroup));
  }
  if (meta->authored & tn::PropMeta::kDoc) {
    if (!ctx->ChargeText(meta->doc.size())) return false;
    // Legacy's canonical metadata printer uses USDA triple quotes for
    // multiline documentation instead of escaping each newline.
    if (meta->doc.find('\n') != std::string::npos &&
        meta->doc.find('\\') == std::string::npos && meta->doc.back() != '"' &&
        meta->doc.find("\"\"\"") == std::string::npos)
      metadata["documentation"] = "\"\"\"" + meta->doc + "\"\"\"";
    else
      metadata["documentation"] = tn::PrintValue(tn::Value(meta->doc));
  }
  if (!add_string_meta(tn::PropMeta::kRenderType, "renderType", meta->renderType) ||
      !add_string_meta(tn::PropMeta::kConnectability, "connectability", meta->connectability) ||
      !add_string_meta(tn::PropMeta::kOutputName, "outputName", meta->outputName) ||
      !add_string_meta(tn::PropMeta::kBindMaterialAs, "bindMaterialAs", meta->bindMaterialAs) ||
      !add_string_meta(tn::PropMeta::kKind, "kind", meta->kind) ||
      !add_string_meta(tn::PropMeta::kPermission, "permission", meta->permission))
    return false;
  if (meta->authored & tn::PropMeta::kUnauthoredIdx)
    metadata["unauthoredValuesIndex"] =
        std::to_string(meta->unauthoredValuesIndex);
  if (meta->authored & tn::PropMeta::kAllowedTokens) {
    minijson::Value tokens = minijson::Value::array();
    for (const std::string& token : meta->allowedTokens) {
      if (!ctx->ChargeText(token.size())) return false;
      tokens.push_back(token);
    }
    metadata["allowedTokens"] = std::move(tokens);
  }
  const auto add_value_meta = [&](uint32_t flag, const char* key,
                                  tn::ValueView value) {
    return !(meta->authored & flag) ||
           AddDictionary(ctx, &metadata, key, value);
  };
  if (!add_value_meta(tn::PropMeta::kCustomData, "customData", meta->customData) ||
      !add_value_meta(tn::PropMeta::kAssetInfo, "assetInfo", meta->assetInfo) ||
      !add_value_meta(tn::PropMeta::kSdrMetadata, "sdrMetadata", meta->sdrMetadata))
    return false;
  if (!AddUnknownMetadata(ctx, &metadata, meta->unknownMeta,
                          meta->unknownFields)) return false;
  if (!metadata.empty()) *out = std::move(metadata);
  return true;
}

// The own opinions of a prim, or of a variant option presented as one: all but
// its children and the contents of `sets`.
minijson::Value EncodePrimSpec(ExportContext* ctx, const tn::PrimSpec* prim,
                               const std::vector<tn::PrimVariantSetData>& sets,
                               bool variant_option) {
  const auto charge_text = [ctx](size_t bytes, size_t overhead = 0) {
    return ctx->ChargeText(bytes, overhead);
  };
  minijson::Value result = minijson::Value::object();
  if (!charge_text(prim->name().size()) ||
      !charge_text(prim->type_name().size(), 256))
    return minijson::Value();
  result["name"] = prim->name();
  result["typeName"] = prim->type_name();
  switch (prim->specifier()) {
    case tn::PrimSpecifier::Def: result["specifier"] = "def"; break;
    case tn::PrimSpecifier::Over: result["specifier"] = "over"; break;
    case tn::PrimSpecifier::Class: result["specifier"] = "class"; break;
  }
  const tn::PrimMetadata& prim_meta = prim->meta();
  const tn::ArcListOps* arc_edits = prim_meta.arc_edits();
  const auto encode_path_ops = [&](const char* field,
                                   const std::vector<std::string>& paths,
                                   const tn::ArcListOp* edit,
                                   bool structured = false) {
    if ((!edit || !edit->authored) && paths.empty()) return true;
    minijson::Value operations = minijson::Value::array();
    const auto append = [&](const char* op,
                            const std::vector<std::string>& items) {
      minijson::Value record = minijson::Value::object();
      minijson::Value encoded_items = minijson::Value::array();
      for (const std::string& item : items) {
        if (structured) {
          const tn::CompositionArc arc = tn::Compositor::ParseReference(item);
          if (!charge_text(arc.asset_path.size() + arc.prim_path.size(), 96))
            return false;
          minijson::Value value = minijson::Value::object();
          value["assetPath"] = arc.asset_path;
          value["primPath"] = arc.prim_path.empty() ? "#INVALID#" : arc.prim_path;
          if (!arc.layer_offset.empty()) {
            double offset = 0.0, scale = 1.0;
            tn::Compositor::ParseLayerOffset(arc.layer_offset, offset, scale);
            if (offset != 0.0 || scale != 1.0) {
              value["offset"] = offset;
              value["scale"] = scale;
            }
          }
          const std::string custom_data = tn::ArcReferenceCustomData(item);
          if (!custom_data.empty()) {
            if (!charge_text(custom_data.size(), 128)) return false;
            tn::Lexer lexer(custom_data.data(), custom_data.size());
            tn::ParseResult parsed = tn::ParseValue(lexer, tn::TypeId::Dictionary);
            if (!parsed.success || lexer.peek().type != tn::TokenType::Eof ||
                !parsed.value.as_dictionary() ||
                !AddDictionary(ctx, &value, "customData", parsed.value))
              return false;
          }
          encoded_items.push_back(std::move(value));
          continue;
        }
        const std::string path = item.size() >= 2 && item.front() == '<' &&
            item.back() == '>' ? item.substr(1, item.size() - 2) : item;
        if (!charge_text(path.size(), 32)) return false;
        encoded_items.push_back(path);
      }
      record["op"] = op;
      record["items"] = std::move(encoded_items);
      operations.push_back(std::move(record));
      return true;
    };
    if (!edit || !edit->authored || edit->is_explicit) {
      if (!append("", paths)) return false;
    } else {
      if ((!edit->added.empty() && !append("add", edit->added)) ||
          (!edit->prepended.empty() && !append("prepend", edit->prepended)) ||
          (!edit->appended.empty() && !append("append", edit->appended)) ||
          (!edit->deleted.empty() && !append("delete", edit->deleted)) ||
          (!edit->ordered.empty() && !append("order", edit->ordered))) return false;
      // An authored edit without items is still an opinion.
      if (operations.size() == 0 && !append("prepend", {})) return false;
    }
    result[field] = std::move(operations);
    return true;
  };
  if (!encode_path_ops("inherits", prim_meta.inherits,
                       arc_edits ? &arc_edits->inherits : nullptr) ||
      !encode_path_ops("specializes", prim_meta.specializes,
                       arc_edits ? &arc_edits->specializes : nullptr) ||
      !encode_path_ops("references", prim_meta.references,
                       arc_edits ? &arc_edits->references : nullptr, true) ||
      !encode_path_ops("payloads", prim_meta.payloads,
                       arc_edits ? &arc_edits->payloads : nullptr, true))
    return minijson::Value();
  const tn::StringListOps& variant_edits = prim_meta.variantSetNameEdits();
  if (variant_edits.authored) {
    if (!AddStringListOps(ctx, &result, "variantSets", variant_edits))
      return minijson::Value();
  } else if (!sets.empty() && !variant_option) {
    std::vector<std::string> names;
    for (const tn::PrimVariantSetData& set : sets) names.push_back(set.name);
    minijson::Value operations = minijson::Value::array();
    if (!AddListOp(ctx, &operations, "prepend", names))
      return minijson::Value();
    result["variantSets"] = std::move(operations);
  }
  const bool set_selected = std::any_of(sets.begin(), sets.end(),
      [](const tn::PrimVariantSetData& set) { return !set.selected.empty(); });
  if (prim_meta.variantSelectionsAuthored() || set_selected ||
      !prim_meta.variantSelections().empty() ||
      !prim_meta.variantSelection.empty()) {
    minijson::Value selections = minijson::Value::object();
    for (const auto& selection : prim_meta.variantSelections()) {
      if (!charge_text(selection.first.size() + selection.second.size(), 64))
        return minijson::Value();
      selections[selection.first] = selection.second;
    }
    if (prim_meta.variantSelections().empty() &&
        !prim_meta.variantSelection.empty()) {
      const size_t equal = prim_meta.variantSelection.find('=');
      if (equal != std::string::npos) {
        const std::string name = prim_meta.variantSelection.substr(0, equal);
        const std::string selected = prim_meta.variantSelection.substr(equal + 1);
        if (!charge_text(name.size() + selected.size(), 64))
          return minijson::Value();
        selections[name] = selected;
      }
    }
    for (const tn::PrimVariantSetData& set : sets) {
      if (set.selected.empty() || selections.contains(set.name)) continue;
      if (!charge_text(set.name.size() + set.selected.size(), 64))
        return minijson::Value();
      selections[set.name] = set.selected;
    }
    result["variants"] = std::move(selections);
  }
  minijson::Value metas;
  if (!EncodePrimMetadata(ctx, prim_meta, &metas)) return minijson::Value();
  if (!metas.is_null()) result["metas"] = std::move(metas);
  minijson::Value properties = minijson::Value::object();
  const tn::PropNameTable& names = tn::GetPropNameTable();
  for (const tn::PropSlot& slot : prim->properties().slots()) {
    if (slot.is_relationship()) continue;  // written below
    const std::string name(names.get(slot.name_id));
    const std::string* declared = prim->property_type_name(slot.name_id);
    const std::string type_name = declared ? *declared
        : tn::PrintTypeName(static_cast<tn::TypeId>(slot.value_type), slot.is_array());
    if (!charge_text(name.size()) || !charge_text(type_name.size(), 256))
      return minijson::Value();
    minijson::Value property = minijson::Value::object();
    minijson::Value attribute = minijson::Value::object();
    const tn::Value* property_value = prim->property_value(slot.name_id);
    // Array edits and undecodable extension defaults keep their canonical
    // USDA text instead of a Value; legacy exports that text as the value.
    const std::string* raw_default = property_value ? nullptr
        : prim->raw_default_source(slot.name_id);
    const tn::PropMeta* prop_meta = prim->property_meta(slot.name_id);
    minijson::Value metadata;
    if (!EncodePropertyMetadata(ctx, prop_meta, &metadata))
      return minijson::Value();
    const std::string* spline = prim->spline_source(slot.name_id);
    if (spline && !charge_text(spline->size(), 32)) return minijson::Value();
    // An authored `timeSamples = {}` is an opinion without samples.
    const bool empty_samples = slot.is_time_sampled() &&
        !prim->has_time_samples(slot.name_id);
    if (!slot.is_connection() && !property_value && !raw_default &&
        !prim->has_time_samples(slot.name_id)) {
      property["propertyType"] = "emptyAttribute";
      property["typeName"] = type_name;
      property["isCustom"] = slot.is_custom();
      property["listEditQual"] = "resetToExplicit";
      property["isAttribute"] = true;
      property["isRelationship"] = false;
      property["isEmpty"] = true;
      property["isAttributeConnection"] = false;
      if (slot.is_uniform()) property["variability"] = "uniform";
      if (!metadata.is_null()) property["metadata"] = std::move(metadata);
      if (spline) property["spline"] = *spline;
      if (empty_samples) property["timeSamples"] = minijson::Value::array();
      properties[name] = std::move(property);
      continue;
    }
    attribute["name"] = (prim->has_time_samples(slot.name_id) ||
        (property_value && property_value->is_block())) ? name : "";
    attribute["typeName"] = type_name;
    attribute["variability"] = slot.is_uniform() ? "uniform" : "varying";
    attribute["isConnection"] = slot.is_connection();
    if (prop_meta && (prop_meta->authored & tn::PropMeta::kInterpolation))
      attribute["interpolation"] = prop_meta->interpolation;
    if (!metadata.is_null()) attribute["metadata"] = std::move(metadata);
    if (spline) attribute["spline"] = *spline;
    property["propertyType"] = slot.is_connection() ? "connection" : "attribute";
    property["isCustom"] = slot.is_custom();
    property["listEditQual"] = "resetToExplicit";
    property["isAttribute"] = true;
    property["isRelationship"] = false;
    property["isAttributeConnection"] = slot.is_connection();
    if (slot.is_connection()) property["valueTypeName"] = attribute["typeName"];
    const std::vector<tn::Path>* connections = prim->connection(name);
    property["isEmpty"] = !property_value && !raw_default &&
        !prim->has_time_samples(slot.name_id) &&
        (!connections || connections->empty());
    if (connections && !connections->empty()) {
      if (connections->size() == 1) {
        if (!charge_text(connections->front().str().size(), 8))
          return minijson::Value();
        attribute["connection"] = connections->front().str();
      }
      else {
        minijson::Value targets = minijson::Value::array();
        for (const tn::Path& target : *connections) {
          if (!charge_text(target.str().size(), 8)) return minijson::Value();
          targets.push_back(target.str());
        }
        attribute["connections"] = std::move(targets);
      }
    }
    const tn::ArcListOp* connection_edit = prim->connection_edit(slot.name_id);
    if (connection_edit && connection_edit->authored &&
        !connection_edit->is_explicit) {
      minijson::Value edits = minijson::Value::array();
      if (!AddListEdits(ctx, &edits, *connection_edit)) return minijson::Value();
      attribute["connectionEdits"] = std::move(edits);
    } else if (connections && connections->empty()) {
      attribute["connectionBlocked"] = true;  // `.connect = None`
    }
    const tn::Value* value = property_value;
    const auto* samples = prim->time_samples(slot.name_id);
    const bool has_samples = samples && !samples->empty();
    const bool blocked_value = value && value->is_block();
    const bool has_value = (value != nullptr && !blocked_value) ||
        raw_default || has_samples;
    attribute["hasValue"] = has_value;
    attribute["valueType"] = blocked_value ? "blocked"
        : (has_value ? "data" : "empty");
    if (value && !blocked_value) {
      const size_t elements = value->array_size();
      if (!ChargeLayerJSONValue(*value, elements, &ctx->estimate))
        return minijson::Value();
      const std::string printed = LayerJSONValueText(*value);
      if (!charge_text(printed.size(), 8)) return minijson::Value();
      attribute["value"] = printed;
      attribute["valueTypeName"] = attribute["typeName"];
    } else if (raw_default) {
      if (!charge_text(raw_default->size(), 8)) return minijson::Value();
      attribute["value"] = *raw_default;
      attribute["valueTypeName"] = attribute["typeName"];
    } else {
      attribute["value"] = minijson::Value();
      if (has_samples) attribute["valueTypeName"] = attribute["typeName"];
    }
    attribute["hasTimeSamples"] = has_samples;
    if (has_samples) {
      minijson::Value encoded = minijson::Value::array();
      for (const auto& sample : *samples) {
        const tn::Value* sample_value = prim->time_sample_value(sample.second);
        if (!sample_value) return minijson::Value();
        const size_t elements = sample_value->array_size();
        if (!ChargeLayerJSONValue(*sample_value, elements, &ctx->estimate))
          return minijson::Value();
        const std::string printed = LayerJSONValueText(*sample_value);
        if (!charge_text(printed.size(), 64)) return minijson::Value();
        minijson::Value item = minijson::Value::object();
        item["time"] = sample.first;
        const bool sample_blocked = sample_value->is_block();
        item["blocked"] = sample_blocked;
        item["value"] = sample_blocked ? minijson::Value() : minijson::Value(printed);
        encoded.push_back(std::move(item));
      }
      attribute["timeSamples"] = std::move(encoded);
    } else if (empty_samples) {
      attribute["timeSamples"] = minijson::Value::array();
    }
    property["attribute"] = std::move(attribute);
    properties[name] = std::move(property);
  }
  for (const std::string& name : prim->relationship_names()) {
    if (!charge_text(name.size(), 96)) return minijson::Value();
    minijson::Value property = minijson::Value::object();
    minijson::Value rel = minijson::Value::object();
    rel["type"] = "relationship";
    const auto* targets = prim->relationship(name);
    const auto edit_it = prim->relationship_edits().find(name);
    const tn::ArcListOp* edit = edit_it == prim->relationship_edits().end()
        ? nullptr : &edit_it->second;
    const std::vector<std::string>* edit_targets = nullptr;
    const char* list_qualifier = "resetToExplicit";
    size_t edit_lists = 0;
    if (edit && edit->authored && !edit->is_explicit) {
      const std::pair<const char*, const std::vector<std::string>*> candidates[] = {
          {"add", &edit->added}, {"prepend", &edit->prepended},
          {"append", &edit->appended}, {"delete", &edit->deleted},
          {"order", &edit->ordered}};
      for (const auto& candidate : candidates) {
        if (candidate.second->empty()) continue;
        if (++edit_lists > 1) continue;
        edit_targets = candidate.second;
        list_qualifier = candidate.first;
      }
    }
    rel["listEditQual"] = list_qualifier;
    // The fields below hold a single operation; state them all when there are
    // more (or when the edit has no items).
    if (edit && edit->authored && !edit->is_explicit && edit_lists != 1) {
      minijson::Value edits = minijson::Value::array();
      if (!AddListEdits(ctx, &edits, *edit)) return minijson::Value();
      rel["listEdits"] = std::move(edits);
    }
    const uint16_t rel_flags = prim->relationship_flags(name);
    if ((rel_flags & tn::PropSlot::kFlagVariabilityAuthored) &&
        (rel_flags & tn::PropSlot::kFlagVarying))
      rel["variability"] = "varying";
    if (const tn::PropMeta* meta = prim->property_meta(name)) {
      minijson::Value metadata;
      if (!EncodePropertyMetadata(ctx, meta, &metadata))
        return minijson::Value();
      if (!metadata.is_null()) rel["metadata"] = std::move(metadata);
      if ((meta->authored & tn::PropMeta::kRelDefault) ||
          !meta->relDefault.empty()) {
        if (!charge_text(meta->relDefault.size(), 32)) return minijson::Value();
        rel["default"] = meta->relDefault;
      }
    }
    const bool explicit_empty = (!targets || targets->empty()) &&
        edit && edit->authored && edit->is_explicit;
    const bool blocked = explicit_empty && edit->is_value_block;
    const size_t target_count = edit_targets ? edit_targets->size()
        : (targets ? targets->size() : 0);
    const auto target_at = [&](size_t i) -> std::string {
      return edit_targets ? (*edit_targets)[i] : (*targets)[i].str();
    };
    if (blocked) {
      rel["valueType"] = "valueBlock";
      rel["hasTargets"] = false;
      rel["blocked"] = true;
    } else if (target_count == 0 && !explicit_empty) {
      rel["valueType"] = "defineOnly";
      rel["hasTargets"] = false;
    } else if (target_count == 1 && !edit_targets) {
      rel["valueType"] = "path";
      rel["hasTargets"] = true;
      rel["target"] = target_at(0);
      property["relationTarget"] = target_at(0);
      minijson::Value relation_targets = minijson::Value::array();
      relation_targets.push_back(target_at(0));
      property["relationTargets"] = std::move(relation_targets);
      if (!charge_text(target_at(0).size(), 8)) return minijson::Value();
    } else {
      rel["valueType"] = "pathVector";
      rel["hasTargets"] = true;
      rel["targets"] = minijson::Value::array();
      minijson::Value relation_targets = minijson::Value::array();
      for (size_t i = 0; i < target_count; ++i) {
        const std::string target = target_at(i);
        if (!charge_text(target.size(), 8)) return minijson::Value();
        rel["targets"].push_back(target);
        relation_targets.push_back(target);
      }
      rel["targetCount"] = static_cast<uint32_t>(target_count);
      if (target_count > 0) property["relationTarget"] = target_at(0);
      if (target_count > 0) property["relationTargets"] = std::move(relation_targets);
    }
    property["propertyType"] = target_count == 0 && !explicit_empty
        ? "noTargetsRelationship" : "relationship";
    property["relationship"] = std::move(rel);
    property["isCustom"] = (rel_flags & tn::PropSlot::kFlagCustom) != 0;
    property["listEditQual"] = list_qualifier;
    property["isAttribute"] = false;
    property["isRelationship"] = true;
    property["isEmpty"] = !explicit_empty && target_count == 0;
    property["isAttributeConnection"] = false;
    properties[name] = std::move(property);
  }
  if (!properties.empty()) result["properties"] = std::move(properties);
  return result;
}

// One variant option as a prim spec: the content root's opinions plus the
// option's inline ones. The option's nested variant sets are not copied.
bool BuildOptionSpec(ExportContext* ctx, const tn::PrimVariantData& option,
                     const tn::PrimSpec* root, tn::PrimSpec* out) {
  if (root) *out = root->Clone();
  else out->set_specifier(tn::PrimSpecifier::Over);
  out->set_name(option.name);
  out->clear_child_indices();
  for (const tn::VariantProperty& property : option.properties) {
    if (property.value.is_empty()) {
      if (out->property(property.name)) continue;
      return ctx->Fail("variant property '" + property.name +
                       "' has neither a value nor a type");
    }
    out->upsert_property(property.name, property.value, property.flags);
  }
  for (const auto& relationship : option.relationships) {
    const auto edit = out->relationship_edits().find(relationship.first);
    if (edit != out->relationship_edits().end() && edit->second.authored)
      return ctx->Fail("variant relationship '" + relationship.first +
                       "' has both explicit targets and list edits");
    out->set_relationship_targets(relationship.first, relationship.second);
    const auto flags = option.relationshipFlags.find(relationship.first);
    if (flags != option.relationshipFlags.end())
      out->set_relationship_flags(relationship.first, flags->second);
  }
  tn::PrimMetadata& meta = out->meta();
  if (!option.active || option.active_authored) {
    meta.active = option.active;
    meta.active_authored = true;
  }
  if (option.hidden || option.hidden_authored) {
    meta.hidden = option.hidden;
    meta.hidden_authored = true;
  }
  if (!option.doc.empty()) meta.doc() = option.doc;
  if (!option.kind.empty()) meta.kind() = option.kind;
  tn::ArcListOps edits;
  if (option.arc_edits) edits = *option.arc_edits;
  else if (meta.arc_edits()) edits = *meta.arc_edits();
  bool arcs_authored = false;
  const auto add_arcs = [&](const std::vector<std::string>& arcs,
                            tn::LazyStringList* list, tn::ArcListOp* edit) {
    if (!arcs.empty()) *list = arcs;
    if (!list->empty() && !edit->authored) {
      // Option arcs without a recorded edit are a plain `prepend`.
      edit->authored = true;
      edit->is_explicit = false;
      edit->prepended = list->get();
    }
    arcs_authored = arcs_authored || edit->authored;
  };
  add_arcs(option.references, &meta.references, &edits.references);
  add_arcs(option.payloads, &meta.payloads, &edits.payloads);
  add_arcs(option.inherits, &meta.inherits, &edits.inherits);
  add_arcs(option.specializes, &meta.specializes, &edits.specializes);
  if (arcs_authored) meta.ensure_arc_edits() = std::move(edits);
  if (!option.variantSelections.empty())
    meta.variantSelections() = option.variantSelections;
  if (option.variantSetNameEdits.authored)
    meta.variantSetNameEdits() = option.variantSetNameEdits;
  if (!option.unknownMeta.empty()) meta.unknownMeta() = option.unknownMeta;
  if (!option.unknownFields.empty())
    meta.unknownFields() = option.unknownFields;
  return true;
}

// A prim subtree, children and variant contents included. The walk keeps its
// own stack; an option's body counts as one more nesting level.
minijson::Value EncodePrimTree(ExportContext* ctx, const tn::Layer& root_layer,
                               uint32_t root_index) {
  struct Frame {
    const tn::Layer* layer;  // null: a variant option without child prims
    std::vector<const tn::PrimSpec*> children;
    const std::vector<tn::PrimVariantSetData>* sets;
    std::string name;
    minijson::Value json;
    minijson::Value set_json, option_json, child_json;
    size_t set_index = 0, option_index = 0, child_index = 0;
    bool option = false;
  };
  std::vector<Frame> stack;
  const auto open_prim = [&](const tn::Layer* layer, uint32_t index) {
    const tn::PrimSpec* prim = layer->prim(index);
    if (!prim || stack.size() > 1024) return false;
    Frame frame;
    frame.layer = layer;
    frame.children = layer->children(index);
    frame.sets = &prim->meta().variantSets();
    frame.name = prim->name();
    frame.json = EncodePrimSpec(ctx, prim, *frame.sets, false);
    if (frame.json.is_null()) return false;
    stack.push_back(std::move(frame));
    return true;
  };
  const auto open_option = [&](const tn::PrimVariantData& option) {
    if (stack.size() > 1024) return false;
    Frame frame;
    frame.layer = option.content.get();
    frame.sets = &option.variantSets;
    const tn::PrimSpec* root = nullptr;
    if (frame.layer && frame.layer->prim_count() != 0) {
      const uint32_t index = frame.layer->index_at_path("/__self__");
      root = index == UINT32_MAX ? nullptr : frame.layer->prim(index);
      if (!root)
        return ctx->Fail("variant option '" + option.name +
                         "' has contents without a root");
      frame.children = frame.layer->children(index);
    }
    frame.name = option.name;
    frame.option = true;
    tn::PrimSpec spec;
    if (!BuildOptionSpec(ctx, option, root, &spec)) return false;
    frame.json = EncodePrimSpec(ctx, &spec, *frame.sets, true);
    if (frame.json.is_null()) return false;
    stack.push_back(std::move(frame));
    return true;
  };
  if (!open_prim(&root_layer, root_index)) return minijson::Value();
  while (true) {
    Frame& frame = stack.back();
    if (frame.set_index < frame.sets->size()) {
      const tn::PrimVariantSetData& set = (*frame.sets)[frame.set_index];
      if (frame.option_index < set.variants.size()) {
        if (!open_option(set.variants[frame.option_index++]))
          return minijson::Value();
        continue;
      }
      if (!set.variants.empty()) {
        if (!ctx->ChargeText(set.name.size(), 64)) return minijson::Value();
        minijson::Value item = minijson::Value::object();
        item["name"] = set.name;
        item["options"] = std::move(frame.option_json);
        frame.option_json = minijson::Value();
        frame.set_json.push_back(std::move(item));
      }
      frame.option_index = 0;
      ++frame.set_index;
      continue;
    }
    if (frame.child_index < frame.children.size()) {
      const tn::PrimSpec* child = frame.children[frame.child_index++];
      const uint32_t index =
          child ? frame.layer->index_at_path(child->path().str()) : UINT32_MAX;
      if (index == UINT32_MAX || !open_prim(frame.layer, index))
        return minijson::Value();
      continue;
    }
    minijson::Value done = std::move(frame.json);
    if (!frame.set_json.is_null())
      done["variantSetOptions"] = std::move(frame.set_json);
    if (!frame.child_json.is_null())
      done["children"] = std::move(frame.child_json);
    const std::string name = std::move(frame.name);
    const bool option = frame.option;
    stack.pop_back();
    if (stack.empty()) return done;
    if (option) stack.back().option_json.push_back(std::move(done));
    else stack.back().child_json[name] = std::move(done);
  }
}

// True when variants are held as bracketed prims (`/P/{set=option}`), the
// crate writer's form, rather than in the owner's metadata.
bool HasVariantHolders(const tn::Layer& layer) {
  for (const tn::PrimSpec& prim : layer.prims()) {
    const std::string& name = prim.name();
    if (name.size() >= 2 && name.front() == '{' && name.back() == '}')
      return true;
  }
  return false;
}

}  // namespace

nonstd::expected<std::string, std::string> WriteLayerToJSON(const Layer& input) {
  const Layer* layer = &input;
  Layer inlined;
  if (HasVariantHolders(input)) {
    inlined = input.Clone();
    InlineVariantHolders(&inlined);
    layer = &inlined;
  }
  const size_t retained = layer->memory_usage();
  if (retained > kMaxLayerJSONBytes / 16)
    return nonstd::make_unexpected<std::string>("Layer JSON output exceeds 512 MiB limit");
  const tn::LayerMeta& meta = layer->meta();
  ExportContext ctx;
  size_t& estimate = ctx.estimate;
  for (const std::string* text : {&meta.doc, &meta.comment, &meta.owner,
       &meta.playbackMode,
       &meta.defaultPrim, &meta.upAxis, &meta.colorConfiguration,
       &meta.colorManagementSystem, &meta.renderSettingsPrimPath}) {
    if (text->size() > (kMaxLayerJSONBytes - estimate) / 8)
      return nonstd::make_unexpected<std::string>("Layer JSON output exceeds 512 MiB limit");
    estimate += text->size() * 8;
  }
  minijson::Value root = minijson::Value::object();
  root["name"] = "";
  root["typeName"] = "Layer";
  minijson::Value encoded_meta = minijson::Value::object();
  if (meta.upAxis_set) encoded_meta["upAxis"] = meta.upAxis;
  if (meta.defaultPrim_set) encoded_meta["defaultPrim"] = meta.defaultPrim;
  if (meta.metersPerUnit_set) encoded_meta["metersPerUnit"] = meta.metersPerUnit;
  if (meta.timeCodesPerSecond_set)
    encoded_meta["timeCodesPerSecond"] = meta.timeCodesPerSecond;
  if (meta.framesPerSecond_set)
    encoded_meta["framesPerSecond"] = meta.framesPerSecond;
  if (meta.startTimeCode_set) encoded_meta["startTimeCode"] = meta.startTimeCode;
  if (meta.endTimeCode_set) encoded_meta["endTimeCode"] = meta.endTimeCode;
  if (meta.kilogramsPerUnit_set)
    encoded_meta["kilogramsPerUnit"] = meta.kilogramsPerUnit;
  if (meta.doc_set) encoded_meta["doc"] = meta.doc;
  if (meta.comment_set) encoded_meta["comment"] = meta.comment;
  if (meta.owner_set) encoded_meta["owner"] = meta.owner;
  if (meta.colorConfiguration_set)
    encoded_meta["colorConfiguration"] = meta.colorConfiguration;
  if (meta.colorManagementSystem_set)
    encoded_meta["colorManagementSystem"] = meta.colorManagementSystem;
  if (meta.renderSettingsPrimPath_set)
    encoded_meta["renderSettingsPrimPath"] = meta.renderSettingsPrimPath;
  if (meta.autoPlay_set) encoded_meta["autoPlay"] = meta.autoPlay;
  if (meta.playbackMode_set)
    encoded_meta["playbackMode"] = meta.playbackMode;
  if (meta.hasOwnedSubLayers_set)
    encoded_meta["hasOwnedSubLayers"] = meta.hasOwnedSubLayers;
  if (meta.rootPrimOrder_set) {
    minijson::Value children = minijson::Value::array();
    for (const std::string& child : meta.rootPrimOrder) {
      if (child.size() > (kMaxLayerJSONBytes - estimate) / 8)
        return nonstd::make_unexpected<std::string>("Layer JSON output exceeds 512 MiB limit");
      estimate += child.size() * 8;
      children.push_back(child);
    }
    encoded_meta["primChildren"] = std::move(children);
  }
  if (meta.subLayers_set) {
    minijson::Value sublayers = minijson::Value::array();
    for (size_t i = 0; i < meta.subLayers.size(); ++i) {
      const std::string& asset = meta.subLayers[i];
      if (asset.size() > (kMaxLayerJSONBytes - estimate) / 8)
        return nonstd::make_unexpected<std::string>("Layer JSON output exceeds 512 MiB limit");
      estimate += asset.size() * 8;
      minijson::Value sublayer = minijson::Value::object();
      sublayer["assetPath"] = asset;
      if (i < meta.subLayerOffsets.size() &&
          (meta.subLayerOffsets[i].first != 0.0 ||
           meta.subLayerOffsets[i].second != 1.0)) {
        minijson::Value offset = minijson::Value::object();
        offset["offset"] = meta.subLayerOffsets[i].first;
        offset["scale"] = meta.subLayerOffsets[i].second;
        sublayer["layerOffset"] = std::move(offset);
      }
      sublayers.push_back(std::move(sublayer));
    }
    encoded_meta["subLayers"] = std::move(sublayers);
  }
  if (meta.relocates_set || !meta.relocates.empty()) {
    minijson::Value relocates = minijson::Value::array();
    for (const auto& entry : meta.relocates) {
      if (entry.first.size() > (kMaxLayerJSONBytes - estimate) / 8 ||
          entry.second.size() > (kMaxLayerJSONBytes - estimate - entry.first.size() * 8) / 8)
        return nonstd::make_unexpected<std::string>("Layer JSON output exceeds 512 MiB limit");
      estimate += (entry.first.size() + entry.second.size()) * 8;
      minijson::Value item = minijson::Value::object();
      item["source"] = entry.first;
      item["target"] = entry.second;
      relocates.push_back(std::move(item));
    }
    encoded_meta["layerRelocates"] = std::move(relocates);
  }
  if (!meta.unknownMeta.empty()) {
    minijson::Value unknown = minijson::Value::object();
    for (const auto& entry : meta.unknownMeta) {
      if (entry.first.size() > (kMaxLayerJSONBytes - estimate) / 8 ||
          entry.second.size() > (kMaxLayerJSONBytes - estimate - entry.first.size() * 8) / 8)
        return nonstd::make_unexpected<std::string>("Layer JSON output exceeds 512 MiB limit");
      estimate += (entry.first.size() + entry.second.size()) * 8;
      unknown[entry.first] = entry.second;
    }
    encoded_meta["unregisteredMetas"] = std::move(unknown);
  }
  const auto failure = [&ctx](const char* fallback) {
    return nonstd::make_unexpected<std::string>(
        ctx.error.empty() ? std::string(fallback) : ctx.error);
  };
  if ((meta.customLayerData_set &&
       !AddDictionary(&ctx, &encoded_meta, "customLayerData",
                      meta.customLayerData)) ||
      (meta.expressionVariables_set &&
       !AddDictionary(&ctx, &encoded_meta, "expressionVariables",
                      meta.expressionVariables)) ||
      !AddUnknownMetadata(&ctx, &encoded_meta, {}, meta.unknownFields))
    return failure("Layer JSON output exceeds 512 MiB limit");
  if (!encoded_meta.empty()) root["metas"] = std::move(encoded_meta);
  minijson::Value prim_specs = minijson::Value::object();
  for (uint32_t index : layer->root_indices()) {
    const tn::PrimSpec* prim = layer->prim(index);
    if (!prim) return nonstd::make_unexpected<std::string>("Invalid root prim in Layer JSON export");
    minijson::Value encoded = EncodePrimTree(&ctx, *layer, index);
    if (encoded.is_null())
      return failure("Layer JSON output exceeds 512 MiB limit or nesting limit");
    prim_specs[prim->name()] = std::move(encoded);
  }
  if (!prim_specs.empty()) root["primSpecs"] = std::move(prim_specs);
  std::string layer_json_;
  minijson::SerializeOptions serialize_options;
  serialize_options.indent = 2;
  serialize_options.max_depth = 1024;  // the importer's limit
  minijson::Error serialize_error;
  if (!minijson::Serialize(root, &layer_json_, &serialize_error,
                           serialize_options))
    return nonstd::make_unexpected<std::string>(
        "Layer JSON serialization failed: " + serialize_error.message);
  if (layer_json_.size() > kMaxLayerJSONBytes ||
      layer_json_.size() > static_cast<size_t>((std::numeric_limits<int32_t>::max)())) {
    layer_json_.clear();
    return nonstd::make_unexpected<std::string>("Layer JSON output exceeds 512 MiB limit");
  }
  return layer_json_;
}

}  // namespace lightusd
