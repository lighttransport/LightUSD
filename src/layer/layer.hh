// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - Layer
// Container for PrimSpecs with flat storage and path indexing

#pragma once

#include "prim-spec.hh"
#include <algorithm>
#include <atomic>
#include <string>
#include <vector>
#include <memory>
#include <map>
#include <set>
#include <unordered_map>
#include <utility>

namespace lightusd {
// Runtime ownership for dependencies produced by foreign-format readers.
// This is not authored USD metadata. Shared immutable bytes survive cache
// teardown and Layer cloning without copying texture payloads.
struct ImportedAssets {
  std::map<std::string, std::shared_ptr<const std::vector<uint8_t>>> by_identifier;
  // Identifiers with no source file (relative paths such as the embedded
  // images of a glTF): written beside a saved layer, packaged in a USDZ.
  std::set<std::string> generated;
};

/// Layer metadata
struct LayerMeta {
  std::shared_ptr<const ImportedAssets> imported_assets;
  std::string defaultPrim;
  bool defaultPrim_set = false;
  std::string upAxis = "Y";
  double metersPerUnit = 0.01;
  double timeCodesPerSecond = 24.0;
  double startTimeCode = 0.0;
  double endTimeCode = 0.0;
  // Authored flags for the core fields above: an opinion authored AT the
  // fallback value ("upAxis = \"Y\"", "startTimeCode = 0") must round-trip
  // as authored, and an unauthored field must not be written.
  bool upAxis_set = false;
  bool metersPerUnit_set = false;
  bool timeCodesPerSecond_set = false;
  bool startTimeCode_set = false;
  bool endTimeCode_set = false;

  // Optional stage metadata (parity with the mature reader). The *_set flags
  // distinguish "authored" from "default" so the writer re-emits only authored
  // opinions.
  double framesPerSecond = 24.0;
  bool framesPerSecond_set = false;
  bool hasOwnedSubLayers = false;
  bool hasOwnedSubLayers_set = false;
  double kilogramsPerUnit = 1.0;
  bool kilogramsPerUnit_set = false;
  std::string colorConfiguration;   // asset path
  std::string colorManagementSystem;  // token
  bool colorConfiguration_set = false;
  bool colorManagementSystem_set = false;
  std::string renderSettingsPrimPath;
  bool renderSettingsPrimPath_set = false;

  std::string doc;
  std::string comment;
  std::string owner;
  bool doc_set = false;
  bool comment_set = false;
  bool owner_set = false;
  bool autoPlay = true;
  bool autoPlay_set = false;
  std::string playbackMode;
  bool playbackMode_set = false;

  // Authored pseudo-root namespace order (`reorder rootPrims = [...]`).
  std::vector<std::string> rootPrimOrder;
  bool rootPrimOrder_set = false;

  // Dictionary-valued stage metadata (Dictionary Value; empty when unauthored).
  Value customLayerData;
  Value expressionVariables;
  bool customLayerData_set = false;
  bool expressionVariables_set = false;

  // Layer-level relocates (SdfRelocates, USD 24.11+): composed source path
  // -> new path. Applied by pcp during stage build (cross-arc prims only).
  std::vector<std::pair<std::string, std::string>> relocates;
  // Authored bit: distinguishes explicit-empty `relocates = {}` from
  // unauthored (matters for layer diffing and round-trip fidelity).
  bool relocates_set = false;

  // Sublayer paths for composition
  std::vector<std::string> subLayers;
  // Authored bit for subLayers (explicit-empty `subLayers = []` vs absent).
  bool subLayers_set = false;
  // Per-sublayer layer offsets (offset, scale), parallel to subLayers.
  // May be shorter than subLayers (older files / API construction): missing
  // entries are identity (0, 1).
  std::vector<std::pair<double, double>> subLayerOffsets;

  // Unknown (unmodeled) stage metadata preserved as raw source text in
  // authored order; the USDA writer re-emits it verbatim.
  std::vector<std::pair<std::string, std::string>> unknownMeta;
  // Decodable unregistered USDC fields retained by name and typed value.
  std::vector<DecodedExtensionField> unknownFields;

