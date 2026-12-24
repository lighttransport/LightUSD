// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - Crate Writer
// Low-level binary USDC format writer

#pragma once

#include "crate-format.hh"
#include "layer/layer.hh"
#include "stage/stage.hh"
#include "core/host-services.hh"
#include <functional>
#include <string>
#include <vector>
#include <unordered_map>

namespace lightusd {

/// Output sink for streaming crate writes: receives the file bytes in order, in
/// chunks. Returns false to abort the write. See WriteLayerToSink().
using CrateWriteSink = std::function<bool(const uint8_t* data, size_t size)>;

/// Seek-write for a seekable sink: overwrite `size` bytes at absolute output
/// position `pos` (bytes already emitted through the sink). Returns false to
/// abort. Used internally for file output (see WriteLayerToFile).
using CrateWritePatch =
    std::function<bool(uint64_t pos, const uint8_t* data, size_t size)>;

/// Options for crate writing
struct CrateWriteOptions {
  /// Refuse authored fields that cannot be represented in the selected Crate
  /// version instead of silently omitting or approximating them.
  bool strict_aousd_conformance = false;

  /// Version to write (default 0.8.0 for broad compatibility)
  uint8_t version_major = 0;
  uint8_t version_minor = 8;
  uint8_t version_patch = 0;

  /// Compress large arrays with LZ4
  bool compress_arrays = true;

  /// Minimum array size to compress (in bytes)
  size_t compression_threshold = 256;

  /// Write string tokens inline if small enough
  bool inline_small_values = true;

  /// Maximum inline value size (bytes)
  size_t max_inline_size = 8;

  /// Stream the output to a sink instead of materializing the whole crate in a
  /// single buffer. Only the (small) structural sections are staged in memory;
  /// the (large) VALUE section is streamed block-by-block straight from the
  /// retained source buffer. Used by WriteLayerToSink(); see that method.
  bool streaming = false;

  /// Worker count for parallel build/sort paths (1 = serial; <=0 = auto, capped).
  /// Only effective in a LIGHTUSD_ENABLE_THREAD build. Output is a valid
  /// round-trippable crate at any thread count and is byte-identical across thread
  /// counts (the parallel build merges per-prim results in deterministic order).
  int num_threads = 1;

  /// Log per-phase wall times ("[core_crate_write] ...") at INFO through
  /// lightusd::logging.
  bool enable_timing = false;

  /// Shared in-memory byte budget for the append-only structural columns
  /// (FIELDS tokens/reps, FIELDSET offsets/flat indices, SPECS). When a write
  /// exceeds it (streamed/batched writes only), each column moves its oldest
  /// fully committed elements to a spill file and hands the bytes back
  /// contiguously when the structural sections build, so a multi-GB scene's
  /// columns never all sit in memory at once. Bytes move, values don't: the
  /// output is byte-identical to an in-memory write.
  /// 0 = never spill (default; the columns stay plain in-memory vectors).
  /// Windows keeps these columns in memory regardless of this budget.
  /// A nonzero budget also bounds mapped-array hashing/copy residency in
  /// streaming writes. Batched writes use these source windows even with a
  /// zero spill budget; ordinary zero-budget writes retain source pages until
  /// each block has been written, favoring throughput.
  uint64_t spill_columns_bytes = 0;

  /// Directory receiving the (unlinked) spill file when
  /// `spill_columns_bytes` is set. Empty = the system temp directory ("/tmp").
  /// The library never reads the environment; callers resolve their own
  /// directory (an app's temp-dir option or env) and pass it here.
  std::string spill_directory;

  /// Consume the input layer's property values while writing: after a prim's
  /// fields are built (its values encoded into the crate's value blocks), the
  /// prim's default values and time samples are released
  /// (PrimSpec::release_value_payloads), so the layer's materialized values
  /// and the staged value blocks never coexist in full -- a peak-RSS cut on
  /// write-and-discard flows (flatten-to-file). The layer stays structurally
  /// valid but value-stripped (AssetPath defaults are kept for post-write
  /// asset collection). Requires the caller's layer to be genuinely mutable;
  /// output bytes are identical to a non-consuming write. Default off.
  bool consume_values = false;

  /// With consume_values, also release each prim down to its namespace
  /// skeleton (name, path, child links) once its specs are encoded: type,
  /// properties, metadata. For a stage that is discarded after the write (a
  /// flatten); byte-identical. Ignored for layers with variant-namespace prims
  /// (their encoding reads an owner prim's metadata).
  bool consume_prims = false;

  /// Build the fields_specs lap (prim/property specs and their value blocks)
  /// on worker threads: prims are chunked, each worker encodes into private
  /// buffers with provisional token/string/path/block ids, and one ordered
  /// commit pass replays the intern block/log ops into the shared tables.
  /// Output bytes are identical to the serial path. Used by Write().
  /// Only effective in a LIGHTUSD_ENABLE_THREAD build. Default on.
  bool parallel_fields = true;

  /// Maximum complete crate size in bytes (0 = unlimited). The writer stops
  /// before growing the output buffer beyond this bound.
  uint64_t max_file_size_bytes = 0;

