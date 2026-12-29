// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#include "cache-internal.hh"

namespace lightusd {
namespace pcp {

// ---------------------------------------------------------------------------
// Cache (thin forwarding shell)
// ---------------------------------------------------------------------------

Cache::Cache() : impl_(new Impl()) {}
Cache::~Cache() = default;
Cache::Cache(Cache &&) noexcept = default;
Cache &Cache::operator=(Cache &&) noexcept = default;

expected<Cache, std::string> Cache::Open(
    AssetResolver &resolver, std::shared_ptr<Layer> root_layer,
    const std::string &root_identifier, const CompositionOptions &options) {
  return Open(resolver, std::move(root_layer), root_identifier, options, nullptr);
}

expected<Cache, std::string> Cache::Open(
    AssetResolver &resolver, std::shared_ptr<Layer> root_layer,
    const std::string &root_identifier, const CompositionOptions &options,
    std::string *open_warnings) {
  if (!root_layer) {
    return make_unexpected(std::string("pcp::Cache::Open: null root layer"));
  }
  Cache cache;
  cache.impl_->resolver = &resolver;
  cache.impl_->options = options;
  cache.impl_->registry.SetLayerLoader(options.layer_loader);
  if (cache.impl_->options.strict_aousd_conformance) {
    cache.impl_->options.usda_parse_options.strict_aousd_conformance = true;
  }
  // Back-compat: a lone `flatten_instances = true` (mode left Native) means the
  // self-contained Holder flatten.
  if (cache.impl_->options.flatten_instances &&
      cache.impl_->options.instance_flatten_mode == InstanceFlattenMode::Native) {
    cache.impl_->options.instance_flatten_mode = InstanceFlattenMode::Holder;
  }
  cache.impl_->root_layer = root_layer;
  cache.impl_->root_identifier = root_identifier;

  std::string warn, err;
  uint32_t root_stack =
      cache.impl_->InternLayerStack(root_layer, root_identifier, &warn, &err);
  if (open_warnings) *open_warnings += warn;
  if (root_stack == Impl::kInvalidStack) {
    return make_unexpected(err.empty()
                                       ? std::string("pcp::Cache::Open: failed "
                                                     "to build root layer stack")
                                       : err);
  }
  // A permissive open may keep the valid part of a layer stack after a load
  // error. Surface that diagnostic without turning it into a fatal failure.
  if (open_warnings) *open_warnings += err;
  return cache;
}

const PrimIndex *Cache::ComputePrimIndex(const Path &prim_path,
                                         std::string *warn, std::string *err) {
  return impl_->ComputePrimIndex(prim_path, warn, err);
}

bool Cache::PrewarmPrimIndices(const std::vector<Path> &paths, std::string *warn,
                               std::string *err) {
  return impl_->PrewarmPrimIndices(paths, warn, err);
}

bool Cache::BuildStage(Stage *stage, std::string *warn, std::string *err,
                       const PreviewCallback& preview_callback) {
  if (!stage) return false;
  bool ok = impl_->BuildStage(stage, warn, err, preview_callback);
  // A failed reference must not turn a strict load into a successful partial
  // stage. Diagnostics are recorded even when the caller omits `err`.
  const bool strict_missing = impl_->options.error_when_asset_not_found;
  const bool strict_load = impl_->options.error_when_layer_load_fails;
  if (ok && (strict_missing || strict_load)) {
    for (const auto &issue : GetCompositionIssues()) {
      if ((strict_missing && issue.code == ErrorCode::InvalidAssetPath) ||
          (strict_load && issue.code == ErrorCode::LayerLoadFailed)) {
        ok = false;
        break;
      }
    }
  }
  if (ok) impl_->reg_->RetainImportedAssets(stage->GetRootLayer());
  return ok;
}

std::vector<std::string> Cache::GetLayerDependencies() const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  std::vector<std::string> dependencies;
  for (const LayerStack& stack : impl_->layer_stacks) {
    for (const std::string& identifier : stack.layer_identifiers) {
      std::string physical = Impl::RealAnchorOf(identifier);
      std::string package, entry;
      if (AssetResolver::ParsePackagePath(physical, &package, &entry)) physical = package;
      if (!physical.empty()) dependencies.push_back(physical);
    }
  }
  if (!impl_->root_identifier.empty()) {
    dependencies.push_back(impl_->root_identifier);
  }
  std::sort(dependencies.begin(), dependencies.end());
  dependencies.erase(std::unique(dependencies.begin(), dependencies.end()),
                     dependencies.end());
  return dependencies;
}

Cache::MemoryStats Cache::GetMemoryStats() const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  MemoryStats stats;
  auto add_source = [&stats](size_t bytes) {
    stats.source_layer_bytes =
        safe::saturating_add(stats.source_layer_bytes, bytes);
  };
  auto add_transient = [&stats](size_t bytes) {
    stats.transient_cache_bytes =
        safe::saturating_add(stats.transient_cache_bytes, bytes);
  };
  std::unordered_set<const Layer *> layers;
  for (const LayerStack &stack : impl_->layer_stacks) {
    for (const std::shared_ptr<Layer> &layer : stack.layers) {
      if (layer && layers.insert(layer.get()).second) {
        add_source(layer->memory_usage());
      }
    }
    add_transient(stack.identifier.capacity());
    add_transient(safe::saturating_mul(stack.layers.capacity(),
                                      sizeof(stack.layers[0])));
    add_transient(safe::saturating_mul(
        stack.layer_identifiers.capacity(), sizeof(stack.layer_identifiers[0])));
    for (const std::string &id : stack.layer_identifiers) {
      add_transient(id.capacity());
    }
    add_transient(safe::saturating_mul(
        stack.layer_offsets.capacity(), sizeof(stack.layer_offsets[0])));
  }
  stats.layer_count = layers.size();
  stats.prim_index_count = impl_->index_cache.size();
  stats.composed_prim_count = impl_->composed_cache_.size();