  /// Fill stage-metadata fields this layer leaves unauthored from a WEAKER
  /// layer (a sublayer): stage metadata resolves through the whole root
  /// layer stack in pxr (upAxis/metersPerUnit/timeCodesPerSecond/...), so a
  /// flatten engine must gap-fill before dropping the subLayers list. Call
  /// with sublayers strongest-first.
  void FillAbsentStageMetaFrom(const LayerMeta& weaker);
};

/// Layer - owns all PrimSpecs for a USD file
/// Design:
/// - PrimSpecs stored in flat vector (cache-friendly)
/// - Path-to-index map for O(1) lookup
/// - Root prims stored by index
/// - Children stored as indices (no pointer chasing)
class Layer;

/// On-demand opinion composition for a layer whose prims are a skeleton
/// (name, path, children) -- the experimental deferred fill
/// (LIGHTUSD_DEFERRED_FILL). Fill(i) composes prim i's opinions into the
/// layer; Release(i) drops them again (back to the skeleton). Each prim is
/// filled at most once (its composition sources are freed after the fill).
class PrimFiller {
 public:
  virtual ~PrimFiller() = default;
  virtual void Fill(Layer& layer, uint32_t index) = 0;
  virtual void Release(Layer& layer, uint32_t index) = 0;
  /// Whatever the filler composes from (e.g. the composition cache).
  std::shared_ptr<void> keepalive;
};

class Layer {
public:
  Layer();
  ~Layer();

  // Move only
  Layer(Layer&&) noexcept;
  Layer& operator=(Layer&&) noexcept;
  Layer(const Layer&) = delete;
  Layer& operator=(const Layer&) = delete;

  // ============================================================
  // Building
  // ============================================================

  /// Reserve space for expected prim count
  void reserve(size_t count);

  /// Add a new PrimSpec and return its index
  uint32_t add_prim(PrimSpec&& spec);
  /// Grow the prim array to `count` default-constructed prims (for callers
  /// that fill prims by index, e.g. the parallel composition walk); existing
  /// prims are kept. Link children / roots afterwards as usual.
  void resize_prims(size_t count);

  /// Set parent-child relationship
  void set_parent(uint32_t child_index, uint32_t parent_index);

  /// Add a root prim index
  void add_root(uint32_t index);

  /// Finalize layer (build path index, sort properties)
  void finalize();

  /// Free every prim (and the path index); the metadata stays. For a source
  /// layer no reader will touch again while its owners still hold it.
  void release_prims();

  /// (Re)build only the path->index map from current prim paths. Unlike
  /// finalize() this is not guarded and does not sort properties, so it can be
  /// called mid-mutation (e.g. composition pass 2 needs prim_at_path lookups
  /// before the layer is finalized, and after prims are added/renamed).
  void build_path_index();

  /// Defer the path index: finalize() then leaves it unbuilt and the first
  /// path lookup (prim_at_path / index_at_path / the mutators) builds it,
  /// thread-safely. For a composed stage that is only written out, the
  /// 10M-entry table is never built. Default off: ordinary layers keep
  /// the eager index (their lookups run inside parallel compose workers).
  void set_lazy_path_index(bool lazy) { lazy_path_index_ = lazy; }
  void set_instance_holder_links(bool enabled) {
    instance_holder_links_ = enabled;
  }
  bool instance_holder_links() const { return instance_holder_links_; }

  /// Deferred-fill hook (see PrimFiller); null for an ordinary layer.
  PrimFiller* prim_filler() const { return prim_filler_.get(); }
  void set_prim_filler(std::shared_ptr<PrimFiller> filler) {
    prim_filler_ = std::move(filler);
  }

  /// Sort prims so every ancestor precedes its descendants and subtrees are
  /// contiguous (lexicographic full-path order). The crate writer's
  /// compressed-paths encoding requires this; composition appends grafted
  /// subtrees out of order. Clears the path index (rebuild after).
  void sort_prims_by_path();

