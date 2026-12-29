// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "binding-core-api.h"
#include <emscripten/emscripten.h>

namespace lightusd {
 class Layer; struct CrateReadOptions;
}

namespace tn = lightusd;
namespace lightusd {
namespace web_core {
extern "C" bool reportLoadProgress(const char* phase, double current, double total)
    EM_IMPORT(reportLoadProgress);
extern "C" bool reportLayerLoadProgress(const char* phase, double current,
                                             double total)
    EM_IMPORT(reportLayerLoadProgress);
bool IsUSDCBytes(const std::string& bytes);
// Size-query copy: return required bytes; leave undersized destinations untouched.
int CopyOutputString(const std::string& value, uint8_t* out, uint32_t cap);
std::string NormalizeRenderAssetKey(const std::string& name);
std::array<double, 16> IdentityMatrix();
std::string JsonEscape(const std::string& s);
std::unique_ptr<tn::Layer> ParseLayerBytes(
    const uint8_t* data, size_t size, const std::string& key,
    const tn::CrateReadOptions& read_opts, std::string* error);
template <typename T>
void ClearVector(std::vector<T>* v) {
  if (!v) return;
  std::vector<T>().swap(*v);
}

template <typename Chunked>
float ChunkedFloatAt(const Chunked& values, size_t i, float fallback = 0.0f) {
  return i < values.size() ? values[i] : fallback;
}

}  // namespace web_core
}  // namespace lightusd