  for (const std::string &path : impl_->path_table) {
    add_transient(safe::saturating_add(sizeof(path), path.capacity()));
  }
  for (const auto &entry : impl_->index_cache) {
    add_transient(safe::saturating_add(sizeof(entry),
                                      entry.first.capacity()));
    if (!entry.second) continue;
    const std::vector<CompNode> &nodes = entry.second->GetNodes();
    add_transient(safe::saturating_mul(nodes.capacity(), sizeof(CompNode)));
    for (const CompNode &node : nodes) {
      add_transient(safe::saturating_mul(
          node.children.capacity(), sizeof(node.children[0])));
    }
    add_transient(safe::saturating_mul(
        entry.second->GetStrengthOrder().capacity(), sizeof(uint16_t)));
  }
  // Stats must not restore owned copies of borrowed source keys. A const
  // Cache still owns a mutable Impl, so select the const traversal explicitly.
  const SrcCache &sources = impl_->sources_cache;
  add_transient(safe::saturating_mul(sources.slots_.capacity(),
                                    sizeof(SrcCache::Slot)));
  add_transient(sources.live_.capacity());
  for (const std::string &key : sources.keys_) {
    add_transient(safe::saturating_add(sizeof(key), key.capacity()));
  }
  sources.for_each([&](const std::string &, const std::vector<Src> &srcs) {
    add_transient(sizeof(srcs));
    add_transient(safe::saturating_mul(srcs.capacity(), sizeof(Src)));
    for (const Src &source : srcs) {
      add_transient(source.site.capacity());
    }
  });
  for (const StackSpecCache &specs : impl_->spec_cache_by_stack_) {
    add_transient(safe::saturating_mul(specs.slots_.capacity(),
                                      sizeof(StackSpecCache::Slot)));
    for (const std::string &key : specs.keys_) {
      add_transient(safe::saturating_add(sizeof(key), key.capacity()));
    }
    for (const std::vector<SpecRef> &refs : specs.vals_) {
      add_transient(sizeof(refs));
      add_transient(safe::saturating_mul(refs.capacity(), sizeof(SpecRef)));
    }
  }
  for (const PathHashFilter &filter : impl_->path_filter_by_stack_) {
    add_transient(safe::saturating_mul(filter.words.capacity(), sizeof(uint64_t)));
  }
  for (const auto &entry : impl_->composed_cache_) {
    add_transient(safe::saturating_add(sizeof(entry),
                                      entry.first.capacity()));
    if (entry.second) add_transient(entry.second->memory_usage());
  }
  for (const auto &entry : impl_->composed_children_) {
    add_transient(safe::saturating_add(sizeof(entry),
                                      entry.first.capacity()));
    add_transient(safe::saturating_mul(entry.second.capacity(),
                                      sizeof(entry.second[0])));
    for (const std::string &child : entry.second) {
      add_transient(child.capacity());
    }
  }
  return stats;
}