  /// Explicitly bake authored namespace restatements into hierarchy vectors.
  /// Finalization preserves the original authored vectors for composition.
  void apply_namespace_ordering();

  /// Ordered stage views without mutating authored hierarchy vectors. Scratch
  /// is used only when a nonempty restatement exists; returned refs otherwise
  /// point directly at the layer/spec, avoiding an allocation in the common case.
  const std::vector<uint32_t>& ordered_root_indices(std::vector<uint32_t>* scratch) const;
  const std::vector<uint32_t>& ordered_child_indices(
      const PrimSpec& prim, std::vector<uint32_t>* scratch) const;

  /// Clone the layer. PrimSpecs are deep-cloned, while Value array payloads keep
  /// their copy-on-write/lazy shared backing, so this is cheap for crate-backed
  /// large arrays.
  Layer Clone() const;

  // ============================================================
  // Parallel-subtree stitch support (USDA parallel prim parse)
  // ============================================================

  /// Placeholder marker bit: root/child index entries carrying this bit refer
  /// to a not-yet-stitched worker fragment (low 31 bits = fragment id). Every
  /// placeholder is resolved by splice_fragments() before finalize.
  static constexpr uint32_t kPendingIndexBit = 0x80000000u;

  /// Append a pending root marker (fragment id), preserving authored order.
  void add_root_pending(uint32_t fragment_id);

  /// Move the prims of every fragment into this layer, reproducing the exact
  /// prim order a serial build would have produced: fragment f's prims are
  /// placed right before this layer's prim number insert_before[f] (= how many
  /// prims this layer held when f was dispatched; non-decreasing in f).
  /// A placeholder expands to ALL of its fragment's roots, in order. All
  /// indices are rebased and placeholders resolved. Returns false (layer
  /// contents unspecified — callers discard it) on any inconsistency.
  bool splice_fragments(const std::vector<Layer*>& fragments,
                        const std::vector<size_t>& insert_before);

  // ============================================================
  // Path-addressed authoring (post-load editing)
  // ============================================================

  /// Define (or fetch) a prim at an absolute path, creating missing ancestors
  /// as typeless `def`s (pxr DefinePrim semantics). If the prim already exists,
  /// a non-empty `type_name` overwrites its type and `specifier` is applied.
  /// Keeps the path index and root/child links up to date incrementally.
  /// Returns the prim's index, or UINT32_MAX for an invalid path (empty,
  /// relative, or containing empty components).
  uint32_t define_prim_at_path(const std::string& path,
                               const std::string& type_name = "",
                               PrimSpecifier specifier = PrimSpecifier::Def);

  /// Remove the prim at `path` (and its whole subtree) from the hierarchy:
  /// unlinks it from its parent / the root list and drops all subtree entries
  /// from the path index. The PrimSpec storage itself is append-only, so the
  /// removed specs stay allocated but unreachable (writers traverse from
  /// root_indices). Returns false if no prim exists at `path`.
  bool remove_prim_at_path(const std::string& path);

  /// Rename the prim at `path` in place (the last path component becomes
  /// `new_name`); every descendant path and the path index are rewritten and
  /// sibling order is kept. Fails for an invalid identifier, a missing prim,
  /// or a sibling that already uses `new_name`. Paths that other specs author
  /// (relationship targets, connections, arcs) are not retargeted.
  bool rename_prim_at_path(const std::string& path, const std::string& new_name);

  // ============================================================
  // Access
  // ============================================================

  /// Get prim by index
  const PrimSpec* prim(uint32_t index) const;
  PrimSpec* prim(uint32_t index);

  /// Get prim by path (O(1) after finalize)
  const PrimSpec* prim_at_path(const Path& path) const;
  const PrimSpec* prim_at_path(const std::string& path) const;
  PrimSpec* prim_at_path_mutable(const std::string& path);

