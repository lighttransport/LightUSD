// SPDX-License-Identifier: Apache-2.0
// Shared property-read helpers for the render converter TUs. Reading a token
// or string property as text, and a bool property, is common across prim-type
// conversion; these were previously copy-pasted into six TUs. Named GetProp*
// (not GetToken/GetBool) to avoid clashing with scene-access.hh's stricter
// token-only reader.
#pragma once
#include <cmath>
#include <string>

#include "stage/stage.hh"
#include "types/value.hh"

namespace lightusd {
namespace tydra {

inline bool GetPropToken(const ::lightusd::UsdPrim& prim,
                         const std::string& name, std::string* out) {
  if (!out) return false;
  const ::lightusd::Value* value = prim.GetPropertyValue(name);
  if (!value) return false;
  if (auto token = value->as_token()) {
    *out = *token;
    return true;
  }
  if (auto text = value->as_string()) {
    *out = *text;
    return true;
  }
  return false;
}

inline bool GetPropBool(const ::lightusd::UsdPrim& prim,
                        const std::string& name, bool* out) {
  if (!out) return false;
  const ::lightusd::Value* value = prim.GetPropertyValue(name);
  if (!value) return false;
  const bool* result = value->as_bool();
  if (!result) return false;
  *out = *result;
  return true;
}

// Value of a small (scalar / tuple) property at `time`: interpolated time
// samples, else the default or schema fallback. NaN reads the default. Empty
// when there is no value. Returns a copy; use the array readers for arrays.
inline ::lightusd::Value GetPropValueAt(const ::lightusd::UsdPrim& prim,
                                        const std::string& name, double time) {
  if (!std::isnan(time) && prim.HasTimeSamples(name)) {
    ::lightusd::Value value = prim.GetInterpolatedValue(name, time);
    if (!value.is_empty()) return value;
  }
  const ::lightusd::Value* value = prim.GetPropertyValue(name);
  return value ? *value : ::lightusd::Value();
}

}  // namespace tydra
}  // namespace lightusd
