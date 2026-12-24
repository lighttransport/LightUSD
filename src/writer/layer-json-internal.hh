// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
// Private layer JSON value conversions shared by import and export.
#pragma once
#include "core/minijson.hh"
#include <cstddef>
#include <string>
namespace lightusd {  class Value; class ValueView;  }

namespace lightusd {
namespace layer_json_detail {
constexpr size_t kMaxLayerJSONBytes = size_t{1} << 29;

minijson::Value ValueJSON(::lightusd::ValueView value);

bool ParseLayerJSONValue(const minijson::Value& encoded,
                         const std::string& type_name, ::lightusd::Value* out,
                         bool* is_array, std::string* error);
// `types` is the optional `<field>Types` hint object written next to a metadata
// dictionary (see EncodeLayerMetadataValue).
bool ParseLayerJSONMetadataValue(const minijson::Value& encoded,
                                ::lightusd::Value* out, size_t depth,
                                size_t* value_count,
                                const minijson::Value* types = nullptr);
// Scalars are plain JSON values. `types` receives, in a parallel object, the
// USD type names of the scalars whose plain form reads back as another type,
// or null when there are none. Fails on a value that has no encoding.
bool EncodeLayerMetadataValue(::lightusd::ValueView value, minijson::Value* out,
                              minijson::Value* types, std::string* error);
// A self-describing `{type, value}` record.
bool EncodeLayerTypedValue(::lightusd::ValueView value, minijson::Value* out,
                           std::string* error);
size_t MetadataValueEntryCount(::lightusd::ValueView value);
}  // namespace layer_json_detail

}  // namespace lightusd
