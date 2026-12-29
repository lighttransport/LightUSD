// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - CrateWriter::Impl top-level write orchestration.
// Included inside CrateWriter::Impl public section.

  explicit Impl(const CrateWriteOptions& options)
      : options_(options), writer_(buffer_, options.max_file_size_bytes) {
    // Initialize buffer
  }

  // `patch` (seek-write at an absolute output position), when given with a
  // sink, enables the streaming-value write: VALUE blocks go to the sink as
  // they are built and the bootstrap is backfilled through `patch`.
  CrateWriteResult Write(const Layer& layer, const CrateWriteSink* sink = nullptr,
                         const CrateWritePatch* patch = nullptr);

  // ---- Batched write (CrateWriter::AddBatchTables .. FinishBatched) ----
  // One composed layer delivered as consecutive namespace pre-order batches,
  // twice. Pass 1 interns every batch's BuildTables entries in prim order, so
  // the token/string tables end up exactly as BuildTables builds them for the
  // whole layer; pass 2 writes the batches' specs in the same order.

  void StreamTablesBatch(const Layer& batch, const std::vector<uint8_t>& repeated);

  bool StreamWriteBegin(const CrateWriteSink* sink) {
    if (!result_.error.empty()) return false;
    serial_sections_ = true;
    // The tables are reserved by the first batch: until then pass 2 is
    // composing it, and the reserve (hundreds of MB, partly touched) would
    // sit under that compose.
    stream_reserved_ = false;
    return BeginValueStream(sink);
  }

  bool StreamWriteBatch(
      Layer& batch, const std::vector<uint8_t>& spine,
      const std::vector<uint8_t>& repeated,
      const std::unordered_map<std::string, std::vector<std::string>>& full_children);

  CrateWriteResult StreamFinish(const CrateWriteSink* sink,
                                const CrateWritePatch* patch);

  // Upper bound of a prim's property specs: one per slot, plus relationships
  // and time-sampled properties, which are not always slots. Reserving it
  // keeps the spec / path / fieldset vectors from doubling (and copying GBs)
  // near the end of a large write.
  static size_t PropertySpecBound(const PrimSpec& p) {
    return p.properties().slots().size() + p.extra_property_spec_bound();
  }

  // Version and file-size options a write can start with.
  bool CheckWriteOptions();

  // Clears all accumulated table state from a previous write.
  void ResetWriteState();

  void ReserveTables(size_t nprim, size_t nprop, bool staged);

  // Streaming-value write: the VALUE section starts right after a 64-byte
  // bootstrap placeholder (backfilled at the end), as in the staged layout.
  bool BeginValueStream(const CrateWriteSink* sink);

  // Everything after the specs: synthesized paths and tokens, then the VALUE
  // layout, the structural sections, the TOC and the bootstrap.
  CrateWriteResult FinishWrite(const CrateWriteSink* sink,
                               const CrateWritePatch* patch,
                               CratePhaseTimer& timer);

  const std::vector<uint8_t>& buffer() const { return buffer_; }
  // Move the finished output buffer out (avoids copying the whole crate -- the
  // VALUE section alone is multi-GB on large scenes). The Impl is not reused after
  // a Write() without a fresh clear(), so moving here is safe.
  std::vector<uint8_t> take_buffer() { return std::move(buffer_); }
