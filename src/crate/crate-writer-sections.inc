// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - CrateWriter::Impl section emission and VALUE layout.
// Included inside CrateWriter::Impl private section.

  // ============================================================
  // Section writing
  // ============================================================

  // Portable relaxed fetch-add for the parallel child-list scatter. GCC/Clang
  // expose the __atomic builtins; MSVC only has the interlocked intrinsics.
  static uint32_t FetchAddRelaxed(uint32_t* value, uint32_t add) {
#if defined(_MSC_VER)
    return static_cast<uint32_t>(::_InterlockedExchangeAdd(
        reinterpret_cast<volatile long*>(value), static_cast<long>(add)));
#else
    return __atomic_fetch_add(value, add, __ATOMIC_RELAXED);
#endif
  }

  // Structural section payloads (TOKENS, FIELDS, FIELDSETS, SPECS) are built
  // into their own buffers -- independently, so the threaded writer prepares
  // them concurrently -- and appended to the output in fixed crate order, which
  // keeps TOC offsets and output bytes identical at any thread count.
  static void WriteCompressedBytes(StreamWriter& out, const uint8_t* data,
                                   size_t size);

  // Usd_IntegerCompression: delta encode + LZ4 (TfFastCompression format).
  static constexpr size_t kMinLowMemoryDeltaCount = size_t(1) << 17;
  void WriteCompressedDeltaU32(StreamWriter& out, const uint32_t* vals,
                                size_t count);

  static void WriteCompressedProjectedU32(
      StreamWriter& out, size_t count,
      const std::function<uint32_t(size_t)>& value_at) {
    std::vector<uint8_t> delta = EncodeDeltaU32Projected(count, value_at);
    WriteCompressedBytes(out, delta.data(), delta.size());
  }

  void WriteBootstrap(int64_t toc_offset);

  void BuildTokensSectionPayload(std::vector<uint8_t>* payload);

  void WriteStringsSection() {
    writer_.write_u64(string_indices_.size());
    for (uint32_t str_idx : string_indices_) {
      writer_.write_u32(str_idx);
    }
  }

  // Returns false (with *error set) when the payload cannot be sized.
  bool BuildFieldsSectionPayload(std::vector<uint8_t>* payload,
                                 std::string* error);

  void BuildFieldsetsSectionPayload(std::vector<uint8_t>* payload);

  // Pre-order rank of a path character: the structural separators sort below
  // every name character ('/' < '.' < everything else), which makes a
  // byte-wise comparison of full path texts a pre-order of the path tree.
  static const uint32_t* PathCharRank() {
    static const uint32_t* const table = []() -> const uint32_t* {
      static uint32_t t[256];
      for (int c = 0; c < 256; ++c) t[c] = 2u + static_cast<uint32_t>(c);
      t[static_cast<unsigned char>('/')] = 0;
      t[static_cast<unsigned char>('.')] = 1;
      return t;
    }();
    return table;
  }
  static bool RankLess(std::string_view a, std::string_view b) {
    const uint32_t* rank = PathCharRank();
    const size_t n = (std::min)(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
      const unsigned char ca = static_cast<unsigned char>(a[i]);
      const unsigned char cb = static_cast<unsigned char>(b[i]);
      if (ca != cb) return rank[ca] < rank[cb];
    }
    return a.size() < b.size();
  }
  // RankLess over the full texts of two path records (stem [+ '.' + name]).
  bool PathRecRankLess(uint32_t ia, uint32_t ib) const;

  // PATHS section payload. Reads only the finished path and token tables, so
  // it is built concurrently with the other structural payloads. Returns
  // false when a path element token is missing from TOKENS (already built).
  // `missing_parent` (optional): set when an absolute path's parent is not in
  // the table -- exactly when SynthesizeAncestorPaths would add a path (every
  // ancestor present means every record's parent lookup hits); the build then
  // stops, since its caller drops the payload. `before_tokens` (optional)
  // runs once the tree is ordered, before the first token lookup: the token
  // table may still change until then.
  bool BuildPathsSectionPayload(
      std::vector<uint8_t>* payload, bool* missing_parent = nullptr,
      const std::function<void()>& before_tokens = std::function<void()>());

  void BuildSpecsSectionPayload(std::vector<uint8_t>* payload);

  void _PatchTimeSamplesBlock(uint64_t data_idx);

  // Relocate the embedded value ValueReps inside a Dictionary block (built by
  // EncodeDictionary) from block-index payloads to absolute file offsets. Block
  // layout: [u64 count] then per entry [u32 keyStrIdx][i64 recOffset][u64 rep]
  // (20 bytes/entry); the rep sits 12 bytes into each entry.
  void _PatchDictBlock(uint64_t data_idx);

  void _PatchEmbeddedValueReps(DataBlock* block);

  // Compute the VALUE section layout (8-byte-aligned block offsets) and patch
  // every field/time-sample ValueRep with its absolute file offset. Returns the
  // total VALUE section size in bytes (== the offset just past the last block).
  // This is pure bookkeeping (no bytes emitted); the bytes are written later by
  // EmitValueBytesToBuffer() (in-memory) or StreamValueBytes() (streaming).
  uint64_t ComputeValueLayoutAndPatch();

  // Emit the VALUE section data blocks into buffer_ (in-memory path), 8-byte
  // aligned. Must produce exactly ComputeValueLayoutAndPatch()'s byte count.
  void EmitValueBytesToBuffer();

  // Stream the VALUE section data blocks straight to `sink`, copying each block
  // verbatim from its source (the retained crate buffer for pass-through arrays,
  // or the re-encoded block) without ever materializing the section. Emits
  // exactly ComputeValueLayoutAndPatch()'s byte count (same 8-byte alignment).
  bool StreamValueBytes(const CrateWriteSink& sink);

  void WriteTOC(const std::vector<CrateSection>& sections) {
    writer_.write_u64(sections.size());
    for (const auto& sec : sections) {
      writer_.write_bytes(sec.name, 16);
      writer_.write_i64(sec.start);
      writer_.write_i64(sec.size);
    }
  }
