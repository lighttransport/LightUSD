// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#include "cache-internal.hh"
#include "layer/prim-path-index.hh"
#include "phase-faults.hh"
#include <iterator>
#include <string_view>

namespace lightusd { namespace pcp {

auto Cache::Impl::BuildStage(Layer *out, const BuildStageWork &root_work,
                  std::string *warn, std::string *err) -> void {
    using ProfClock = std::chrono::steady_clock;
    const bool prof = options.enable_timing;
    std::vector<BuildStageWork> stack;
    stack.push_back(root_work);

    while (!stack.empty()) {
      BuildStageWork w = std::move(stack.back());
      stack.pop_back();

      // Namespace-depth backstop: an arc-induced namespace that keeps growing
      // (e.g. an ancestor cycle a stronger check missed) must surface as an
      // error, never as C++ stack exhaustion.
      if (w.depth > options.max_namespace_depth) {
        AddIssue(ErrorCode::MaxDepthExceeded, w.out_path.str(),
                 "BuildStage max namespace depth exceeded at: " + w.out_path.str(),
                 err);
        continue;
      }
      auto ps0 = prof ? ProfClock::now() : ProfClock::time_point{};
      // Parallel warm keys stack-0 sources directly by the composed path.
      // Avoid SourcesKey's path-string copy on the overwhelmingly common hit;
      // retain the full resolver for an unwarmed/mutated miss.
      const std::vector<Src>* cached_srcs =
          FindCachedSources(w.out_path.str());
      if (prof) {
        if (cached_srcs) {
          ++prof_source_hits_;
        } else {
          ++prof_source_misses_;
        }
        ++prof_structure_nodes_;
      }
      const std::vector<Src> &srcs = cached_srcs
                                         ? *cached_srcs
                                         : SourcesForPath(w.out_path, warn, err);
      auto ps1 = prof ? ProfClock::now() : ProfClock::time_point{};

      // STRUCTURE PASS: fix this prim's slot, parent, child order and instancing
      // now, but DEFER opinion composition to the parallel fill below. Child-name
      // order (ComposeChildNames) and instancing (RegisterInstance) depend only on
      // `srcs`, never on the prim's own composed opinions, so deferring opinions
      // does not change the tree the walk produces.
      PrimSpec spec(w.out_path.name());
      // The path is moved into the spec just before add_prim (below).
      std::vector<std::string> children;
      bool children_filtered = false;
      // pxr instancing rule: descendants of an instanceable prim compose ONLY
      // from the instance's key-defining arcs (direct references/payloads and
      // implied classes) — "overrides on descendent prims are ignored". Local
      // and ancestral-positional sources still apply to the instance ROOT
      // itself (property overrides there are allowed), so this prim's own
      // opinion fill keeps the full source list; only the CHILD derivation is
      // filtered (recursively, via the pre-seeded source cache below).
      std::vector<Src> shared_srcs;
      bool subtree_filtered = false;
      const bool instanceable = IsInstanceableSources(srcs);
      if (instanceable) {
        shared_srcs.reserve(srcs.size());
        for (const Src &s : srcs) {
          if (!s.variant && Mapping(s.map_idx).MapsFrom(s.site)) {
            shared_srcs.push_back(s);
            // Same (stack, site): carry the known spec state across the copy.
            shared_srcs.back().spec_state.v = s.spec_state.v;
          }
        }
        if (!shared_srcs.empty()) {
          subtree_filtered = true;
          children = ComposeChildNames(shared_srcs);
          children_filtered = true;
        }
      }
      // Preserve the unfiltered child set when the instanceable source list has
      // no shareable mapped sources.  In the common non-instanceable case this
      // also avoids constructing and then potentially replacing the vector.
      auto cn0 = prof ? ProfClock::now() : ProfClock::time_point{};
      if (!children_filtered) children = ComposeChildNames(srcs);
      if (batch_scope_ && batch_scope_->Masks(w.out_path.str()))
        batch_scope_->Filter(w.out_path.str(), &children);
      auto ps2 = prof ? ProfClock::now() : ProfClock::time_point{};
      if (prof) {
        prof_childnames_ns_ +=
            std::chrono::duration_cast<std::chrono::nanoseconds>(ps2 - cn0).count();
      }
      if (prof) {
        prof_sources_ns_ += std::chrono::duration_cast<std::chrono::nanoseconds>(ps1 - ps0).count();
        prof_compose_ns_ += std::chrono::duration_cast<std::chrono::nanoseconds>(ps2 - ps1).count();
      }

      // Instancing: register this prim. If it is an instance (not the prototype
      // of its group), link it to the prototype and do NOT duplicate its subtree
      // -- children are provided by the prototype (UsdPrim follows
      // instance_prototype).
      auto pr0 = prof ? ProfClock::now() : ProfClock::time_point{};
      // A deactivated prim composes no subtree and forms NO instance in pxr —
      // registering it would extract an orphan Flattened_Prototype for
      // content the flatten output prunes.
      const bool composed_active = ComposedActive(srcs);
      const bool registered = composed_active && instanceable &&
                              RegisterInstanceKnownInstanceable(
                                  w.out_path.str(), srcs);
      if (prof) prof_reg_ns_ += std::chrono::duration_cast<std::chrono::nanoseconds>(ProfClock::now() - pr0).count();
      auto pm0 = prof ? ProfClock::now() : ProfClock::time_point{};
      bool is_instance = false;
      // Only an instanceable prim (registered now, or by the warm pass with
      // the same sources) can be in prototype_of: skip the string lookup for
      // the rest.
      if (registered) {
        auto pit = prototype_of.find(w.out_path.str());
        if (pit != prototype_of.end() && pit->second.proto != w.out_path.str()) {
          spec.meta().instance_prototype() = pit->second.proto.str();
          is_instance = true;
        }
      }

      auto pm1 = prof ? ProfClock::now() : ProfClock::time_point{};
      if (prof) {
        prof_protomap_ns_ +=
            std::chrono::duration_cast<std::chrono::nanoseconds>(pm1 - pm0).count();
      }
      spec.set_path(std::move(w.out_path));
      uint32_t idx = out->add_prim(std::move(spec));
      // From here the path lives in the stored prim. No prim is added to `out`
      // until the next iteration, so the reference stays valid.
      const Path &here = out->prim(idx)->path();
      if (registered) RecordInstanceIndex(here.str(), idx);
      auto ap1 = prof ? ProfClock::now() : ProfClock::time_point{};
      if (prof) {
        prof_addprim_ns_ +=
            std::chrono::duration_cast<std::chrono::nanoseconds>(ap1 - pm1).count();
      }
      if (w.is_root) {
        out->add_root(idx);
      } else {
        out->set_parent(idx, w.parent_idx);
      }
      // Opinions for this slot are filled (in parallel) after the whole walk.
      fill_.push_back({idx, &srcs});

      if (is_instance) continue;  // prototype provides the subtree

      // A deactivated prim composes NO subtree (pxr prunes children of an
      // inactive prim; usdcat --flatten drops the prim itself too — the prim
      // is kept here, with its authored active=false, so stage consumers can
      // still query IsActive on it).
      if (!composed_active) continue;

      // Push children in reverse order so the first child processes first
      // (preserving the original visitation order). `children` is already the
      // post-relocation child list: departed names are gone and relocated-in
      // names are present (ComposeChildNames), and each child's sources resolve
      // back to its pre-relocation site (DeriveChildSources).
      if (subtree_filtered) {
        // Pre-seed each child's composed-namespace source cache with the
        // filtered derivation so the entire prototype subtree (recursively)
        // composes shared content only.
        for (const std::string &cn : children) {
          const Path child = here.append_child_unchecked(cn);
          const std::string ck = SourcesKey(0, child.str());
          if (!sources_cache.contains(ck)) {
            std::vector<Src> base =
                DeriveChildSources(shared_srcs, cn, child.str(), warn, err);
            GetOrCreateCachedSources(ck) = ExpandList(base, child.str(), warn, err);
          }
        }
      }
      // Child names come from spec names / relocation arrivals, which the
      // parsers already validated: skip the per-character identifier check.
      for (auto it = children.rbegin(); it != children.rend(); ++it) {
        // The walk composes each child at its own path, so only out_path is
        // carried (src_path stays empty; one path string per prim, not two).
        stack.push_back({Path(), here.append_child_unchecked(*it), idx,
                         /*is_root=*/false, w.depth + 1});
      }
      if (prof) {
        prof_push_ns_ += std::chrono::duration_cast<std::chrono::nanoseconds>(
            ProfClock::now() - ap1).count();
      }
    }
  }


// Prim index lookup for the flatten passes: the walk-recorded instance
// indices first, a full path->index map built once on the first miss.
namespace {
struct InstanceIndexLookup {
  using Recorded = std::unordered_map<std::string_view,
                                      Cache::Impl::InstanceIndexEntry>;
  const Layer *out;
  const Recorded &recorded;
  lightusd::detail::OffsetIndex full;
  bool full_built = false;
  InstanceIndexLookup(const Layer *o, const Recorded &r) : out(o), recorded(r) {}
  // Returns UINT32_MAX when the path has no prim.
  uint32_t find(const std::string &path) {
    auto it = recorded.find(path);
    if (it != recorded.end()) return it->second.idx;
    if (!full_built) {
      full.reserve(out->prim_count());
      for (uint32_t i = 0; i < out->prim_count(); ++i)
        lightusd::detail::IndexPrimPath(full, out->prims(), i, true);
      full_built = true;
    }
    return lightusd::detail::FindPrimPath(full, out->prims(), path);
  }
};
}  // namespace

#if defined(LIGHTUSD_DEFERRED_FILL)
// Composes a prim's opinions when the writer asks for it, with the same steps
// the eager path runs for every prim: ComposeOpinions (FillOpinions), the
// Holder instance flatten (FlattenInstances, recorded as per-prim fix-ups) and
// finalize_properties (Layer::finalize). Owns the fill-phase source / spec
// storage; `keepalive` holds the composition Cache it composes through.
class Cache::Impl::DeferredFiller final : public PrimFiller {
 public:
  Impl *impl = nullptr;
  std::vector<SpecStore> fill_specs;
  SourceRows fill_sources;
  std::vector<const std::vector<Src> *> srcs;     // by prim index
  bool release = false;
  struct Fixup {
    bool prototype = false;
    std::string ref;  // member: reference to its prototype
  };
  std::unordered_map<uint32_t, Fixup> fixups;  // read-only once filling starts

