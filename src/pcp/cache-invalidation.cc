// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#include "cache-internal.hh"

namespace lightusd { namespace pcp {

auto Cache::Impl::DropIndex(const std::string &key) -> void {
    auto it = index_to_sites.find(key);
    if (it != index_to_sites.end()) {
      for (const Site &s : it->second) {
        auto sit = site_to_indices.find(s);
        if (sit != site_to_indices.end()) sit->second.erase(key);
      }
      index_to_sites.erase(it);
    }
    index_cache.erase(key);
    sources_cache.erase(key);
    composed_cache_.erase(key);
    composed_children_.erase(key);
    DropInstancing(key);
  }

auto Cache::Impl::Invalidate(const Path &prim_path) -> void {
    LIGHTUSD_PCP_LOCK(api_mu_);
    Invalidate_locked(prim_path, /*site_changed=*/true);
  }

auto Cache::Impl::Invalidate_locked(const Path &prim_path,
                                    bool site_changed) -> void {
    const std::string base = prim_path.str();
    std::set<std::string> to_drop;

    // index_cache is a std::map (sorted). Use lower_bound to scan only entries
    // at/under base instead of the entire map (Fix #12).
    for (auto it = index_cache.lower_bound(base);
         it != index_cache.end() && IsPathAtOrUnder(it->first, base); ++it) {
      to_drop.insert(it->first);
    }
    for (const auto &kv : site_to_indices) {
      if (IsPathAtOrUnder(kv.first.prim_path, base)) {
        for (const std::string &dep : kv.second) to_drop.insert(dep);
      }
    }
    for (const std::string &k : to_drop) DropIndex(k);

    // Lazily composed prims record no dependencies: when the opinions at `base`
    // changed, any of them can hold sources that came through an arc to it. A
    // variant selection or payload rule is scoped to the composed path, so it
    // reaches only the prims at/under it. Stack-qualified intermediate keys
    // ("@N:/path" / "!N:/path") are cheap to recompute and always dropped.
    sources_cache.erase_if([&](const std::string &k) {
      const bool qualified = !k.empty() && (k[0] == '@' || k[0] == '!');
      return site_changed || qualified || IsPathAtOrUnder(k, base);
    });
    for (auto it = deferred_payload_prims.begin();
         it != deferred_payload_prims.end();) {
      if (IsPathAtOrUnder(*it, base)) it = deferred_payload_prims.erase(it);
      else ++it;
    }
    for (auto it = composed_cache_.begin(); it != composed_cache_.end();) {
      if (site_changed || IsPathAtOrUnder(it->first, base)) it = composed_cache_.erase(it);
      else ++it;
    }
    for (auto it = composed_children_.begin(); it != composed_children_.end();) {
      if (site_changed || IsPathAtOrUnder(it->first, base)) it = composed_children_.erase(it);
      else ++it;
    }
    // Diagnostics are a per-edit-cycle log: an invalidation begins a fresh
    // accumulation (matches GetCompositionIssues' contract; also bounds growth
    // across repeated recompositions). Issues are global, not path-keyed.
    issues_.clear();
  }

auto Cache::Impl::InvalidateLayer(const std::string &layer_id) -> void {
    LIGHTUSD_PCP_LOCK(api_mu_);
    std::set<std::string> to_drop;
    for (const auto &kv : site_to_indices) {
      if (kv.first.layer_id == layer_id) {
        for (const std::string &dep : kv.second) to_drop.insert(dep);
      }
    }
    for (const std::string &k : to_drop) DropIndex(k);
    // spec cache keys are (stack_idx, site), not prim paths; layer contents
    // changed so clear it entirely. (Src::specs_ memo pointers into it live
    // only in sources_cache entries, cleared just below.) The arc-target memo
    // caches resolved layers, so a dropped/re-parsed layer must re-resolve.
    spec_cache_by_stack_.clear();
    path_filter_by_stack_.clear();
    path_filter_bits_ = 0;
    arc_target_memo_.clear();
    // Sources and lazy composed specs can be populated without a PrimIndex, so
    // site_to_indices is not a complete dependency map for them. Be conservative
    // until lazy composition records its own layer-site dependencies.
    sources_cache.clear();
    composed_cache_.clear();
    composed_children_.clear();
    issues_.clear();  // fresh diagnostics for the recomposition.
    reg_->Drop(layer_id);
    // The stacks holding the old layer stay (other entries refer to them by
    // index), but the next arc that asks for one builds it anew. The root
    // stack is entry 0 and is replaced by ReloadLayer only.
    for (auto it = stack_by_id.begin(); it != stack_by_id.end();) {
      const auto &ids = layer_stacks[it->second].layer_identifiers;
      const bool holds = it->second != 0 &&
                         std::find(ids.begin(), ids.end(), layer_id) != ids.end();
      it = holds ? stack_by_id.erase(it) : std::next(it);
    }
  }

auto Cache::Impl::ReloadLayer(const std::string &layer_id, std::string *warn,
                   std::string *err) -> bool {
    LIGHTUSD_PCP_LOCK(api_mu_);

    bool known_dependency = layer_id == root_identifier;
    for (const LayerStack &stack : layer_stacks) {
      for (const std::string &identifier : stack.layer_identifiers) {
        if (identifier == layer_id) {
          known_dependency = true;
          break;
        }
      }
      if (known_dependency) break;
    }
    if (!known_dependency) {
      if (err) *err += "Cannot reload a non-dependency layer: " + layer_id + "\n";
      return false;
    }

    LayerLoadOptions load_opts;
    load_opts.max_memory = options.max_layer_memory;
    load_opts.max_array_elements = options.max_array_elements;
    load_opts.usdc_limits = options.usdc_limits;
    load_opts.max_archive_entries = options.max_archive_entries;
    load_opts.usdc_lazy_arrays = options.usdc_lazy_arrays;
    load_opts.usdc_use_mmap = options.usdc_use_mmap;
    load_opts.usda_parse_options = options.usda_parse_options;
    load_opts.parse_num_threads = options.usda_parse_options.num_threads;
    load_opts.strict_aousd_conformance = options.strict_aousd_conformance;

    std::shared_ptr<Layer> replacement;
    if (!AssetResolver::GetIdentifierScheme(layer_id).empty() ||
        resolver->NeedsResolverRead(layer_id)) {
      std::vector<uint8_t> bytes;
      if (resolver->ReadAsset(layer_id, &bytes, err)) {
        replacement = LoadLayerFromMemory(layer_id, bytes.data(), bytes.size(),
                                          warn, err, load_opts);
      }
    } else {
      // `layer_id` was previously resolved and is already part of this cache's
      // dependency set. Reload it directly: applying the untrusted resolver's
      // absolute-path rejection a second time would make safe reloads
      // impossible even though no new filesystem authority is being granted.
      replacement = LoadLayerFromFile(layer_id, warn, err, load_opts);
    }
    if (!replacement) return false;
    // Keep the previously registered dependency intact until parsing the
    // replacement succeeds. Preload atomically replaces the registry entry.
    reg_->Preload(layer_id, replacement);

    // The replacement can still fail to open (a missing sublayer with
    // error_when_asset_not_found): keep composing the old stacks then.
    const std::shared_ptr<Layer> old_root = root_layer;
    std::shared_ptr<Layer> old_layer;
    for (const LayerStack &stack : layer_stacks) {
      for (size_t i = 0; i < stack.layers.size() && !old_layer; ++i)
        if (stack.layer_identifiers[i] == layer_id) old_layer = stack.layers[i];
    }
    if (layer_id == root_identifier) root_layer = replacement;

    // PrimIndex and Src objects retain layer-stack indices and pointers into
    // layer specs. Rebuild the stack table as a unit so a reload also observes
    // edits to subLayerPaths, offsets, relocates, and expression variables.
    index_cache.clear();
    sources_cache.clear();
    sources_in_progress.clear();
    reloc_content_in_progress.clear();
    site_to_indices.clear();
    index_to_sites.clear();
    composed_cache_.clear();
    composed_children_.clear();
    spec_cache_by_stack_.clear();
    path_filter_by_stack_.clear();
    path_filter_bits_ = 0;
    arc_target_memo_.clear();
    deferred_payload_prims.clear();
    prototype_by_key.clear();
    instance_key_order.clear();
    prototype_of.clear();
    instances_by_prototype.clear();
    issues_.clear();
    auto old_stacks = std::move(layer_stacks);
    auto old_stack_ids = std::move(stack_by_id);
    layer_stacks.clear();
    stack_by_id.clear();

    if (InternLayerStack(root_layer, root_identifier, warn, err) !=
        kInvalidStack) {
      return true;
    }
    layer_stacks = std::move(old_stacks);
    stack_by_id = std::move(old_stack_ids);
    root_layer = old_root;
    if (old_layer) reg_->Preload(layer_id, std::move(old_layer));
    return false;
  }

auto Cache::Impl::LoadPayload(const Path &prim_path, bool with_descendants,
                   std::string *warn, std::string *err) -> bool {
    LIGHTUSD_PCP_LOCK(api_mu_);
    if (with_descendants) {
      load_rules_.LoadWithDescendants(prim_path.str());
    } else {
      load_rules_.LoadWithoutDescendants(prim_path.str());
    }
    Invalidate_locked(prim_path);
    ComputePrimIndex_locked(prim_path, warn, err);  // recompose now.
    return true;
  }

auto Cache::Impl::LoadPayloads(const std::vector<Path> &prim_paths,
                    bool with_descendants) -> bool {
    LIGHTUSD_PCP_LOCK(api_mu_);
    Path common;
    for (const Path &path : prim_paths) {
      if (path.empty()) continue;
      if (with_descendants) load_rules_.LoadWithDescendants(path.str());
      else load_rules_.LoadWithoutDescendants(path.str());
      if (common.empty()) {
        common = path;
      } else {
        while (!common.empty() &&
               !IsPathAtOrUnder(path.str(), common.str())) {
          common = common.parent();
        }
      }
    }
    if (!common.empty()) Invalidate_locked(common);
    return true;
  }

auto Cache::Impl::UnloadPayload(const Path &prim_path) -> bool {
    LIGHTUSD_PCP_LOCK(api_mu_);
    load_rules_.Unload(prim_path.str());
    Invalidate_locked(prim_path);
    // Recompose so the deferred-payload set (and HasDeferredPayload) reflects
    // the unload immediately -- Invalidate() drops the deferred entries under
    // the path, and ExpandArcs repopulates them on the next composition.
    std::string warn, err;
    ComputePrimIndex_locked(prim_path, &warn, &err);
    return true;
  }

auto Cache::Impl::SetLoadRules(const LoadRules &rules) -> void {
    LIGHTUSD_PCP_LOCK(api_mu_);
    // Idempotent call: viewer code and round-trip tests re-apply the same rule
    // set routinely, and nuking every prim index / composed spec / instancing
    // group for it forced a full stage recomposition for nothing.
    if (rules.rules() == load_rules_.rules()) return;
    load_rules_ = rules;
    // A wholesale rule change can affect any prim; drop everything (lazy
    // rebuild). Deferred state is recomputed as prims recompose.
    index_cache.clear();
    sources_cache.clear();
    site_to_indices.clear();
    index_to_sites.clear();
    deferred_payload_prims.clear();
    prototype_by_key.clear();
    prototype_of.clear();
    instances_by_prototype.clear();
    // Must be cleared with the rest of the instancing state. Leaving it grew
    // without bound across recompositions AND corrupted prototype numbering:
    // the parallel warm path picks prototypes by scanning it in REVERSE
    // (cache-parallel-warm.inc), so stale/duplicated keys changed which
    // prototype won.
    instance_key_order.clear();
    composed_cache_.clear();  // Phase 10
    composed_children_.clear();
    issues_.clear();  // fresh diagnostics for the recomposition.
  }

auto Cache::Impl::SetVariantSelections(
      const CompositionOptions::VariantSelectionMap &selections) -> void {
    LIGHTUSD_PCP_LOCK(api_mu_);
    std::set<std::string> changed;
    for (const auto &entry : options.variant_overrides_by_path) {
      const auto it = selections.find(entry.first);
      if (it == selections.end() || it->second != entry.second) {
        changed.insert(entry.first);
      }
    }
    for (const auto &entry : selections) {
      const auto it = options.variant_overrides_by_path.find(entry.first);
      if (it == options.variant_overrides_by_path.end() ||
          it->second != entry.second) {
        changed.insert(entry.first);
      }
    }
    options.variant_overrides_by_path = selections;
    for (const std::string &path : changed) Invalidate_locked(Path(path));
  }

}}  // namespace lightusd::pcp
