// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - Layer Implementation

#include "int64-listop.hh"
#include "layer.hh"
#include "memory-trim.hh"
#include "prim/identifier.hh"
#include "core/safe-arithmetic.hh"
#include <algorithm>
#include <unordered_set>
#if defined(LIGHTUSD_ENABLE_THREAD)
#include <mutex>
#include <thread>
#include <vector>
#include "execution.hh"
#endif

namespace lightusd {

void LayerMeta::FillAbsentStageMetaFrom(const LayerMeta& weaker) {
    if (!rootPrimOrder_set &&
        (weaker.rootPrimOrder_set || !weaker.rootPrimOrder.empty())) {
      rootPrimOrder = weaker.rootPrimOrder;
      rootPrimOrder_set = true;
    }
    if (!defaultPrim_set &&
        (weaker.defaultPrim_set || !weaker.defaultPrim.empty())) {
      defaultPrim = weaker.defaultPrim;
      defaultPrim_set = true;
    }
    if (!doc_set && weaker.doc_set) {
      doc = weaker.doc;
      doc_set = true;
    }
    if (!owner_set && weaker.owner_set) {
      owner = weaker.owner;
      owner_set = true;
    }
    if (!comment_set && weaker.comment_set) {
      comment = weaker.comment;
      comment_set = true;
    }
    if (!playbackMode_set && weaker.playbackMode_set) {
      playbackMode = weaker.playbackMode;
      playbackMode_set = true;
    }
    if (!colorConfiguration_set && weaker.colorConfiguration_set) {
      colorConfiguration = weaker.colorConfiguration;
      colorConfiguration_set = true;
    }
    if (!colorManagementSystem_set && weaker.colorManagementSystem_set) {
      colorManagementSystem = weaker.colorManagementSystem;
      colorManagementSystem_set = true;
    }
    if (!renderSettingsPrimPath_set && weaker.renderSettingsPrimPath_set) {
      renderSettingsPrimPath = weaker.renderSettingsPrimPath;
      renderSettingsPrimPath_set = true;
    }
    if (!upAxis_set && weaker.upAxis_set) {
      upAxis = weaker.upAxis;
      upAxis_set = true;
    }
    if (!metersPerUnit_set && weaker.metersPerUnit_set) {
      metersPerUnit = weaker.metersPerUnit;
      metersPerUnit_set = true;
    }
    if (!timeCodesPerSecond_set && weaker.timeCodesPerSecond_set) {
      timeCodesPerSecond = weaker.timeCodesPerSecond;
      timeCodesPerSecond_set = true;
    }
    if (!framesPerSecond_set && weaker.framesPerSecond_set) {
      framesPerSecond = weaker.framesPerSecond;
      framesPerSecond_set = true;
    }
    if (!kilogramsPerUnit_set && weaker.kilogramsPerUnit_set) {
      kilogramsPerUnit = weaker.kilogramsPerUnit;
      kilogramsPerUnit_set = true;
    }
    if (!startTimeCode_set && weaker.startTimeCode_set) {
      startTimeCode = weaker.startTimeCode;
      startTimeCode_set = true;
    }
    if (!endTimeCode_set && weaker.endTimeCode_set) {
      endTimeCode = weaker.endTimeCode;
      endTimeCode_set = true;
    }
    MergeWeakerRawFields(&unknownMeta, weaker.unknownMeta);
    MergeWeakerExtensionFields(&unknownFields, weaker.unknownFields);
  }

// ============================================================
// Layer
// ============================================================

Layer::Layer() = default;
Layer::~Layer() {
  // A composed stage's layer holds millions of prims whose destructors
  // (metadata, property values, cold data) are independent of each other;
  // freeing them serially took tens of seconds at the end of a large flatten.
  // Large layers release each prim's contents in parallel (moving in an empty
  // PrimSpec), then the vector frees the empty shells. Shared payloads
  // (buffers, lazy-array sources) are refcounted atomically. Same threshold
  // as the parallel finalize below, so small and per-worker layers stay
  // serial.
#if defined(LIGHTUSD_ENABLE_THREAD)
  // (hardware_concurrency() reads sysfs on every call: ask only for a
  // layer large enough to split; parsers destroy many small fragments.)
  const size_t workers =
      prims_.size() < 65536
          ? 1
          : std::min<size_t>(std::max(1u, std::thread::hardware_concurrency()),
                             static_cast<size_t>(kMaxExecutionThreads));
  if (workers > 1) {
    std::vector<std::thread> pool;
    pool.reserve(workers);
    const size_t n = prims_.size();
    for (size_t t = 0; t < workers; ++t) {
      const size_t lo = n * t / workers;
      const size_t hi = n * (t + 1) / workers;
      pool.emplace_back([this, lo, hi]() {
        for (size_t i = lo; i < hi; ++i) prims_[i] = PrimSpec();
      });
    }
    for (std::thread& th : pool) th.join();
  }
#endif
}

// Hand-written moves: the deferred-index flag is an atomic (not movable by
// default); everything else moves member-wise.
Layer::Layer(Layer&& other) noexcept
    : prims_(std::move(other.prims_)),
      root_indices_(std::move(other.root_indices_)),
      path_to_index_(std::move(other.path_to_index_)),
      meta_(std::move(other.meta_)),
      finalized_(other.finalized_),
      lazy_path_index_(other.lazy_path_index_),
      instance_holder_links_(other.instance_holder_links_),
      source_asset_anchor_id_(other.source_asset_anchor_id_),
      path_index_dirty_(other.path_index_dirty_.load()),
      prim_filler_(std::move(other.prim_filler_)) {
  other.path_index_dirty_.store(false);
}
Layer& Layer::operator=(Layer&& other) noexcept {
  if (this != &other) {
    prims_ = std::move(other.prims_);
    root_indices_ = std::move(other.root_indices_);
    path_to_index_ = std::move(other.path_to_index_);
    meta_ = std::move(other.meta_);
    finalized_ = other.finalized_;
    lazy_path_index_ = other.lazy_path_index_;
    instance_holder_links_ = other.instance_holder_links_;
    source_asset_anchor_id_ = other.source_asset_anchor_id_;
    path_index_dirty_.store(other.path_index_dirty_.load());
    other.path_index_dirty_.store(false);
    prim_filler_ = std::move(other.prim_filler_);
  }
  return *this;
}

void Layer::reserve(size_t count) {
  prims_.reserve(count);
  root_indices_.reserve(count / 4);  // Estimate ~25% are roots
}

void Layer::resize_prims(size_t count) {
  if (count <= prims_.size()) return;
  // A composed stage's prim array is GBs: default-constructing it serially
  // also takes every first-touch page fault on one thread. Populate the
  // reserved pages from several threads first (no object is touched).
  if (count >= (size_t(1) << 20) && count > prims_.capacity()) {
    prims_.reserve(count);
    PopulatePagesParallel(prims_.data() + prims_.size(),
                          (count - prims_.size()) * sizeof(PrimSpec));
  }
  prims_.resize(count);
}

uint32_t Layer::add_prim(PrimSpec&& spec) {
  uint32_t index = static_cast<uint32_t>(prims_.size());
  prims_.push_back(std::move(spec));
  return index;
}

void Layer::set_parent(uint32_t child_index, uint32_t parent_index) {
  if (parent_index < prims_.size() && child_index < prims_.size()) {
    prims_[parent_index].add_child_index(child_index);
  }
}

void Layer::add_root(uint32_t index) {
  if (index < prims_.size()) {
    root_indices_.push_back(index);
  }
}

void Layer::add_root_pending(uint32_t fragment_id) {
  root_indices_.push_back(kPendingIndexBit | fragment_id);
}

bool Layer::splice_fragments(const std::vector<Layer*>& fragments,
                             const std::vector<size_t>& insert_before) {
  const size_t nf = fragments.size();
  if (insert_before.size() != nf) return false;
  const size_t nmain = prims_.size();
  size_t total = nmain;
  for (size_t f = 0; f < nf; ++f) {
    const Layer* frag = fragments[f];
    if (!frag || frag->prims_.empty() || frag->root_indices_.empty() ||
        insert_before[f] > nmain ||
        (f > 0 && insert_before[f] < insert_before[f - 1])) {
      return false;
    }
    for (uint32_t r : frag->root_indices_) {
      if (r >= frag->prims_.size()) return false;
    }
    total += frag->prims_.size();
  }
  if (total >= kPendingIndexBit) return false;

  // Final positions: fragment f occupies [frag_off[f], +size) right before
  // main prim insert_before[f]; the main prims keep their relative order.
  std::vector<uint32_t> main_map(nmain);
  std::vector<uint32_t> frag_off(nf);
  {
    size_t next = 0;
    size_t f = 0;
    for (size_t i = 0; i <= nmain; ++i) {
      while (f < nf && insert_before[f] == i) {
        frag_off[f] = static_cast<uint32_t>(next);
        next += fragments[f]->prims_.size();
        ++f;
      }
      if (i < nmain) main_map[i] = static_cast<uint32_t>(next++);
    }
  }
  // Remap one index list: main indices through main_map, each placeholder
  // expanded to its fragment's (rebased) roots.
  auto remap_list = [&](std::vector<uint32_t>* list) -> bool {
    bool has_pending = false;
    for (uint32_t& v : *list) {
      if (v & kPendingIndexBit) {
        has_pending = true;
        continue;
      }
      if (v >= nmain) return false;
      v = main_map[v];
    }
    if (!has_pending) return true;
    std::vector<uint32_t> out;
    out.reserve(list->size() + 4);
    for (uint32_t v : *list) {
      if (!(v & kPendingIndexBit)) {
        out.push_back(v);
        continue;
      }
      const uint32_t id = v & ~kPendingIndexBit;
      if (id >= nf) return false;
      for (uint32_t r : fragments[id]->root_indices_) {
        out.push_back(frag_off[id] + r);
      }
    }
    *list = std::move(out);
    return true;
  };

  // Validate/remap every index before moving anything.
  if (!remap_list(&root_indices_)) return false;
  for (PrimSpec& p : prims_) {
    if (!remap_list(&p.mutable_child_indices())) return false;
  }
  for (size_t f = 0; f < nf; ++f) {
    const size_t fsize = fragments[f]->prims_.size();
    for (PrimSpec& p : fragments[f]->prims_) {
      for (uint32_t& ci : p.mutable_child_indices()) {
        if (ci >= fsize) return false;  // (also rejects nested placeholders)
        ci += frag_off[f];
      }
    }
  }

  // One exact-size allocation, every PrimSpec moved once (a per-fragment
  // append with exact reserves reallocates the whole vector per fragment:
  // quadratic).
  std::vector<PrimSpec> out;
  out.reserve(total);
  size_t f = 0;
  for (size_t i = 0; i <= nmain; ++i) {
    while (f < nf && insert_before[f] == i) {
      for (PrimSpec& p : fragments[f]->prims_) out.push_back(std::move(p));
      fragments[f]->prims_.clear();
      fragments[f]->path_to_index_.clear();
      fragments[f]->root_indices_.clear();
      ++f;
    }
    if (i < nmain) out.push_back(std::move(prims_[i]));
  }
  prims_ = std::move(out);
  path_to_index_.clear();
  return true;
}

void Layer::PathIndex::clear() {
  slots_.clear();
  count_ = used_ = 0;
}

// The slot holding `path`, or the unused slot that ends its probe sequence.
// slots_ is never empty here nor full.
size_t Layer::PathIndex::locate(const std::vector<PrimSpec>& prims,
                                const std::string& path, size_t hash) const {
  const size_t mask = slots_.size() - 1;
  const uint32_t tag = static_cast<uint32_t>(uint64_t(hash) >> 32);
  for (size_t s = hash & mask;; s = (s + 1) & mask) {
    const Slot& slot = slots_[s];
    if (slot.index == kNone) return s;
    if (slot.index != kErased && slot.tag == tag &&
        prims[slot.index].path().str() == path) {
      return s;
    }
  }
}

void Layer::PathIndex::rehash(const std::vector<PrimSpec>& prims,
                              size_t count) {
  size_t capacity = 16;
  while (capacity / 4 * 3 < count) capacity *= 2;  // at most 3/4 full
  std::vector<Slot> old = std::move(slots_);
  slots_.assign(capacity, Slot{kNone, 0});
  const std::hash<std::string> hasher;
  for (const Slot& slot : old) {
    if (slot.index == kNone || slot.index == kErased) continue;
    size_t s = hasher(prims[slot.index].path().str()) & (capacity - 1);
    while (slots_[s].index != kNone) s = (s + 1) & (capacity - 1);
    slots_[s] = slot;
  }
  used_ = count_;
}

void Layer::PathIndex::reserve(size_t count) {
  if (count_ == 0 && count > 0) {
    slots_.clear();
    rehash({}, count);
  }
}

uint32_t Layer::PathIndex::find(const std::vector<PrimSpec>& prims,
                                const std::string& path) const {
  if (count_ == 0) return kNone;
  return slots_[locate(prims, path, std::hash<std::string>()(path))].index;
}

void Layer::PathIndex::assign(const std::vector<PrimSpec>& prims,
                              uint32_t index) {
  if (used_ + 1 > slots_.size() / 4 * 3) rehash(prims, (count_ + 1) * 2);
  const std::string& path = prims[index].path().str();
  const size_t hash = std::hash<std::string>()(path);
  Slot& slot = slots_[locate(prims, path, hash)];
  if (slot.index == kNone) {
    ++count_;
    ++used_;
  }
  slot = Slot{index, static_cast<uint32_t>(uint64_t(hash) >> 32)};
}

void Layer::PathIndex::erase(const std::vector<PrimSpec>& prims,
                             const std::string& path) {
  if (count_ == 0) return;
  Slot& slot = slots_[locate(prims, path, std::hash<std::string>()(path))];
  if (slot.index == kNone) return;
  slot.index = kErased;
  --count_;
}

void Layer::build_path_index() {
  path_to_index_.clear();
  path_to_index_.reserve(prims_.size());
  for (size_t i = 0; i < prims_.size(); ++i) {
    if (!prims_[i].path().str().empty()) {
      path_to_index_.assign(prims_, static_cast<uint32_t>(i));
    }
  }
  path_index_dirty_.store(false, std::memory_order_release);
  lu_storage_note_materialization();
}

void Layer::ensure_path_index() const {
  if (!path_index_dirty_.load(std::memory_order_acquire)) return;
#if defined(LIGHTUSD_ENABLE_THREAD)
  // One process-wide lock: a deferred index is built once per layer, so the
  // serialization is irrelevant and the Layer stays trivially movable.
  static std::mutex mu;
  std::lock_guard<std::mutex> lk(mu);
  if (!path_index_dirty_.load(std::memory_order_acquire)) return;
#endif
  const_cast<Layer*>(this)->build_path_index();
}

void Layer::sort_prims_by_path() {
  std::stable_sort(prims_.begin(), prims_.end(),
                   [](const PrimSpec& a, const PrimSpec& b) {
                     return a.path().str() < b.path().str();
                   });

  path_to_index_.clear();
  path_to_index_.reserve(prims_.size());
  for (size_t i = 0; i < prims_.size(); ++i) {
    prims_[i].clear_child_indices();
    if (!prims_[i].path().str().empty()) {
      path_to_index_.assign(prims_, static_cast<uint32_t>(i));
    }
  }

  root_indices_.clear();
  for (size_t i = 0; i < prims_.size(); ++i) {
    const std::string& path_str = prims_[i].path().str();
    if (path_str.size() < 2 || path_str[0] != '/') continue;
    const size_t slash = path_str.rfind('/');
    if (slash == 0) {
      root_indices_.push_back(static_cast<uint32_t>(i));
      continue;
    }
    const std::string parent_path = path_str.substr(0, slash);
    const uint32_t parent = path_to_index_.find(prims_, parent_path);
    if (parent != PathIndex::kNone) {
      prims_[parent].add_child_index(static_cast<uint32_t>(i));
    }
  }
}

namespace {
const std::vector<uint32_t>& OrderedIndices(
    const std::vector<uint32_t>& indices, const std::vector<std::string>& order,
    const std::vector<PrimSpec>& prims, std::vector<uint32_t>* scratch) {
  if (order.empty() || indices.empty() || !scratch) return indices;
  std::vector<std::string> names;
  std::unordered_map<std::string, uint32_t> by_name;
  names.reserve(indices.size());
  by_name.reserve(indices.size());
  for (uint32_t idx : indices) {
    if (idx < prims.size()) {
      names.push_back(prims[idx].name());
      by_name.emplace(names.back(), idx);
    }
  }
  ApplyStringListOrder(order, &names);
  scratch->clear();
  scratch->reserve(names.size());
  for (const std::string& name : names) {
    const auto found = by_name.find(name);
    if (found != by_name.end()) scratch->push_back(found->second);
  }
  return *scratch;
}
}  // namespace

const std::vector<uint32_t>& Layer::ordered_root_indices(
    std::vector<uint32_t>* scratch) const {
  return OrderedIndices(root_indices_, meta_.rootPrimOrder, prims_, scratch);
}

const std::vector<uint32_t>& Layer::ordered_child_indices(
    const PrimSpec& prim, std::vector<uint32_t>* scratch) const {
  return OrderedIndices(prim.child_indices(), prim.meta().primOrder(), prims_, scratch);
}

void Layer::apply_namespace_ordering() {
  std::vector<uint32_t> scratch;
  if (!meta_.rootPrimOrder.empty() && !root_indices_.empty()) {
    ordered_root_indices(&scratch);
    root_indices_.swap(scratch);
  }
  for (PrimSpec& prim : prims_) {
    if (static_cast<const PrimSpec&>(prim).meta().primOrder().empty() ||
        prim.child_indices().empty()) continue;
    ordered_child_indices(prim, &scratch);
    prim.clear_child_indices();
    for (uint32_t child : scratch) prim.add_child_index(child);
  }
}

Layer Layer::Clone() const {
  Layer out;
  out.prims_.reserve(prims_.size());
  for (const PrimSpec& prim : prims_) {
    out.prims_.push_back(prim.Clone());
  }
  out.root_indices_ = root_indices_;
  out.meta_ = meta_;
  out.source_asset_anchor_id_ = source_asset_anchor_id_;
  out.finalized_ = finalized_;
  out.instance_holder_links_ = instance_holder_links_;
  out.build_path_index();
  return out;
}

uint32_t Layer::define_prim_at_path(const std::string& path,
                                    const std::string& type_name,
                                    PrimSpecifier specifier) {
  if (path.size() < 2 || path[0] != '/') return UINT32_MAX;
  // Validate the whole path before creating anything, so an invalid path
  // (empty component / trailing slash) does not leave partial ancestors.
  for (size_t i = 1; i < path.size(); ++i) {
    if (path[i] == '/' && (i + 1 == path.size() || path[i + 1] == '/')) {
      return UINT32_MAX;
    }
  }
  // Authoring boundary: every component must be a valid identifier
  // (strict UTF-8 + Unicode XID), so untrusted strings cannot author prims
  // the parser/validator would reject.
  {
    size_t comp = 1;
    while (comp < path.size()) {
      size_t next = path.find('/', comp);
      if (next == std::string::npos) next = path.size();
      if (!IsValidIdentifier(path.substr(comp, next - comp))) {
        return UINT32_MAX;
      }
      comp = next + 1;
    }
  }

  // The incremental updates below rely on the path index being current.
  ensure_path_index();
  if (path_to_index_.empty() && !prims_.empty()) {
    build_path_index();
  }

  uint32_t parent_index = UINT32_MAX;
  uint32_t index = UINT32_MAX;
  size_t pos = 1;
  std::string cur_path;
  cur_path.reserve(path.size());

  while (pos <= path.size()) {
    size_t next = path.find('/', pos);
    if (next == std::string::npos) next = path.size();
    if (next == pos) return UINT32_MAX;  // empty component ("//" or trailing '/')
    const std::string name = path.substr(pos, next - pos);
    cur_path += '/';
    cur_path += name;
    const bool is_leaf = (next == path.size());

    const uint32_t found = path_to_index_.find(prims_, cur_path);
    if (found != PathIndex::kNone) {
      index = found;
    } else {
      PrimSpec spec(name);  // typeless def for intermediate ancestors
      spec.set_path(Path(cur_path));
      index = add_prim(std::move(spec));  // may reallocate prims_
      path_to_index_.assign(prims_, index);
      if (parent_index == UINT32_MAX) {
        add_root(index);
      } else {
        set_parent(index, parent_index);
      }
    }

    if (is_leaf) {
      PrimSpec* leaf = prim(index);
      if (!type_name.empty()) leaf->set_type_name(type_name);
      leaf->set_specifier(specifier);
      return index;
    }

    parent_index = index;
    pos = next + 1;
  }
  return UINT32_MAX;
}

bool Layer::remove_prim_at_path(const std::string& path) {
  ensure_path_index();
  if (path_to_index_.empty() && !prims_.empty()) {
    build_path_index();
  }
  const uint32_t index = path_to_index_.find(prims_, path);
  if (index == PathIndex::kNone) return false;

  // Unlink from parent (or the root list).
  size_t slash = path.find_last_of('/');
  if (slash == 0) {
    auto rit = std::find(root_indices_.begin(), root_indices_.end(), index);
    if (rit != root_indices_.end()) root_indices_.erase(rit);
  } else {
    const std::string parent_path = path.substr(0, slash);
    // (kNone is out of range, so prim() returns null for it.)
    if (PrimSpec* parent = prim(path_to_index_.find(prims_, parent_path))) {
      parent->remove_child_index(index);
    }
  }

  // Drop the whole subtree from the path index (iterative DFS; the specs stay
  // allocated but unreachable).
  std::vector<uint32_t> stack{index};
  while (!stack.empty()) {
    uint32_t cur = stack.back();
    stack.pop_back();
    const PrimSpec* p = prim(cur);
    if (!p) continue;
    path_to_index_.erase(prims_, p->path().str());
    for (uint32_t child : p->child_indices()) {
      stack.push_back(child);
    }
  }
  return true;
}

bool Layer::rename_prim_at_path(const std::string& path,
                                const std::string& new_name) {
  if (!IsValidIdentifier(new_name)) return false;
  ensure_path_index();
  if (path_to_index_.empty() && !prims_.empty()) {
    build_path_index();
  }
  const uint32_t index = path_to_index_.find(prims_, path);
  if (index == PathIndex::kNone) return false;
  const size_t slash = path.find_last_of('/');
  const std::string parent_path = path.substr(0, slash);
  const std::string new_path =
      (slash == 0 ? std::string("/") : parent_path + "/") + new_name;
  if (new_path == path) return true;
  if (path_to_index_.find(prims_, new_path) != PathIndex::kNone) return false;  // sibling collision

  // Rewrite the renamed prim and every descendant: their paths all share the
  // old prefix, which is replaced by the new one.
  std::vector<uint32_t> stack{index};
  while (!stack.empty()) {
    const uint32_t cur = stack.back();
    stack.pop_back();
    PrimSpec* p = prim(cur);
    if (!p) continue;
    const std::string old_str = p->path().str();
    const std::string new_str = new_path + old_str.substr(path.size());
    path_to_index_.erase(prims_, old_str);
    p->set_path(Path(new_str));
    path_to_index_.assign(prims_, cur);
    for (uint32_t child : p->child_indices()) stack.push_back(child);
  }
  prim(index)->set_name(new_name);
  return true;
}

void Layer::release_prims() {
  std::vector<PrimSpec>().swap(prims_);
  std::vector<uint32_t>().swap(root_indices_);
  path_to_index_ = PathIndex();
}

void Layer::finalize() {
  if (finalized_) return;

  // Build path-to-index map (or defer it to the first lookup).
  if (lazy_path_index_) {
    path_index_dirty_.store(true, std::memory_order_release);
  } else {
    build_path_index();
  }

  // Finalize each prim's properties (sort for binary search). Each prim's
  // sort orders only its own slots, so large layers (a composed stage) sort in
  // parallel with identical results. The 64k-prim threshold keeps ordinary
  // layers -- including per-worker layers finalized during a parallel scene
  // load -- on the serial path, avoiding nested thread fan-out.
#if defined(LIGHTUSD_ENABLE_THREAD)
  // (hardware_concurrency() reads sysfs on every call: ask only for a
  // layer large enough to split; parsers destroy many small fragments.)
  const size_t workers =
      prims_.size() < 65536
          ? 1
          : std::min<size_t>(std::max(1u, std::thread::hardware_concurrency()),
                             static_cast<size_t>(kMaxExecutionThreads));
  if (workers > 1) {
    std::vector<std::thread> pool;
    pool.reserve(workers);
    const size_t n = prims_.size();
    for (size_t t = 0; t < workers; ++t) {
      const size_t lo = n * t / workers;
      const size_t hi = n * (t + 1) / workers;
      pool.emplace_back([this, lo, hi]() {
        for (size_t i = lo; i < hi; ++i) prims_[i].finalize_properties();
      });
    }
    for (std::thread& th : pool) th.join();
  } else
#endif
  {
    for (auto& prim : prims_) {
      prim.finalize_properties();
    }
  }


  finalized_ = true;
}

const PrimSpec* Layer::prim(uint32_t index) const {
  if (index >= prims_.size()) return nullptr;
  return &prims_[index];
}

PrimSpec* Layer::prim(uint32_t index) {
  if (index >= prims_.size()) return nullptr;
  return &prims_[index];
}

const PrimSpec* Layer::prim_at_path(const Path& path) const {
  return prim_at_path(path.str());
}

const PrimSpec* Layer::prim_at_path(const std::string& path) const {
  ensure_path_index();
  return prim(path_to_index_.find(prims_, path));  // null for kNone
}

PrimSpec* Layer::prim_at_path_mutable(const std::string& path) {
  ensure_path_index();
  return prim(path_to_index_.find(prims_, path));  // null for kNone
}

uint32_t Layer::index_at_path(const std::string& path) const {
  ensure_path_index();
  return path_to_index_.find(prims_, path);
}

PrimSpec* Layer::prim_mutable(uint32_t index) {
  if (index >= prims_.size()) return nullptr;
  return &prims_[index];
}

std::vector<const PrimSpec*> Layer::children(uint32_t prim_index) const {
  std::vector<const PrimSpec*> result;
  const PrimSpec* p = prim(prim_index);
  if (!p) return result;

  const auto& indices = p->child_indices();
  result.reserve(indices.size());
  for (uint32_t idx : indices) {
    if (const PrimSpec* child = prim(idx)) {
      result.push_back(child);
    }
  }
  return result;
}

size_t Layer::memory_usage() const {
  size_t size = 0;
  auto add = [&size](size_t bytes) {
    size = safe::saturating_add(size, bytes);
  };
  const auto add_strings = [&add](const std::vector<std::string>& strings) {
    add(safe::saturating_mul(strings.capacity(), sizeof(std::string)));
    for (const std::string& text : strings) add(text.capacity());
  };
  const auto add_value = [&add](const Value& value) {
    add(value.heap_memory_usage());
  };
  std::vector<const Layer*> pending_layers{this};
  std::unordered_set<const Layer*> visited_layers;
  std::unordered_set<const std::vector<uint8_t>*> visited_import_assets;
  while (!pending_layers.empty()) {
    const Layer* layer = pending_layers.back();
    pending_layers.pop_back();
    if (!layer || !visited_layers.insert(layer).second) continue;
    add(sizeof(Layer));
    if (layer->meta_.imported_assets) {
      for (const auto& asset : layer->meta_.imported_assets->by_identifier) {
        add(asset.first.capacity());
        if (asset.second && visited_import_assets.insert(asset.second.get()).second)
          add(asset.second->size());
      }
    }

    // Each shared variant content Layer is charged once, even if multiple
    // options reference it or an authored graph points back to an ancestor.
    add(safe::saturating_mul(layer->prims_.capacity(), sizeof(PrimSpec)));
    for (const PrimSpec& prim : layer->prims_) {
      const size_t prim_bytes = prim.memory_usage();
      add(prim_bytes >= sizeof(PrimSpec) ? prim_bytes - sizeof(PrimSpec) : 0);
      std::vector<const PrimVariantSetData*> pending_sets;
      for (const PrimVariantSetData& set : prim.meta().variantSets())
        pending_sets.push_back(&set);
      while (!pending_sets.empty()) {
        const PrimVariantSetData* set = pending_sets.back();
        pending_sets.pop_back();
        for (const PrimVariantData& option : set->variants) {
          if (option.content) pending_layers.push_back(option.content.get());
          for (const PrimVariantSetData& nested : option.variantSets)
            pending_sets.push_back(&nested);
        }
      }
    }

    add(safe::saturating_mul(layer->root_indices_.capacity(), sizeof(uint32_t)));
    add(layer->path_to_index_.bytes());

    // Metadata. JSON import/export budgets must include retained dictionaries,
    // numeric arrays, ordering, and decodable extension payloads.
    const LayerMeta& meta = layer->meta_;
    for (const std::string* text : {&meta.defaultPrim, &meta.upAxis,
         &meta.doc, &meta.comment, &meta.owner, &meta.playbackMode,
         &meta.colorConfiguration, &meta.colorManagementSystem,
         &meta.renderSettingsPrimPath}) add(text->capacity());
    add_strings(meta.rootPrimOrder);
    add_strings(meta.subLayers);
    add(safe::saturating_mul(meta.subLayerOffsets.capacity(),
                             sizeof(std::pair<double, double>)));
    add(safe::saturating_mul(meta.relocates.capacity(),
                             sizeof(std::pair<std::string, std::string>)));
    for (const auto& relocate : meta.relocates) {
      add(relocate.first.capacity());
      add(relocate.second.capacity());
    }
    add_value(meta.customLayerData);
    add_value(meta.expressionVariables);
    add(safe::saturating_mul(meta.unknownMeta.capacity(),
                             sizeof(std::pair<std::string, std::string>)));
    for (const auto& entry : meta.unknownMeta) {
      add(entry.first.capacity());
      add(entry.second.capacity());
    }
    add(safe::saturating_mul(meta.unknownFields.capacity(),
                             sizeof(DecodedExtensionField)));
    for (const DecodedExtensionField& field : meta.unknownFields) {
      add(field.name.capacity());
      add(field.unregistered_source.capacity());
      if (field.int64_list_op) add(Int64ListOpsMemoryUsage(*field.int64_list_op));
      add_value(field.value);
    }
  }

  return size;
}

Layer::Stats Layer::stats() const {
  Stats s{};
  s.prim_count = prims_.size();
  s.root_count = root_indices_.size();

  for (const auto& prim : prims_) {
    s.total_properties += prim.properties().size();
    // Count time samples (simplified)
  }

  s.memory_bytes = memory_usage();
  return s;
}

// ============================================================
// LayerBuilder
// ============================================================

LayerBuilder::LayerBuilder(Layer& layer)
    : layer_(layer) {}

uint32_t LayerBuilder::FindExistingPrim(const std::string& path_str) {
  // Rebuild when the layer was mutated outside the builder (or on first use),
  // so the map can never disagree with the layer.
  if (!path_index_built_ || layer_.prim_count() != indexed_prim_count_) {
    path_index_.clear();
    path_index_.reserve(layer_.prim_count());
    for (size_t i = 0; i < layer_.prim_count(); ++i) {
      if (const PrimSpec* p = layer_.prim(static_cast<uint32_t>(i))) {
        // emplace, not operator[]: on a duplicate path keep the FIRST, which
        // is what the linear scan this replaces returned.
        path_index_.emplace(p->path().str(), static_cast<uint32_t>(i));
      }
    }
    indexed_prim_count_ = layer_.prim_count();
    path_index_built_ = true;
  }
  auto it = path_index_.find(path_str);
  return it == path_index_.end() ? UINT32_MAX : it->second;
}

uint32_t LayerBuilder::begin_prim(const std::string& name, const std::string& type_name,
                                   PrimSpecifier specifier) {
  PrimSpec spec(name, type_name);
  spec.set_specifier(specifier);

  // Build path based on parent stack
  std::string path_str;
  if (prim_stack_.empty()) {
    // Exact-size joins (`a + "/" + b` doubles its temporary; every prim keeps
    // its path). The prefix is empty for a real root.
    path_str.reserve(path_prefix_.size() + 1 + name.size());
    path_str.append(path_prefix_).append(1, '/').append(name);
  } else {
    // Get parent path
    const PrimSpec* parent = layer_.prim(prim_stack_.back());
    if (parent) {
      const std::string& pp = parent->path().str();
      path_str.reserve(pp.size() + 1 + name.size());
      path_str.append(pp).append(1, '/').append(name);
    } else {
      path_str = "/" + name;
    }
  }
  spec.set_path(Path(path_str));

  // Duplicate sibling name: re-open the existing prim instead of appending a
  // second spec with the same path. Two same-path specs corrupt a subsequent
  // crate write (pxr: "invalid specs: spec repeated") — pxr errors on the
  // duplicate at parse time; merging keeps the file loadable while staying
  // single-spec-per-path.
  const uint32_t existing = FindExistingPrim(path_str);
  if (existing != UINT32_MAX) {
    current_index_ = existing;
    if (!type_name.empty() && layer_.prim(existing)->type_name().empty()) {
      layer_.prim_mutable(existing)->set_type_name(type_name);
    }
    prim_stack_.push_back(current_index_);
    return current_index_;
  }

  current_index_ = layer_.add_prim(std::move(spec));

  // Set up parent-child relationship
  if (!prim_stack_.empty()) {
    layer_.set_parent(current_index_, prim_stack_.back());
  } else {
    layer_.add_root(current_index_);
  }

  // Keep the lookup map in step with the layer.
  path_index_.emplace(path_str, current_index_);
  indexed_prim_count_ = layer_.prim_count();

  // Push to stack
  prim_stack_.push_back(current_index_);

  return current_index_;
}

uint32_t LayerBuilder::define_prim(const std::string& name,
                                   const std::string& type_name,
                                   PrimSpecifier specifier, std::string* err) {
  if (!IsValidIdentifier(name)) {
    if (err) *err = "Not a valid prim name: " + name;
    return UINT32_MAX;
  }
  return begin_prim(name, type_name, specifier);
}

void LayerBuilder::end_prim() {
  if (!prim_stack_.empty()) {
    prim_stack_.pop_back();
  }
  current_index_ = prim_stack_.empty() ? UINT32_MAX : prim_stack_.back();
}

PrimSpec* LayerBuilder::current() {
  if (current_index_ == UINT32_MAX) return nullptr;
  return layer_.prim(current_index_);
}

void LayerBuilder::add_property(const std::string& name, Value value, uint16_t flags) {
  if (PrimSpec* p = current()) {
    p->add_property(name, std::move(value), flags);
  }
}

void LayerBuilder::add_time_sample(const std::string& prop_name, double time,
                                   Value value, bool dedup) {
  // Authoring boundary (see PrimSpec::add_property): keep the name a valid
  // (possibly namespaced) identifier so API scenes stay round-trippable.
  if (!IsValidNamespacedIdentifier(prop_name)) return;
  if (PrimSpec* p = current()) {
    PropNameId name_id = GetPropNameTable().intern(prop_name);

    // First, add the time sample (stores the value and records time)
    TypeId type_id = value.type_id();
    bool is_array = value.is_array();
    p->add_time_sample(name_id, time, std::move(value), dedup);

    // Ensure property slot exists with the time-sampled flag set.
    const PropSlot* existing = p->property(name_id);
    if (!existing) {
      // Create property slot for this time-sampled property
      uint16_t flags = PropSlot::kFlagTimeSampled;
      if (is_array) {
        flags |= PropSlot::kFlagArray;
      }
      // Add slot with type info but no default value
      p->add_property_slot(name_id, type_id, flags);
    } else {
      // The attribute was already declared (e.g. a `<type> <name> ( meta )` line
      // before its `.timeSamples`): OR the flag onto the existing slot, else the
      // writer never emits the samples and they are silently lost on roundtrip.
      p->mark_property_time_sampled(name_id);
    }
  }
}

void LayerBuilder::add_relationship(const std::string& name, const Path& target) {
  if (PrimSpec* p = current()) {
    p->add_relationship(name, target);
  }
}

void LayerBuilder::add_connection(const std::string& name, const Path& target) {
  if (PrimSpec* p = current()) {
    const PropNameId name_id = GetPropNameTable().intern(name);
    if (!p->property(name_id)) {
      // A connection-only attribute still needs a property slot. Without it,
      // composition and crate serialization never visit the connection map.
      // Callers with a more specific type may declare the slot first.
      p->add_property_slot(name_id, TypeId::Token,
                           PropSlot::kFlagConnection);
    }
    p->add_connection(name, target);
  }
}

void LayerBuilder::set_active(bool active) {
  if (PrimSpec* p = current()) {
    p->meta().active = active;
  }
}

void LayerBuilder::set_hidden(bool hidden) {
  if (PrimSpec* p = current()) {
    p->meta().hidden = hidden;
  }
}

void LayerBuilder::finalize() {
  layer_.finalize();
}

// ---------------------------------------------------------------------------
// Inline method bodies moved out of the header so units that include it do
// not re-parse them.
// ---------------------------------------------------------------------------
const std::vector<uint32_t>& Layer::root_indices() const { return root_indices_; }
void Layer::set_root_indices(std::vector<uint32_t>&& idx) {
    root_indices_ = std::move(idx);
  }
const std::vector<PrimSpec>& Layer::prims() const { return prims_; }
size_t Layer::prim_count() const { return prims_.size(); }
const LayerMeta& Layer::meta() const { return meta_; }
LayerMeta& Layer::meta() { return meta_; }
double Layer::effective_timeCodesPerSecond() const {
    if (meta_.timeCodesPerSecond_set) return meta_.timeCodesPerSecond;
    if (meta_.framesPerSecond_set) return meta_.framesPerSecond;
    return 24.0;
  }
bool LayerBuilder::contains_path(const std::string& path_str) {
    return FindExistingPrim(path_str) != UINT32_MAX;
  }
void LayerBuilder::set_path_prefix(std::string prefix) { path_prefix_ = std::move(prefix); }

}  // namespace lightusd
