// SPDX-License-Identifier: Apache-2.0
// usdMediaValidators:ShadowedOrDuplicateAuthorship for lusdchecker --composed.
#pragma once
#include <functional>
#include <memory>
#include <string>

#include "resolver/asset-resolver.hh"
#include "validation/usd-validation.hh"

namespace lightusd {
class Layer;

/// Composes `root` with a pcp::Cache and compares, per prim, the AuthorshipAPI
/// instances applied by each contributing prim spec with the composed
/// applied-schema list: an instance applied by some spec but absent from the
/// composed prim is shadowed; one applied by more than one spec is a duplicate
/// (both warnings, `core.media.authorshipApplication`). `load_layer` maps a
/// resolved layer identifier to its layer. Does nothing when no spec in any
/// loaded layer applies AuthorshipAPI.
void CheckMediaAuthorshipStacks(
    const std::string& root_identifier, std::shared_ptr<Layer> root,
    AssetResolver& resolver,
    const std::function<std::shared_ptr<Layer>(const std::string&, std::string*)>& load_layer,
    USDValidationResult* result);
}  // namespace lightusd