void Cache::TrimTransientCaches() {
  LIGHTUSD_PCP_WRITE_LOCK(impl_->api_mu_);
  impl_->index_cache.clear();
  impl_->sources_cache.clear();
  impl_->composed_cache_.clear();
  impl_->composed_children_.clear();
  impl_->site_to_indices.clear();
  impl_->index_to_sites.clear();
  impl_->spec_cache_by_stack_.clear();
  impl_->path_filter_by_stack_.clear();
  impl_->path_filter_bits_ = 0;
  impl_->arc_target_memo_.clear();
  impl_->prototype_by_key.clear();
  impl_->prototype_of.clear();
  impl_->instances_by_prototype.clear();
  impl_->path_table.clear();
  impl_->path_intern.clear();
  impl_->nm_pool_.clear();
  impl_->nm_pool_.push_back(NamespaceMapping{});
  std::vector<std::pair<uint32_t, const std::vector<Src>*>>().swap(impl_->fill_);
}

const PrimSpec *Cache::ComposePrim(const Path &prim_path, std::string *warn,
                                   std::string *err) {
#if defined(LIGHTUSD_ENABLE_THREAD) && defined(LIGHTUSD_FINE_LOCKS)
  {
    LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
    auto it = impl_->composed_cache_.find(prim_path.str());
    if (it != impl_->composed_cache_.end()) return it->second.get();
  }
#endif
  LIGHTUSD_PCP_WRITE_LOCK(impl_->api_mu_);
  return impl_->ComposePrim_locked(prim_path, warn, err);
}

std::vector<std::string> Cache::ComposedChildNames(const Path &prim_path,
                                                   std::string *warn,
                                                   std::string *err) {
  LIGHTUSD_PCP_WRITE_LOCK(impl_->api_mu_);
  impl_->ComposePrim_locked(prim_path, warn, err);  // ensure cached
  auto it = impl_->composed_children_.find(prim_path.str());
  return it != impl_->composed_children_.end() ? it->second
                                               : std::vector<std::string>();
}

bool Cache::IsInstance(const Path &p) const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  auto it = impl_->prototype_of.find(p.str());
  return it != impl_->prototype_of.end() && it->second.proto != p.str();
}
Path Cache::GetPrototype(const Path &p) const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  auto it = impl_->prototype_of.find(p.str());
  return it != impl_->prototype_of.end() ? Path(it->second.proto.str()) : Path();
}
std::vector<Path> Cache::GetPrototypePaths() const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  std::vector<Path> out;
  out.reserve(impl_->instances_by_prototype.size());
  for (const auto &kv : impl_->instances_by_prototype) out.push_back(Path(kv.first));
  return out;
}
std::vector<Path> Cache::GetInstancesForPrototype(const Path &proto) const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  std::vector<Path> out;
  auto it = impl_->instances_by_prototype.find(proto.str());
  if (it != impl_->instances_by_prototype.end()) {
    for (const std::string &s : it->second) out.push_back(Path(s));
  }
  return out;
}
size_t Cache::PrototypeCount() const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  return impl_->instances_by_prototype.size();
}
Path Cache::TranslatePathToPrototype(const Path &path) const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  if (path.empty()) return Path();
  // An instance root A maps A -> prototype_of[A] (which differs from A; the
  // prototype maps to itself). Rewrite the nearest enclosing instance prefix,
  // then repeat so a nested instance living inside the prototype is translated
  // too. Bounded by a hard iteration cap: a prototype cannot structurally
  // contain itself (instance keys forbid it), so this converges well within.
  std::string cur = path.str();
  bool translated = false;
  for (int iter = 0; iter < 128; ++iter) {
    // Nearest ancestor (or cur itself) that is an instance (prototype_of maps
    // it to a *different* prototype root).
    std::string a;
    for (Path p(cur); !p.empty(); p = p.parent()) {
      auto it = impl_->prototype_of.find(p.str());
      if (it != impl_->prototype_of.end() && it->second.proto != p.str()) {
        a = p.str();
        break;
      }
      if (p.is_root()) break;
    }
    if (a.empty()) break;  // no enclosing instance remains
    // `a` is a prefix of `cur` on a '/' boundary (or equal); splice its
    // prototype root in for the instance-space prefix.
    cur = impl_->prototype_of.at(a).proto.str() + cur.substr(a.size());
    translated = true;
  }
  return translated ? Path(cur) : Path();
}
Path Cache::TranslatePathFromPrototype(const Path &proto_path,
                                       const Path &instance_root) const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  auto it = impl_->prototype_of.find(instance_root.str());
  if (it == impl_->prototype_of.end() || it->second.proto == instance_root.str()) {
    return Path();  // instance_root is not an instance
  }
  const std::string &proto = it->second.proto.str();
  const std::string &pp = proto_path.str();
  if (pp == proto) return instance_root;  // the prototype root itself
  // proto must enclose proto_path on a '/' boundary.
  if (pp.size() > proto.size() && pp.compare(0, proto.size(), proto) == 0 &&
      pp[proto.size()] == '/') {
    return Path(instance_root.str() + pp.substr(proto.size()));
  }
  return Path();
}
std::string Cache::ComputeInstanceKey(const Path &p, std::string *warn,
                                      std::string *err) {
  return impl_->ComputeInstanceKey(p, warn, err);
}

