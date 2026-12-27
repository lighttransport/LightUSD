// SPDX-License-Identifier: Apache-2.0
#include "cache-internal.hh"
#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace lightusd {
namespace pcp {

LayerOffset Cache::Impl::ParseArcOffset(const CompositionArc &arc,
                                        const std::string &arc_site,
                                        std::string *err) {
    if (arc.layer_offset.empty()) return LayerOffset{};
    double o = 0.0, s = 1.0;
    Compositor::ParseLayerOffset(arc.layer_offset, o, s);
    if (!std::isfinite(o) || !std::isfinite(s) || !(s > 0.0)) {
      AddIssue(ErrorCode::InvalidReferenceOffset, arc_site,
               "Invalid reference/payload layer offset; using identity "
               "mapping", err);
      return LayerOffset{};
    }
    return LayerOffset{o, s};
  }

LayerOffset Cache::Impl::StackOffsetAt(const Src &src, const std::string &site,
                                       const std::string &composed_path,
                                       std::string *warn, std::string *err) {
    // Variant content sits in a stack of its own, but its arcs address the
    // layer stack that hosts the variant.
    uint32_t stack = src.stack_idx;
    while (layer_stacks[stack].variant_owner_stack != 0xFFFFFFFFu)
      stack = layer_stacks[stack].variant_owner_stack;
    // The root stack is expressed in stage time.
    if (stack == 0) return LayerOffset{};
    // Sources derived from one arc share its offset, so the nearest composed
    // ancestor with a source of this stack above `site` has it. The source at
    // the arc's own target always survives DropInertSources, so the walk does
    // not depend on which inert sources were dropped.
    const auto usable = [](const LayerOffset &o) {
      return std::isfinite(o.offset) && std::isfinite(o.scale) && o.scale != 0.0;
    };
    for (Path cur(composed_path); !cur.empty() && !cur.is_root();
         cur = cur.parent()) {
      const LayerOffset *found = nullptr;
      for (const Src &s : SourcesForPath(cur, warn, err)) {
        if (s.stack_idx != stack || !IsPathAtOrUnder(site, s.site))
          continue;
        const LayerOffset &o = s.offset();
        // The same asset can be referenced at several offsets: prefer the one
        // the arc was reached through.
        if (o.offset == src.offset().offset && o.scale == src.offset().scale)
          return usable(o) ? o : LayerOffset{};
        if (!found) found = &o;
      }
      if (found) return usable(*found) ? *found : LayerOffset{};
    }
    return usable(src.offset()) ? src.offset() : LayerOffset{};
  }

std::shared_ptr<const Value> Cache::Impl::OverlayExpressionVariables(
    const std::shared_ptr<const Value> &weaker,
    const std::shared_ptr<const Value> &stronger) {
    const auto empty = [](const std::shared_ptr<const Value> &v) {
      if (!v) return true;
      const auto d = v->view().as_dictionary();
      return !d || d->entries().empty();
    };
    if (weaker == stronger || empty(weaker)) return stronger;
    if (empty(stronger)) return weaker;
    return std::make_shared<const Value>(
        ComposeExpressionVariables(*weaker, *stronger));
  }

bool Cache::Impl::SelectionsChangeTarget(
    const std::vector<Src> &target,
    const std::map<std::string, std::string> &sels) const {
    if (sels.empty()) return false;
    for (const Src &s : target) {
      // The options applied at this site. Selections authored on an option do
      // not appear in the source list, so the record is the only reliable
      // account. Prims expanded by a warm worker have none.
      const auto rec = applied_variants_.find(AppliedVariantKey(s));
      const bool recorded = rec != applied_variants_.end();
      if (recorded) {
        for (const AppliedVariant &applied : rec->second) {
          const auto wanted = sels.find(applied.set_name);
          if (wanted != sels.end() && wanted->second != applied.variant_name)
            return true;
        }
      }
      const auto undecided = [&](const std::vector<PrimVariantSetData> &sets) {
        for (const PrimVariantSetData &vss : sets) {
          if (sels.count(vss.name)) {
            const bool applied =
                recorded &&
                std::any_of(rec->second.begin(), rec->second.end(),
                            [&](const AppliedVariant &v) {
                              return v.set_name == vss.name;
                            });
            if (!applied) return true;
          }
          if (recorded) continue;
          for (const PrimVariantData &option : vss.variants)
            if (!option.variantSets.empty()) return true;
        }
        return false;
      };
      if (s.variant) {
        if (undecided(s.variant->variantSets)) return true;
      } else if (!s.suppress_site_specs) {
        for (const SpecRef &sr : Specs(s.stack_idx, s.site))
          if (undecided(sr.spec->meta().variantSets())) return true;
      }
    }
    return false;
  }

std::vector<Src> Cache::Impl::WholeSourcesForPath(const Path &path,
                                                  std::string *warn,
                                                  std::string *err) {
    // Walk up to the nearest ancestor whose cached list is whole, then derive
    // back down without touching the cache.
    std::vector<Path> pending;
    std::vector<Src> list;
    for (Path cur = path;; cur = cur.parent()) {
      const std::vector<Src> &cached = SourcesForPath(cur, warn, err);
      if (cached.empty() || !cached.front().inert_dropped) {
        list = cached;
        break;
      }
      pending.push_back(cur);
      const Path parent = cur.parent();
      if (parent.is_root() || parent.empty() || parent.str() == "/") {
        list.clear();
        break;
      }
    }
    for (size_t i = pending.size(); i-- > 0;) {
      const Path &p = pending[i];
      const Path parent = p.parent();
      const bool at_root =
          parent.is_root() || parent.empty() || parent.str() == "/";
      const std::vector<Src> base =
          at_root ? RootPrimBaseSources(0, p, warn, err)
                  : DeriveChildSources(list, p.name(), p.str(), warn, err);
      list = ExpandList(base, p.str(), warn, err);
    }
    return list;
  }

bool Cache::Impl::ExpandTargetWithSelections(
    const std::string &target_path, const std::string &destination,
    const std::map<std::string, std::string> &sels, std::vector<Src> *out,
    std::string *warn, std::string *err) {
    // A cycle of internal arcs with differing selections comes back here for
    // the same target: the caller then uses the target's cached sources.
    if (!reselect_in_progress_.insert(target_path).second) return false;
    if (reselect_in_progress_.size() > options.max_depth) {
      reselect_in_progress_.erase(target_path);
      AddIssue(ErrorCode::MaxDepthExceeded, target_path,
               "Composition max depth exceeded", err);
      return false;
    }

    // This expansion describes `destination`, not the target prim. Keep what
    // it records per prim path off the target's own entries.
    const bool target_deferred = deferred_payload_prims.count(target_path) != 0;
    const size_t issue_count = issues_.size();
    auto outer_applied = std::move(applied_variants_);
    applied_variants_.clear();
    auto observer = std::move(options.variant_observer);
    options.variant_observer = nullptr;
    if (observer) {
      options.variant_observer = [&](const std::string &path,
                                     const PrimVariantSetData &set,
                                     const std::string &chosen) {
        observer(path == target_path ? destination : path, set, chosen);
      };
    }

    const Path path(target_path);
    const Path parent = path.parent();
    std::vector<Src> base;
    if (parent.is_root() || parent.empty() || parent.str() == "/") {
      base = RootPrimBaseSources(0, path, warn, err);
    } else {
      base = DeriveChildSources(WholeSourcesForPath(parent, warn, err),
                                path.name(), target_path, warn, err);
    }
    // Rebuilding the ancestors repeats what their first expansion recorded.
    applied_variants_.clear();
    issues_.erase(issues_.begin() + static_cast<ptrdiff_t>(issue_count),
                  issues_.end());
    auto outer_alias = std::move(payload_rule_alias_);
    payload_rule_alias_ = {target_path, destination};
    deferred_payload_prims.erase(target_path);
    *out = ExpandList(base, target_path, warn, err, &sels);
    payload_rule_alias_ = std::move(outer_alias);
    if (deferred_payload_prims.count(target_path))
      deferred_payload_prims.insert(destination);

    options.variant_observer = std::move(observer);
    const std::string suffix = ":target:" + target_path;
    for (auto &entry : applied_variants_) {
      const std::string &key = entry.first;
      const bool own = key.size() >= suffix.size() &&
                       key.compare(key.size() - suffix.size(), suffix.size(),
                                   suffix) == 0;
      auto &to = outer_applied[own ? key.substr(0, key.size() - suffix.size()) +
                                         ":target:" + destination
                                   : key];
      to.insert(to.end(), std::make_move_iterator(entry.second.begin()),
                std::make_move_iterator(entry.second.end()));
    }
    applied_variants_ = std::move(outer_applied);
    if (target_deferred) deferred_payload_prims.insert(target_path);
    else deferred_payload_prims.erase(target_path);
    reselect_in_progress_.erase(target_path);
    return true;
  }

void Cache::Impl::ProcessArc(const Src &src, const CompositionArc &arc_in, ArcType kind,
                  const ExpansionFrame *frame, std::vector<Src> *out,
                  std::vector<Src> *spec_out,
                  std::map<std::string, std::string> *sels,
                  const ArcChain &chain, std::string *warn,
                  std::string *err, const std::string &authoring_layer_id) {
    CompositionArc arc = arc_in;
    if (arc.asset_path.empty() && !arc.prim_path.empty() &&
        arc.prim_path[0] != '/') {
      arc.prim_path = ResolveArcPrimPath(src.site, arc.prim_path);
      if (arc.prim_path.empty()) {
        AddIssue(ErrorCode::UnresolvedPrimPath, src.site,
                 "Relative arc target escapes the pseudo-root: " +
                     arc_in.prim_path,
                 warn);
        return;
      }
    }
    uint32_t arc_stack_idx;
    std::string arc_site;
    std::string evaluated_asset_path = arc.asset_path;
    if (!arc.asset_path.empty() &&
        options.expression_variable_policy !=
            ExpressionVariablePolicy::Disabled) {
      const Value empty = Value::MakeDictionary();
      const ExpressionEvaluation expression = EvaluateAssetPathExpression(
          arc.asset_path,
          src.expression_variables() ? *src.expression_variables() : empty);
      if (expression.is_expression && !expression.success) {
        AddIssue(ErrorCode::ExpressionVariableError, arc.asset_path,
                 expression.error,
                 options.expression_variable_policy ==
                         ExpressionVariablePolicy::RequireResolved
                     ? err
                     : warn);
        if (options.expression_variable_policy ==
            ExpressionVariablePolicy::RequireResolved) {
          return;
        }
      } else if (expression.is_expression && expression.is_none) {
        // The expression evaluated to None: the arc authors no opinion.
        return;
      } else if (expression.success) {
        evaluated_asset_path = expression.value;
      }
    }

    // An internal arc (class arc or internal reference) targets the COMPOSED
    // namespace, not a raw spec in this layer stack: the target prim may be
    // introduced by an arc of its own (SubrootReferenceNonCycle), delivered by
    // an ancestral inherit (TrickyLocalClassHierarchyWithRelocates), or carry
    // opinions from a VARIANT whose selection is authored in an outer layer
    // stack (TrickyInheritsInVariants). Reuse the target's composed sources and
    // remap them onto this site; the target path must be expressed in the
    // composed namespace to find them (this site's own mapping does that -- the
    // class path is authored in THIS stack's namespace).
    if ((arc.is_internal || evaluated_asset_path.empty()) &&
        !arc.prim_path.empty() &&
        PathInRelocateSource(src.stack_idx, arc.prim_path)) {
      // An internal arc addressing a relocation SOURCE path is invalid
      // ("salted earth": BadRigInstance inheriting the class's pre-move
      // path composes nothing in pxr).
      AddIssue(ErrorCode::UnresolvedPrimPath, src.site,
               "Arc targets a relocation source path (prohibited): " +
                   arc.prim_path,
               warn);
      return;
    }
    bool needs_implied_ancestor_variants = false;
    if (IsClassBasedArc(kind) && !arc.prim_path.empty()) {
      const std::string root_target = Mapping(src.map_idx).Apply(arc.prim_path);
      for (const auto& node : chain) {
        if (node.first == src.stack_idx) continue;
        const std::string expressing_target =
            Mapping(node.second).ReverseApply(root_target);
        const std::string expressing_parent = Mapping(node.second).Apply(
            Path(expressing_target).parent().str());
        const std::string destination = Mapping(src.map_idx).Apply(src.site);
        if (!IsPathAtOrUnder(destination, expressing_parent) &&
            AncestorAuthorsVariantSet(node.first, expressing_target)) {
          needs_implied_ancestor_variants = true;
          break;
        }
      }
    }
    // Reusing only the already-composed direct target would bypass propagation
    // into expressing stacks with independent ancestor variant selections.
    if (!needs_implied_ancestor_variants &&
        (arc.is_internal || evaluated_asset_path.empty()) &&
        !arc.prim_path.empty() &&
        (Specs(src.stack_idx, arc.prim_path).empty() ||
         PathInRelocateTarget(src.stack_idx, arc.prim_path) ||
         AncestorAuthorsVariantSet(src.stack_idx, arc.prim_path))) {
      const std::string destination = Mapping(src.map_idx).Apply(src.site);
      const std::string composed_path = Mapping(src.map_idx).Apply(arc.prim_path);
      // A target at or under this site composes from this site -- reusing its
      // sources would graft the prim under itself.
      const bool self_target = IsPathAtOrUnder(destination, composed_path) ||
                               IsPathAtOrUnder(composed_path, destination);
      if (!self_target) {
        const std::vector<Src>& default_target =
            SourcesForPath(Path(composed_path), warn, err);
        bool has_opinions = false;
        for (const Src& target_src : default_target) {
          if (target_src.variant || !Specs(target_src.stack_idx, target_src.site).empty()) {
            has_opinions = true;
            break;
          }
        }
        if (has_opinions) {
          std::vector<Src>* target =
              (kind == ArcType::Specialize) ? spec_out : out;
          NamespaceMapping internal{composed_path, destination};
          internal.intra_stack = true;
          // The cached sources carry the target's own variant selections. A
          // selection already made on the referencing prim is stronger.
          std::vector<Src> reselected;
          // Payloads of the target load by the rules of the referencing prim.
          const bool rules_differ =
              !load_rules_.empty() && load_rules_.GetEffect(composed_path) !=
                                          load_rules_.GetEffect(destination);
          const bool use_reselected =
              (rules_differ || SelectionsChangeTarget(default_target, *sels)) &&
              ExpandTargetWithSelections(composed_path, destination, *sels,
                                         &reselected, warn, err);
          if (!use_reselected && IsPayloadDeferred(composed_path))
            deferred_payload_prims.insert(destination);
          const std::vector<Src>& composed_target =
              use_reselected ? reselected : default_target;
          // Target offsets already map to stage time through the reference
          // that brought in this layer stack. Undo that part, then apply this
          // arc's offset and the offset of the authoring site.
          const LayerOffset arc_off = ParseArcOffset(arc, arc.prim_path, err);
          const LayerOffset entry =
              StackOffsetAt(src, arc.prim_path, composed_path, warn, err);
          LayerOffset time_map;
          // Equal offsets cancel exactly, without rounding the sample times.
          if (!arc_off.is_identity() || entry.offset != src.offset().offset ||
              entry.scale != src.offset().scale)
            time_map = src.offset().Compose(arc_off).Compose(entry.Inverse());
          std::shared_ptr<const Value> target_vars, combined_vars;
          for (const Src& target_src : composed_target) {
            if (frame && frame->Contains(target_src.stack_idx, target_src.site))
              continue;
            if (target_src.stack_idx == src.stack_idx &&
                IsPathAtOrUnder(src.site, target_src.site)) {
              continue;
            }
            Src remapped = target_src;
            remapped.map_idx = InternMapping(NamespaceMapping::Compose(
                internal, Mapping(target_src.map_idx)));
            remapped.set_offset(time_map.Compose(target_src.offset()));
            remapped.arc_kind = kind;
            remapped.ancestral = false;  // reached via this prim's own arc
            // Keep the variables of the layers the target came through; the
            // referencing site's values are stronger.
            if (!combined_vars ||
                target_vars != target_src.expression_variables()) {
              target_vars = target_src.expression_variables();
              combined_vars = OverlayExpressionVariables(
                  target_vars, src.expression_variables());
            }
            remapped.set_expression_variables(combined_vars);
            target->push_back(std::move(remapped));
          }
          return;
        }
      }
    }
    if (arc.is_internal || evaluated_asset_path.empty()) {
      arc_stack_idx = src.stack_idx;
      if (!arc.prim_path.empty()) {
        arc_site = arc.prim_path;
      } else {
        // An explicitly empty internal target (`<>`) selects the defaultPrim
        // of the current layer stack, just as an external @asset@ with an
        // omitted path selects the target layer's defaultPrim. It does not
        // mean a self-reference to the authoring site.
        std::string default_prim;
        for (const std::shared_ptr<Layer>& candidate :
             layer_stacks[src.stack_idx].layers) {
          if (candidate->meta().defaultPrim_set ||
              !candidate->meta().defaultPrim.empty()) {
            default_prim = candidate->meta().defaultPrim;
            break;
          }
        }
        if (default_prim.empty()) {
          AddIssue(ErrorCode::UnresolvedPrimPath, src.site,
                   "Unresolved internal arc target <>: layer stack has no "
                   "defaultPrim", warn);
          return;
        }
        arc_site = "/" + default_prim;
      }
    } else {
      // Anchor = the FILE path of the LAYER that authored the arc (Resolve
      // derives its dir). A reference/payload authored in a SUBLAYER resolves
      // relative to that sublayer, not the layer-stack's root — fall back to the
      // stack identifier only when the authoring layer is unknown.
      const std::string &anchor_source =
          !authoring_layer_id.empty()
              ? authoring_layer_id
              : layer_stacks[src.stack_idx].identifier;
      // Memo key = the arc target's pre-resolution identity (see
      // arc_target_memo_). Expression variables join by the SAME content
      // fingerprint InternLayerStack keys stacks with (arc crossings
      // make_shared a fresh — but usually equal — dictionary per instance,
      // so pointer identity would never hit; the fingerprint is empty/cheap
      // for the no-expression-variables common case).
      std::string memo_key;
      memo_key.reserve(anchor_source.size() + evaluated_asset_path.size() + 2);
      memo_key += anchor_source;
      memo_key += '\1';
      memo_key += evaluated_asset_path;
      memo_key += '\1';
      if (src.expression_variables()) {
        AppendExpressionVarsFingerprint(src.expression_variables()->view(), &memo_key);
      }

      std::shared_ptr<Layer> arc_layer;
      std::string arc_id;
      auto mit = arc_target_memo_.find(memo_key);
      if (mit != arc_target_memo_.end()) {
        arc_layer = mit->second.layer;
        arc_id = mit->second.arc_id;
        arc_stack_idx = mit->second.stack_idx;
      } else {
        // COPY, not a reference: GetOrLoad/InternLayerStack below can grow
        // layer_stacks and invalidate a reference into it.
        const std::string anchor = RealAnchorOf(anchor_source);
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
        arc_layer =
            reg_->GetOrLoad(*resolver, evaluated_asset_path, anchor, warn, err,
                            load_opts);
        if (!arc_layer) {
          if (options.error_when_asset_not_found || options.report_missing_arc_assets) {
            AddIssue(ErrorCode::InvalidAssetPath, arc.asset_path,
                     "Failed to load arc asset: " + arc.asset_path, err);
          }
          if (options.error_when_layer_load_fails &&
              resolver->Resolve(evaluated_asset_path, anchor,
                                !options.strict_aousd_conformance).exists) {
            AddIssue(ErrorCode::LayerLoadFailed, arc.asset_path,
                     "Referenced layer exists but could not be loaded: " +
                         arc.asset_path, err);
          }
          return;
        }
        arc_id = resolver->ResolvePath(
            evaluated_asset_path, anchor, !options.strict_aousd_conformance);
        // The referencing site's composed expression variables become part of
        // the target stack's IDENTITY (pxr: (identifier, expression variables))
        // and feed its sublayer path expressions.
        arc_stack_idx = InternLayerStack(arc_layer, arc_id, warn, err,
                                         src.expression_variables());
        if (arc_stack_idx == kInvalidStack) return;
        arc_target_memo_.emplace(
            std::move(memo_key), ArcTargetEntry{arc_layer, arc_id, arc_stack_idx});
      }
      if (!arc.prim_path.empty()) {
        arc_site = arc.prim_path;
      } else if (!arc_layer->meta().defaultPrim.empty()) {
        arc_site = "/" + arc_layer->meta().defaultPrim;
      } else {
        // No target prim path and no authored defaultPrim: pxr reports
        // "Unresolved reference prim path @...@<defaultPrim>" and the arc
        // contributes NOTHING (the referencing prim composes empty). The
        // previous silent fallback to the first root prim composed content
        // pxr never would.
        AddIssue(ErrorCode::UnresolvedPrimPath, arc_id,
                 "Unresolved reference prim path @" + arc.asset_path +
                     "@<defaultPrim>: layer has no defaultPrim and the arc "
                     "names no prim path",
                 warn);
        return;
      }
    }

    // A reference/payload to a relocation SOURCE path in the TARGET layer stack
    // is prohibited (pxr "salted earth"): the arc composes nothing, exactly like
    // the internal-arc case checked above but for external @asset@ targets
    // (ErrorInvalidReferenceToRelocationSource /Bad_RefToPreRelo references
    // char.usd</Char/PreRelo>, which char.usd relocated away).
    if (!evaluated_asset_path.empty() &&
        PathInRelocateSource(arc_stack_idx, arc_site)) {
      AddIssue(ErrorCode::UnresolvedPrimPath, arc_site,
               "Reference targets a relocation source path (prohibited): " +
                   arc_site,
               warn);
      return;
    }

    // Re-entering an ancestor of a site on this arc branch also closes a
    // cycle: /Parent/Child -> other.usda:/Model -> /Parent would otherwise
    // graft Child beneath itself. Exact site equality misses that return.
    bool closes_cycle = false;
    for (const ExpansionFrame* ancestor = frame; ancestor; ancestor = ancestor->prev) {
      if (ancestor->stack_idx == arc_stack_idx &&
          IsPathAtOrUnder(*ancestor->site, arc_site)) {
        closes_cycle = true;
        break;
      }
    }
    if (closes_cycle) {
      const std::string site =
          layer_stacks[arc_stack_idx].identifier + ":" + arc_site;
      AddIssue(ErrorCode::ArcCycle, site,
               "Composition cycle detected at arc: " + site, err);
      return;
    }
    if (frame && frame->depth + 1 >= options.max_depth) {
      AddIssue(ErrorCode::MaxDepthExceeded,
               layer_stacks[arc_stack_idx].identifier + ":" + arc_site,
               "Composition max depth exceeded", err);
      return;
    }
    // A same-stack arc that targets a namespace ANCESTOR of its own source site
    // grafts the source under itself: the composed namespace grows without
    // bound (e.g. `def "A" { def "B" (references = </A>) {} }`). The frame
    // chain cannot see this (each child prim starts a fresh expansion), so
    // reject it here.
    if (arc_stack_idx == src.stack_idx && arc_site != src.site &&
        IsPathAtOrUnder(src.site, arc_site)) {
      AddIssue(ErrorCode::ArcCycle, src.site,
               "Composition cycle detected: arc at " + src.site +
                   " targets ancestor " + arc_site,
               err);
      return;
    }

    // Same rule in COMPOSED space: a same-stack internal arc whose target maps
    // to an ANCESTOR of this prim's own composed path is a cycle even when the
    // source sites live under different roots (co-recursive inherits across
    // sibling root prims: CoRecursiveParent1/Child1 inherits CoRecursiveParent2
    // whose child inherits back — the arc target composes to /CoRecursiveParent1,
    // an ancestor of the composed /CoRecursiveParent1/Child1/Child2). pxr drops
    // the arc, leaving the re-entrant prim as a bare `over`. The source-site
    // check above misses this because the sites are under different roots.
    if (arc_stack_idx == src.stack_idx) {
      const std::string cur_composed = Mapping(src.map_idx).Apply(src.site);
      const std::string arc_composed = Mapping(src.map_idx).Apply(arc_site);
      if (arc_composed != cur_composed &&
          IsPathAtOrUnder(cur_composed, arc_composed)) {
        AddIssue(ErrorCode::ArcCycle, src.site,
                 "Composition cycle detected: arc composed target " +
                     arc_composed + " is an ancestor of " + cur_composed,
                 err);
        return;
      }
    }

    NamespaceMapping local{arc_site, src.site};
    // A LOCAL class-based arc (class and instance in the same layer stack)
    // gets pxr's identity-plus-pair map function: targets outside the class
    // namespace pass through; targets under the instance are invalid
    // instance targets and drop (see NamespaceMapping::intra_stack).
    // An internal reference/payload has the same identity fallback; naming
    // this very file by asset path does not.
    if ((IsClassBasedArc(kind) && arc_stack_idx == src.stack_idx) ||
        arc.is_internal || evaluated_asset_path.empty()) {
      local.intra_stack = true;
    }
    Src arc_src;
    arc_src.stack_idx = arc_stack_idx;
    arc_src.site = arc_site;
    // A subtree expanded under an implied class stays anchored to the same
    // expressing stack (the whole block composes at that strength position).
    arc_src.implied_anchor = src.implied_anchor;
    arc_src.map_idx = InternMapping(WithStackRelocates(
        arc_stack_idx,
        NamespaceMapping::Compose(Mapping(src.map_idx), local)));
    // Compose this arc's layer offset under the parent's (root..arc chain), so
    // the referenced content's time samples are mapped into root/stage time.
    LayerOffset arc_off = ParseArcOffset(arc, arc_site, err);
    // timeCodesPerSecond auto-scale between the referencing layer stack and
    // the referenced layer stack (pxr parity), composed UNDER the authored
    // offset — same rule as the sublayer edge in cache-layer-stack.inc.
    if (arc_stack_idx != src.stack_idx &&
        !layer_stacks[src.stack_idx].layers.empty() &&
        !layer_stacks[arc_stack_idx].layers.empty() &&
        layer_stacks[src.stack_idx].layers[0] &&
        layer_stacks[arc_stack_idx].layers[0]) {
      const double parent_tcps = layer_stacks[src.stack_idx]
                                     .layers[0]
                                     ->effective_timeCodesPerSecond();
      const double child_tcps = layer_stacks[arc_stack_idx]
                                    .layers[0]
                                    ->effective_timeCodesPerSecond();
      if (parent_tcps != child_tcps && child_tcps > 0.0 &&
          std::isfinite(parent_tcps) && std::isfinite(child_tcps)) {
        arc_off = arc_off.Compose(LayerOffset{0.0, parent_tcps / child_tcps});
      }
    }
    arc_src.set_offset(src.offset().Compose(arc_off));
    arc_src.arc_kind = kind;
    if (arc_stack_idx == src.stack_idx) {
      arc_src.set_expression_variables(src.expression_variables());
    } else {
      const Value inherited = src.expression_variables()
                                  ? *src.expression_variables()
                                  : Value::MakeDictionary();
      arc_src.set_expression_variables(std::make_shared<const Value>(
          ComposeExpressionVariables(
              layer_stacks[arc_stack_idx].expression_variables, inherited)));
    }

    // A specialize subtree is globally weakest: it (and everything beneath it)
    // is collected into spec_out.
    std::vector<Src> *target = (kind == ArcType::Specialize) ? spec_out : out;

    // The rest runs as engine steps (see ArcEmit): every child expansion
    // finishes before the work that followed it in the recursive form.
    auto a = std::make_shared<ArcCall>();
    a->src = src;
    a->kind = kind;
    a->frame = frame;
    a->out = out;
    a->spec_out = spec_out;
    a->sels = sels;
    a->chain = chain;
    a->warn = warn;
    a->err = err;
    a->arc_stack_idx = arc_stack_idx;
    a->arc_site = arc_site;
    a->arc_src = std::move(arc_src);
    a->target = target;
    a->target_mark = target->size();

    // Implied class-arc propagation: a class (inherit/specialize) reached
    // through a reference chain is ALSO expressed in EVERY ancestor layer stack
    // on that chain (root + intermediate references), so an override authored on
    // the same class path at any level composes. Ancestors are pushed first
    // (root strongest) so they outrank the referenced-stack class opinions.
    // Class paths are global, so the site is unchanged across stacks.
    if (IsClassBasedArc(kind)) {
      // The implied class path must be expressed in the ANCESTOR stack's own
      // namespace: an inherit to a SUB-ROOT class (e.g. </Models/_class_X>
      // where /Models is referenced as /World) is implied at the MAPPED path
      // (/World/_class_X) in the referencing stack, so overrides authored
      // there compose (pxr maps implied classes through the arc's map
      // function). A root-level class path lies outside every arc's source
      // prefix, so Apply() leaves it unchanged (the previous behavior).
      a->root_implied_site = Mapping(src.map_idx).Apply(arc_site);
      for (size_t ni = 0; ni < a->chain.size(); ++ni)
        ArcEmit([this, a, ni] { ProcessImpliedNodeStep(a, ni); });
      ArcEmit([this, a] { ProcessImpliedRootStep(a); });
    }
    ArcEmit([this, a] { ProcessArcTargetsStep(a); });
    if (IsClassBasedArc(kind))
      ArcEmit([this, a] { ProcessClassSupplementStep(a); });
  }

void Cache::Impl::ProcessImpliedNodeStep(const std::shared_ptr<ArcCall> &a,
                                         size_t node_index) {
  const Src &src = a->src;
  const ArcType kind = a->kind;
  const ExpansionFrame *frame = a->frame;
  std::vector<Src> *spec_out = a->spec_out;
  std::map<std::string, std::string> *sels = a->sels;
  const ArcChain &chain = a->chain;
  std::string *warn = a->warn;
  std::string *err = a->err;
  const uint32_t arc_stack_idx = a->arc_stack_idx;
  const std::string &arc_site = a->arc_site;
  const Src &arc_src = a->arc_src;
  std::vector<Src> *target = a->target;
  const size_t target_mark = a->target_mark;
  (void)src; (void)kind; (void)frame; (void)spec_out; (void)sels; (void)chain;
  (void)warn; (void)err; (void)arc_stack_idx; (void)arc_site; (void)arc_src;
  (void)target; (void)target_mark;
  const std::string &root_implied_site = a->root_implied_site;
  std::set<std::pair<uint32_t, uint32_t>> &seen_node = a->seen_node;
  const auto &node = a->chain[node_index];
        const uint32_t as = node.first;
        const uint32_t ancestor_map_idx = node.second;
        if (as == arc_stack_idx ||
            !seen_node.emplace(node.first, node.second).second) return;
        const std::string implied_site =
            Mapping(ancestor_map_idx).ReverseApply(root_implied_site);
        const std::vector<SpecRef>& implied_specs = Specs(as, implied_site);
        std::vector<Src> implied_targets;
        const std::string implied_destination = Mapping(src.map_idx).Apply(src.site);
        const std::string expressing_parent = Mapping(ancestor_map_idx).Apply(
            Path(implied_site).parent().str());
        if (!IsPathAtOrUnder(implied_destination, expressing_parent) &&
            AncestorAuthorsVariantSet(as, implied_site)) {
          // Re-evaluate ancestor variants in the expressing stack. The target
          // may exist only inside that stack's selected ancestor option; a raw
          // Specs lookup cannot see it, and the introducing stack's ancestor
          // selection must not override the expressing stack's own selection.
          // A shared ancestor of the inheriting prim instead keeps the current
          // prim-index selection context (e.g. modelComplexity=full).
          const Path path(implied_site);
          implied_targets = DeriveChildSources(
              as == 0 ? WholeSourcesForPath(path.parent(), warn, err)
                      : SourcesForSite(as, path.parent(), warn, err),
              path.name(), implied_site, warn, err);
        } else if (!implied_specs.empty()) {
          Src seed;
          seed.stack_idx = as;
          seed.site = implied_site;
          implied_targets.push_back(std::move(seed));
        }
        if (implied_targets.empty()) return;
        // An implied class opinion in a closer-to-root layer stack is stronger
        // than selections authored at the referenced site that introduced the
        // inherit. Record that ancestor stack independently (strong-first),
        // then overlay it onto the accumulated selection context.
        std::map<std::string, std::string> ancestor_selections;
        for (const SpecRef& implied_spec : implied_specs) {
          RecordSelections(*implied_spec.spec, &ancestor_selections,
                           arc_src.expression_variables(), warn, err);
        }
        // A variant selection the INHERITING prim (instance) authors on ITS OWN
        // path in this same ancestor stack beats the class's implied selection
        // (pxr: an instance's direct selection is stronger than the selection it
        // inherits from its class -- TrickySpookyVariantSelectionInClass, where
        // RightLegRig authors LegRigStyle=2Leg but inherits SymLegRig whose root
        // over selects 1Leg). Read the instance's own selections at this stack
        // (the class arc's destination, mapped back into `as`) and never let the
        // class overwrite them.
        std::map<std::string, std::string> own_selections;
        {
          const std::string dest = Mapping(src.map_idx).Apply(src.site);
          const std::string dest_in_as =
              Mapping(ancestor_map_idx).ReverseApply(dest);
          for (const SpecRef& own_spec : Specs(as, dest_in_as)) {
            RecordSelections(*own_spec.spec, &own_selections,
                             arc_src.expression_variables(), warn, err);
          }
        }
        for (const auto& selection : ancestor_selections) {
          if (own_selections.count(selection.first)) continue;  // instance wins
          // Specializes remain weaker than selections already contributed by
          // the specializing prim, including those across a reference. An
          // implied specialize cannot promote its ancestor-stack selection
          // above that context as an implied inherit can.
          if (kind == ArcType::Specialize)
            sels->emplace(selection.first, selection.second);
          else
            (*sels)[selection.first] = selection.second;
        }
        Src implied = arc_src;
        implied.stack_idx = as;
        implied.implied_anchor = as;  // composes at stack `as`'s position
        // The opinion is authored in `as`: neither the offsets nor the
        // timeCodesPerSecond of the arcs below that stack apply to it.
        implied.set_offset(node.offset);
        if (implied_site != arc_site) {
          implied.site = implied_site;
          // Implied specs live at implied_site and compose onto the SAME
          // destination the direct class arc maps to -- the INHERITING prim in
          // root space (`destination`), not the class prim's own composed path.
          // These differ when the inherit is authored inside a referenced layer
          // stack (src.map_idx non-identity); mapping to the class path would
          // land the implied opinions (and their relationship targets) on the
          // class instead of on the prim that inherits it.
          const std::string destination = Mapping(src.map_idx).Apply(src.site);
          NamespaceMapping im{implied_site, destination};
          // A relocate authored in the arc's (referenced) stack that moves a
          // DESCENDANT of the inheriting prim must chain into this implied map:
          // a connection/relationship target authored in the CLASS namespace
          // that points at a relocated descendant otherwise stops at the
          // pre-relocate inherited path. Add, per such relocate, a class-namespace
          // rename so one longest-prefix ApplyTarget does inherit-then-relocate
          // (TrickyConnectionToRelocatedAttribute: SymEyeRig/Anim.baz -> LEye.baz,
          // where LEyeRig/Anim->LEye lives in the FaceRig stack).
          const StackRelocates &arel = layer_stacks[arc_stack_idx].relocates;
          if (!arel.empty()) {
            const NamespaceMapping &amap = Mapping(src.map_idx);
            // Arc pairs only (relocate renames stripped): maps a relocate SOURCE
            // to its PRE-relocate composed path so it lands under `destination`;
            // the full amap (relocates baked in by WithStackRelocates) gives the
            // post-relocate destination.
            NamespaceMapping arc_only = amap;
            {
              std::vector<NamespaceMapping::Pair> kept;
              for (const auto &pr : arc_only.pairs)
                if (!arel.src_to_dst.count(pr.first)) kept.push_back(pr);
              arc_only.pairs = std::move(kept);
            }
            for (const auto &r : arel.src_to_dst) {
              if (r.second.empty()) continue;
              const std::string rsrc = arc_only.crosses_arc
                                           ? arc_only.ApplyTarget(r.first)
                                           : arc_only.Apply(r.first);
              const std::string rdst = amap.crosses_arc
                                           ? amap.ApplyTarget(r.first)
                                           : amap.Apply(r.first);
              if (rsrc.empty() || rdst.empty()) continue;
              if (!NamespaceMapping::AtOrUnder(rsrc, destination)) continue;
              im.AddRename(implied_site + rsrc.substr(destination.size()), rdst);
            }
          }
          implied.map_idx = InternMapping(std::move(im));
        }
        // Each implied target expands in turn: the next one's mapping is
        // interned after the previous target's subtree, as before.
        auto implied_p = std::make_shared<const Src>(std::move(implied));
        for (Src &implied_target : implied_targets) {
          ArcEmit([this, a, as, implied_p,
                   target_src = std::move(implied_target)] {
            const ExpansionFrame *frame = a->frame;
            if (frame && frame->Contains(target_src.stack_idx, target_src.site))
              return;
            const Src &implied = *implied_p;
            Src expanded = implied;
            expanded.stack_idx = target_src.stack_idx;
            expanded.site = target_src.site;
            expanded.variant = target_src.variant;
            expanded.suppress_site_specs = target_src.suppress_site_specs;
            expanded.map_idx = InternMapping(NamespaceMapping::Compose(
                Mapping(implied.map_idx), Mapping(target_src.map_idx)));
            expanded.set_offset(implied.offset().Compose(target_src.offset()));
            const ArcChain ichain{{as, expanded.map_idx, expanded.offset()}};
            ArcEmitExpand(std::move(expanded), frame, ichain, a->target,
                          a->spec_out, a->sels, a->warn, a->err);
          });
        }
}

void Cache::Impl::ProcessImpliedRootStep(const std::shared_ptr<ArcCall> &a) {
  const Src &src = a->src;
  const ArcType kind = a->kind;
  const ExpansionFrame *frame = a->frame;
  std::vector<Src> *spec_out = a->spec_out;
  std::map<std::string, std::string> *sels = a->sels;
  const ArcChain &chain = a->chain;
  std::string *warn = a->warn;
  std::string *err = a->err;
  const uint32_t arc_stack_idx = a->arc_stack_idx;
  const std::string &arc_site = a->arc_site;
  const Src &arc_src = a->arc_src;
  std::vector<Src> *target = a->target;
  const size_t target_mark = a->target_mark;
  (void)src; (void)kind; (void)frame; (void)spec_out; (void)sels; (void)chain;
  (void)warn; (void)err; (void)arc_stack_idx; (void)arc_site; (void)arc_src;
  (void)target; (void)target_mark;
  const std::string &root_implied_site = a->root_implied_site;
      // Same-stack implied class/specialize: this arc's target may map (through
      // an ANCESTOR class arc in THIS stack -- `/A specializes /_class_`) to a
      // DIFFERENT path that carries opinions. `/A/render` specializing
      // `/_class_/defaultImplementation` therefore ALSO implies a specialize to
      // `/A/defaultImplementation` (root_implied_site == Apply(arc_site)), whose
      // ancestor-context override composes STRONGER than the direct target
      // (SpecializesAndVariants4, VariantSpecializesAndReferenceSurprising-
      // Behavior). Add it before the direct target below, mirroring the chain
      // loop but for the current stack (which that loop skips via as==arc_stack).
      if (root_implied_site != arc_site &&
          !Specs(arc_stack_idx, root_implied_site).empty()) {
        Src implied = arc_src;
        implied.stack_idx = arc_stack_idx;
        implied.site = root_implied_site;
        implied.implied_anchor = arc_stack_idx;
        implied.map_idx = InternMapping(NamespaceMapping{
            root_implied_site, Mapping(src.map_idx).Apply(src.site)});
        const ArcChain ichain{
            {arc_stack_idx, implied.map_idx, implied.offset()}};
        ArcEmitExpand(std::move(implied), frame, ichain, target, spec_out, sels,
                      warn, err);
      } else if (root_implied_site != arc_site &&
                 kind == ArcType::Specialize) {
        // The implied specialize target (`root_implied_site`, e.g. /Model/Material)
        // composes via ARCS, with no raw spec of its own. pxr propagates the
        // specialize to it, and its contributors reached via an arc ANCESTRAL to
        // the specialize-declaration (a prepend reference on the INSTANCE, not
        // inside the selected variant) compose STRONGER than the DIRECT target —
        // the reverse of the target's own composition. But a contributor that is
        // also part of the DIRECT target's (`arc_site`) OWN composition (a
        // reference authored INSIDE the variant that carries the declaration) is
        // NOT ancestral and must stay in normal order.
        //   VariantSpecializesAndReferenceSurprisingBehavior: the reference is on
        //     /Model (ancestral) -> reference>variant, Material_Child.myInt=0.
        //   VariantSpecializesAndReference: the reference is inside the variant
        //     (on /New_Shading_Variant) -> variant>reference, myInt=1 (unchanged).
        // Route only the contributors of `root_implied_site` that the DIRECT
        // target does NOT already deliver, ahead of it (stronger).
        std::set<std::pair<uint32_t, std::string>> direct_sites;
        for (const Src &ds :
             SourcesForSite(arc_stack_idx, Path(arc_site), warn, err))
          direct_sites.emplace(ds.stack_idx, ds.site);
        const std::string destination = Mapping(src.map_idx).Apply(src.site);
        NamespaceMapping redirect;
        redirect.AddRename(root_implied_site, destination);
        for (const Src &cs :
             SourcesForSite(arc_stack_idx, Path(root_implied_site), warn, err)) {
          if (cs.variant) continue;  // the variant graft that carries the decl
          if (cs.arc_kind == ArcType::Root && cs.site == root_implied_site)
            continue;  // the empty composed-prim placeholder
          if (direct_sites.count({cs.stack_idx, cs.site}))
            continue;  // delivered by the DIRECT specialize (not ancestral)
          Src si = cs;
          si.map_idx =
              InternMapping(NamespaceMapping::Compose(redirect, Mapping(cs.map_idx)));
          si.arc_kind = ArcType::Specialize;
          si.implied_anchor = arc_stack_idx;
          si.ancestral = true;
          spec_out->push_back(std::move(si));
        }
      }
    }

void Cache::Impl::ProcessArcTargetsStep(const std::shared_ptr<ArcCall> &a) {
  const Src &src = a->src;
  const ArcType kind = a->kind;
  const ExpansionFrame *frame = a->frame;
  std::vector<Src> *spec_out = a->spec_out;
  std::map<std::string, std::string> *sels = a->sels;
  const ArcChain &chain = a->chain;
  std::string *warn = a->warn;
  std::string *err = a->err;
  const uint32_t arc_stack_idx = a->arc_stack_idx;
  const std::string &arc_site = a->arc_site;
  const Src &arc_src = a->arc_src;
  std::vector<Src> *target = a->target;
  const size_t target_mark = a->target_mark;
  (void)src; (void)kind; (void)frame; (void)spec_out; (void)sels; (void)chain;
  (void)warn; (void)err; (void)arc_stack_idx; (void)arc_site; (void)arc_src;
  (void)target; (void)target_mark;
    // The arc's target is not just the spec at `arc_site`: the target prim's own
    // ANCESTORS inside the target layer stack may carry arcs that deliver it (a
    // sub-root reference `@char.usd@</Char/Sub>` where `/Char` itself references
    // model.usd), and the target stack's relocates may have moved it there. So
    // derive the target's sources from its parent's stack-local expansion --
    // exactly how the composed namespace derives any child -- instead of seeding
    // a bare (stack, site). The site's own spec is always the first, strongest
    // entry, so the common (root-prim target) case is unchanged.
    //
    // Only the ANCESTORS resolve in the target stack's own context: variant
    // selections authored at the referencing site apply to the target prim and
    // below, so each target source is expanded here with the caller's `sels`.
    std::vector<Src> &arc_srcs = a->arc_srcs;
    {
      const Path arc_path(arc_site);
      const Path arc_parent = arc_path.parent();
      const bool root_prim = arc_parent.is_root() || arc_parent.empty() ||
                             arc_parent.str() == "/";
      if (root_prim) {
        Src seed;
        seed.stack_idx = arc_stack_idx;
        seed.site = arc_site;
        arc_srcs.push_back(std::move(seed));
        // A ROOT-prim target can still be a relocate ARRIVAL in the target
        // stack (`relocates = { </CharRig/.../Path>: </Path> }` moves a rig
        // scope to a NEW root prim that is then referenced directly). The
        // non-root branch gets this through DeriveChildSources; mirror the
        // arrival rule here so the relocation SOURCE's opinions (its def
        // specifier, type, and subtree arcs) compose into the arc target.
        const StackRelocates &rel = layer_stacks[arc_stack_idx].relocates;
        if (!rel.empty()) {
          if (const StackRelocates::Arrival *arrival =
                  rel.ArrivalOf("/", arc_path.name())) {
            // Pseudo-parent at the target stack's root: identity mapping, so
            // the arrival mappings stay expressed in the target stack's
            // namespace like every other arc_srcs entry (the seed above is
            // the dst-site spec itself; AddRelocatedSources would re-add it,
            // so only its relocate-source CONTENT expansion is appended).
            Src ps;
            ps.stack_idx = arc_stack_idx;
            std::vector<Src> with_content;
            AddRelocatedSources(ps, *arrival, arc_site, &with_content, warn,
                                err);
            for (Src &c : with_content) {
              // The dst-site spec itself is already seeded above.
              if (c.stack_idx == arc_stack_idx && c.site == arc_site) continue;
              arc_srcs.push_back(std::move(c));
            }
          }
        }
      } else {
        arc_srcs = DeriveChildSources(
            arc_stack_idx == 0
                ? WholeSourcesForPath(arc_parent, warn, err)
                : SourcesForSite(arc_stack_idx, arc_parent, warn, err),
            arc_path.name(), arc_site, warn, err);
      }
    }

    if (options.report_missing_arc_assets &&
        (kind == ArcType::Reference || kind == ArcType::Payload) &&
        std::none_of(arc_srcs.begin(), arc_srcs.end(), [&](const Src& candidate) {
          return !candidate.suppress_site_specs &&
                 (candidate.variant || !Specs(candidate.stack_idx, candidate.site).empty());
        })) {
      const auto source = Mapping(src.map_idx).Apply(src.site);
      AddIssue(ErrorCode::UnresolvedPrimPath, source,
               "Unresolved reference or payload prim path <" + arc_site +
                   "> introduced at <" + source + ">",
               err);
    }

    for (size_t index = 0; index < a->arc_srcs.size(); ++index) {
      ArcEmit([this, a, index] {
        const Src &src = a->src;
        const ArcType kind = a->kind;
        const ExpansionFrame *frame = a->frame;
        std::vector<Src> *spec_out = a->spec_out;
        std::map<std::string, std::string> *sels = a->sels;
        const ArcChain &chain = a->chain;
        std::string *warn = a->warn;
        std::string *err = a->err;
        const uint32_t arc_stack_idx = a->arc_stack_idx;
        const std::string &arc_site = a->arc_site;
        const Src &arc_src = a->arc_src;
        std::vector<Src> *target = a->target;
        const size_t target_mark = a->target_mark;
        (void)src; (void)kind; (void)frame; (void)spec_out; (void)sels; (void)chain;
        (void)warn; (void)err; (void)arc_stack_idx; (void)arc_site; (void)arc_src;
        (void)target; (void)target_mark;
      const Src &target_src = a->arc_srcs[index];
      if (frame && frame->Contains(target_src.stack_idx, target_src.site))
        return;
      if (target_src.stack_idx == src.stack_idx &&
          target_src.site != arc_site &&
          IsPathAtOrUnder(src.site, target_src.site)) {
        return;  // would graft this prim under itself
      }
      Src s = arc_src;
      s.stack_idx = target_src.stack_idx;
      s.site = target_src.site;
      // A relocation-source anchor stays suppressed when reached THROUGH an arc
      // (a reference to a relocate arrival re-delivers the arrival's sources,
      // including the prohibited source-site opinions): without carrying the
      // flag, the source's specs and children leak into the referencing prim
      // (ErrorInvalidReferenceToRelocationSource /Good_RefToRelocated).
      s.suppress_site_specs = target_src.suppress_site_specs;
      // A subroot target's inherited sources may already contain class
      // opinions implied into an expressing ancestor stack. Preserve that
      // strength anchor across the reference/payload graft. An enclosing
      // implied block keeps its own anchor for the entire subtree. Specializes
      // retain their weak position rather than being promoted with inherits.
      if (s.implied_anchor == UINT32_MAX &&
          target_src.arc_kind != ArcType::Specialize)
        s.implied_anchor = target_src.implied_anchor;
      // target_src's mapping is expressed in the TARGET STACK's namespace (it
      // maps its own site to `arc_site`); compose it under this arc's mapping.
      s.map_idx = InternMapping(NamespaceMapping::Compose(
          Mapping(arc_src.map_idx), Mapping(target_src.map_idx)));
      s.set_offset(arc_src.offset().Compose(target_src.offset()));
      if (s.stack_idx != arc_stack_idx) {
        const Value inherited = arc_src.expression_variables()
                                    ? *arc_src.expression_variables()
                                    : Value::MakeDictionary();
        s.set_expression_variables(std::make_shared<const Value>(
            ComposeExpressionVariables(
                layer_stacks[s.stack_idx].expression_variables, inherited)));
      }

      // Reference/payload arcs descend into a new layer stack -> extend the chain.
      // The chain rides ALONG with the source (Src::arc_chain), so a child prim
      // re-rooted from it still knows every stack (and each stack's entry
      // mapping) that a class arc must be implied in.
      ArcChain child_chain = chain;
      if (s.stack_idx != src.stack_idx) {
        child_chain.emplace_back(s.stack_idx, s.map_idx, s.offset());
      }
      s.set_arc_chain(std::make_shared<const ArcChain>(child_chain));

      // Extend the persisted arc-site trail with EVERY arc hop (cross-stack
      // references AND same-stack internal inherits/specializes), so both an
      // ancestral reference cycle (AnotherParent) and a same-stack co-recursive
      // inherit cycle (CoRecursiveParent1<->2) are detectable after the live
      // frame chain is gone (see Src::arc_sites). A benign re-reference does NOT
      // false-positive: a LOCAL child derives from its local parent with a clean
      // trail (only content reached THROUGH the arc carries the target), so a
      // hit means the arc genuinely re-enters its own derivation path.
      {
        auto sites = std::make_shared<std::vector<std::pair<uint32_t, std::string>>>();
        if (src.arc_sites()) *sites = *src.arc_sites();
        sites->emplace_back(s.stack_idx, s.site);
        s.set_arc_sites(std::move(sites));
      }

      ArcEmitExpand(std::move(s), frame, child_chain, target, spec_out, sels,
                    warn, err);

      });
    }
}

void Cache::Impl::ProcessClassSupplementStep(const std::shared_ptr<ArcCall> &a) {
  const Src &src = a->src;
  const ArcType kind = a->kind;
  const ExpansionFrame *frame = a->frame;
  std::vector<Src> *spec_out = a->spec_out;
  std::map<std::string, std::string> *sels = a->sels;
  const ArcChain &chain = a->chain;
  std::string *warn = a->warn;
  std::string *err = a->err;
  const uint32_t arc_stack_idx = a->arc_stack_idx;
  const std::string &arc_site = a->arc_site;
  const Src &arc_src = a->arc_src;
  std::vector<Src> *target = a->target;
  const size_t target_mark = a->target_mark;
  (void)src; (void)kind; (void)frame; (void)spec_out; (void)sels; (void)chain;
  (void)warn; (void)err; (void)arc_stack_idx; (void)arc_site; (void)arc_src;
  (void)target; (void)target_mark;
    // A class prim can also carry opinions that only exist in the COMPOSED
    // namespace: an `over` on the class authored inside a VARIANT of one of its
    // ancestors, where the selection comes from an outer layer stack
    // (TrickyInheritsInVariants). The expansion above resolves the class in its
    // own stack, which cannot see that selection. Supplement it with the class
    // prim as the stage composes it, skipping everything already gathered.
    {
      const std::string destination = Mapping(src.map_idx).Apply(src.site);
      const std::string composed_path = Mapping(src.map_idx).Apply(arc_site);
      if (!IsPathAtOrUnder(destination, composed_path) &&
          !IsPathAtOrUnder(composed_path, destination)) {
        std::set<std::pair<uint32_t, std::string>> seen;
        for (size_t i = target_mark; i < target->size(); ++i) {
          seen.emplace((*target)[i].stack_idx, (*target)[i].site);
        }
        for (const Src &composed_src :
             SourcesForPath(Path(composed_path), warn, err)) {
          if (composed_src.variant) continue;  // inline opinions travel with their host
          if (!seen.insert({composed_src.stack_idx, composed_src.site}).second) {
            continue;
          }
          if (frame && frame->Contains(composed_src.stack_idx, composed_src.site))
            continue;
          if (Specs(composed_src.stack_idx, composed_src.site).empty()) continue;
          Src s = composed_src;
          NamespaceMapping internal{composed_path, destination};
          internal.intra_stack = true;
          s.map_idx = InternMapping(NamespaceMapping::Compose(
              internal, Mapping(composed_src.map_idx)));
          // `composed_src` comes from the stage namespace: its offset already
          // is the whole way to stage time.
          s.arc_kind = kind;
          s.ancestral = false;  // reached via this prim's own arc
          target->push_back(std::move(s));
        }
      }
    }
}

}  // namespace pcp
}  // namespace lightusd
