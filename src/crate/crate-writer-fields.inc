// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - CrateWriter::Impl fieldset/spec construction.
// Included inside CrateWriter::Impl private section.

  bool EncodeRelocatesBlock(
      const std::vector<std::pair<std::string, std::string>>& entries,
      const std::string& anchor, uint64_t* block);

  // One prim spec + its property specs. Operates on `this` Impl's tables, so a
  // worker Impl can build a disjoint prim range in parallel. `variant_names` is
  // a read-only prescan shared across workers.
  void BuildOnePrim(
      const Layer& layer, size_t i,
      const std::unordered_map<std::string,
          std::map<std::string, std::vector<std::string>>>& variant_names,
      const std::unordered_map<std::string, std::vector<std::string>>&
          parent_children);

  static bool IsVariantHolderName(const std::string& nm) {
    return nm.size() >= 2 && nm.back() == '}' &&
           nm.find('{') != std::string::npos;
  }

  // True when child_indices reproduce the path-derived parent->children
  // relation exactly: every child link points at a prim whose path is
  // "<parent path>/<name>", and every non-root, non-holder prim with a
  // regular path is linked exactly once.
  bool ChildrenFullyLinked(const Layer& layer) const;

  void BuildFieldsAndSpecs(const Layer& layer) {
    // 1. PseudoRoot spec (index 0)
    EmitPseudoRootSpec(layer, nullptr);
    // 2. Prim specs
    BuildPrimSpecs(layer);
  }

  // The pseudo-root spec from the layer metadata. Its primChildren are the
  // layer's root prims, or `root_names` when given (a batched write whose
  // batch holds only some of them).
  void EmitPseudoRootSpec(const Layer& layer,
                          const std::vector<std::string>* root_names);

  // Every prim's specs, in layer order (prims flagged in skip_prims_ are left
  // out).
  void BuildPrimSpecs(const Layer& layer);

  // ============================================================
  // Parallel fields_specs: ordered commit + orchestration
  // ============================================================

  static constexpr size_t kMinPrimsForParallelFields = 8192;
  static constexpr size_t kFieldsChunkPrims = 1024;
  static constexpr size_t kChunksForWideFields = 256;  // ~262 K prims

  // A scheduling estimate, not a memory bound: count immutable array headers
  // without decoding or hashing any payload. Variable-sized elements use
  // their string-object footprint as a proxy for per-element encoding work.
  static size_t EstimatePrimArrayWork(const PrimSpec& prim, size_t limit);

  // Refine only within the original chunks: ordinary prim ranges retain the
  // 1024-prim cap, while a heavy prim gets its own independently encoded
  // range. First-use/commit order stays identical to the prim order.
  std::vector<size_t> MakeFieldsChunkBounds(const Layer& layer, bool refine);

  // Final id tables for one chunk's provisional id domains: fin_tok[i] maps
  // token provisional id (w_base_tok + i) to its final global index, likewise
  // strings/paths; fin_block[i] maps block provisional ref (op i) to the final
  // value_data_ index (staged) or absolute VALUE-section offset (streaming).
  struct ChunkFin {
    const std::vector<uint32_t>* tok;
    const std::vector<uint32_t>* str;
    const std::vector<uint32_t>* path;
    const std::vector<uint64_t>* block;
  };

  // Remap one ValueRep from provisional worker ids to final ones. Inlined
  // scalar payloads carry token/string-domain ids only for Token / AssetPath
  // (token domain) and String (string domain); every other inline scalar keeps
  // its raw bits. A non-inlined payload is either the reserved empty-array
  // marker (0, untouched) or a provisional block ref (op index + 1).
  ValueRep RemapValueRep(ValueRep rep, const ChunkFin& fin) const;

  // Fix one provisionally-embedded ValueRep (8 bytes) inside a block.
  // Returns true when the bytes changed (the content digest must be redone).
  bool FixEmbeddedRep64(void* p8, const ChunkFin& fin) {
    uint64_t raw;
    std::memcpy(&raw, p8, 8);
    const ValueRep fixed = RemapValueRep(ValueRep(raw), fin);
    if (fixed.raw() == raw) return false;
    const uint64_t out = fixed.raw();
    std::memcpy(p8, &out, 8);
    return true;
  }

  // Fix blob-internal provisional ids of a worker-logged block to FINAL
  // values. Runs before the serial dedup probe so identical-block matching
  // compares final bytes, exactly like the serial writer. The layout per tag
  // mirrors the encoder that produced the blob (see the kBlob* tags); the
  // fix-up is applied exactly once per rep, so it is not idempotent by
  // design (all payloads here are provisional op refs).
  // Fix-up passes: token/string/path ids (need only the chunk's interned
  // ids) and embedded ValueReps (need fin.block: earlier blocks' final
  // offsets). The walk reads only counts/lengths, which neither pass rewrites,
  // so running the passes separately (streaming stage B: kFixIds in parallel,
  // kFixReps in op order) gives the same bytes as one combined pass.
  enum : unsigned { kFixIds = 1, kFixReps = 2 };
  // True when the block may carry embedded ValueReps (fixed by kFixReps).
  static bool OpHasEmbeddedReps(const WorkerCtx::BlockLogOp& op);
  bool FixOpBlobIds(WorkerCtx::BlockLogOp& op, const ChunkFin& fin,
                    unsigned mode = kFixIds | kFixReps);

  // Replay ONE worker chunk into the shared tables, in stages that touch
  // disjoint writer state, so consecutive chunks pipeline across four commit
  // threads: A1(k) after A1(k-1); A2(k) after A2(k-1); B(k) after A1(k),
  // A2(k) and B(k-1); C(k) after B(k) and C(k-1). Each stage alone keeps the
  // serial writer's first-use order, so the output equals a one-thread replay.
  //   A1: intern events (token/string tables)
  //   A2: path events (path table)
  //   B:  block ops, fixed ids then exact intern/push semantics (VALUE side)
  //   C:  fields -> fieldsets -> specs, then the counter merges
  void CommitStageA1(WorkerCtx& w);

  // Group a finished chunk's path events by path shard (worker side).
  static void BucketPathEvents(WorkerCtx& w);

  // A fixed team of threads that runs one job over shard slices; Run() calls
  // job(t) for t = 0 .. size-1 (t = 0 on the caller) and returns when all are
  // done. Used by stage A2 twice per chunk.
  struct ShardTeam {
    size_t size = 1;
#if defined(LIGHTUSD_ENABLE_THREAD)
    // Runs come back to back (several per committed chunk, ~10 K chunks on a
    // large write), so both sides spin briefly before sleeping: a condvar
    // wake per run otherwise adds its latency to every commit stage.
    static constexpr int kSpin = 4096;
    std::mutex m;
    std::condition_variable go, done;
    std::atomic<uint64_t> gen{0};
    std::atomic<size_t> pending{0};
    std::atomic<int> sleepers{0};  // helpers blocked on `go` (counted under m)
    std::atomic<bool> quit{false};
    std::atomic<const std::function<void(size_t)>*> job{nullptr};
    std::vector<std::thread> threads;

    static void Relax() {
#if defined(__x86_64__) || defined(__i386__)
      __builtin_ia32_pause();
#endif
    }

    void Start(size_t n) {
      size = n < 1 ? 1 : n;
      for (size_t t = 1; t < size; ++t) {
        threads.emplace_back([this, t] {
          uint64_t seen = 0;
          for (;;) {
            bool ready = false;
            for (int i = 0; i < kSpin && !ready; ++i) {
              if (quit.load(std::memory_order_acquire)) return;
              ready = gen.load(std::memory_order_acquire) != seen;
              if (!ready) Relax();
            }
            if (!ready) {
              std::unique_lock<std::mutex> lk(m);
              sleepers.fetch_add(1, std::memory_order_relaxed);
              go.wait(lk, [&] {
                return quit.load(std::memory_order_acquire) ||
                       gen.load(std::memory_order_acquire) != seen;
              });
              sleepers.fetch_sub(1, std::memory_order_relaxed);
              if (quit.load(std::memory_order_acquire)) return;
            }
            seen = gen.load(std::memory_order_acquire);
            (*job.load(std::memory_order_acquire))(t);
            if (pending.fetch_sub(1, std::memory_order_acq_rel) == 1) {
              std::lock_guard<std::mutex> lk(m);
              done.notify_one();
            }
          }
        });
      }
    }
    void Run(const std::function<void(size_t)>& fn) {
      if (size == 1) {
        fn(0);
        return;
      }
      job.store(&fn, std::memory_order_release);
      pending.store(size - 1, std::memory_order_release);
      {
        // Under m: a helper about to sleep has counted itself and re-checks
        // `gen` while holding m, so this bump is never missed.
        std::lock_guard<std::mutex> lk(m);
        gen.fetch_add(1, std::memory_order_acq_rel);
      }
      if (sleepers.load(std::memory_order_acquire) > 0) go.notify_all();
      fn(0);
      for (int i = 0; i < kSpin; ++i) {
        if (pending.load(std::memory_order_acquire) == 0) return;
        Relax();
      }
      std::unique_lock<std::mutex> lk(m);
      done.wait(lk, [&] { return pending.load(std::memory_order_acquire) == 0; });
    }
    void Stop() {
      {
        std::lock_guard<std::mutex> lk(m);
        quit = true;
      }
      go.notify_all();
      for (std::thread& th : threads) th.join();
      threads.clear();
    }
#else
    void Run(const std::function<void(size_t)>& fn) { fn(0); }
#endif
  };

  void CommitStageA2(WorkerCtx& w, ShardTeam& team);

  void CommitStageB(WorkerCtx& w);

  // Content digest of a block as the streaming / staged dedup tables key it.
  void DigestBlock(const DataBlock& b, uint64_t* h, uint64_t* h2) const;

  // Entries one chunk added to the dedup / source-range tables, for the
  // in-chunk lookups of streaming stage B (P2). Generation-stamped, so a new
  // chunk starts empty without clearing; owned by the stage-B thread.
  struct ChunkDedupTables {
    struct DD { uint64_t h, h2, n, off; uint32_t gen; };
    struct RG { uint64_t id, o, len, out; uint32_t gen; };
    std::vector<DD> dd;
    std::vector<RG> rg;
    uint32_t gen = 0;
    void Begin(size_t max_inserts) {
      size_t cap = 64;
      while (cap < max_inserts * 2) cap *= 2;
      if (cap > dd.size()) {
        dd.assign(cap, DD{0, 0, 0, 0, 0});
        rg.assign(cap, RG{0, 0, 0, 0, 0});
        gen = 0;
      }
      ++gen;
    }
    const uint64_t* find_dd(uint64_t h, uint64_t h2, uint64_t n) const {
      const size_t mask = dd.size() - 1;
      for (size_t i = static_cast<size_t>(h) & mask; dd[i].gen == gen;
           i = (i + 1) & mask) {
        if (dd[i].h == h && dd[i].h2 == h2 && dd[i].n == n) return &dd[i].off;
      }
      return nullptr;
    }
    void add_dd(uint64_t h, uint64_t h2, uint64_t n, uint64_t off) {
      const size_t mask = dd.size() - 1;
      size_t i = static_cast<size_t>(h) & mask;
      while (dd[i].gen == gen) i = (i + 1) & mask;
      dd[i] = DD{h, h2, n, off, gen};
    }
    const uint64_t* find_rg(uint64_t id, uint64_t o, uint64_t len) const {
      if (len == 0) return nullptr;
      const size_t mask = rg.size() - 1;
      for (size_t i = StreamSourceRangeTable::Hash(id, o, len) & mask;
           rg[i].gen == gen; i = (i + 1) & mask) {
        if (rg[i].id == id && rg[i].o == o && rg[i].len == len) return &rg[i].out;
      }
      return nullptr;
    }
    void add_rg(uint64_t id, uint64_t o, uint64_t len, uint64_t out) {
      const size_t mask = rg.size() - 1;
      size_t i = StreamSourceRangeTable::Hash(id, o, len) & mask;
      while (rg[i].gen == gen) i = (i + 1) & mask;
      rg[i] = RG{id, o, len, out, gen};
    }
  } chunk_dedup_;

  // Streaming-mode stage B. Serial semantics per op (CommitStageB): fix ids
  // and embedded reps, redo the digest if bytes changed, then push (write) or
  // intern (source-range hit -> content hit -> write + index). Split:
  //   P1 (parallel slices): id fix-up of every block; for blocks without
  //      embedded reps also the digest redo and the probes of the global
  //      tables, which hold exactly the earlier chunks' entries.
  //   P2 (serial, op order): embedded-rep fix-up (needs earlier blocks'
  //      offsets), probes that must also see this chunk's earlier entries
  //      (chunk-local tables), output offsets planned exactly as
  //      StreamRawBlock would place them, dedup counters.
  //   P3 (parallel shards): insert the chunk's new entries.
  // The writes themselves happen in stage W (CommitStageW) in op order.
  void CommitStageBStream(WorkerCtx& w, ShardTeam& team);

  // Streaming-mode stage W: write the blocks stage B planned, in op order
  // (chunk order across chunks), at exactly the planned offsets.
  void CommitStageW(WorkerCtx& w) {
    for (size_t j = 0; j < w.wjob_op.size(); ++j) {
      const DataBlock& b = w.ops[w.wjob_op[j]].block;
      const uint64_t off = StreamRawBlock(b.bytes(), b.size(), &b);
      if (off != w.wjob_off[j]) stream_plan_mismatch_ = true;
      if (b.is_ref()) DropStreamedSourceRange(b);
    }
  }

  void CommitStageC(WorkerCtx& w);

  // Free the per-thread ctx pointers before the ctx storage goes away.
  static void ReleaseWorkerTLS() { WorkerTLS() = nullptr; }

  void BuildFieldsChunk(
      const Layer& layer, size_t lo, size_t hi,
      const std::unordered_map<std::string,
          std::map<std::string, std::vector<std::string>>>& variant_names,
      const std::unordered_map<std::string, std::vector<std::string>>&
          parent_children) {
    for (size_t i = lo; i < hi; ++i) {
      FillForWrite(layer, i);
      BuildOnePrim(layer, i, variant_names, parent_children);
      ReleaseAfterWrite(layer, i);
      if (WHaveError()) return;
    }
  }

  // Parallel fields_specs build: W workers encode contiguous prim chunks into
  // private WorkerCtx buffers; the main thread commits chunks strictly in
  // index order as they finish. Returns true when the build was completed (or
  // failed fatally after >= 1 committed chunk: result_.error is set); returns
  // false to let the caller fall back to the serial loop (no chunk had been
  // committed yet, so the global tables are untouched).
  bool BuildFieldsAndSpecsParallel(
      const Layer& layer,
      const std::unordered_map<std::string,
          std::map<std::string, std::vector<std::string>>>& variant_names,
      const std::unordered_map<std::string, std::vector<std::string>>&
          parent_children);