bool Cache::LoadPayload(const Path &p, std::string *warn, std::string *err) {
  return impl_->LoadPayload(p, /*with_descendants=*/true, warn, err);
}
bool Cache::LoadPayload(const Path &p, LoadPolicy policy, std::string *warn,
                        std::string *err) {
  return impl_->LoadPayload(p, policy == LoadPolicy::WithDescendants, warn, err);
}
bool Cache::LoadPayloads(const std::vector<Path> &paths, LoadPolicy policy) {
  return impl_->LoadPayloads(paths,
                            policy == LoadPolicy::WithDescendants);
}
bool Cache::UnloadPayload(const Path &p) { return impl_->UnloadPayload(p); }
void Cache::SetLoadRules(const LoadRules &rules) { impl_->SetLoadRules(rules); }
LoadRules Cache::GetLoadRules() const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  return impl_->load_rules_;
}
void Cache::SetVariantSelections(
    const CompositionOptions::VariantSelectionMap &selections) {
  impl_->SetVariantSelections(selections);
}
CompositionOptions::VariantSelectionMap Cache::GetVariantSelections() const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  return impl_->options.variant_overrides_by_path;
}
bool Cache::HasDeferredPayload(const Path &p) const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  return impl_->deferred_payload_prims.count(p.str()) != 0;
}
std::vector<Path> Cache::GetDeferredPayloadPaths() const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  std::vector<Path> out;
  out.reserve(impl_->deferred_payload_prims.size());
  for (const std::string &s : impl_->deferred_payload_prims) out.push_back(Path(s));
  return out;
}

std::vector<Cache::CompositionIssue> Cache::GetCompositionIssues() const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  return impl_->issues_;  // copy out under the lock (see header)
}
size_t Cache::GetCompositionIssueCount() const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  return impl_->issues_.size();
}
bool Cache::GetCompositionIssue(size_t index, CompositionIssue* out) const {
  if (!out) return false;
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  if (index >= impl_->issues_.size()) return false;
  *out = impl_->issues_[index];
  return true;
}
void Cache::ClearCompositionIssues() {
  LIGHTUSD_PCP_WRITE_LOCK(impl_->api_mu_);
  impl_->issues_.clear();
}

void Cache::Invalidate(const Path &prim_path) { impl_->Invalidate(prim_path); }
void Cache::InvalidateLayer(const std::string &id) { impl_->InvalidateLayer(id); }
bool Cache::ReloadLayer(const std::string &id, std::string *warn,
                        std::string *err) {
  return impl_->ReloadLayer(id, warn, err);
}

bool Cache::HasComputedPrimIndex(const Path &prim_path) const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  return impl_->index_cache.count(prim_path.str()) != 0;
}
size_t Cache::ComputedPrimIndexCount() const {
  LIGHTUSD_PCP_READ_LOCK(impl_->api_mu_);
  return impl_->index_cache.size();
}
const LayerRegistry &Cache::layer_registry() const { return impl_->registry; }
void Cache::PreloadLayer(const std::string &identifier,
                         std::shared_ptr<Layer> layer) {
  impl_->registry.Preload(identifier, std::move(layer));
}

