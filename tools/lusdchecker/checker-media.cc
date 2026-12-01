// SPDX-License-Identifier: Apache-2.0
#include "checker-media.hh"

#include <map>
#include <set>
#include <vector>

#include "layer/layer.hh"
#include "layer/listop-field-table.hh"
#include "pcp/cache.hh"
#include "stage/stage.hh"

namespace lightusd {
namespace {

constexpr const char kApi[] = "AuthorshipAPI:";

// Instance names of every AuthorshipAPI application the spec's apiSchemas
// list op adds (explicit, added, prepended, appended); deletes and reorders
// do not indicate presence.
std::set<std::string> SpecInstances(const PrimSpec& spec) {
  const StringListOps ops = listop_field_detail::ApiSchemasNormalizedEdits(spec.meta());
  std::set<std::string> found;
  for (const auto* items : {&ops.explicit_items, &ops.added, &ops.prepended, &ops.appended})
    for (const std::string& item : *items)
      if (item.compare(0, sizeof(kApi) - 1, kApi) == 0 && item.size() > sizeof(kApi) - 1)
        found.insert(item.substr(sizeof(kApi) - 1));
  return found;
}

void Add(USDValidationResult* result, const std::string& path, const std::string& message) {
  USDValidationIssue issue;
  issue.severity = USDValidationSeverity::Warning;
  issue.rule_id = "core.media.authorshipApplication";
  issue.location = path;
  issue.message = message;
  result->issues.push_back(std::move(issue));
}

}  // namespace

void CheckMediaAuthorshipStacks(
    const std::string& root_identifier, std::shared_ptr<Layer> root,
    AssetResolver& resolver,
    const std::function<std::shared_ptr<Layer>(const std::string&, std::string*)>& load_layer,
    USDValidationResult* result) {
  if (!root) return;
  std::string warn;
  auto opened = pcp::Cache::Open(resolver, std::move(root), root_identifier, pcp::CompositionOptions(), &warn);
  if (!opened) return;
  pcp::Cache cache(std::move(*opened));
  Stage stage;
  std::string err;
  if (!cache.BuildStage(&stage, &warn, &err)) return;

  std::map<std::string, std::shared_ptr<Layer>> layers;
  auto layer_of = [&](const std::string& id) -> std::shared_ptr<Layer> {
    auto it = layers.find(id);
    if (it != layers.end()) return it->second;
    std::string load_error;
    return layers[id] = load_layer(id, &load_error);
  };

  std::vector<UsdPrim> pending = stage.GetRootPrims();
  while (!pending.empty()) {
    UsdPrim prim = pending.back();
    pending.pop_back();
    for (const UsdPrim& child : prim.GetChildren()) pending.push_back(child);

    const std::string path = prim.GetPath().str();
    std::string stack_warn, stack_err;
    const auto stack = cache.GetPrimStack(prim.GetPath(), &stack_warn, &stack_err);
    if (stack.empty()) continue;
    std::map<std::string, size_t> counts;
    for (const pcp::PrimStackEntry& entry : stack) {
      // Variant-content sites (`/Owner{set=name}child`) are not addressable in the layer.
      if (entry.prim_path.find('{') != std::string::npos) continue;
      const auto layer = layer_of(entry.layer_identifier);
      const PrimSpec* spec = layer ? layer->prim_at_path(entry.prim_path) : nullptr;
      if (!spec) continue;
      for (const std::string& instance : SpecInstances(*spec)) ++counts[instance];
    }
    if (counts.empty()) continue;

    std::set<std::string> composed;
    for (const std::string& applied : prim.GetAppliedSchemas())
      if (applied.compare(0, sizeof(kApi) - 1, kApi) == 0) composed.insert(applied.substr(sizeof(kApi) - 1));
    for (const auto& [instance, count] : counts) {
      if (!composed.count(instance))
        Add(result, path, "AuthorshipAPI:" + instance + " on <" + path +
            "> is shadowed by a stronger, explicit apiSchemas list and is not applied on the composed prim.");
      if (count > 1)
        Add(result, path, "AuthorshipAPI:" + instance + " on <" + path +
            "> is applied in more than one prim spec; only the strongest opinion for each field survives composition.");
    }
  }
}

}  // namespace lightusd
