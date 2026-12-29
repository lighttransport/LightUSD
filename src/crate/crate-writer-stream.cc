// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#include "core/native-io.hh"
#include "crate-writer-internal.hh"
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#endif
#define XXH_INLINE_ALL
#include "external/xxhash.h"  // XXH3_128bits (streaming-write dedup)
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace lightusd {

CrateWriteResult CrateWriter::Impl::Write(const Layer& layer, const CrateWriteSink* sink,
                         const CrateWritePatch* patch) {
  result_ = CrateWriteResult();
  required_version_minor_ = 0;
  CratePhaseTimer timer(options_.enable_timing, "core_crate_write", options_.host_services);
  auto lap = [&](const char* phase) { timer.lap(phase); };

  if (!CheckWriteOptions()) return result_;
  if (options_.max_memory_bytes) {
    // Layer::memory_usage includes retained values and source buffers. Add a
    // conservative per-spec allowance for the writer's table, hash-map, and
    // relocation entries before reserving or constructing those structures.
    size_t spec_count = 0;
    for (const auto& prim : layer.prims()) {
      const size_t properties = prim.properties().slots().size();
      if (spec_count == (std::numeric_limits<size_t>::max)() ||
          properties > (std::numeric_limits<size_t>::max)() - spec_count - 1) {
        result_.error = "Crate estimated working set exceeds configured memory limit";
        return result_;
      }
      spec_count += 1 + properties;
    }
    constexpr size_t kEstimatedBytesPerSpec = 512;
    const size_t layer_bytes = layer.memory_usage();
    if (spec_count > ((std::numeric_limits<size_t>::max)() - layer_bytes) /
                         kEstimatedBytesPerSpec ||
        layer_bytes + spec_count * kEstimatedBytesPerSpec >
            options_.max_memory_bytes) {
      result_.error = "Crate estimated working set exceeds configured memory limit";
      return result_;
    }
  }
  ResetWriteState();

  // Reserve table/map capacity up front: a big scene appends millions of
  // paths/specs/fields and dedup entries, and the repeated geometric reallocs +
  // unordered_map rehashes are a top serial cost (alloc churn, ~18% on reference scene).
  // Each prim yields ~1 prim spec + 1 spec per property; sizes are heuristic
  // (over-reserve is cheaper than rehashing), so this never changes output.
#if defined(LIGHTUSD_DEFERRED_FILL)
  deferred_filler_ = layer.prim_filler();
#endif
  auto reserve = [&]() {
    size_t nprop = 0;
#if defined(LIGHTUSD_DEFERRED_FILL)
    // A deferred-fill layer has no properties yet (sizing hint only).
    if (!deferred_filler_)
#endif
    for (const auto& p : layer.prims()) nprop += PropertySpecBound(p);
    ReserveTables(layer.prims().size(), nprop, !(sink && patch && *patch));
  };
  // The reserves (path / spec / field tables, ~5 GB on a 60 M-spec write,
  // zero-filled path shards) touch none of the token / string tables
  // BuildTables fills, so a large write overlaps the two.
  bool reserving = false;
#if defined(LIGHTUSD_ENABLE_THREAD)
  std::thread reserver;
  if (layer.prims().size() >= kPrimTablesParallelMinPrims && ResolveThreads() > 1) {
    reserver = std::thread(reserve);
    reserving = true;
  }
#endif
  if (!reserving) reserve();

  if (sink && patch && *patch) {
    if (!BeginValueStream(sink)) {
#if defined(LIGHTUSD_ENABLE_THREAD)
      if (reserver.joinable()) reserver.join();
#endif
      return result_;
    }
  }

  lap("setup");
  // Build tables from layer
  BuildTables(layer);
#if defined(LIGHTUSD_ENABLE_THREAD)
  if (reserver.joinable()) reserver.join();
#endif
  lap("tables");

  // Build fields, fieldsets, and specs from layer
  BuildFieldsAndSpecs(layer);
  lap("fields_specs");
  if (!result_.error.empty()) {
    result_.success = false;
    return result_;
  }
  return FinishWrite(sink, patch, timer);
}

void CrateWriter::Impl::StreamTablesBatch(const Layer& batch, const std::vector<uint8_t>& repeated) {
  if (!stream_meta_done_) {
    result_ = CrateWriteResult();
    required_version_minor_ = 0;
    if (!CheckWriteOptions()) return;
    ResetWriteState();
    stream_root_done_ = false;
    stream_nprim_ = stream_nprop_ = 0;
    InternFixedTokens(batch);
    stream_meta_done_ = true;
  }
  PropNameTable& name_table = GetPropNameTable();
  const auto& prims = batch.prims();
  for (size_t i = 0; i < prims.size(); ++i) {
    if (i < repeated.size() && repeated[i]) continue;
    (void)InternPrimTables(prims[i], name_table);
    ++stream_nprim_;
    stream_nprop_ += PropertySpecBound(prims[i]);
  }
}

bool CrateWriter::Impl::StreamWriteBatch(
      Layer& batch, const std::vector<uint8_t>& spine,
      const std::vector<uint8_t>& repeated,
      const std::unordered_map<std::string, std::vector<std::string>>& full_children) {
  if (!result_.error.empty()) return false;
  if (!stream_reserved_) {
    ReserveTables(stream_nprim_, stream_nprop_, false);
    stream_reserved_ = true;
  }
  const size_t n = batch.prims().size();
  // A full child list in the order Layer::apply_namespace_ordering gives
  // the linked children: the names `order` lists first, then the rest.
  auto ordered = [](std::vector<std::string> names,
                    const std::vector<std::string>& order) {
    if (order.empty() || names.empty()) return names;
    std::vector<std::string> out;
    std::vector<uint8_t> taken(names.size(), 0);
    out.reserve(names.size());
    for (const std::string& wanted : order) {
      for (size_t k = 0; k < names.size(); ++k) {
        if (!taken[k] && names[k] == wanted) {
          out.push_back(names[k]);
          taken[k] = 1;
          break;
        }
      }
    }
    for (size_t k = 0; k < names.size(); ++k)
      if (!taken[k]) out.push_back(std::move(names[k]));
    return out;
  };
  if (!stream_root_done_) {
    auto roots = full_children.find("/");
    std::vector<std::string> root_names;
    if (roots != full_children.end()) {
      root_names = ordered(roots->second, batch.meta().rootPrimOrder);
    } else {
      for (uint32_t ri : batch.root_indices())
        if (const PrimSpec* rp = batch.prim(ri)) root_names.push_back(rp->name());
    }
    EmitPseudoRootSpec(batch, &root_names);
    stream_root_done_ = true;
  }
  // Every name was interned in pass 1: these are lookups.
  const size_t tokens_before = tokens_.size();
  prim_name_tokens_.assign(n, 0);
  for (size_t i = 0; i < n; ++i)
    prim_name_tokens_[i] = InternToken(batch.prims()[i].name());
  stream_child_tokens_.clear();
  for (size_t i = 0; i < n; ++i) {
    if (i >= spine.size() || !spine[i] || repeated[i]) continue;
    auto it = full_children.find(batch.prims()[i].path().str());
    if (it == full_children.end()) continue;
    const PrimMetadata& meta = batch.prims()[i].meta();
    std::vector<uint32_t>& toks = stream_child_tokens_[static_cast<uint32_t>(i)];
    for (const std::string& cn : ordered(it->second, meta.primOrder())) {
      if (IsVariantHolderName(cn)) continue;
      toks.push_back(InternToken(cn));
    }
  }
  if (tokens_.size() != tokens_before) {
    result_.error = "batched write: a prim name is missing from the pass-1 tables";
    return false;
  }
  // A short stream can peak while this batch's originals and packed copies
  // coexist. Pack only when this batch's copy fits the Path-object storage
  // saved over the whole stream; otherwise retain the existing move path.
  size_t copy_budget = stream_nprim_ > SIZE_MAX / sizeof(Path)
      ? SIZE_MAX : stream_nprim_ * sizeof(Path);
  bool pack_paths = true;
  for (size_t i = 0; i < n; ++i) {
    if (repeated[i]) continue;
    const size_t bytes = batch.prims()[i].path().str().size();
    if (bytes > copy_budget) { pack_paths = false; break; }
    copy_budget -= bytes;
  }
  if (pack_paths) {
    stream_path_views_.assign(n, std::string_view());
    for (size_t i = 0; i < n; ++i)
      if (!repeated[i])
        stream_path_views_[i] = OwnStreamPath(batch.prims()[i].path().str());
  } else {
    // Short strings keep text inside the Path object: promote them to a
    // heap buffer that survives moving the written paths into the deque.
    for (size_t i = 0; i < n; ++i) {
      if (repeated[i]) continue;
      const std::string& p = batch.prims()[i].path().str();
      if (p.size() >= 16) continue;
      std::string heap;
      heap.reserve(16);
      heap = p;
      batch.prim(static_cast<uint32_t>(i))->set_path(Path(std::move(heap)));
    }
  }
  skip_prims_ = &repeated;
  BuildPrimSpecs(batch);
  skip_prims_ = nullptr;
  stream_child_tokens_.clear();
  stream_path_views_.clear();
  if (!pack_paths)
    for (size_t i = 0; i < n; ++i)
      if (!repeated[i])
        stream_paths_.push_back(batch.prim(static_cast<uint32_t>(i))->take_path());
  // Batch boundary: every column append of this batch is complete, so the
  // front chunks can move to the spill file without any element changing
  // meaning.
  MaybeSpillColumns();
  if (!result_.error.empty()) {
    result_.success = false;
    return false;
  }
  return true;
}

CrateWriteResult CrateWriter::Impl::StreamFinish(const CrateWriteSink* sink,
                                const CrateWritePatch* patch) {
  stream_meta_done_ = false;
  if (!result_.error.empty()) {
    result_.success = false;
    return result_;
  }
  CratePhaseTimer timer(options_.enable_timing, "core_crate_write", options_.host_services);
  return FinishWrite(sink, patch, timer);
}

bool CrateWriter::Impl::CheckWriteOptions() {
  if (!::lightusd::NativeIOEnabled() && options_.spill_columns_bytes) {
    result_.error = "writer spilling requires native filesystem I/O";
    return false;
  }
  const CrateVersion requested_version{options_.version_major,
                                       options_.version_minor,
                                       options_.version_patch};
  if (!requested_version.is_valid()) {
    result_.error = "Unsupported Crate output version " +
                    requested_version.to_string();
    return false;
  }
  if (options_.max_file_size_bytes &&
      options_.max_file_size_bytes < kCrateBootstrapSize) {
    result_.error = "Crate output exceeds configured file-size limit";
    return false;
  }
  return true;
}

void CrateWriter::Impl::ResetWriteState() {
  prepared_log_.reset();
  prepared_batches_ = 0;
  prepared_contexts_ = 0;
  prepared_continuation_ = false;
  preparing_plan_ = false;
  buffer_.clear();
  writer_.clearFailure();
  serial_sections_ = false;

  // Clear all accumulated table state from previous writes
  // Clear the lookup maps BEFORE the string storage their keys view: MSVC's
  // unordered_map::clear() may re-hash keys, which would read freed memory.
  token_to_index_.clear();
  string_to_index_.clear();
  tokens_.clear();
  type_name_token_cache_.clear();
  declared_type_token_cache_.clear();
  ResetFieldTokens();
  prim_name_tokens_.clear();
  prop_name_tokens_.clear();
  children_from_links_ = false;
  string_indices_.clear();
  string_to_index_.clear();
  paths_.clear();
  ClearStreamPaths();
  for (PathShard& sh : path_shards_) {
    sh.slots.clear();
    sh.count = 0;
  }
  path_owned_.clear();
  path_fingerprints_.clear();
  fields_.clear();
  fieldset_offsets_.clear();
  flat_fieldsets_.clear();
  specs_.clear();
  value_data_.clear();
  value_offsets_.clear();
  arrays_passed_through_ = 0;
  arrays_reencoded_ = 0;
  block_slots_.clear();
  block_slots_used_ = 0;
  stream_dedup_.clear();
  stream_source_ranges_.clear();
  stream_values_ = false;
  value_sink_ = nullptr;
  value_stream_error_ = false;
  blocks_deduped_ = 0;
  // Reserve block index 0 (empty placeholder). The writer emits empty arrays
  // as a ValueRep with payload==0 / non-inlined (pxrUSD's empty-array marker);
  // reserving index 0 ensures no real block is ever referenced by payload 0,
  // so the offset-patch pass can safely leave payload-0 reps untouched.
  value_data_.push_back({TypeId::Invalid, std::vector<uint8_t>()});
  // writer_ already references buffer_; just clear buffer

  // Reserve space for bootstrap header
  buffer_.resize(kCrateBootstrapSize, 0);
}

void CrateWriter::Impl::ReserveTables(size_t nprim, size_t nprop, bool staged) {
  const size_t nspec = nprim + nprop + 16;
  ReservePaths(nspec);
  // Structural columns spill mode, configured once, before any append (the
  // columns are empty here).
  const bool spill_columns = options_.spill_columns_bytes != 0;
  ConfigureSpillColumns();
  specs_.reserve(nspec);
  fieldset_offsets_.reserve(nspec);
  // Replace the old per-spec vector-header reservation with the smaller
  // offsets plus an estimated three fields and one sentinel per spec.
  size_t flat_capacity = 0;
  if (safe::mul(nspec, size_t(4), &flat_capacity)) {
    flat_fieldsets_.reserve(flat_capacity);
  }
  fields_.reserve(nspec * 3);
  // Large writes: back the big append-only tables with huge pages (fewer
  // first-touch faults, and a process exit tears ~6 GB down in a fraction
  // of the 4 KiB-page cost). In spill mode each chunk is small and fresh,
  // so the reserved-span advice would be near-useless; skip it.
  if (nspec >= (size_t(1) << 22)) {
    AdviseHugePages(paths_.data(), paths_.capacity() * sizeof(PathRec));
    AdviseHugePages(path_fingerprints_.data(),
                    path_fingerprints_.capacity() * sizeof(uint16_t));
    if (!spill_columns) {
      fields_.tokens.AdviseHugePagesOnChunks();
      fields_.reps.AdviseHugePagesOnChunks();
      flat_fieldsets_.AdviseHugePagesOnChunks();
      fieldset_offsets_.AdviseHugePagesOnChunks();
      specs_.AdviseHugePagesOnChunks();
    }
  }
  if (staged) {
    // Staged VALUE blocks (the streaming write keeps none).
    value_data_.reserve(nprop + nprim + 16);
    // Most values inline or dedup; the table grows (amortized) past this.
    GrowBlockSlots(
        std::min<size_t>((nprop + nprim + 16) * 2, size_t(1) << 20));
  }
}

bool CrateWriter::Impl::BeginValueStream(const CrateWriteSink* sink) {
  stream_values_ = true;
  value_sink_ = sink;
  value_start_offset_ = 64;
  value_stream_pos_ = 64;
  static const uint8_t kBootstrapPlaceholder[64] = {0};
  if (!(*sink)(kBootstrapPlaceholder, 64)) {
    result_.error = "sink aborted (bootstrap placeholder)";
    return false;
  }
  return true;
}

CrateWriteResult CrateWriter::Impl::FinishWrite(const CrateWriteSink* sink,
                               const CrateWritePatch* patch,
                               CratePhaseTimer& timer) {
  auto lap = [&](const char* phase) { timer.lap(phase); };
  // Counts for the result (a batched write frees the tables early).
  const size_t n_specs = specs_.size();
  const size_t n_fields = fields_.size();

  // Structural payloads, built below (concurrently in a threaded build when
  // the tables are large) and appended in crate order.
  std::vector<uint8_t> tokens_payload;
  std::vector<uint8_t> fields_payload;
  std::vector<uint8_t> fieldsets_payload;
  std::vector<uint8_t> specs_payload;
  std::vector<uint8_t> paths_payload;
  bool paths_ok = true;
  std::string fields_error;
  bool fields_ok = true;
  auto build_fields = [&]() {
    fields_ok = BuildFieldsSectionPayload(&fields_payload, &fields_error);
  };
  auto build_fieldsets = [&]() {
    BuildFieldsetsSectionPayload(&fieldsets_payload);
  };
  auto build_specs = [&]() { BuildSpecsSectionPayload(&specs_payload); };
  // consume_prims freed most of the composed stage during fields_specs;
  // return those pages while the path tree and sections build (the
  // allocator would otherwise hold them to the end, and a process exit
  // pays for every resident page).
  MemoryTrimmer trimmer(options_.host_services);
  if (consume_prims_ && specs_.size() >= (size_t(1) << 22)) trimmer.Request();
#if defined(LIGHTUSD_ENABLE_THREAD)
  bool early_started = false;
  // Joins on every return path (declared after the payloads it fills).
  struct Joiner {
    std::vector<std::thread> threads;
    void join() {
      for (std::thread& th : threads)
        if (th.joinable()) th.join();
    }
    ~Joiner() { join(); }
  } early;
  // A streamed write's FIELDS / FIELDSETS / SPECS columns are final now
  // (value reps carry their final offsets; ancestor paths only append), so
  // those payloads build while the path tree is completed.
  if (stream_values_ && !serial_sections_ && ResolveThreads() > 1 &&
      fields_.size() + fieldset_offsets_.size() + specs_.size() >= 4096) {
    early.threads.emplace_back(build_fields);
    early.threads.emplace_back(build_fieldsets);
    early.threads.emplace_back(build_specs);
    early_started = true;
  }
#endif

  // Complete the path tree (synthesized ancestors) and pre-register every
  // path element token so they're included in the TOKENS section:
  // the PATHS payload only looks them up (built alongside TOKENS).
#if defined(LIGHTUSD_ENABLE_THREAD)
  bool paths_ready = false;  // paths_payload built (speculatively, below)
  if (early_started) {
    // A composed stage normally has every ancestor path, so the PATHS
    // payload is built while the two read-only pre-passes confirm that. If
    // an ancestor is missing, the speculative payload is dropped and rebuilt
    // after the additions (same bytes). The PATHS build's parent lookups
    // answer SynthesizeAncestorPaths' dry run; the element-token check runs
    // alongside. Element tokens it finds missing (Island: one, a property
    // name seen only in connection targets) are registered before the
    // build's first token lookup, which waits for that: its tree work reads
    // no token.
    bool add_paths = false;
    std::mutex tok_mu;
    std::condition_variable tok_cv;
    int add_tokens = -1;  // unknown until the dry run ends
    bool tokens_registered = false;
    std::thread th_paths([&] {
      paths_ok = BuildPathsSectionPayload(&paths_payload, &add_paths, [&] {
        std::unique_lock<std::mutex> lk(tok_mu);
        tok_cv.wait(lk, [&] { return add_tokens >= 0; });
        // No ancestor is missing (the build stops otherwise), so this is
        // the RegisterPathElementTokens the serial order runs next.
        if (add_tokens) RegisterPathElementTokens();
        tokens_registered = true;
      });
    });
    const bool dry_tokens = RegisterPathElementTokens(/*dry_run=*/true);
    {
      std::lock_guard<std::mutex> lk(tok_mu);
      add_tokens = dry_tokens ? 1 : 0;
    }
    tok_cv.notify_all();
    th_paths.join();
    // (A build that encodes no path returns before that lookup.)
    if (add_paths || (add_tokens && !tokens_registered)) {
      std::vector<uint8_t>().swap(paths_payload);
      paths_ok = true;
      SynthesizeAncestorPaths();
      RegisterPathElementTokens();
    } else {
      paths_ready = true;
    }
  } else
#endif
  {
    SynthesizeAncestorPaths();
    RegisterPathElementTokens();
  }
  const size_t n_paths = paths_.size();

  lap("path_tokens");
  // Write all sections and record offsets
  std::vector<CrateSection> sections;

  // VALUE DATA section must come FIRST (before structural sections), NOT in TOC.
  // pxrUSD stores VALUE data between bootstrap and structural sections.
  // The bootstrap TOC offset points past the VALUE data to the TOC itself.
  // Bootstrap is 64 bytes, so reserve 64 bytes before VALUE section.
  // WriteBootstrap at the end patches these first 64 bytes.
  buffer_.resize(64, 0);
  value_start_offset_ = 64;

  // Compute the VALUE section layout and patch field offsets. Streamed
  // blocks already sit at their final offsets (baked into every ValueRep),
  // so the section size is just how many bytes were streamed.
  uint64_t value_section_size = 0;
  if (stream_values_) {
    if (value_stream_error_) {
      result_.error = "sink aborted (value section)";
      return result_;
    }
    value_section_size = value_stream_pos_ - value_start_offset_;
  } else {
    value_section_size = ComputeValueLayoutAndPatch();
  }
  lap("value_layout");
  if (value_section_size >
      static_cast<uint64_t>((std::numeric_limits<size_t>::max)())) {
    result_.error = "Crate output exceeds addressable size";
    return result_;
  }
  if (options_.max_file_size_bytes &&
      (value_section_size > options_.max_file_size_bytes ||
       kCrateBootstrapSize > options_.max_file_size_bytes -
                                 value_section_size)) {
    result_.error = "Crate output exceeds configured file-size limit";
    return result_;
  }
  if (options_.max_file_size_bytes) {
    writer_.setMaxSize(sink
        ? options_.max_file_size_bytes - value_section_size
        : options_.max_file_size_bytes);
  }

  // Streaming mode keeps the VALUE bytes OUT of buffer_ (they are streamed
  // straight from their source at the end), so the structural sections sit at
  // physical buffer offset 64 but their TRUE file offset is shifted past the
  // (absent) value section. struct_base is that shift; 0 in the in-memory path
  // where the value bytes are physically present in buffer_.
  const uint64_t struct_base = sink ? value_section_size : 0;

  if (!sink) {
    // Reserve the output buffer up-front. The VALUE section dominates the
    // output; without a reserve std::vector growth would double its capacity
    // repeatedly, transiently needing ~2x the output size — expensive and a
    // real risk near the wasm32 2 GB ceiling. Over-estimating only wastes
    // capacity; under-estimating just falls back to normal growth.
    {
      size_t est = 64;
      for (const auto& b : value_data_) est += b.size() + 8;  // +8 align slack
      est += est / 8 + (size_t(1) << 20);  // ~12% for structural sections + 1MB
      if (options_.max_file_size_bytes &&
          est > options_.max_file_size_bytes) {
        est = static_cast<size_t>(std::min<uint64_t>(
            options_.max_file_size_bytes,
            static_cast<uint64_t>((std::numeric_limits<size_t>::max)())));
      }
      if (est > buffer_.capacity()) buffer_.reserve(est);
    }
    EmitValueBytesToBuffer();
  }
  lap("value_emit");

  {
    auto build_tokens = [&]() { BuildTokensSectionPayload(&tokens_payload); };
    auto build_paths = [&]() {
      paths_ok = BuildPathsSectionPayload(&paths_payload);
    };
    bool prepared = false;
    if (serial_sections_) {
      // Batched (low-memory) write: one payload at a time, PATHS first, and
      // each source table freed as soon as its payload exists. Only the
      // compressed payloads wait for their place in file order.
      build_paths();
      std::vector<PathRec>().swap(paths_);
      std::vector<uint16_t>().swap(path_fingerprints_);
      for (PathShard& sh : path_shards_) {
        std::vector<uint64_t>().swap(sh.slots);
        sh.count = 0;
      }
      std::deque<std::string>().swap(path_owned_);
      ClearStreamPaths();
      // With the path table gone the rest fit side by side.
      auto fields_task = [&]() {
        build_fields();
        fields_.tokens.Release();
        fields_.reps.Release();
      };
      auto fieldsets_task = [&]() {
        build_fieldsets();
        flat_fieldsets_.Release();
      };
      auto specs_task = [&]() {
        build_specs();
        fieldset_offsets_.Release();
        specs_.Release();
      };
#if defined(LIGHTUSD_ENABLE_THREAD)
      if (ResolveThreads() > 1) {
        std::thread th_fields(fields_task);
        std::thread th_fieldsets(fieldsets_task);
        std::thread th_specs(specs_task);
        build_tokens();
        th_fields.join();
        th_fieldsets.join();
        th_specs.join();
      } else
#endif
      {
        fields_task();
        fieldsets_task();
        specs_task();
        build_tokens();
      }
      prepared = true;
    }
#if defined(LIGHTUSD_ENABLE_THREAD)
    if (!prepared && early_started) {
      if (paths_ready) {
        build_tokens();
      } else {
        std::thread th_paths(build_paths);
        build_tokens();
        th_paths.join();
      }
      early.join();
      prepared = true;
    }
    if (!prepared && ResolveThreads() > 1 &&
        tokens_.size() + fields_.size() + fieldset_offsets_.size() + specs_.size() >=
            4096) {
      std::thread th_fields(build_fields);
      std::thread th_fieldsets(build_fieldsets);
      std::thread th_specs(build_specs);
      std::thread th_paths(build_paths);
      build_tokens();
      th_fields.join();
      th_fieldsets.join();
      th_specs.join();
      th_paths.join();
      prepared = true;
    }
#endif
    if (!prepared) {
      build_tokens();
      build_fields();
      build_fieldsets();
      build_specs();
      build_paths();
    }
  }
  if (!paths_ok) {
    result_.error = "Crate PATHS: a path element token is missing";
    result_.success = false;
    return result_;
  }
  if (SpillIoFailed()) {
    result_.error = fields_error.empty()
                        ? "Crate writer spill file I/O failed"
                        : fields_error;
    result_.success = false;
    return result_;
  }
  if (!fields_ok) {
    result_.error = fields_error;
    result_.success = false;
    return result_;
  }
  lap("structural_payloads");

  // A streamed write with no file-size cap sends each structural section
  // to the sink as soon as it exists instead of collecting them in buffer_
  // (which keeps only the bootstrap and whatever is not flushed yet).
  const bool direct = sink && stream_values_ && !options_.max_file_size_bytes;
  uint64_t flushed = 0;  // structural bytes already in the sink
  auto flush = [&]() -> bool {
    if (!direct || buffer_.size() <= 64) return true;
    if (!(*sink)(buffer_.data() + 64, buffer_.size() - 64)) return false;
    flushed += buffer_.size() - 64;
    buffer_.resize(64);
    return true;
  };
  auto pos = [&]() -> int64_t {
    return static_cast<int64_t>(buffer_.size() + flushed + struct_base);
  };

  // Append one prepared section payload and record its TOC entry.
  auto append_section = [&](const char* name,
                            const std::vector<uint8_t>& payload) -> bool {
    CrateSection sec;
    std::memset(sec.name, 0, sizeof(sec.name));
    std::strncpy(sec.name, name, sizeof(sec.name) - 1);
    if (direct) {
      if (!flush() ||
          (!payload.empty() && !(*sink)(payload.data(), payload.size()))) {
        result_.error = "sink aborted (structural sections)";
        return false;
      }
      sec.start = pos();
      flushed += payload.size();
      sec.size = static_cast<int64_t>(payload.size());
      sections.push_back(sec);
      return true;
    }
    sec.start = static_cast<int64_t>(buffer_.size() + struct_base);
    if (!payload.empty()) writer_.write_bytes(payload.data(), payload.size());
    if (writer_.failed()) {
      result_.error = "Crate output exceeds configured file-size limit";
      return false;
    }
    sec.size = static_cast<int64_t>(buffer_.size() + struct_base) - sec.start;
    sections.push_back(sec);
    return true;
  };

  // TOKENS section
  if (!append_section("TOKENS", tokens_payload)) return result_;
  std::vector<uint8_t>().swap(tokens_payload);

  // STRINGS section
  {
    CrateSection sec;
    std::memset(sec.name, 0, sizeof(sec.name));
    std::strncpy(sec.name, "STRINGS", sizeof(sec.name) - 1);
    sec.start = pos();
    WriteStringsSection();
    lap("STRINGS");
    if (writer_.failed()) {
      result_.error = "Crate output exceeds configured file-size limit";
      return result_;
    }
    sec.size = pos() - sec.start;
    sections.push_back(sec);
    if (!flush()) {
      result_.error = "sink aborted (structural sections)";
      return result_;
    }
  }

  // FIELDS section (written before VALUE so we know the offsets)
  if (!append_section("FIELDS", fields_payload)) {
    result_.success = false;
    return result_;
  }
  std::vector<uint8_t>().swap(fields_payload);

  // FIELDSETS section
  if (!append_section("FIELDSETS", fieldsets_payload)) return result_;
  std::vector<uint8_t>().swap(fieldsets_payload);

  // PATHS section
  if (!append_section("PATHS", paths_payload)) return result_;
  std::vector<uint8_t>().swap(paths_payload);
  lap("PATHS");

  // SPECS section
  if (!append_section("SPECS", specs_payload)) return result_;

  // Write TOC at the end (VALUE section is NOT included in TOC)
  int64_t toc_offset = pos();
  WriteTOC(sections);
  if (writer_.failed()) {
    result_.error = "Crate output exceeds configured file-size limit";
    return result_;
  }

  // Write bootstrap header at the beginning
  const uint64_t complete_size = sink
      ? static_cast<uint64_t>(64) + value_section_size +
            flushed + static_cast<uint64_t>(buffer_.size() - 64)
      : static_cast<uint64_t>(buffer_.size());
  if (options_.max_file_size_bytes &&
      complete_size > options_.max_file_size_bytes) {
    result_.error = "Crate output exceeds configured file-size limit";
    return result_;
  }
  WriteBootstrap(toc_offset);

  // Streaming emit: bootstrap (64 B) -> VALUE bytes (streamed from source) ->
  // structural sections + TOC (the only part staged in buffer_). buffer_ holds
  // [bootstrap(64)][TOKENS..SPECS][TOC] with the VALUE section logically spliced
  // in after the bootstrap; stream the three parts in file order.
  if (sink && stream_values_) {
    // The placeholder bootstrap and the whole VALUE section are already in
    // the sink: append the structural sections + TOC, then backfill the real
    // bootstrap at offset 0.
    if (buffer_.size() > 64 &&
        !(*sink)(buffer_.data() + 64, buffer_.size() - 64)) {
      result_.error = "sink aborted (structural sections)";
      return result_;
    }
    if (!(*patch)(0, buffer_.data(), 64)) {
      result_.error = "sink aborted (bootstrap backfill)";
      return result_;
    }
  } else if (sink) {
    if (!(*sink)(buffer_.data(), 64)) {
      result_.error = "sink aborted (bootstrap)";
      return result_;
    }
    if (!StreamValueBytes(*sink)) {
      result_.error = "sink aborted (value section)";
      return result_;
    }
    if (buffer_.size() > 64 &&
        !(*sink)(buffer_.data() + 64, buffer_.size() - 64)) {
      result_.error = "sink aborted (structural sections)";
      return result_;
    }
  }

  lap("toc_stream");
  result_.success = true;
  result_.bytes_written =
      sink ? (64 + value_section_size + flushed + (buffer_.size() - 64))
           : buffer_.size();
  result_.token_count = tokens_.size();
  result_.string_count = string_indices_.size();
  result_.path_count = n_paths;
  result_.spec_count = n_specs;
  result_.field_count = n_fields;
  result_.arrays_passed_through = arrays_passed_through_;
  result_.arrays_reencoded = arrays_reencoded_;
  result_.blocks_deduped = blocks_deduped_;

  return result_;
}

bool CrateWriter::Impl::PlanPut(const void* bytes, size_t count) {
  if (!result_.error.empty()) return false;
  if (prepared_log_->size() > options_.max_prepared_bytes ||
      count > options_.max_prepared_bytes - prepared_log_->size() ||
      count > SIZE_MAX - prepared_log_->size()) {
    result_.error = "prepared writer log byte limit exceeded";
    return false;
  }
  const auto* p = static_cast<const uint8_t*>(bytes);
  while (count) {
    const size_t part = std::min(count, size_t(1) << 20);
    prepared_log_->append(p, part);
    prepared_log_->SpillSealed(UINT64_MAX, &result_.error);
    if (!result_.error.empty() || prepared_log_->io_failed()) return false;
    count -= part;
    p += part;
  }
  return true;
}

bool CrateWriter::Impl::SavePreparedContext(const WorkerCtx& w) {
  PlanPod(uint8_t(prepared_continuation_));
  PlanPod(w_base_tok); PlanPod(w_base_str); PlanPod(w_base_path);
  PlanPod(w.ntok); PlanPod(w.nstr); PlanPod(w.req_minor);
  PlanPod(uint64_t(w.passed)); PlanPod(uint64_t(w.reencoded));
  PlanPod(uint64_t(w.events.size()));
  for (const InternEvent& e : w.events) {
    PlanPod(e.kind); PlanPod(e.local); PlanPod(e.field); PlanString(e.text);
  }
  PlanPod(uint64_t(w.pevents.size()));
  for (const PathEvent& e : w.pevents) {
    PlanPod(e.local); PlanPod(e.hash);
    std::string full(e.stem);
    if (!e.name.empty()) { full.push_back('.'); full.append(e.name); }
    PlanString(full);
  }
  PlanPod(uint64_t(w.ops.size()));
  for (const auto& op : w.ops) {
    PlanPod(op.kind); PlanPod(op.tag); PlanPod(op.block.type);
    PlanPod(op.digest); PlanPod(op.digest2);
    PlanVector(op.block.embedded_value_rep_offsets);
    PlanPod(uint64_t(op.block.size()));
    const uint64_t* saved = op.kind == kOpIntern && op.block.size()
        ? stream_dedup_.find(op.digest, op.digest2, op.block.size()) : nullptr;
    PlanPod(uint8_t(saved ? 0 : 1));
    if (saved) {
      PlanPod(*saved);
      continue;
    }
    const uint64_t payload_offset = prepared_log_->size();
    for (size_t at = 0; at < op.block.size() && result_.error.empty();) {
      const size_t part = std::min(size_t(1) << 20, op.block.size() - at);
      PlanPut(op.block.bytes() + at, part);
      DropStreamedSourceRange(op.block, at, part);
      at += part;
    }
    if (op.kind == kOpIntern && op.block.size() && result_.error.empty())
      stream_dedup_.insert(op.digest, op.digest2, op.block.size(), payload_offset);
  }
  PlanVector(w.fields.tokens); PlanVector(w.fields.reps);
  PlanVector(w.fs_offsets); PlanVector(w.flat); PlanVector(w.specs);
  PlanPod(uint64_t(w.pending_instance_fields.size()));
  for (const auto& field : w.pending_instance_fields) {
    PlanPod(uint64_t(field.field)); PlanPod(uint8_t(field.authored));
    PlanString(field.path);
  }
  return result_.error.empty();
}

bool CrateWriter::Impl::FlushPreparedContext(WorkerCtx& w) {
  if (!w.error.empty()) { result_.error = w.error; return false; }
  if (w.fields.size() == 0 && w.ops.empty() && w.events.empty()) return true;
  if (!SavePreparedContext(w)) return false;
  ++prepared_contexts_;
  prepared_continuation_ = true;
  // Keep the token/string domains: batch-wide name arrays reference them.
  // Subsequent records contain only new events, with cumulative domain sizes.
  w.events.clear();
  w.ops.clear(); w.fields.clear(); w.fs_offsets.clear(); w.flat.clear(); w.specs.clear();
  w.pending_instance_fields.clear();
  w.ptab.slots.clear(); w.ptab.hashes.clear(); w.ptab.recs.clear();
  w.path_store.clear(); w.pevents.clear(); w.npath = 0;
  w.req_minor = 0; w.passed = 0; w.reencoded = 0;
  return true;
}

bool CrateWriter::Impl::LoadPreparedContext(PlanReader& r, WorkerCtx& w, bool* continuation) {
  uint8_t continues = 0; r.pod(&continues); *continuation = continues != 0;
  r.pod(&w_base_tok); r.pod(&w_base_str); r.pod(&w_base_path);
  r.pod(&w.ntok); r.pod(&w.nstr); r.pod(&w.req_minor);
  w.passed = static_cast<size_t>(r.count());
  w.reencoded = static_cast<size_t>(r.count());
  uint64_t count = r.count();
  for (uint64_t i = 0; i < count && r.good; ++i) {
    InternEvent e{};
    r.pod(&e.kind); r.pod(&e.local); r.pod(&e.field);
    auto& strings = e.kind == 0 ? w.tok_store : w.str_store;
    strings.push_back(r.string());
    e.text = strings.back(); w.events.push_back(e);
  }
  count = r.count();
  for (uint64_t i = 0; i < count && r.good; ++i) {
    PathEvent e{};
    r.pod(&e.local); r.pod(&e.hash);
    e.store = static_cast<uint32_t>(w.path_store.size());
    w.path_store.push_back(r.string());
    const PathRec path = SplitPath(w.path_store.back());
    e.stem = path.stem(); e.name = path.name(); w.pevents.push_back(e);
  }
  w.npath = static_cast<uint32_t>(w.pevents.size());
  count = r.count();
  for (uint64_t i = 0; i < count && r.good; ++i) {
    WorkerCtx::BlockLogOp op;
    r.pod(&op.kind); r.pod(&op.tag); r.pod(&op.block.type);
    r.pod(&op.digest); r.pod(&op.digest2);
    r.vector(&op.block.embedded_value_rep_offsets);
    const uint64_t size = r.count();
    uint8_t inline_payload = 0; r.pod(&inline_payload);
    size_t offset = r.at;
    const uint8_t* bytes = nullptr;
    if (inline_payload) bytes = r.span(size);
    else {
      const uint64_t prior = r.count();
      if (prior > offset || size > offset - prior) r.good = false;
      else { offset = static_cast<size_t>(prior); bytes = r.source->base() + offset; }
    }
    if (!bytes) break;
    if (op.tag || !op.block.embedded_value_rep_offsets.empty()) {
      op.block.data.assign(bytes, bytes + static_cast<size_t>(size));
    } else {
      op.block.src = r.source; op.block.src_offset = offset; op.block.src_len = size;
    }
    w.ops.push_back(std::move(op));
  }
  r.vector(&w.fields.tokens); r.vector(&w.fields.reps);
  r.vector(&w.fs_offsets); r.vector(&w.flat); r.vector(&w.specs);
  count = r.count();
  for (uint64_t i = 0; i < count && r.good; ++i) {
    WorkerCtx::PendingInstanceField field{};
    field.field = static_cast<size_t>(r.count());
    uint8_t authored = 0; r.pod(&authored); field.authored = authored != 0;
    field.path = r.string(); w.pending_instance_fields.push_back(std::move(field));
  }
  if (!r.good) result_.error = "truncated prepared writer log";
  return r.good;
}

void CrateWriter::Impl::FixPreparedInstances(WorkerCtx& w,
                             const std::unordered_set<std::string>& cleared) {
  if (w.pending_instance_fields.empty() || cleared.empty()) return;
  const size_t n = w.fields.size();
  std::vector<uint32_t> remap(n, 0);
  for (const auto& f : w.pending_instance_fields) {
    if (!cleared.count(f.path)) continue;
    if (f.authored)
      w.fields.reps[f.field] = ValueRep::Make(CrateTypeId::Bool, 0, false, true);
    else remap[f.field] = UINT32_MAX;
  }
  w.events.erase(std::remove_if(w.events.begin(), w.events.end(),
      [&](const InternEvent& e) {
        return e.kind == 2 && e.field < n && remap[static_cast<size_t>(e.field)] == UINT32_MAX;
      }), w.events.end());
  size_t next = 0;
  for (size_t i = 0; i < n; ++i) {
    if (remap[i] == UINT32_MAX) continue;
    remap[i] = static_cast<uint32_t>(next);
    w.fields.tokens[next] = w.fields.tokens[i]; w.fields.reps[next] = w.fields.reps[i];
    ++next;
  }
  w.fields.tokens.resize(next); w.fields.reps.resize(next);
  size_t out = 0;
  for (uint32_t& offset : w.fs_offsets) {
    size_t in = offset;
    offset = static_cast<uint32_t>(out);
    while (w.flat[in] != UINT32_MAX) {
      const uint32_t field = remap[w.flat[in++]];
      if (field != UINT32_MAX) w.flat[out++] = field;
    }
    w.flat[out++] = UINT32_MAX;
  }
  w.flat.resize(out);
}

bool CrateWriter::Impl::StreamPrepareBatch(Layer& batch, const std::vector<uint8_t>& spine,
      const std::vector<uint8_t>& repeated,
      const std::unordered_map<std::string, std::vector<std::string>>& children) {
#if !defined(LIGHTUSD_PLAN_HAVE_MMAP)
  result_.error = "prepared writing requires the native mapped spill backend";
  return false;
#endif
  if (options_.spill_directory.empty()) {
    result_.error = "prepared writing requires an explicit disk spill directory";
    return false;
  }
  StreamTablesBatch(batch, repeated);
  if (!result_.error.empty()) return false;
  if (!prepared_log_) {
    prepared_log_.reset(new SpillVec<uint8_t>());
    prepared_log_->set_spill_enabled(true);
    prepared_log_->set_spill_directory(options_.spill_directory);
  }
  WorkerCtx w;
  prepared_continuation_ = false;
  w_base_tok = static_cast<uint32_t>(tokens_.size());
  w_base_str = static_cast<uint32_t>(string_indices_.size());
  w_base_path = 0;
  // No VALUE bytes enter the final sink yet; the worker log records exactly
  // those writes and their provisional references in namespace order.
  stream_values_ = true; serial_sections_ = true; preparing_plan_ = true;
  struct Scope {
    Impl& self;
    Scope(Impl& s, WorkerCtx& w) : self(s) { WorkerTLS() = &w; }
    ~Scope() { WorkerTLS() = nullptr; self.preparing_plan_ = false; }
  } scope(*this, w);
  if (!StreamWriteBatch(batch, spine, repeated, children) || !w.error.empty()) {
    if (result_.error.empty()) result_.error = w.error;
    return false;
  }
  const bool ok = FlushPreparedContext(w);
  ClearStreamPaths();
  if (ok) {
    ++prepared_batches_;
    if (options_.enable_timing)
      LIGHTUSD_LOG_I("[core_crate_prepare] batch=" + std::to_string(prepared_batches_) +
          " contexts=" + std::to_string(prepared_contexts_) +
          " scratch_bytes=" + std::to_string(prepared_log_->size()));
  }
  return ok;
}

bool CrateWriter::Impl::ReplayPrepared(const std::vector<std::string>& cleared_prototypes) {
  if (!prepared_log_ || !result_.error.empty()) return false;
  auto source = std::make_shared<PreparedLogSource>();
  if (!prepared_log_->ResolveReadOnly(&source->view, &result_.error, true)) return false;
  // During preparation this table indexes identical scratch payloads. Replay
  // must rebuild it from FINAL bytes and final output offsets, in op order.
  stream_dedup_.clear();
  PlanReader reader{source};
  std::unordered_set<std::string> cleared(cleared_prototypes.begin(), cleared_prototypes.end());
  ShardTeam team;
  std::vector<uint32_t> prior_tokens, prior_strings;
  for (size_t context = 0; context < prepared_contexts_; ++context) {
    WorkerCtx w;
    bool continuation = false;
    if (!LoadPreparedContext(reader, w, &continuation)) return false;
    FixPreparedInstances(w, cleared);
    if (continuation) {
      w.fin_tok.swap(prior_tokens); w.fin_str.swap(prior_strings);
    }
    w.fin_tok.resize(w.ntok); w.fin_str.resize(w.nstr);
    for (const InternEvent& event : w.events) {
      if (event.kind == 2) {
        w.fin_tok[event.local - w_base_tok] = InternToken(event.text);
      } else if (event.kind == 3) {
        const auto known = token_to_index_.find(event.text);
        w.fin_tok[event.local - w_base_tok] = known == token_to_index_.end() ? 0 : known->second;
      } else if (event.kind == 0) {
        w.fin_tok[event.local - w_base_tok] = InternToken(event.text);
      } else w.fin_str[event.local - w_base_str] = InternString(event.text);
    }
    BucketPathEvents(w);
    CommitStageA2(w, team);
    CommitStageB(w);
    CommitStageC(w);
    w.fin_tok.swap(prior_tokens); w.fin_str.swap(prior_strings);
    MaybeSpillColumns();
    if (!result_.error.empty() || value_stream_error_) return false;
  }
  if (reader.at != source->size()) {
    result_.error = "unexpected prepared writer log tail";
    return false;
  }
  return true;
}

CrateWriter::Impl::Digest CrateWriter::Impl::StreamDigest(const uint8_t* p, size_t n,
                             const DataBlock* source) const {
  const bool discard = WindowMappedSources() && source && source->is_ref() &&
                       source->src->is_mmapped();
  if (n < kParallelDigestMinBytes) {
    if (!discard || n < kSourceWindowBytes) {
      const XXH128_hash_t digest = XXH3_128bits(p, n);
      if (discard) DropStreamedSourceRange(*source);
      return {digest.low64, digest.high64};
    }
    // Streaming XXH3 matches its one-shot digest; only source residency and
    // read granularity change, never the content-dedup key.
    XXH3_state_t state;
    (void)XXH3_128bits_reset(&state);
    for (size_t at = 0; at < n;) {
      const size_t count = std::min(kSourceWindowBytes, n - at);
      (void)XXH3_128bits_update(&state, p + at, count);
      DropStreamedSourceRange(*source, at, count);
      at += count;
    }
    const XXH128_hash_t digest = XXH3_128bits_digest(&state);
    DropStreamedSourceRange(*source);  // boundary pages and a short last window
    return {digest.low64, digest.high64};
  }
  const size_t pieces = (n + kDigestPieceBytes - 1) / kDigestPieceBytes;
  std::vector<XXH128_hash_t> d(pieces);
  auto run = [&](size_t lo, size_t hi) {
    for (size_t k = lo; k < hi; ++k) {
      const size_t off = k * kDigestPieceBytes;
      const size_t count = std::min(kDigestPieceBytes, n - off);
      d[k] = XXH3_128bits(p + off, count);
      if (discard) DropStreamedSourceRange(*source, off, count);
    }
  };
#if defined(LIGHTUSD_ENABLE_THREAD)
  const size_t T = std::min<size_t>(8, static_cast<size_t>(ResolveThreads()));
  if (T > 1) {
    std::vector<std::thread> pool;
    pool.reserve(T - 1);
    for (size_t t = 1; t < T; ++t)
      pool.emplace_back(run, pieces * t / T, pieces * (t + 1) / T);
    run(0, pieces / T);
    for (std::thread& th : pool) th.join();
  } else
#endif
    run(0, pieces);
  const XXH128_hash_t digest = XXH3_128bits_withSeed(
      d.data(), pieces * sizeof(XXH128_hash_t), static_cast<XXH64_hash_t>(n));
  if (discard) DropStreamedSourceRange(*source);
  return {digest.low64, digest.high64};
}

int CrateWriter::Impl::ResolveThreads() const {
#if defined(LIGHTUSD_ENABLE_THREAD)
  const int req = options_.num_threads;
  if (req == 1) return 1;
  if (req > 1) return req;
  int hw = static_cast<int>(std::thread::hardware_concurrency());
  if (hw < 1) hw = 1;
  return std::min(hw, 16);
#else
  return 1;
#endif
}

}  // namespace lightusd