// --- one-call composition helpers ------------------------------------------

namespace {
#if defined(LIGHTUSD_ENABLE_THREAD)
// Destroys composition caches off the caller's thread (background_reclaim);
// joined by WaitForBackgroundReclaim or at static destruction.
class BackgroundReclaimer {
 public:
  static BackgroundReclaimer &Get() {
    static BackgroundReclaimer r;
    return r;
  }
  void Add(Cache &&cache) {
    std::unique_ptr<Cache> owned(new Cache(std::move(cache)));
    std::lock_guard<std::mutex> lk(mu_);
    threads_.emplace_back([c = std::move(owned)]() mutable { c.reset(); });
  }
  void Wait() {
    std::vector<std::thread> threads;
    {
      std::lock_guard<std::mutex> lk(mu_);
      threads.swap(threads_);
    }
    for (std::thread &th : threads) th.join();
  }
  ~BackgroundReclaimer() { Wait(); }

 private:
  std::mutex mu_;
  std::vector<std::thread> threads_;
};
#endif
}  // namespace

void WaitForBackgroundReclaim() {
#if defined(LIGHTUSD_ENABLE_THREAD)
  BackgroundReclaimer::Get().Wait();
#endif
}

bool ComposeStageFromLayer(std::shared_ptr<Layer> root_layer,
                           AssetResolver &resolver, Stage *out_stage,
                           const std::string &root_identifier,
                           const CompositionOptions &options, std::string *warn,
                           std::string *err, CompositionReport *report) {
  if (!root_layer || !out_stage) return false;

  // A layer without composition work is already a complete stage.
  // Building a Cache/PrimIndex for it would clone every PrimSpec and
  // copy every lazy Value handle before the caller writes the stage again.
  // Keep the source layer intact so crate-backed arrays remain eligible for
  // the writer's byte-range pass-through path.  This is also the behavior of
  // the public composed loader's no-composition fast path.
  if (!LayerNeedsComposition(*root_layer)) {
    if (report) {
      // Match the composed path's overwrite semantics when callers reuse a
      // report object across loads.
      report->layer_dependencies.clear();
      report->issues.clear();
      if (!root_identifier.empty()) {
        report->layer_dependencies.push_back(root_identifier);
      }
    }
    out_stage->SetRootLayer(std::move(*root_layer));
    return true;
  }

  const bool timing = options.enable_timing;
  using Clock = std::chrono::steady_clock;
  auto ms = [](Clock::duration d) {
    return std::chrono::duration<double, std::milli>(d).count();
  };
  const auto t0 = Clock::now();
  // The Cache is local to this call and discarded right after BuildStage, so
  // its cached composition sources can always be freed during the fill.
  CompositionOptions build_options = options;
  build_options.release_build_sources = true;
  auto opened = Cache::Open(resolver, std::move(root_layer), root_identifier,
                            build_options, warn);
  if (!opened) {
    if (err) *err += opened.error() + "\n";
    return false;
  }
  Cache cache = std::move(*opened);
  const auto t1 = Clock::now();
  bool ok = cache.BuildStage(out_stage, warn, err);
  if (report) {
    report->layer_dependencies = cache.GetLayerDependencies();
    report->issues = cache.GetCompositionIssues();
  }
  const auto t2 = Clock::now();
#if defined(LIGHTUSD_DEFERRED_FILL)
  // A deferred-fill stage composes through this cache later: hand it over.
  if (Layer *root_out = out_stage->GetRootLayer()) {
    if (PrimFiller *filler = root_out->prim_filler())
      filler->keepalive = std::make_shared<Cache>(std::move(cache));
  }
#endif
#if defined(LIGHTUSD_ENABLE_THREAD)
  if (options.background_reclaim) {
    BackgroundReclaimer::Get().Add(std::move(cache));
  } else
#endif
  {
    cache = Cache();  // synchronous reclamation belongs to load/compose latency
  }
  const auto t3 = Clock::now();
  if (timing) {
    LIGHTUSD_LOG_I("[core_compose] open=" + FormatMilliseconds(ms(t1 - t0)) +
                "ms build_stage=" + FormatMilliseconds(ms(t2 - t1)) +
                "ms reclaim=" + FormatMilliseconds(ms(t3 - t2)) + "ms");
  }
  return ok;
}

