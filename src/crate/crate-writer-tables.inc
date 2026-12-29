// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - CrateWriter::Impl token/string/path table helpers.
// Included inside CrateWriter::Impl private section.

  // ============================================================
  // Table building
  // ============================================================

  uint32_t InternToken(std::string_view s);

  uint32_t InternString(std::string_view s);

  // ---- Path table -------------------------------------------------------
  //
  // A path is kept as a canonical (stem, name) split of its text: `name` is
  // what follows the property '.' of the last element (PropDotPos), `stem`
  // the rest; the full path is stem + "." + name, or just stem for a prim
  // path. Property specs intern (prim path, property name) directly -- no
  // per-property string concatenation or allocation -- and the PATHS section
  // derives parents and element names from the split.

  // Position of the property '.' separator in a path, or npos. A '.' inside a
  // bracketed variant-selection element ("{set=sel.2}") is part of the
  // element name, NOT a property separator: when the last element starts
  // with '{', the property dot can only come after its '}'.
  static size_t PropDotPos(std::string_view p);
  // Start of the `[...]` element that ends `stem` (`/A.r[/B]`), or npos.
  static size_t TargetElemPos(std::string_view stem) {
    if (stem.empty() || stem.back() != ']') return std::string_view::npos;
    size_t depth = 0;
    for (size_t i = stem.size(); i-- > 0;) {
      if (stem[i] == ']') ++depth;
      else if (stem[i] == '[' && --depth == 0) return i;
    }
    return std::string_view::npos;
  }
  static PathRec SplitPath(std::string_view full) {
    const size_t dot = PropDotPos(full);
    if (dot == std::string_view::npos) return PathRec{full, std::string_view()};
    return PathRec{full.substr(0, dot), full.substr(dot + 1)};
  }
  static uint64_t HashPathText(std::string_view s, uint64_t h) {
    for (unsigned char c : s) h = (h ^ c) * 1099511628211ull;
    return h;
  }
  static uint64_t HashStem(std::string_view stem) {
    return HashPathText(stem, 14695981039346656037ull);
  }
  static uint64_t HashPathKey(uint64_t stem_hash, std::string_view name) {
    if (name.empty()) return stem_hash;
    // Continue the stem hash across a '.' separator: equal to hashing the
    // full text, so both interning routes agree for any canonical split.
    return HashPathText(name, (stem_hash ^ '.') * 1099511628211ull);
  }

  static constexpr size_t kNoPathSlot = static_cast<size_t>(-1);

  static size_t PathShardOf(uint64_t h) {
    return static_cast<size_t>(h >> 28) & (kPathShards - 1);
  }
  static uint64_t PathSlotTag(uint64_t h) { return h & 0xFFFFFFFF00000000ull; }
  // Slot capacity keeps each shard's load factor <= 3/4: a probe chain is
  // walked in the slot array alone (fingerprints), so a fuller table costs a
  // few more adjacent slots, not more misses, and the 64-bit slots then take
  // no more memory than 32-bit ones at load <= 1/2.
  static bool PathSlotsFull(size_t n, size_t cap) { return n * 4 > cap * 3; }

  // Touch the slot a coming probe will read. The path table is far larger
  // than any cache on a big scene, so each intern otherwise starts with a
  // stalled random load; the emit loops know the core path one step ahead.
  void PrefetchPathSlot(uint64_t h) const {
    if (WorkerTLS()) return;  // the global slot arrays may rehash concurrently
#if defined(__GNUC__) || defined(__clang__)
    const std::vector<uint64_t>& slots = path_shards_[PathShardOf(h)].slots;
    if (!slots.empty())
      __builtin_prefetch(&slots[static_cast<size_t>(h) & (slots.size() - 1)]);
#else
    (void)h;
#endif
  }

  // Probe for (stem, name). On a miss, *empty_slot (if given) receives the
  // empty slot ending the chain in the key's shard, for AddPathRec.
  uint32_t FindPathKey(std::string_view stem, std::string_view name,
                       uint64_t h, size_t* empty_slot = nullptr) const;
  static void PlaceInShard(std::vector<uint64_t>& slots, uint64_t h,
                           uint32_t idx) {
    const size_t mask = slots.size() - 1;
    size_t i = static_cast<size_t>(h) & mask;
    while (slots[i] != 0) i = (i + 1) & mask;
    slots[i] = PathSlotTag(h) | (uint64_t(idx) + 1);
  }
  // Grow one shard to hold at least `n` records (re-places only its own
  // entries, read back from the old slots; touches no other shard).
  void ReservePathShard(PathShard& sh, size_t n);
  void ReservePaths(size_t n);
  // Insert record `idx` (hash h) into its shard, growing it when full;
  // `slot` is a FindPathKey empty-slot hint in that shard (or kNoPathSlot).
  void InsertPathSlot(uint64_t h, uint32_t idx, size_t slot = kNoPathSlot) {
    PathShard& sh = path_shards_[PathShardOf(h)];
    if (PathSlotsFull(sh.count + 1, sh.slots.size())) {
      ReservePathShard(sh, std::max<size_t>(64, (sh.count + 1) * 2));
      slot = kNoPathSlot;  // rehash invalidates the failed lookup's slot
    }
    if (slot == kNoPathSlot) PlaceInShard(sh.slots, h, idx);
    else sh.slots[slot] = PathSlotTag(h) | (uint64_t(idx) + 1);
    ++sh.count;
  }
  // Append a new record (views must outlive the write).
  uint32_t AddPathRec(std::string_view stem, std::string_view name,
                      uint64_t h, size_t slot = kNoPathSlot) {
    const uint32_t idx = static_cast<uint32_t>(paths_.size());
    paths_.push_back(PathRec{stem, name});
    path_fingerprints_.push_back(static_cast<uint16_t>(h));
    InsertPathSlot(h, idx, slot);
    return idx;
  }

  // Append a new (or log-local) path record. Worker mode logs a PathEvent
  // (the commit replays probe+insert in event order = serial first-use
  // order) and mirrors it in the worker's private table. When `owned_full`
  // is non-empty the caller's text may be transient (scratch built for one
  // prim): duplicate it into the ctx's owned storage and use stable views for
  // both the private table and the commit event.
  uint32_t WorkerInternPathKey(WorkerCtx* w, std::string_view stem,
                               std::string_view name, uint64_t h,
                               std::string_view owned_full);

  // Intern a path whose text is transient: copied (once) when new.
  uint32_t InternPath(const std::string& path);
  // Intern a path whose text outlives the write (e.g. a Layer prim path).
  uint32_t InternPathStable(std::string_view path);
  // Intern "<prim_path>.<name>" for stable views, given HashStem(prim_path).
  // Only valid when that concatenation splits back into exactly
  // (prim_path, name) -- see PropPathSplitsCleanly().
  uint32_t InternPropPath(std::string_view prim_path, uint64_t prim_hash,
                          std::string_view name);
  // True when every "<prim_path>.<name>" (name without '/') canonically
  // splits back into (prim_path, name).
  static bool PropPathSplitsCleanly(std::string_view prim_path);
  uint32_t FindPath(std::string_view path) const {
    const PathRec key = SplitPath(path);
    return FindPathKey(key.stem(), key.name(),
                       HashPathKey(HashStem(key.stem()), key.name()));
  }

  // pxr's compressed path tree requires EVERY ancestor of every path to be
  // present as a node. Connection/relationship TARGET paths can reference
  // prims that have no spec in this layer (e.g. material shader outputs in a
  // not-yet-composed referenced file), so synthesize the missing ancestor
  // chain (tree-only nodes; no spec refers to them), appended in scan order.
  // Ancestors are prefixes of existing stems, so they are stored as views.
  // `a` is `b` or a namespace ancestor of it ("/A/B" vs "/A/B/C").
  static bool IsSlashPrefix(std::string_view a, std::string_view b) {
    if (a.size() > b.size()) return false;
    if (b.compare(0, a.size(), a) != 0) return false;
    return a.size() == b.size() || b[a.size()] == '/';
  }

  // With `dry_run`, only report whether any ancestor path is missing (the
  // read-only pre-pass; nothing is added).
  bool SynthesizeAncestorPaths(bool dry_run = false);

  // Register every path-element token before the TOKENS section is written
  // (WritePathsSection only looks them up). Components are interned in the
  // same order as splitting each full path text on '/' and '.' (skipping its
  // first character). Interning an already-present token is a no-op, so only
  // components that may be NEW need a lookup; two cheap proofs skip the rest
  // without changing which tokens are added or their order:
  //  - the stem components before the longest '/'-bounded prefix shared with
  //    the previous record's stem were interned when that stem was split;
  //  - property names are views into the PropNameTable, so a repeated
  //    (pointer, length) is a name already split once.
  // With `dry_run`, only report whether any path element token is missing.
  bool RegisterPathElementTokens(bool dry_run = false);

  // First-use-order prim/type/property-name interning, built in parallel.
  //
  // The token and string tables are ordered by first use in the prim walk.
  // Each slice records unique texts in local encounter order; slices cover
  // contiguous prim ranges, so replay in slice order preserves the global
  // order. Per-prim id arrays are filled after the table is immutable.
  //
  // Returns false for small layers or a non-threaded build; the caller then
  // runs the serial loop.
  bool BuildPrimTablesParallel(const Layer& layer, PropNameTable& name_table);

  static constexpr size_t kPrimTablesParallelMinPrims = 65536;

  void BuildTables(const Layer& layer);

  // The tokens every write interns first, then the layer metadata's.
  void InternFixedTokens(const Layer& layer);

  // One prim's names, type name, property names and metadata tokens/strings,
  // in BuildTables order. Returns the prim name's token.
  uint32_t InternPrimTables(const PrimSpec& prim, PropNameTable& name_table);
