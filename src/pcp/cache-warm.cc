// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#include "cache-internal.hh"

namespace lightusd { namespace pcp {

#if defined(LIGHTUSD_ENABLE_THREAD)
auto Cache::Impl::ArcLayerLoadOptions() const -> LayerLoadOptions {
    // Must match the options ProcessArc / AppendLayerAndSublayers load with:
    // the registry keys on the resolved path only, so the first loader's
    // options decide how the shared Layer is parsed.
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
    return load_opts;
  }
#endif

#if defined(LIGHTUSD_ENABLE_THREAD)
auto Cache::Impl::CollectArcLayerTargets(const Layer &layer, const std::string &id,
                              bool payloads,
                              std::vector<ArcLayerPrefetch::Item> *out) const -> void {
    auto add = [&](const std::string &asset) {
      if (asset.empty() || asset.front() == '`') return;
      out->push_back({asset, id});
    };
    for (const std::string &sub : layer.meta().subLayers) add(sub);
    auto add_arcs = [&](const std::vector<std::string> &arcs, bool payload) {
      for (const std::string &s : arcs) {
        const CompositionArc a = payload ? Compositor::ParsePayload(s)
                                         : Compositor::ParseReference(s);
        add(a.asset_path);
      }
    };
    auto add_edit = [&](const ArcListOp &e, bool payload) {
      if (!e.authored) return;
      add_arcs(e.added, payload);
      add_arcs(e.prepended, payload);
      add_arcs(e.appended, payload);
    };
    for (const PrimSpec &ps : layer.prims()) {
      const PrimMetadata &m = ps.meta();
      add_arcs(m.references, false);
      if (payloads) add_arcs(m.payloads, true);
      if (const ArcListOps *e = m.arc_edits()) {
        add_edit(e->references, false);
        if (payloads) add_edit(e->payloads, true);
      }
    }
  }
#endif

#if defined(LIGHTUSD_ENABLE_THREAD)
auto Cache::Impl::EnqueueArcLayerTargets(ArcLayerPrefetch *pf,
                              std::vector<ArcLayerPrefetch::Item> *items) -> void {
    // Resolve outside the lock (the resolver may touch the filesystem).
    std::vector<std::string> ids(items->size());
    for (size_t i = 0; i < items->size(); ++i) {
      ids[i] = resolver->ResolvePath((*items)[i].asset, (*items)[i].anchor,
                                     !options.strict_aousd_conformance);
    }
    std::lock_guard<std::mutex> lk(pf->mu);
    for (size_t i = 0; i < items->size(); ++i) {
      if (ids[i].empty() || !pf->seen.insert(ids[i]).second) continue;
      pf->queue.push_back(std::move((*items)[i]));
    }
  }
#endif

#if defined(LIGHTUSD_ENABLE_THREAD)
auto Cache::Impl::StartArcLayerPrefetch(ArcLayerPrefetch *pf, int nt) -> void {
    if (!reg_ || !resolver) return;
    // Payload targets are prefetched only under the plain load-everything
    // policy; a callback or load rule may decline them.
    const bool payloads = options.load_payloads && !options.payload_policy &&
                          !options.payload_policy_with_prim &&
                          load_rules_.empty();
    LayerLoadOptions load_opts = ArcLayerLoadOptions();
    std::vector<ArcLayerPrefetch::Item> seeds;
    const LayerStack &root_stack = layer_stacks[0];
    for (size_t i = 0; i < root_stack.layers.size(); ++i) {
      const std::string &id = i < root_stack.layer_identifiers.size()
                                  ? root_stack.layer_identifiers[i]
                                  : root_stack.identifier;
      pf->seen.insert(id);
      CollectArcLayerTargets(*root_stack.layers[i], id, payloads, &seeds);
    }
    EnqueueArcLayerTargets(pf, &seeds);
    if (pf->queue.empty()) return;
    size_t n = std::min<size_t>(static_cast<size_t>(nt), pf->queue.size());
    if (load_opts.parse_num_threads <= 0) {
      // Divide the loading budget between files and each file's parser.
      // All-serial readers strand cores behind a large layer; an automatic
      // arena per outer worker would multiply the budget instead.
      // A single seed can reveal many targets. Keep the full outer team
      // available for that fan-out rather than permanently sizing it to the
      // initial queue. Idle workers wait while another load is active.
      n = static_cast<size_t>(std::max(1, nt / 4));
      const int parse_threads = std::min(8, nt / static_cast<int>(n));
      load_opts.parse_num_threads = parse_threads;
      load_opts.usda_parse_options.num_threads = parse_threads;
      load_opts.min_parallel_parse_bytes = size_t{64} << 20;
    }
    if (options.enable_timing)
      LIGHTUSD_LOG_I("[next_prefetch] workers=" + UIntToStr(n) +
                    " parse_threads=" + IntToStr(load_opts.parse_num_threads));
    auto worker = [this, pf, payloads, load_opts]() {
      for (;;) {
        ArcLayerPrefetch::Item item;
        {
          std::unique_lock<std::mutex> lk(pf->mu);
          pf->cv.wait(lk, [pf]() {
            return pf->stop || !pf->queue.empty() || pf->active == 0;
          });
          if (pf->stop || pf->queue.empty()) {
            pf->cv.notify_all();  // queue drained with nothing in flight
            return;
          }
          item = std::move(pf->queue.front());
          pf->queue.pop_front();
          ++pf->active;
        }
        std::string w, e;
        std::shared_ptr<Layer> layer = reg_->GetOrLoad(
            *resolver, item.asset, item.anchor, &w, &e, load_opts);
        std::vector<ArcLayerPrefetch::Item> found;
        if (layer) {
          const std::string id = resolver->ResolvePath(
              item.asset, item.anchor, !options.strict_aousd_conformance);
          CollectArcLayerTargets(*layer, id, payloads, &found);
          EnqueueArcLayerTargets(pf, &found);
        }
        // Load errors are dropped: a failed load is not cached, so the
        // structure walk retries it and reports it at the authoring site.
        {
          std::lock_guard<std::mutex> lk(pf->mu);
          --pf->active;
          pf->warn += w;
        }
        pf->cv.notify_all();
      }
    };
    pf->threads.reserve(n);
    for (size_t t = 0; t < n; ++t) pf->threads.emplace_back(worker);
  }
#endif

#if defined(LIGHTUSD_ENABLE_THREAD)
auto Cache::Impl::StopArcLayerPrefetch(ArcLayerPrefetch *pf, std::string *warn) -> void {
    pf->Join();
    if (warn) *warn += pf->warn;
    pf->warn.clear();
  }
#endif

#if defined(LIGHTUSD_ENABLE_THREAD)
auto Cache::Impl::AdoptStack(const LayerStack &ws) -> uint32_t {
    const std::string &key =
        ws.cache_key.empty() ? ws.identifier : ws.cache_key;
    auto it = stack_by_id.find(key);
    if (it != stack_by_id.end()) return it->second;
    uint32_t idx = static_cast<uint32_t>(layer_stacks.size());
    layer_stacks.push_back(ws);
    stack_by_id.emplace(key, idx);
    return idx;
  }
#endif

#if defined(LIGHTUSD_ENABLE_THREAD)
auto Cache::Impl::PreseedPrototypeChildren(const Path &proto, const std::vector<Src> &srcs,
                                std::vector<std::string> *children,
                                std::string *warn, std::string *err) -> bool {
    std::vector<Src> shared_srcs;
    for (const Src &s : srcs) {
      if (!s.variant && Mapping(s.map_idx).MapsFrom(s.site)) {
        shared_srcs.push_back(s);
      }
    }
    if (shared_srcs.empty()) return false;
    *children = ComposeChildNames(shared_srcs);
    for (const std::string &cn : *children) {
      const Path child = proto.append_child(cn);
      const std::string ck = SourcesKey(0, child.str());
      if (!HasCachedSources(ck)) {
        std::vector<Src> base =
            DeriveChildSources(shared_srcs, cn, child.str(), warn, err);
        GetOrCreateCachedSources(ck) = ExpandList(base, child.str(), warn, err);
      }
    }
    return true;
  }
#endif

#if defined(LIGHTUSD_ENABLE_THREAD)
auto Cache::Impl::ExpandWarmNode(const WarmTask &it, WarmShared *shared,
                      std::vector<std::string> *children,
                      std::shared_ptr<const std::vector<Path>> *child_protos,
                      std::string *warn, std::string *err) -> bool {
    children->clear();
    *child_protos = it.protos;
    if (it.depth > options.max_namespace_depth) return false;
    const std::vector<Src> &srcs = SourcesForPath(it.p, warn, err);
    // An inactive prim composes no subtree (and forms no instance).
    if (!ComposedActive(srcs)) return false;
    if (options.detect_instances && IsInstanceableSources(srcs)) {
      if (!shared->Claim(ComputeInstanceKeyImpl(srcs), it.order)) {
        // A later instance: the serial walk skips its subtree. Should the
        // walk still expand it as a prototype, an instanceable prim with
        // shared (arc-targeted) sources derives its children from those
        // alone (PreseedPrototypeChildren / the walk's seeding), and every
        // shared source is kept -- so nothing reads the whole list again.
        if (warm_drop_inert_ && HasSharedSource(srcs)) {
          if (std::vector<Src> *own = sources_cache.find(it.p.str()))
            DropInertSources(it.p.str(), *own, nullptr);
        }
        return false;
      }
      if (PreseedPrototypeChildren(it.p, srcs, children, warn, err)) {
        // The prototype's children are seeded from its shared sources; the
        // check covers those (filtered) child names.
        if (warm_drop_inert_) {
          if (std::vector<Src> *own = sources_cache.find(it.p.str()))
            DropInertSources(it.p.str(), *own, children);
        }
        auto protos = std::make_shared<std::vector<Path>>();
        if (it.protos) *protos = *it.protos;
        protos->push_back(it.p);
        *child_protos = std::move(protos);
        if (batch_scope_ && batch_scope_->Masks(it.p.str()))
          batch_scope_->Filter(it.p.str(), children);
        return true;
      }
    }
    *children = ComposeChildNames(srcs);
    if (batch_scope_ && batch_scope_->Masks(it.p.str()))
      batch_scope_->Filter(it.p.str(), children);
    if (warm_drop_inert_ && children->empty()) {
      // A leaf derives nothing: drop its inert sources right away. (A parent
      // waits for its last child, see WarmSubtree.) Only this worker's own
      // entry is compacted -- the seed cache is shared.
      if (std::vector<Src> *own = sources_cache.find(it.p.str()))
        DropInertSources(it.p.str(), *own, children);
    }
    return true;
  }
#endif

#if defined(LIGHTUSD_ENABLE_THREAD)
auto Cache::Impl::MakeChildWarmTask(
      const WarmTask &parent, const std::string &name, uint32_t index,
      const std::shared_ptr<const std::vector<Path>> &protos) -> WarmTask {
    WarmTask child;
    child.p = parent.p.append_child_unchecked(name);
    child.depth = parent.depth + 1;
    child.order.reserve(parent.order.size() + 1);
    child.order = parent.order;
    child.order.push_back(index);
    child.protos = protos;
    return child;
  }
#endif

#if defined(LIGHTUSD_ENABLE_THREAD)
auto Cache::Impl::WarmSubtree(WarmTask root, WarmShared *shared,
                   std::unordered_set<std::string> *seeded_protos,
                   std::string *warn, std::string *err) -> void {
    if (root.protos) {
      std::vector<std::string> ignored;
      for (const Path &proto : *root.protos) {
        if (!seeded_protos->insert(proto.str()).second) continue;
        const std::vector<Src> &srcs = SourcesForPath(proto, warn, err);
        PreseedPrototypeChildren(proto, srcs, &ignored, warn, err);
      }
    }
    std::deque<WarmTask> stack;  // back = next (pre-order); front = shallowest
    stack.push_back(std::move(root));
    std::vector<std::string> children;
    std::shared_ptr<const std::vector<Path>> child_protos;
    while (!stack.empty()) {
      if (stack.size() > 1 &&
          shared->idle.load(std::memory_order_relaxed) > 0) {
        // Hand over the shallowest half: a wide node (thousands of leaf
        // children) would otherwise trickle out one tiny task per step.
        shared->Donate(&stack, stack.size() / 2);
      }
      WarmTask it = std::move(stack.back());
      stack.pop_back();
      const bool expanded =
          ExpandWarmNode(it, shared, &children, &child_protos, warn, err);
      if (it.parent_children) {
        // The parent's last child: every sibling this worker kept has derived
        // its sources from the parent's list by now, so its inert sources can
        // go. DropInertSources leaves it whole unless every child's list is
        // cached here (a donated sibling is derived elsewhere).
        const Path parent = it.p.parent();
        if (std::vector<Src> *own = sources_cache.find(parent.str()))
          DropInertSources(parent.str(), *own, it.parent_children.get());
      }
      if (!expanded) continue;
      const bool seeded = child_protos && child_protos != it.protos;
      if (seeded) {
        seeded_protos->insert(it.p.str());  // seeded here, in this cache
      }
      for (size_t ci = children.size(); ci-- > 0;) {
        stack.push_back(MakeChildWarmTask(
            it, children[ci], static_cast<uint32_t>(ci), child_protos));
      }
      // A prototype's children were seeded from its filtered sources; leave
      // its own list as the walk will see it.
      if (warm_drop_inert_ && !seeded && !children.empty()) {
        stack[stack.size() - children.size()].parent_children =
            std::make_shared<const std::vector<std::string>>(children);
      }
    }
  }
#endif

#if defined(LIGHTUSD_ENABLE_THREAD)
auto Cache::Impl::AdoptWorkerIssues(std::vector<CompositionIssue> found) -> void {
    // Which worker resolves a prim, and whether two of them re-derive a shared
    // ancestor, depends on timing: sort and drop repeats so the result does not.
    const auto key = [](const CompositionIssue &i) {
      return std::tie(i.code, i.site, i.message);
    };
    const auto less = [&](const CompositionIssue &a, const CompositionIssue &b) {
      return key(a) < key(b);
    };
    std::vector<CompositionIssue> known(issues_);
    std::sort(known.begin(), known.end(), less);
    std::sort(found.begin(), found.end(), less);
    found.erase(std::unique(found.begin(), found.end(),
                            [&](const CompositionIssue &a,
                                const CompositionIssue &b) {
                              return key(a) == key(b);
                            }),
                found.end());
    for (CompositionIssue &issue : found) {
      if (!std::binary_search(known.begin(), known.end(), issue, less))
        issues_.push_back(std::move(issue));
    }
  }

auto Cache::Impl::AdoptWarmDeferredPayloads() -> void {
    // The warm pass may descend an instance before it sees the group's first
    // member. The stage has no prims below such an instance, so a payload
    // deferred there is not one of the stage's.
    const auto below_instance = [&](const std::string &path) {
      for (size_t slash = path.rfind('/');
           slash != std::string::npos && slash != 0;
           slash = path.rfind('/', slash - 1)) {
        const std::string_view ancestor(path.data(), slash);
        const auto it = prototype_of.find(ancestor);
        if (it != prototype_of.end() && it->second.proto != std::string(ancestor))
          return true;
      }
      return false;
    };
    for (const std::string &path : warm_deferred_payloads_) {
      if (!below_instance(path)) deferred_payload_prims.insert(path);
    }
    warm_deferred_payloads_.clear();
  }

auto Cache::Impl::ParallelWarmSources(const std::vector<std::string> &root_names, int nt,
                          std::string *warn, std::string *err) -> void {
    using PWClock = std::chrono::steady_clock;
    const bool prof = options.enable_timing;
    auto t_start = prof ? PWClock::now() : PWClock::time_point{};
    // Frontier size: a few roots per worker. Discovery is SERIAL (every level
    // resolves its prims on this thread), so digging deeper for a finer
    // frontier costs more than it saves now that busy workers donate subtrees
    // to idle ones (see WarmSubtree). Measured on reference scene (32 threads), the
    // next-refactor tuning nt*16 / depth 12 cut the worker phase ~1.4 s but
    // added ~2.6 s of serial discovery (it now also expands instance
    // prototypes), a net ~1 s loss.
    const size_t want = static_cast<size_t>(nt) * 4;
    const uint32_t kMaxFrontierDepth = 8;
    // Discovery applies the workers' instancing rules (ExpandWarmNode) with
    // the shared claim table, so a top-level instance prototype -- often the
    // bulk of a scene -- is split across workers instead of warmed whole by
    // one; its filtered child seeds land in the main cache, which every worker
    // reads as its seed. Items are kept in namespace order.
    WarmShared shared;
    if (batch_scope_) {
      // Earlier batches own these prototypes: no member here is the first.
      for (const std::string &key : batch_scope_->seeded_keys)
        shared.first_member.emplace(key, WarmOrder{});
    }
    std::vector<WarmTask> level;
    level.reserve(root_names.size());
    for (size_t i = 0; i < root_names.size(); ++i) {
      WarmTask task;
      task.p = Path("/" + root_names[i]);
      task.depth = 1;
      task.order.push_back(static_cast<uint32_t>(i));
      level.push_back(std::move(task));
    }
    {
      std::vector<std::string> children;
      std::shared_ptr<const std::vector<Path>> child_protos;
      for (uint32_t d = 1;
           d < kMaxFrontierDepth && level.size() < want;
           ++d) {
        std::vector<WarmTask> next;
        next.reserve(std::min(level.size() * 4, want));
        bool grew = false;
        for (WarmTask &entry : level) {
          if (!ExpandWarmNode(entry, &shared, &children, &child_protos, warn,
                              err)) {
            continue;  // nothing below composes; the serial walk resolves it
          }
          if (children.empty()) {
            next.push_back(std::move(entry));  // leaf: nothing to parallelize
            continue;
          }
          grew = true;
          for (size_t ci = 0; ci < children.size(); ++ci) {
            next.push_back(MakeChildWarmTask(entry, children[ci],
                                             static_cast<uint32_t>(ci),
                                             child_protos));
          }
        }
        level = std::move(next);
        if (!grew) break;
      }
    }
    if (level.size() < 2) return;  // not enough fan-out to parallelize
    // Source entries are borrowed through source_seed_cache rather than copied
    // into each worker. Keep worker fanout enabled for broad production scenes:
    // those are exactly the inputs where stopping at a 100k-entry threshold
    // serialized the remaining namespace and dominated cold composition.
    auto t_discover = prof ? PWClock::now() : PWClock::time_point{};

    // Snapshot the main resolution context built by the serial discovery above.
    const size_t seed_stack_count = layer_stacks.size();
    const size_t seed_pool_count = nm_pool_.size();

    // Subtree donation (see WarmSubtree) keeps workers beyond the frontier
    // size busy, so use every worker thread.
    const int W = nt;
    std::vector<std::unique_ptr<Impl>> workers;
    workers.reserve(static_cast<size_t>(W));
    std::vector<std::string> wwarn(static_cast<size_t>(W));
    std::vector<std::string> werr(static_cast<size_t>(W));
    for (int t = 0; t < W; ++t) {
      std::unique_ptr<Impl> wp(new Impl());
      wp->resolver = resolver;
      wp->options = options;
      if (wp->options.usda_parse_options.num_threads <= 0)
        wp->options.usda_parse_options.num_threads = 1;
      wp->load_rules_ = load_rules_;
      wp->reg_ = reg_;  // borrow the shared, parse-once registry
      wp->batch_scope_ = batch_scope_;  // same namespace mask
      wp->root_layer = root_layer;
      wp->root_identifier = root_identifier;
      // Seed the worker with the main's resolution context so its reference
      // resolution produces identical layer-stack identities (the crux of
      // byte-identity). Source entries are borrowed from the immutable main
      // cache; only newly resolved entries are retained in the worker delta.
      wp->layer_stacks = layer_stacks;
      wp->stack_by_id = stack_by_id;
      wp->source_seed_cache = &sources_cache;
      wp->deferred_payload_seed_ = &deferred_payload_prims;
      wp->nm_pool_.clear();
      wp->nm_seed_ = &nm_pool_;
      wp->nm_seed_count_ = seed_pool_count;
      wp->warm_drop_inert_ = warm_drop_inert_;
      workers.push_back(std::move(wp));
    }

    // Workers operate on private (seeded) Impls + the thread-safe registry only;
    // the main thread holds api_mu_ throughout. Dynamic work-stealing over the
    // frontier roots, plus subtree donation (see WarmSubtree) -- frontier
    // subtrees are very uneven, so static chunks leave workers idle behind one
    // heavy subtree.
    for (WarmTask &task : level) shared.queue.push_back(std::move(task));
    WarmShared *sh = &shared;
    std::vector<std::thread> ts;
    ts.reserve(static_cast<size_t>(W));
    for (int t = 0; t < W; ++t) {
      Impl *wk = workers[static_cast<size_t>(t)].get();
      std::string *pw = &wwarn[static_cast<size_t>(t)];
      std::string *pe = &werr[static_cast<size_t>(t)];
      ts.emplace_back([wk, sh, pw, pe]() {
        std::unordered_set<std::string> seeded_protos;
        WarmTask task;
        while (sh->Pop(&task)) {
          wk->WarmSubtree(std::move(task), sh, &seeded_protos, pw, pe);
          sh->Done();
        }
        // Drop the source vectors' push_back growth slack (~28% of their
        // bytes) here, on the worker's own thread, so the freed buffers are
        // reused by its own copies instead of lingering through the merge
        // and the structure walk. (shrink_to_fit is a no-op in this
        // -fno-exceptions build.) Worker Srcs carry no spec memo.
        wk->sources_cache.for_each([](const std::string &, std::vector<Src> &v) {
          if (v.capacity() > v.size()) {
            std::vector<Src>(std::make_move_iterator(v.begin()),
                             std::make_move_iterator(v.end()))
                .swap(v);
          }
        });
      });
    }
    for (auto &t : ts) t.join();
    auto t_workers = prof ? PWClock::now() : PWClock::time_point{};
    // The structure walk registers about one instance per claim made here
    // (both skip the subtrees of later instances): size its instancing maps
    // once instead of rehashing them through ~1 M serial commits.
    prototype_of.reserve(prototype_of.size() + shared.claims);
    instance_prim_index_.reserve(instance_prim_index_.size() + shared.claims);

    size_t worker_delta_entries = 0;
    uint64_t merge_ns = 0, destroy_ns = 0;
    // Size the main cache's index once for every worker's delta (an upper
    // bound: duplicates and stack-qualified keys are not adopted) instead of
    // growing it through several rehashes across the merges below.
    {
      size_t total = sources_cache.size();
      for (int t = 0; t < W; ++t)
        total += workers[static_cast<size_t>(t)]->sources_cache.size();
      sources_cache.reserve(total);
    }
    // All source/mapping references of a worker are adopted or remapped by the
    // time MergeSources returns, so its state can be released while the next
    // worker merges. That teardown is ~1.2 s of the merge wall on full45; a
    // single helper thread keeps at most two workers alive (the same overlap
    // as the previous inline reset) but takes the free off the critical path.
    std::mutex destroy_mu;
    std::condition_variable destroy_cv;
    std::unique_ptr<Impl> destroy_slot;
    bool destroy_quit = false;
    std::thread destroyer([&destroy_mu, &destroy_cv, &destroy_slot, &destroy_quit] {
      for (;;) {
        std::unique_ptr<Impl> victim;
        {
          std::unique_lock<std::mutex> lk(destroy_mu);
          destroy_cv.wait(lk, [&] { return destroy_quit || destroy_slot != nullptr; });
          victim = std::move(destroy_slot);
          if (!victim && destroy_quit) return;
        }
        victim.reset();
      }
    });
    auto hand_off = [&](std::unique_ptr<Impl> victim) {
      {
        std::lock_guard<std::mutex> lk(destroy_mu);
        destroy_slot = std::move(victim);
      }
      destroy_cv.notify_one();
    };
    std::vector<CompositionIssue> worker_issues;
    for (int t = 0; t < W; ++t) {
      worker_delta_entries += workers[static_cast<size_t>(t)]->sources_cache.size();
      const auto m0 = PWClock::now();
      MergeSources(*workers[static_cast<size_t>(t)], seed_stack_count,
                   seed_pool_count);
      const auto m1 = PWClock::now();
      if (prof) {
        merge_ns += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(m1 - m0).count());
      }
      if (warn) *warn += wwarn[static_cast<size_t>(t)];
      if (err) *err += werr[static_cast<size_t>(t)];
      Impl &wk = *workers[static_cast<size_t>(t)];
      std::move(wk.issues_.begin(), wk.issues_.end(),
                std::back_inserter(worker_issues));
      warm_deferred_payloads_.insert(wk.deferred_payload_prims.begin(),
                                     wk.deferred_payload_prims.end());
      hand_off(std::move(workers[static_cast<size_t>(t)]));
      if (prof) {
        destroy_ns += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                PWClock::now() - m1).count());
      }
    }
    {
      std::lock_guard<std::mutex> lk(destroy_mu);
      destroy_quit = true;
    }
    destroy_cv.notify_one();
    destroyer.join();
    AdoptWorkerIssues(std::move(worker_issues));
    if (prof) {
      auto ms = [](PWClock::time_point a, PWClock::time_point b) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(b - a)
                   .count() / 1e6;
      };
      auto t_merge = PWClock::now();
      LIGHTUSD_LOG_I("[core_warm] frontier=" + UIntToStr(level.size()) +
                  " W=" + IntToStr(W) +
                  " discover=" + FormatMilliseconds(ms(t_start, t_discover)) +
                  "ms workers=" + FormatMilliseconds(ms(t_discover, t_workers)) +
                  "ms merge=" + FormatMilliseconds(ms(t_workers, t_merge)) +
                  "ms merge_loop=" + FormatMilliseconds(merge_ns / 1e6) +
                  "ms destroy=" + FormatMilliseconds(destroy_ns / 1e6) +
                  "ms cache=" + UIntToStr(sources_cache.size()) +
                  " delta=" + UIntToStr(worker_delta_entries));
    }
  }
#endif

}}  // namespace lightusd::pcp