bool ComposeStageFromFile(const std::string &filename, AssetResolver &resolver,
                          Stage *out_stage, const CompositionOptions &options,
                          std::string *warn, std::string *err) {
  LayerLoadOptions lopts;
  lopts.max_memory = options.max_layer_memory;
  lopts.max_array_elements = options.max_array_elements;
  lopts.usdc_limits = options.usdc_limits;
  lopts.max_archive_entries = options.max_archive_entries;
  lopts.usdc_lazy_arrays = options.usdc_lazy_arrays;
  lopts.usdc_use_mmap = options.usdc_use_mmap;
  lopts.strict_aousd_conformance = options.strict_aousd_conformance;
  lopts.usda_parse_options = options.usda_parse_options;
  lopts.parse_num_threads = options.usda_parse_options.num_threads;
  if (options.strict_aousd_conformance) {
    lopts.usda_parse_options.strict_aousd_conformance = true;
  }
  ResolverScopedCache scope(&resolver);
  const auto resolved = resolver.Resolve(filename, "", !options.strict_aousd_conformance);
  if (!resolved.exists || resolved.resolved_path.empty()) {
    if (err) *err += "asset resolver could not resolve root: " + filename + "\n";
    return false;
  }
  LayerRegistry registry;
  std::shared_ptr<Layer> root = registry.GetOrLoad(resolver, filename, "", warn, err, lopts);
  if (!root) return false;
  return ComposeStageFromLayer(std::move(root), resolver, out_stage, resolved.resolved_path,
                               options, warn, err);
}

}  // namespace pcp
}  // namespace lightusd

