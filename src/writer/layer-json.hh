// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <string>
#include "nonstd/expected.hpp"
namespace lightusd {
class Layer;
// Export authored layer metadata, prims, attributes, relationships and variants
// (prim metadata under `metas`, option bodies under `variantSetOptions`).
// Numeric attribute values use canonical USD text. Metadata scalars are plain
// JSON values; `<field>Types` next to the dictionary names their USD types where
// JSON cannot. Content without an encoding is an error, never dropped. Output
// and traversal limits match the core WASM layer JSON contract.
nonstd::expected<std::string, std::string> WriteLayerToJSON(const Layer& layer);
}