  /// Index of the prim at `path`, or UINT32_MAX if absent (O(1), from the path
  /// index). Lets a caller build a UsdPrim without re-scanning for the index.
  uint32_t index_at_path(const std::string& path) const;

  /// Get prim by index (mutable)
  PrimSpec* prim_mutable(uint32_t index);

  /// Get root prim indices
  const std::vector<uint32_t>& root_indices() const;

  /// Replace the root prim order (namespace reordering; e.g. the crate reader
  /// restoring authored order from the pseudo-root's primChildren).
  void set_root_indices(std::vector<uint32_t>&& idx);

  /// Get all prims (flat array)
  const std::vector<PrimSpec>& prims() const;

  /// Get prim count
  size_t prim_count() const;

  /// Get children of a prim
  std::vector<const PrimSpec*> children(uint32_t prim_index) const;

  // ============================================================
  // Metadata
  // ============================================================

  const LayerMeta& meta() const;
  LayerMeta& meta();
  // Runtime source provenance, including empty package root layers. Not USD
  // metadata and never serialized into authored data.
  uint32_t source_asset_anchor_id() const { return source_asset_anchor_id_; }
  void set_source_asset_anchor_id(uint32_t id) { source_asset_anchor_id_ = id; }

  /// Effective timeCodesPerSecond with pxr SdfLayer fallback order:
  /// authored timeCodesPerSecond, else authored framesPerSecond, else 24.
  /// Used for the automatic time scaling between layers authored at
  /// different rates (sublayer/reference arcs).
  double effective_timeCodesPerSecond() const;

  // ============================================================
  // Memory
  // ============================================================

  /// Get total memory usage
  size_t memory_usage() const;

  /// Get statistics
  struct Stats {
    size_t prim_count;
    size_t root_count;
    size_t total_properties;
    size_t total_time_samples;
    size_t memory_bytes;
  };
  Stats stats() const;

private:
  // Build the deferred path index on first use (see set_lazy_path_index).
  void ensure_path_index() const;

  std::vector<PrimSpec> prims_;
  std::vector<uint32_t> root_indices_;

  // Prim path -> index in prims_: open addressing over 8-byte slots. The keys
  // are the prims' own paths, so an entry must be erased before its prim's path
  // changes.
  class PathIndex {
   public:
    static constexpr uint32_t kNone = UINT32_MAX;
    PathIndex() = default;
    PathIndex(PathIndex&& other) noexcept { *this = std::move(other); }
    PathIndex& operator=(PathIndex&& other) noexcept {
      slots_ = std::move(other.slots_);
      count_ = std::exchange(other.count_, 0);
      used_ = std::exchange(other.used_, 0);
      other.slots_.clear();
      return *this;
    }
    bool empty() const { return count_ == 0; }
    size_t bytes() const { return slots_.capacity() * sizeof(Slot); }
    void clear();
    void reserve(size_t count);
    uint32_t find(const std::vector<PrimSpec>& prims,
                  const std::string& path) const;
    // Index prims[index] under its path, replacing an earlier entry for it.
    void assign(const std::vector<PrimSpec>& prims, uint32_t index);
    void erase(const std::vector<PrimSpec>& prims, const std::string& path);

   private:
    struct Slot {
      uint32_t index;  // kNone: never used; kErased: skip
      uint32_t tag;    // hash bits, to avoid most path comparisons
    };
    static constexpr uint32_t kErased = UINT32_MAX - 1;
    size_t locate(const std::vector<PrimSpec>& prims, const std::string& path,
                  size_t hash) const;
    void rehash(const std::vector<PrimSpec>& prims, size_t count);
    std::vector<Slot> slots_;  // size: 0 or a power of two
    size_t count_ = 0;         // live entries
    size_t used_ = 0;          // live + erased
  };
  PathIndex path_to_index_;
  LayerMeta meta_;
  bool finalized_ = false;
  bool lazy_path_index_ = false;
  // Holder-mode instance flattening leaves instance members referencing the
  // de-instanced holder prim instead of duplicating its subtree. Child
  // enumeration and proxy lookup expand that link. ExtractedPrototypes keeps
  // members orphaned on purpose so a writer preserves explicit prototype
  // references, so this is a per-layer runtime flag, not model metadata.
  bool instance_holder_links_ = false;
  uint32_t source_asset_anchor_id_ = 0;
  // Set by finalize() when the index was deferred; cleared by the build.
  mutable std::atomic<bool> path_index_dirty_{false};
  std::shared_ptr<PrimFiller> prim_filler_;
};

/// Layer builder - helper for constructing layers from parsed data
class LayerBuilder {
public:
  explicit LayerBuilder(Layer& layer);

