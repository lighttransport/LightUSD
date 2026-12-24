// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#pragma once

#include <cstdlib>
#include <string>

#include "dtoa.hh"
#include "value-printer.hh"
#include "layer/arc-reference.hh"

namespace lightusd {

// Render the internal arc spelling as canonical USDA text. Arc strings are
// stored as "@asset@</prim>", "</prim>", or a bare asset path, optionally
// followed by "?layerOffset=offset:scale".
inline std::string FormatArcRef(const std::string& arc) {
  std::string body = ArcReferenceBody(arc);
  const std::string custom_data = ArcReferenceCustomData(arc);
  std::string suffix;
  const size_t q = body.find("?layerOffset=");
  if (q != std::string::npos) {
    const char* c = body.c_str() + q + 13;
    char* endp = nullptr;
    const double off = std::strtod(c, &endp);
    const double scl = (endp && *endp == ':')
                           ? std::strtod(endp + 1, nullptr)
                           : 1.0;
    body.resize(q);
    if (off != 0.0 || scl != 1.0) {
      suffix = " (";
      if (off != 0.0) {
        suffix += "offset = " + dtos(off);
        if (scl != 1.0) suffix += "; ";
      }
      if (scl != 1.0) suffix += "scale = " + dtos(scl);
      suffix += ")";
    }
  }

  std::string out;
  if (!body.empty() && body[0] == '<') {
    out = body;
  } else if (!body.empty() && body[0] == '@') {
    const size_t close = ArcAssetEnd(body);
    out = close == std::string::npos
              ? FormatAssetPathForUsda(body)
              : FormatAssetPathForUsda(body.substr(1, close - 1)) +
                    body.substr(close + 1);
  } else {
    out = FormatAssetPathForUsda(body);
  }
  if (!custom_data.empty()) {
    if (suffix.empty()) suffix = " (customData = " + custom_data + ")";
    else {
      suffix.pop_back();
      suffix += "; customData = " + custom_data + ")";
    }
  }
  return out + suffix;
}

}  // namespace lightusd