  void Fill(Layer &layer, uint32_t index) override {
    PrimSpec *ps = layer.prim_mutable(index);
    if (!ps) return;
    const std::vector<Src> *s = index < srcs.size() ? srcs[index] : nullptr;
    if (s) {
      impl->ComposeOpinions(*s, ps);
      if (release && !s->empty() && s->front().fill_uses != 2)
        std::vector<Src>().swap(*const_cast<std::vector<Src> *>(s));
    }
    auto it = fixups.find(index);
    if (it != fixups.end()) {
      ps->meta().instanceable = !it->second.prototype;
      ps->meta().instance_prototype().clear();
      if (!it->second.prototype) {
        auto &refs = ps->meta().references;
        if (std::find(refs.begin(), refs.end(), it->second.ref) == refs.end())
          refs.push_back(it->second.ref);
      }
    }
    ps->finalize_properties();
  }
  // Back to the skeleton (the writer keeps views into the path string, which
  // stays in place).
  void Release(Layer &layer, uint32_t index) override {
    if (PrimSpec *ps = layer.prim_mutable(index)) ps->release_to_skeleton();
  }
};
#endif

auto Cache::Impl::ComposeRootNames() const -> std::vector<std::string> {
  // Root (pseudo-root child) names compose WEAK->STRONG too, like nested
  // children (pxr PcpComposeSiteChildNames): iterate the root layer stack
  // weakest-first so a sublayer-only root prim keeps its position. Prototype
  // assignment is order-independent (see test_prototype_order_independent).
  std::set<std::string> seen_root;
  std::vector<std::string> root_names;
  // A relocate may move a prim to a NEW ROOT PRIM. The root layer need not
  // author a spec for the new name, so take the names from the root layer
  // stack's namespace edits as well.
  if (const std::vector<StackRelocates::Arrival> *arrivals =
          layer_stacks[0].relocates.ArrivalsAt("/")) {
    for (const StackRelocates::Arrival &a : *arrivals) {
      seen_root.insert(a.name);
    }
  }
  root_names.assign(seen_root.begin(), seen_root.end());
  for (auto lit = layer_stacks[0].layers.rbegin();
       lit != layer_stacks[0].layers.rend(); ++lit) {
    const auto &lp = *lit;
    for (uint32_t ri : lp->root_indices()) {
      const PrimSpec *ps = lp->prim(ri);
      if (!ps) continue;
      if (seen_root.insert(ps->name()).second) root_names.push_back(ps->name());
    }
    ApplyStringListOrder(lp->meta().rootPrimOrder, &root_names);
  }
  return root_names;
}

auto Cache::Impl::BuildStage(Stage *stage, std::string *warn, std::string *err,
                  const Cache::PreviewCallback &preview_callback) -> bool {
    LIGHTUSD_PCP_LOCK(api_mu_);
    auto out = std::unique_ptr<Layer>(new Layer());
    // release_layers_during_fill: the source compaction and the fill free
    // gigabytes in the middle of the composition peak; return those pages on
    // a helper thread (joined when this build returns). (A purge right after
    // the warm merge contended with the structure walk for no lower peak.)
    MemoryTrimmer trimmer(options.host_services);
    struct TrimmerScope {
      MemoryTrimmer *&slot;
      ~TrimmerScope() { slot = nullptr; }
    } trimmer_scope{trimmer_};
    if (options.release_layers_during_fill && !batch_scope_) trimmer_ = &trimmer;

    // BuildStage re-registers every prim's instancing from scratch below, so
    // reset the prototype maps first. They are otherwise only pruned via
    // index_cache-driven Invalidate, which BuildStage's direct RegisterInstance
    // path doesn't populate -- leaving stale groupings across recomposition
    // (e.g. after Load/UnloadPayload changes a prim's arc set and instance key).
    prototype_by_key.clear();
    prototype_of.clear();
    instances_by_prototype.clear();
    instance_key_order.clear();
    instance_prim_index_.clear();
    if (batch_scope_) {
      // Prototypes from earlier batches: their later members are instances.
      for (const auto &kp : batch_scope_->seeded_protos) {
        prototype_by_key[kp.first] = PathStr(kp.second);
        instance_key_order.push_back(kp.first);
      }
    }

    const Layer *root = layer_stacks[0].layers[0].get();
    std::vector<std::string> root_names = ComposeRootNames();
    if (batch_scope_ && batch_scope_->Masks("/"))
      batch_scope_->Filter("/", &root_names);
    prof_sources_ns_ = prof_compose_ns_ = prof_reg_ns_ = 0;
    prof_childnames_ns_ = prof_protomap_ns_ = prof_addprim_ns_ = prof_push_ns_ = 0;
    prof_source_hits_ = prof_source_misses_ = prof_structure_nodes_ = 0;
    const auto warm_t0 = std::chrono::steady_clock::now();
    // Residency attribution: the composed layer reaches ~75 GiB on the
    // all-district crate, so each phase reports its share of the page faults.
    const FaultCounters fault_t0 = ReadFaultCounters(options.host_services);
#if defined(LIGHTUSD_ENABLE_THREAD)
    // Resolve independent namespace subtrees concurrently before the serial
    // structure walk. ParallelWarmSources was previously implemented but never
    // invoked, leaving num_threads effective only for the much cheaper opinion
    // fill pass.
    int warm_threads = options.num_threads;
    if (warm_threads < 0)
      warm_threads = std::min<int>(
          static_cast<int>(std::thread::hardware_concurrency()),
          kMaxExecutionThreads);
    warm_threads = std::min(warm_threads, kMaxExecutionThreads);
    // Load the external layers the scene reaches through reference/payload/
    // sublayer arcs on background threads while the serial frontier discovery
    // and structure walk run. Those walks otherwise load each arc target on
    // first touch -- a serial parse in the middle of LIVRPS resolution; with
    // the prefetch running they find the layer already parsed or join its
    // in-flight load in the registry. Byte-neutral: the registry keys layers by
    // resolved path and the prefetch loads with the exact options the arc and
    // sublayer paths use, so every consumer gets the same Layer it would have
    // parsed itself. Stopped (and joined) right after the structure pass.
    ArcLayerPrefetch prefetch;
    // A batch (batched build) reaches only its own subtrees' layers, which
    // its workers load on first touch; the prefetch would crawl every arc of
    // every loaded layer again for each batch.
    if (warm_threads > 1 && !batch_scope_)
      StartArcLayerPrefetch(&prefetch, warm_threads);
    if (warm_threads > 1) {
      // Sources die with this build: drop inert ones while warming, before
      // they pile up (see DropInertSources).
      warm_drop_inert_ = options.release_build_sources;
      ParallelWarmSources(root_names, warm_threads, warn, err);
      warm_drop_inert_ = false;
    }
#endif
    const FaultCounters fault_warm1 = ReadFaultCounters(options.host_services);
    const auto structure_t0 = std::chrono::steady_clock::now();
    if (options.release_build_sources && sources_cache.size() >= 65536) {
      // A source's root-space site commonly equals the cache key. Reuse that
      // stable string before allocating the output's copies of those paths.
      const size_t borrowed = sources_cache.borrow_site_keys();
      if (options.enable_timing)
        LIGHTUSD_LOG_I("[next_lookup] borrowed_keys=" + UIntToStr(borrowed));
    }
    // Warmed sources include filtered sites and instance members. Allocate
    // prim blocks on demand during a serial walk. The parallel walk reserves
    // its exact committed row count in MaterializeWalk.
    // Structure pass (serial): walk every root, fixing each prim's slot/parent/
    // child-order/instancing and recording its (slot, sources) for opinion fill.
    // Namespace resolution is complete. fill_ borrows the source vectors,
    // not their lookup keys: keep those vectors address-stable while freeing
    // the large path-key/hash index before it overlaps the finished stage.
    // Prime every spec memo before discarding its lookup index. The fill
    // reads only these resolved vectors; keeping their pinned blocks in a
    // separate owner lets the hash tables die first.
    // Declare this owner before fill_sources so source memos die first too.
    // Runs once the walk has committed every prim: right before the parallel
    // walk materializes its PrimSpecs (so the freed sources do not overlap
    // them), else at the start of the fill.
    std::vector<SpecStore> fill_specs;
    SourceRows fill_sources;
    std::vector<OpinionRows> batches;
    size_t opinion_batch = 1;
    bool fill_prepared = false;
    auto prepare_fill = [&]() {
      if (fill_prepared) return;
      fill_prepared = true;
      int workers = 1;
#if defined(LIGHTUSD_ENABLE_THREAD)
      workers = options.num_threads < 0
          ? static_cast<int>(std::thread::hardware_concurrency()) : options.num_threads;
      workers = std::max(1, std::min(workers, kMaxExecutionThreads));
#endif
      opinion_batch = options.opinion_batch_size
          ? std::min(options.opinion_batch_size, std::max<size_t>(1, fill_.size()))
          : std::max<size_t>(1, fill_.size() / (size_t(workers) * 32));
      if (options.release_build_sources) {
        for (const auto &record : fill_) {
          if (!record.sources) continue;
          if (!record.sources->empty()) {
            auto &uses = record.sources->front().fill_uses;
            if (uses < 2) ++uses;
          }
          for (const Src &source : *record.sources) {
            if (!source.variant && !source.suppress_site_specs) SpecsFor(source);
          }
        }
        fill_specs.reserve(spec_cache_by_stack_.size());
        for (StackSpecCache &cache : spec_cache_by_stack_) {
          fill_specs.push_back(cache.take_values());
        }
        fill_sources = sources_cache.take_values();

        // A shared vector stays read-only until the final owner dies. Unique
        // vectors can be retired independently without sorting their addresses.
        // Preview and deferred consumers still use the full source interface.
        const bool seal = !preview_callback && !options.defer_opinion_fill;
        const size_t n = fill_.empty() ? 0 : 1 + (fill_.size() - 1) / opinion_batch;
        if (seal) batches.resize(n);
        auto compact = [&](size_t lo, size_t hi) {
          for (size_t k = lo; k < hi; ++k) {
            const size_t end = std::min(fill_.size(), (k + 1) * opinion_batch);
            for (size_t i = k * opinion_batch; i < end; ++i) {
              auto &record = fill_[i];
              if (!record.sources || record.sources->empty() ||
                  record.sources->front().fill_uses != 1) continue;
              auto &sources = *const_cast<std::vector<Src> *>(record.sources);
              // A site without a spec can still introduce ancestor clips.
              if (std::any_of(sources.begin(), sources.end(), [&](const Src &s) {
                    return layer_stacks[s.stack_idx].has_value_clips;
                  })) continue;
              if (!seal || sources.size() > UINT32_MAX - batches[k].size() ||
                  std::any_of(sources.begin(), sources.end(), [](const Src &s) {
                    return s.variant || (!s.suppress_site_specs &&
                        s.spec_state.v != SpecState::kNone && !s.specs_.p);
                  })) {
                CompactOpinionSources(sources);
                continue;
              }
              auto &rows = batches[k];
              const auto start = static_cast<uint32_t>(rows.size());
              for (const Src &s : sources) {
                if (!s.suppress_site_specs && s.specs_.p && !s.specs_.p->empty())
                  rows.emplace_back(s);
              }
              record.count = static_cast<uint32_t>(rows.size() - start);
              if (record.count) record.start = start;
              std::vector<Src>().swap(sources);
            }
          }
        };
#if defined(LIGHTUSD_ENABLE_THREAD)
        if (workers > 1 && fill_.size() >= 65536) {
          std::vector<std::thread> pool;
          const size_t nt = std::min(n, static_cast<size_t>(workers));
          for (size_t t = 0; t < nt; ++t)
            pool.emplace_back(compact, n * t / nt, n * (t + 1) / nt);
          for (auto &thread : pool) thread.join();
        } else
#endif
        compact(0, n);
        if (seal && std::all_of(fill_.begin(), fill_.end(),
                                [](const FillRecord &r) { return r.count != 0; }))
          fill_sources = {};
        if (trimmer_) trimmer_->Request();
      }
    };
    fill_.clear();
    bool walked = false;
#if defined(LIGHTUSD_ENABLE_THREAD)
    // Large scenes walk independent subtrees in parallel (same output; it
    // falls back here, with everything reset, when it cannot guarantee that).
    if (warm_threads > 1 && sources_cache.size() >= 65536) {
      walked = ParallelStructureWalk(out.get(), root_names, warm_threads,
                                     prepare_fill, warn, err);
    }
#endif
    if (!walked) {
      for (const std::string &nm : root_names) {
        BuildStage(out.get(), {Path("/" + nm), Path("/" + nm), 0, true, 1},
                   warn, err);
      }
    }
#if defined(LIGHTUSD_ENABLE_THREAD)
    // Every layer the composed namespace needs is loaded by now; anything the
    // prefetch still has queued was not reached (e.g. arcs on inactive prims).
    StopArcLayerPrefetch(&prefetch, warn);
    AdoptWarmDeferredPayloads();
#endif
    if (trimmer_) {
      // The arc-layer prefetch loads every arc target it finds, including
      // unselected variants' (e.g. the proxy LODs of a full-LOD stage). A
      // layer no layer stack holds is never read by this build (composition
      // reads layers only through stacks): free those prims now, before the
      // composed prims are built.
      std::unordered_set<const Layer *> in_stacks;
      for (const LayerStack &st : layer_stacks)
        for (const auto &l : st.layers) in_stacks.insert(l.get());
      size_t unread = 0, unread_prims = 0;
      for (const std::shared_ptr<Layer> &l : reg_->layers()) {
        if (in_stacks.count(l.get()) || l->prims().empty()) continue;
        ++unread;
        unread_prims += l->prims().size();
        l->release_prims();
      }
      if (unread) trimmer_->Request();
      if (options.enable_timing)
        LIGHTUSD_LOG_I("[core_build] unread_layers_released=" + UIntToStr(unread) +
                       " prims=" + UIntToStr(unread_prims));
    }
    const FaultCounters fault_structure1 = ReadFaultCounters(options.host_services);
    const auto structure_t1 = std::chrono::steady_clock::now();
    if (preview_callback) {
      // The callback receives an independent immutable-in-practice Stage. The
      // authoritative layer remains owned here and is filled below only after
      // the callback returns, so a consumer may retain the preview safely.
      Layer preview_layer = BuildPreviewLayer(*out);
      preview_layer.meta() = root->meta();
      preview_layer.meta().subLayers.clear();
      preview_layer.meta().subLayers_set = false;
      preview_layer.meta().subLayerOffsets.clear();
      preview_layer.meta().relocates.clear();
      preview_layer.finalize();
      Stage preview_stage;
      preview_stage.SetRootLayer(std::move(preview_layer));
      if (!preview_callback(std::move(preview_stage))) {
        if (err && err->empty()) *err = "stage preview callback cancelled";
        return false;
      }
    }
    // Opinion-fill pass: compose every slot's opinions, in parallel when
    // num_threads > 1 (each slot is independent; resolved vectors stay stable).
    auto fill_t0 = std::chrono::steady_clock::now();
#if defined(LIGHTUSD_DEFERRED_FILL)
    std::shared_ptr<DeferredFiller> deferred;
#endif
    if (options.enable_timing) LIGHTUSD_LOG_I("[next_fill] begin=1");
    {
      prepare_fill();
      if (options.enable_timing) LIGHTUSD_LOG_I("[next_fill] lookup_released=1");
#if defined(LIGHTUSD_DEFERRED_FILL)
      // Small stages fill eagerly: keeping the composition Cache alive through
      // the write costs more than deferring saves (merged ALab: +23% RSS).
      if (options.defer_opinion_fill && out->prim_count() >= 65536 &&
          options.instance_flatten_mode != InstanceFlattenMode::ExtractedPrototypes) {
        // Hand the fill state to the layer's filler instead of composing
        // every prim now (see DeferredFiller).
        GetPropNameTable().freeze();
        deferred = std::make_shared<DeferredFiller>();
        deferred->impl = this;
        deferred->release = options.release_build_sources;
        deferred->fill_specs = std::move(fill_specs);
        deferred->fill_sources = std::move(fill_sources);
        deferred->srcs.assign(out->prim_count(), nullptr);
        for (const auto &record : fill_) {
          if (record.prim < deferred->srcs.size())
            deferred->srcs[record.prim] = record.sources;
        }
      } else
#endif
      FillOpinions(out.get(), opinion_batch, batches);
      std::vector<FillRecord>().swap(fill_);
      // Drop any newly resolved entries as before. The transferred vectors
      // (including shared ones that FillOpinions could not drain) die here.
      if (options.release_build_sources) sources_cache.clear();
      // (Destruction order of the two owners, as when they were locals here.)
      SourceRows().swap(fill_sources);
      std::vector<SpecStore>().swap(fill_specs);
    }
    const FaultCounters fault_fill1 = ReadFaultCounters(options.host_services);
    const auto fill_t1 = std::chrono::steady_clock::now();
    if (options.enable_timing) {
      prof_compose_ns_ +=
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              fill_t1 - fill_t0).count();
    }
    switch (options.instance_flatten_mode) {
      case InstanceFlattenMode::Holder:
#if defined(LIGHTUSD_DEFERRED_FILL)
        if (deferred) {
          // FlattenInstances' edits, recorded for after each prim's fill.
          if (!instances_by_prototype.empty()) {
            InstanceIndexLookup idx_by_path(out.get(), instance_prim_index_);
            for (const auto &grp : instances_by_prototype) {
              const std::string &proto_path = grp.first;
              bool has_instance = false;
              for (const std::string &m : grp.second)
                if (m != proto_path) { has_instance = true; break; }
              if (!has_instance) continue;
              const uint32_t proto_idx = idx_by_path.find(proto_path);
              if (proto_idx == UINT32_MAX) continue;
              deferred->fixups[proto_idx].prototype = true;
              const std::string ref = "<" + proto_path + ">";
              for (const std::string &m : grp.second) {
                if (m == proto_path) continue;
                const uint32_t m_idx = idx_by_path.find(m);
                if (m_idx == UINT32_MAX) continue;
                DeferredFiller::Fixup &fx = deferred->fixups[m_idx];
                fx.prototype = false;
                fx.ref = ref;
              }
            }
          }
          break;
        }
#endif
        FlattenInstances(out.get());
        break;
      case InstanceFlattenMode::ExtractedPrototypes:
        FlattenInstancesExtracted(out.get(), options.prototype_numbering);
        break;
      case InstanceFlattenMode::Native:
        break;
    }
    const FaultCounters fault_flatten1 = ReadFaultCounters(options.host_services);
    const auto flatten_t1 = std::chrono::steady_clock::now();