  /// Maximum estimated writer working set in bytes (0 = unlimited). This is
  /// based on retained Layer data plus Crate table/index overhead; it is a
  /// policy estimate, not an operating-system RSS limit.
  uint64_t max_memory_bytes = 0;
  /// Total encoded-operation scratch bytes allowed while planning and encoding
  /// overlap. Requires an explicit spill_directory and a mapped native backend.
  uint64_t max_prepared_bytes = uint64_t(8) << 30;
  // Optional allocator trimming; no OS hooks run by default.
  std::shared_ptr<const HostServices> host_services;

  /// Emit the resolved apiSchemas as explicit opinions for a flattened stage.
  bool composed_stage_output = false;
};

/// Result of crate write operation
struct CrateWriteResult {
  bool success = false;
  std::string error;
  size_t bytes_written = 0;

  /// Statistics
  size_t token_count = 0;
  size_t string_count = 0;
  size_t path_count = 0;
  size_t spec_count = 0;
  size_t field_count = 0;

  /// Lazy-array write accounting: arrays copied verbatim from the source crate
  /// (byte pass-through) vs. arrays decoded and re-encoded.
  size_t arrays_passed_through = 0;
  size_t arrays_reencoded = 0;

  /// VALUE blocks elided because an identical-bytes block was already written
  /// (cross-spec content dedup).
  size_t blocks_deduped = 0;
};

/// Crate file writer
/// Writes Stage/Layer to binary USDC format
class CrateWriter {
public:
  explicit CrateWriter(const CrateWriteOptions& options = {});
  ~CrateWriter();

  /// Write Stage to a file
  CrateWriteResult WriteToFile(const char* filename, const Stage& stage);
  CrateWriteResult WriteToFile(const std::string& filename, const Stage& stage);

  /// Write Stage to memory buffer
  CrateWriteResult WriteToMemory(std::vector<uint8_t>& buffer, const Stage& stage);

  /// Write Layer to a file (for individual layer export)
  CrateWriteResult WriteLayerToFile(const char* filename, const Layer& layer);

  /// Write Layer to memory buffer
  CrateWriteResult WriteLayerToMemory(std::vector<uint8_t>& buffer, const Layer& layer);

  /// Write Layer to a streaming sink. The crate is emitted in file order
  /// (bootstrap, VALUE section, structural sections, TOC) without ever holding
  /// the full output in memory: peak working set is the (small) structural
  /// sections plus the retained source buffer, with VALUE bytes streamed
  /// straight from their source. `sink` receives ordered byte chunks and
  /// returns false to abort. Output is byte-identical to WriteLayerToMemory.
  CrateWriteResult WriteLayerToSink(const CrateWriteSink& sink, const Layer& layer);

  /// Like WriteLayerToSink, for a sink that can also seek-write (`patch`):
  /// VALUE blocks are streamed as they are built instead of being staged
  /// until the end, so the value section is never held in memory. Output is
  /// byte-identical to WriteLayerToMemory.
  CrateWriteResult WriteLayerToSeekableSink(const CrateWriteSink& sink,
                                            const CrateWritePatch& patch,
                                            const Layer& layer);

  /// Batched (low-memory) write of one composed layer that arrives as
  /// consecutive namespace pre-order batches (pcp::BatchedComposer), twice.
  /// Pass 1: AddBatchTables for every batch, in order. Pass 2:
  /// BeginBatchedFile, WriteBatch for the same batches in the same order,
  /// FinishBatched. `repeated` flags a batch's prims an earlier batch already
  /// holds (written once); a prim in `full_children` (flagged in `spine`)
  /// gets that child-name list as its primChildren. The file is
  /// byte-identical to WriteLayerToFile of the whole layer. WriteBatch retains
  /// private path text (copying or moving written paths), so the caller may
  /// release `batch` after it returns.
  void AddBatchTables(const Layer& batch, const std::vector<uint8_t>& repeated);
  /// Encode a batch while subsequent batches are still being planned. Writes
  /// bounded operation scratch, without retaining the input Layer. Final ids,
  /// raw-byte dedup and late Holder metadata are resolved by WritePreparedFile.
  /// PrepareBatch owns the table prepass; do not also call AddBatchTables.
  bool PrepareBatch(Layer& batch, const std::vector<uint8_t>& spine,
                    const std::vector<uint8_t>& repeated,
                    const std::unordered_map<std::string, std::vector<std::string>>&
                        full_children);
  CrateWriteResult WritePreparedFile(
      const char* filename, const std::vector<std::string>& cleared_prototypes);
  bool BeginBatchedFile(const char* filename);
  bool WriteBatch(Layer& batch, const std::vector<uint8_t>& spine,
                  const std::vector<uint8_t>& repeated,
                  const std::unordered_map<std::string, std::vector<std::string>>&
                      full_children);
  /// Pass complete = false when a batch failed: the output is discarded.
  CrateWriteResult FinishBatched(bool complete = true);

private:
  class Impl;
  std::unique_ptr<Impl> impl_;
  struct BatchedFile;
  std::unique_ptr<BatchedFile> batched_file_;
};

}  // namespace lightusd