  /// Start a new prim at the given path
  /// Returns the prim index
  uint32_t begin_prim(const std::string& name, const std::string& type_name,
                      PrimSpecifier specifier = PrimSpecifier::Def);

  /// Strict authoring entry point: validates the prim name (a plain
  /// identifier) before creating it, so the C++ API can't author a
  /// non-identifier prim name that won't round-trip (pxr rejects e.g.
  /// "0abc" / "bad name"). begin_prim is the unvalidated reconstruction
  /// primitive the parser/reader use (the crate reader passes variant
  /// last-components like "{geo=hi}" as the name). Prefer this for authoring;
  /// returns UINT32_MAX (and sets *err) on an invalid name, leaving the layer
  /// unchanged.
  uint32_t define_prim(const std::string& name, const std::string& type_name,
                       PrimSpecifier specifier = PrimSpecifier::Def,
                       std::string* err = nullptr);

  /// End current prim (validates and finalizes)
  void end_prim();

  /// Get current prim being built
  PrimSpec* current();

  /// Add property to current prim
  void add_property(const std::string& name, Value value, uint16_t flags = 0);

  /// Add time sample to current prim. `dedup=false` skips content-hash dedup
  /// (deferred-fill values from the batched USDA array parse; see PrimSpec).
  void add_time_sample(const std::string& prop_name, double time, Value value,
                       bool dedup = true);

  /// Add relationship to current prim
  void add_relationship(const std::string& name, const Path& target);

  /// Add an attribute connection to current prim
  void add_connection(const std::string& name, const Path& target);

  /// Set metadata on current prim
  void set_active(bool active);
  void set_hidden(bool hidden);

  /// Finalize the layer
  void finalize();

  /// True if the layer already holds a prim at `path_str` (same lookup
  /// begin_prim() uses to re-open duplicate siblings).
  bool contains_path(const std::string& path_str);

  /// Absolute-path prefix applied to prims begun with an EMPTY parent stack
  /// (path = prefix + "/" + name). Used by parallel subtree sub-parsers whose
  /// fragment root is not a real layer root. Empty (default) keeps the normal
  /// root behavior.
  void set_path_prefix(std::string prefix);

private:
  /// Index of the prim already at `path_str`, or UINT32_MAX.
  ///
  /// begin_prim() must re-open an existing prim rather than append a second
  /// spec with the same path (two same-path specs corrupt a crate write). That
  /// check used to be a LINEAR SCAN of the parent's children -- or of the root
  /// prims -- on every single begin_prim(), making construction of a layer
  /// with N siblings under one parent O(N^2). Building a 40k-prim library took
  /// 34s, essentially all of it in this scan; it is the same shape a USDA/USDC
  /// reader or a URDF/MJCF importer hits on any wide layer.
  ///
  /// Same parent + same name is exactly the same path, so a path->index map is
  /// an equivalent test at O(1). It is rebuilt if the layer gains prims behind
  /// the builder's back, so it can never go stale.
  uint32_t FindExistingPrim(const std::string& path_str);

  Layer& layer_;
  std::vector<uint32_t> prim_stack_;  // Stack of parent indices
  uint32_t current_index_ = UINT32_MAX;
  std::unordered_map<std::string, uint32_t> path_index_;
  size_t indexed_prim_count_ = 0;
  bool path_index_built_ = false;
  std::string path_prefix_;
};

}  // namespace lightusd