    // The composed layer is read by index (writers, Stage traversal); defer
    // its path->index map to the first path lookup instead of hashing every
    // prim path here.
    out->set_lazy_path_index(true);
    // Holder flattening keeps instance content under the de-instanced holder
    // and leaves members referencing it; consumers must expand that link or
    // every shared/nested instance after the first loses its subtree.
    out->set_instance_holder_links(options.instance_flatten_mode ==
                                   InstanceFlattenMode::Holder);
    out->finalize();
    const FaultCounters fault_finalize1 = ReadFaultCounters(options.host_services);
    const auto finalize_t1 = std::chrono::steady_clock::now();
    if (options.enable_timing) {
      auto elapsed_ms = [](std::chrono::steady_clock::duration duration) {
        return std::chrono::duration<double, std::milli>(duration).count();
      };
      LIGHTUSD_LOG_I("[core_build] warm=" +
                  FormatMilliseconds(elapsed_ms(structure_t0 - warm_t0)) +
                  "ms sources=" +
                  FormatMilliseconds(prof_sources_ns_ / 1e6) +
                  "ms structure=" +
                  FormatMilliseconds(elapsed_ms(structure_t1 - structure_t0)) +
                  "ms compose=" + FormatMilliseconds(prof_compose_ns_ / 1e6) +
                  "ms register=" + FormatMilliseconds(prof_reg_ns_ / 1e6) +
                  "ms childnames=" +
                  FormatMilliseconds(prof_childnames_ns_ / 1e6) +
                  "ms protomap=" + FormatMilliseconds(prof_protomap_ns_ / 1e6) +
                  "ms addprim=" + FormatMilliseconds(prof_addprim_ns_ / 1e6) +
                  "ms push=" + FormatMilliseconds(prof_push_ns_ / 1e6) +
                  "ms source_hits=" + UIntToStr(prof_source_hits_) +
                  " source_misses=" + UIntToStr(prof_source_misses_) +
                  " nodes=" + UIntToStr(prof_structure_nodes_) +
                  " spec_filter=" + UIntToStr(prof_path_filter_built_) +
                  " skips=" + UIntToStr(prof_path_filter_skips_) +
                  " disabled=" + UIntToStr(prof_path_filter_disabled_) +
                  " filter_build=" +
                  FormatMilliseconds(prof_path_filter_build_ns_ / 1e6) +
                  "ms filter_mem=" + UIntToStr(path_filter_bits_ / 8 / 1024) +
                  "KiB filter_paths=" + UIntToStr(prof_path_filter_paths_) +
                  " flatten=" +
                  FormatMilliseconds(elapsed_ms(flatten_t1 - fill_t1)) +
                  "ms finalize=" +
                  FormatMilliseconds(elapsed_ms(finalize_t1 - flatten_t1)) +
                  "ms"
                  " faults=maj[" +
                  UIntToStr(fault_warm1.major - fault_t0.major) + "," +
                  UIntToStr(fault_structure1.major - fault_warm1.major) + "," +
                  UIntToStr(fault_fill1.major - fault_structure1.major) + "," +
                  UIntToStr(fault_flatten1.major - fault_fill1.major) + "," +
                  UIntToStr(fault_finalize1.major - fault_flatten1.major) +
                  "] min[" +
                  UIntToStr(fault_warm1.minor - fault_t0.minor) + "," +
                  UIntToStr(fault_structure1.minor - fault_warm1.minor) + "," +
                  UIntToStr(fault_fill1.minor - fault_structure1.minor) + "," +
                  UIntToStr(fault_flatten1.minor - fault_fill1.minor) + "," +
                  UIntToStr(fault_finalize1.minor - fault_flatten1.minor) +
                  "]");
    }
    out->meta() = root->meta();
    // Stage metadata comes from the ROOT layer only. pxr does NOT fall back
    // to sublayer-authored stage fields (verified against the 26.05 oracle:
    // a sublayer-only upAxis leaves the stage at the fallback "Y" and
    // usdcat --flatten omits it) — the old fill-from-sublayers pass here was
    // nonconformant.
    // Sublayer opinions are baked into the flattened output; keeping the
    // subLayers list would re-apply (now stale) layers when the exported
    // layer is read back. Relocates are likewise already APPLIED by the
    // stage-build walk — keeping them would re-relocate on re-read.
    out->meta().subLayers.clear();
    out->meta().subLayers_set = false;
    out->meta().subLayerOffsets.clear();
    out->meta().relocates.clear();
    for (const std::string &path : deferred_payload_prims) {
      if (PrimSpec *prim = out->prim_at_path_mutable(path)) {
        prim->meta().loaded = false;
      }
    }
#if defined(LIGHTUSD_DEFERRED_FILL)
    if (deferred) out->set_prim_filler(std::move(deferred));
#endif
    stage->SetRootLayer(std::move(*out));
    return true;
  }


auto Cache::Impl::FlattenInstances(Layer *out) -> void {
    if (instances_by_prototype.empty()) return;

    InstanceIndexLookup idx_by_path(out, instance_prim_index_);

    // One group's Holder edits: the prototype stays a plain (non-instanceable)
    // reference target, every other member references it. Each prim is in at
    // most one group, so groups are independent. `find` resolves a path to
    // its prim index; false when the group needs the serial lookup instead.
    auto flatten_group = [&](const std::string &proto_path,
                             const std::vector<PathStr> &members,
                             auto &&find) -> bool {
      // A lone instanceable prim with no peers still composed its own subtree as
      // the prototype; leaving it untouched is already a valid flatten.
      bool has_instance = false;
      for (const std::string &m : members)
        if (m != proto_path) { has_instance = true; break; }
      // Batched build: the peers may all be in other batches.
      if (!has_instance && batch_scope_ && batch_scope_->holders_with_peers &&
          batch_scope_->holders_with_peers->count(proto_path))
        has_instance = true;
      if (!has_instance) return true;

      // A batched build's prototype may live in an earlier batch: its members
      // here are still rewritten.
      uint32_t proto_idx = UINT32_MAX;
      if (!(batch_scope_ && batch_scope_->seeded_proto_paths.count(proto_path)) &&
          !find(proto_path, &proto_idx))
        return false;
      if (proto_idx == UINT32_MAX && !batch_scope_) return true;
      std::vector<uint32_t> member_idx;
      member_idx.reserve(members.size());
      for (const std::string &m : members) {
        if (m == proto_path) continue;
        uint32_t m_idx = UINT32_MAX;
        if (!find(m, &m_idx)) return false;
        member_idx.push_back(m_idx);
      }
      // Holder: keep the composed subtree, drop the instanceable flag so it is a
      // plain reference target (an instanceable holder would hide its content).
      if (PrimSpec *proto = proto_idx == UINT32_MAX ? nullptr : out->prim(proto_idx)) {
        proto->meta().instanceable = false;
        proto->meta().instance_prototype().clear();
      }

      const std::string ref = "<" + proto_path + ">";
      for (const uint32_t m_idx : member_idx) {
        if (m_idx == UINT32_MAX) continue;
        PrimSpec *mp = out->prim(m_idx);
        if (!mp) continue;
        mp->meta().instanceable = true;
        mp->meta().instance_prototype().clear();
        // Avoid duplicate refs if FlattenInstances somehow runs twice.
        auto &refs = mp->meta().references;
        if (std::find(refs.begin(), refs.end(), ref) == refs.end())
          refs.push_back(ref);
      }
      return true;
    };
    auto serial_find = [&](const std::string &path, uint32_t *idx) {
      *idx = idx_by_path.find(path);
      return true;
    };
#if defined(LIGHTUSD_ENABLE_THREAD)
    // Large stages (full-LOD: 1.06 M members in ~7 K groups) edit groups in
    // parallel. Workers only read the recorded index; a group with a path it
    // lacks is left whole to the serial pass (whose lookup may build the full
    // map), so every edit is applied once, by one thread.
    int nt = options.num_threads;
    if (nt < 0)
      nt = std::min<int>(static_cast<int>(std::thread::hardware_concurrency()),
                         kMaxExecutionThreads);
    nt = std::max(1, std::min(nt, 16));
    if (nt > 1 && instance_prim_index_.size() >= 65536) {
      std::vector<std::pair<const std::string *, const std::vector<PathStr> *>> groups;
      groups.reserve(instances_by_prototype.size());
      for (const auto &grp : instances_by_prototype)
        groups.emplace_back(&grp.first, &grp.second);
      auto recorded_find = [&](const std::string &path, uint32_t *idx) {
        auto it = instance_prim_index_.find(path);
        if (it == instance_prim_index_.end()) return false;
        *idx = it->second.idx;
        return true;
      };
      std::vector<uint8_t> deferred(groups.size(), 0);
      std::atomic<size_t> next{0};
      std::vector<std::thread> pool;
      for (int t = 0; t < nt; ++t) {
        pool.emplace_back([&] {
          for (size_t g; (g = next.fetch_add(1)) < groups.size();) {
            if (!flatten_group(*groups[g].first, *groups[g].second, recorded_find))
              deferred[g] = 1;
          }
        });
      }
      for (std::thread &th : pool) th.join();
      for (size_t g = 0; g < groups.size(); ++g)
        if (deferred[g]) flatten_group(*groups[g].first, *groups[g].second, serial_find);
      return;
    }
#endif
    for (const auto &grp : instances_by_prototype)
      flatten_group(grp.first, grp.second, serial_find);
  }

auto Cache::Impl::FlattenInstancesExtracted(Layer *out, PrototypeNumbering numbering) -> void {
    if (instances_by_prototype.empty()) return;

    // path -> prim index (for member rewrites in Pass 2). Member indices stay
    // valid: Pass 1 only ADDS prims (FP roots + clones), never reindexes.
    InstanceIndexLookup idx_by_path(out, instance_prim_index_);

    // --- order groups, assign /Flattened_Prototype_N ------------------------
    // members[0] == prototype path == namespace-pre-order-first instance.
    std::vector<std::string> ordered;
    {
      std::vector<std::string> protos;
      protos.reserve(instances_by_prototype.size());
      for (const auto &g : instances_by_prototype) protos.push_back(g.first);
      std::sort(protos.begin(), protos.end());  // by prototype path (== pxr front)
      if (numbering == PrototypeNumbering::Deterministic) {
        ordered = std::move(protos);
      } else {
        // UsdcatCompatible: pxr labels prototypes `__Prototype_{rank+1}` in
        // REVERSE discovery order (the LAST instance key to first appear during
        // the stage walk becomes __Prototype_1) — pxr registers prototypes on a
        // stack, so the numbering is last-in-first-numbered. GetPrototypes()
        // then re-sorts by label STRING (differs from numeric at >9 groups:
        // _1,_10,_2...). Verified against usdcat: instances referencing A,B,C
        // discovered in that order number A=_3, B=_2, C=_1.
        std::vector<std::string> front;
        front.reserve(protos.size());
        {
          std::set<std::string> remaining(protos.begin(), protos.end());
          for (size_t r = instance_key_order.size(); r-- > 0;) {
            auto kit = prototype_by_key.find(instance_key_order[r]);
            if (kit == prototype_by_key.end()) continue;
            if (remaining.erase(kit->second)) front.push_back(kit->second);
          }
          for (const std::string &pp : protos) {  // defensive leftovers
            if (remaining.count(pp)) front.push_back(pp);
          }
        }
        std::vector<std::pair<std::string, std::string>> labelled;
        labelled.reserve(front.size());
        for (size_t i = 0; i < front.size(); ++i)
          labelled.emplace_back("__Prototype_" + UIntToStr(i + 1), front[i]);
        std::sort(labelled.begin(), labelled.end(),
                  [](const auto &a, const auto &b) { return a.first < b.first; });
        ordered.reserve(labelled.size());
        for (auto &lp : labelled) ordered.push_back(std::move(lp.second));
      }
    }

    std::unordered_map<std::string, std::string> fpath;  // proto -> "/Flattened_Prototype_j"
    {
      // "/Flattened_Prototype_N" is a root path: only a ROOT prim can clash.
      std::unordered_set<std::string> used;
      for (uint32_t ri : out->root_indices()) {
        if (const PrimSpec *p = out->prim(ri)) used.insert(p->path().str());
      }
      size_t n = 1;
      for (const std::string &proto : ordered) {
        std::string p;
        do { p = "/Flattened_Prototype_" + UIntToStr(n++); }
        while (!used.insert(p).second);  // skip user-named clashes
        fpath[proto] = p;
      }
    }

    // FP a descendant `d` should reference when cloned into a prototype subtree:
    // `d` itself if it is a (nested) prototype group key, else d's prototype.
    auto fp_ref_for = [&](const std::string &d_path,
                          const std::string &d_inst_proto) -> const std::string * {
      auto it = fpath.find(d_path);
      if (it != fpath.end()) return &it->second;            // nested prototype
      if (!d_inst_proto.empty()) {
        auto j = fpath.find(d_inst_proto);
        if (j != fpath.end()) return &j->second;            // nested instance
      }
      return nullptr;
    };

    // --- Pass 1: emit FP roots + clone each prototype's shared subtree -------
    // Reads ORIGINAL prims; all of Pass 1 runs before any Pass 2 orphaning.
    struct CloneWork {
      uint32_t src_idx;
      uint32_t dst_parent_idx;
      std::string dst_parent_path;
    };
    for (const std::string &proto : ordered) {
      const uint32_t proto_idx = idx_by_path.find(proto);
      if (proto_idx == UINT32_MAX) continue;
      const std::string &fp = fpath[proto];

      PrimSpec root(fp.substr(1));  // "Flattened_Prototype_j"
      root.set_path(Path(fp));
      root.set_specifier(PrimSpecifier::Over);  // typeless `over`, like usdcat
      uint32_t fp_idx = out->add_prim(std::move(root));
      out->add_root(fp_idx);

      // Push children reversed so the work STACK pops them first-child-first,
      // preserving source namespace order in the cloned subtree.
      std::vector<CloneWork> work;
      {
        const auto &cc = out->prim(proto_idx)->child_indices();
        for (auto it = cc.rbegin(); it != cc.rend(); ++it)
          work.push_back({*it, fp_idx, fp});
      }

      while (!work.empty()) {
        CloneWork cw = work.back();
        work.pop_back();
        // Capture everything from the source BEFORE add_prim (it may realloc).
        std::string name, new_path, src_path, inst_proto;
        std::vector<uint32_t> src_children;
        PrimSpec clone;
        {
          const PrimSpec *src = out->prim(cw.src_idx);
          if (!src) continue;
          name = src->name();
          src_path = src->path().str();
          inst_proto = src->meta().instance_prototype();
          src_children = src->child_indices();
          new_path = cw.dst_parent_path + "/" + name;
          clone = src->Clone();
        }
        const std::string *ref = fp_ref_for(src_path, inst_proto);
        const bool leaf = (ref != nullptr);

        clone.set_name(name);
        clone.set_path(Path(new_path));
        clone.clear_child_indices();  // Clone copied stale source child links
        // Retarget internal material:binding / connections that pointed inside
        // the prototype (under `proto`) to the moved /Flattened_Prototype_N root.
        clone.remap_target_prefix(proto, fp);
        if (leaf) {
          clone.meta().instanceable = true;
          clone.meta().instance_prototype().clear();
          clone.meta().references.clear();
          clone.meta().references.push_back("<" + *ref + ">");
          // pxr flatten spells the prototype arc `append references = </FP_N>`
          // (OpenUSD 7c0651a52 moved off the deprecated `add` list-op).
          ArcListOp &redit = clone.meta().ensure_arc_edits().references;
          redit = ArcListOp();
          redit.authored = true;
          redit.is_explicit = false;
          redit.appended.push_back("<" + *ref + ">");
        }
        uint32_t new_idx = out->add_prim(std::move(clone));  // invalidates ptrs
        out->set_parent(new_idx, cw.dst_parent_idx);
        if (!leaf)
          for (auto it = src_children.rbegin(); it != src_children.rend(); ++it)
            work.push_back({*it, new_idx, new_path});
      }
    }

    // --- Pass 2: rewrite every member at its original namespace position -----
    for (const std::string &proto : ordered) {
      const std::string ref = "<" + fpath[proto] + ">";
      auto mit = instances_by_prototype.find(proto);
      if (mit == instances_by_prototype.end()) continue;
      for (const std::string &m : mit->second) {
        const uint32_t m_idx = idx_by_path.find(m);
        if (m_idx == UINT32_MAX) continue;
        PrimSpec *mp = out->prim(m_idx);
        if (!mp) continue;
        mp->meta().instanceable = true;
        mp->meta().instance_prototype().clear();
        mp->clear_child_indices();  // orphan inline subtree (now under the FP root)
        auto &refs = mp->meta().references;
        if (std::find(refs.begin(), refs.end(), ref) == refs.end())
          refs.push_back(ref);
        // pxr flatten spells the prototype arc `append references = </FP_N>`
          // (OpenUSD 7c0651a52 moved off the deprecated `add` list-op).
        ArcListOp &redit = mp->meta().ensure_arc_edits().references;
        redit = ArcListOp();
        redit.authored = true;
        redit.is_explicit = false;
        redit.appended.push_back(ref);
      }
    }
  }

}}  // namespace lightusd::pcp