namespace lightusd {  namespace pcp {

auto Cache::Impl::PrewarmPrimIndices(const std::vector<Path> &paths, std::string *warn,
                           std::string *err) -> bool {
#if defined(LIGHTUSD_ENABLE_THREAD)
    // Use unique_lock (not lock_guard) so we can release api_mu_ during the
    // parallel build and reacquire it for the merge.
    std::unique_lock<PcpMutex> wlk(api_mu_);
    int nt = options.num_threads;
    if (nt < 0) {
      nt = std::min<int>(static_cast<int>(std::thread::hardware_concurrency()),
                         kMaxExecutionThreads);
    }
    nt = std::min(nt, kMaxExecutionThreads);
    if (nt > 1) {
      // (a) Prefetch root-level reference/payload assets to warm the shared
      // registry (reduces redundant double-parses across workers).
      std::vector<std::pair<std::string, std::string>> assets;  // (asset, anchor)
      std::set<std::string> seen;
      // Anchor each layer's arcs to THAT layer's identifier (a sublayer's
      // relative reference resolves against the sublayer, not the stack root).
      const auto &ids = layer_stacks[0].layer_identifiers;
      for (size_t li = 0; li < layer_stacks[0].layers.size(); ++li) {
        const auto &lp = layer_stacks[0].layers[li];
        const std::string &anchor =
            li < ids.size() ? ids[li] : layer_stacks[0].identifier;
        for (const PrimSpec &ps : lp->prims()) {
          for (const std::string &r : ps.meta().references) {
            CompositionArc a = Compositor::ParseReference(r);
            if (!a.asset_path.empty() && seen.insert(a.asset_path).second)
              assets.emplace_back(a.asset_path, anchor);
          }
          for (const std::string &r : ps.meta().payloads) {
            CompositionArc a = Compositor::ParsePayload(r);
            if (!a.asset_path.empty() && seen.insert(a.asset_path).second)
              assets.emplace_back(a.asset_path, anchor);
          }
        }
      }
      if (!assets.empty()) {
        std::atomic<size_t> next_idx{0};
        int pf = std::min<int>(nt, static_cast<int>(assets.size()));
        std::vector<std::thread> ts;
        auto fn = [&]() {
          for (;;) {
            size_t i = next_idx.fetch_add(1);
            if (i >= assets.size()) break;
            std::string w, e;
            LayerLoadOptions load_opts;
            load_opts.max_memory = options.max_layer_memory;
            load_opts.max_array_elements = options.max_array_elements;
            load_opts.usdc_limits = options.usdc_limits;
            load_opts.max_archive_entries = options.max_archive_entries;
            load_opts.usdc_lazy_arrays = options.usdc_lazy_arrays;
            load_opts.usdc_use_mmap = options.usdc_use_mmap;
            load_opts.usda_parse_options = options.usda_parse_options;
            load_opts.parse_num_threads = options.usda_parse_options.num_threads;
            if (load_opts.parse_num_threads <= 0) {
              load_opts.parse_num_threads = 1;
              load_opts.usda_parse_options.num_threads = 1;
            }
            load_opts.strict_aousd_conformance =
                options.strict_aousd_conformance;
            reg_->GetOrLoad(*resolver, assets[i].first, assets[i].second, &w,
                            &e, load_opts);
          }
        };
        ts.reserve(static_cast<size_t>(pf));
        for (int t = 0; t < pf; ++t) ts.emplace_back(fn);
        for (auto &t : ts) t.join();
      }

      // (b) Parallel per-prim index build into private worker Impls, then a
      // deterministic input-order merge.
      if (paths.size() > 1) {
        const int W = std::min<int>(nt, static_cast<int>(paths.size()));
        auto chunk_start = [&](int t) -> size_t {
          return static_cast<size_t>(t) * paths.size() / static_cast<size_t>(W);
        };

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
          wp->defer_instances_ = true;
          std::string sw, se;
          wp->InternLayerStack(root_layer, root_identifier, &sw, &se);  // root @0
          workers.push_back(std::move(wp));
        }

        // Release api_mu_ during the parallel build so that concurrent API
        // calls (ComputePrimIndex, SourcesForPath, etc.) are not blocked.
        // Workers operate on private Impls and only borrow the thread-safe
        // shared registry; they never touch shared cache state.
        wlk.unlock();

        std::vector<std::thread> bts;
        bts.reserve(static_cast<size_t>(W));
        for (int t = 0; t < W; ++t) {
          Impl *wk = workers[static_cast<size_t>(t)].get();
          size_t s = chunk_start(t), e = chunk_start(t + 1);
          std::string *pw = &wwarn[static_cast<size_t>(t)];
          std::string *pe = &werr[static_cast<size_t>(t)];
          bts.emplace_back([wk, s, e, &paths, pw, pe]() {
            for (size_t i = s; i < e; ++i) {
              wk->ComputePrimIndex(paths[i], pw, pe);
            }
          });
        }
        for (auto &t : bts) t.join();

        // Reacquire api_mu_ for the serial merge into shared cache state.
        wlk.lock();

        // Merge in input order (chunks are contiguous and ascending).
        for (int t = 0; t < W; ++t) {
          size_t s = chunk_start(t), e = chunk_start(t + 1);
          for (size_t i = s; i < e; ++i) {
            MergeWorkerIndex(*workers[static_cast<size_t>(t)], paths[i].str());
          }
        }
        for (int t = 0; t < W; ++t) {
          if (warn) *warn += wwarn[static_cast<size_t>(t)];
          if (err) *err += werr[static_cast<size_t>(t)];
          Impl &wk = *workers[static_cast<size_t>(t)];
          for (const std::string &dp : wk.deferred_payload_prims) {
            deferred_payload_prims.insert(dp);
          }
          // Fold per-worker typed diagnostics into the main Impl (workers each
          // own a private issues_, so this join is race-free).
          for (auto &iss : wk.issues_) issues_.push_back(std::move(iss));
        }
        return true;
      }
    }
#else
    {
      LIGHTUSD_PCP_LOCK(api_mu_);
      for (const Path &p : paths) ComputePrimIndex_locked(p, warn, err);
    }
#endif
#if defined(LIGHTUSD_ENABLE_THREAD)
    // The thread-enabled serial fallback reaches here with `wlk` already
    // holding api_mu_. Do not take LIGHTUSD_PCP_LOCK again: the default mutex is
    // intentionally non-recursive.
    for (const Path &p : paths) ComputePrimIndex_locked(p, warn, err);
#endif
    return true;
  }

auto Cache::Impl::ComputeInstanceKey(const Path &path, std::string *warn,
                                 std::string *err) -> std::string {
    LIGHTUSD_PCP_LOCK(api_mu_);
    const std::vector<Src> &srcs = SourcesForPath(path, warn, err);
    return ComputeInstanceKeyImpl(srcs);
  }

}} // namespace lightusd::pcp
