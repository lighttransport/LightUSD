// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#include "crate-writer-internal.hh"

namespace lightusd {

void CrateWriter::Impl::WriteCompressedBytes(StreamWriter& out, const uint8_t* data,
                                   size_t size) {
  const bool compressed = CompressCrateBlobTo(data, size,
      [&out](const uint8_t* encoded, size_t encoded_size) {
        out.write_u64(encoded_size);
        out.write_bytes(encoded, encoded_size);
      });
  if (!compressed) {
    // Fall back to storing uncompressed.
    out.write_u64(size);
    if (size) out.write_bytes(data, size);
  }
}

void CrateWriter::Impl::WriteCompressedDeltaU32(StreamWriter& out, const uint32_t* vals,
                                size_t count) {
  // Medium structural columns otherwise use the C encoder's full delta
  // array and worst-case output scratch. Select exact-size encoding for
  // memory-saving writes too, below its normal large-column threshold.
  const bool exact = count >= kMinLowMemoryDeltaCount &&
      (serial_sections_ || options_.spill_columns_bytes != 0);
  std::vector<uint8_t> delta = exact
      ? EncodeDeltaU32Projected(count, [vals](size_t i) { return vals[i]; })
      : EncodeDeltaU32(vals, count);
  WriteCompressedBytes(out, delta.data(), delta.size());
}

void CrateWriter::Impl::WriteBootstrap(int64_t toc_offset) {
  // Bootstrap is exactly 64 bytes: [ident(8)][version(8)][tocOffset(8)][reserved(40)]
  size_t pos = 0;
  std::memcpy(buffer_.data() + pos, kCrateMagic, 8); pos += 8;
  buffer_[pos++] = options_.version_major;
  buffer_[pos++] = std::max(options_.version_minor, required_version_minor_);
  buffer_[pos++] = options_.version_patch;
  buffer_[pos++] = 0; // pad
  buffer_[pos++] = 0; buffer_[pos++] = 0;
  buffer_[pos++] = 0; buffer_[pos++] = 0; // total 8 bytes for version
  writer_.patch_u64(pos, static_cast<uint64_t>(toc_offset)); pos += 8;
  // Reserved padding to 64 bytes
  while (pos < 64) buffer_[pos++] = 0;
}

void CrateWriter::Impl::BuildTokensSectionPayload(std::vector<uint8_t>* payload) {
  StreamWriter out(*payload);
  // Build uncompressed token data: concatenated null-terminated strings
  std::vector<uint8_t> raw;
  size_t total = 0;
  for (const auto& token : tokens_) total += token.size() + 1;
  raw.reserve(total);  // avoid incremental reallocations
  for (const auto& token : tokens_) {
    raw.insert(raw.end(), token.begin(), token.end());
    raw.push_back(0);  // null terminator
  }

  out.write_u64(tokens_.size());
  out.write_u64(raw.size());  // uncompressed_size

  if (raw.empty()) {
    out.write_u64(0);  // compressed_size = 0
    return;
  }
  WriteCompressedBytes(out, raw.data(), raw.size());
}

bool CrateWriter::Impl::BuildFieldsSectionPayload(std::vector<uint8_t>* payload,
                                 std::string* error) {
  StreamWriter out(*payload);
  uint64_t num_fields = fields_.size();
  out.write_u64(num_fields);

  // Map spilled input directly for the unchanged codecs. Finish the token
  // input before preparing reps, so both reconstructed columns never have
  // to coexist when a mapping is unavailable.
  SpillVec<uint32_t>::ReadView tokens;
  if (!fields_.tokens.ResolveReadOnly(&tokens, error)) {
    return false;
  }

  // Encode the retained token column directly (delta + LZ4).
  WriteCompressedDeltaU32(out, tokens.data(), num_fields);
  tokens.Reset();

  // Write compressed value reps (TfFastCompression LZ4 format)
  size_t value_rep_bytes = 0;
  if (!safe::mul(static_cast<size_t>(num_fields), size_t(8), &value_rep_bytes)) {
    *error = "Field value-rep byte size overflow";
    return false;
  }
  static_assert(sizeof(ValueRep) == sizeof(uint64_t) &&
                    std::is_trivially_copyable<ValueRep>::value,
                "ValueRep must retain its raw 64-bit object representation");
  SpillVec<ValueRep>::ReadView reps;
  if (!fields_.reps.ResolveReadOnly(&reps, error)) return false;
  WriteCompressedBytes(out,
      reinterpret_cast<const uint8_t*>(reps.data()), value_rep_bytes);
  return true;
}

void CrateWriter::Impl::BuildFieldsetsSectionPayload(std::vector<uint8_t>* payload) {
  StreamWriter out(*payload);
  // The construction pass already retains indices and sentinels in exactly
  // this order. Compress in place without a second full-size flat copy.
  SpillVec<uint32_t>::ReadView flat;
  {
    std::string resolve_error;
    if (!flat_fieldsets_.ResolveReadOnly(&flat, &resolve_error)) {
      // The writer-level spill I/O flag aborts the finish; leave the
      // payload incomplete rather than corrupt the shared result from this
      // thread.
      return;
    }
  }
  const uint64_t flat_count = flat_fieldsets_.size();
  out.write_u64(flat_count);
  // Use Usd_IntegerCompression (delta + LZ4)
  WriteCompressedDeltaU32(out, flat.data(), static_cast<size_t>(flat_count));
}

bool CrateWriter::Impl::PathRecRankLess(uint32_t ia, uint32_t ib) const {
  const PathRec& a = paths_[ia];
  const PathRec& b = paths_[ib];
  const size_t la = a.stem().size() + (a.name().empty() ? 0 : 1 + a.name().size());
  const size_t lb = b.stem().size() + (b.name().empty() ? 0 : 1 + b.name().size());
  auto at = [](const PathRec& r, size_t k) -> unsigned char {
    if (k < r.stem().size()) return static_cast<unsigned char>(r.stem()[k]);
    if (k == r.stem().size()) return static_cast<unsigned char>('.');
    return static_cast<unsigned char>(r.name()[k - r.stem().size() - 1]);
  };
  const uint32_t* rank = PathCharRank();
  const size_t n = (std::min)(la, lb);
  for (size_t k = 0; k < n; ++k) {
    const unsigned char ca = at(a, k);
    const unsigned char cb = at(b, k);
    if (ca != cb) return rank[ca] < rank[cb];
  }
  return la < lb;
}

bool CrateWriter::Impl::BuildPathsSectionPayload(
      std::vector<uint8_t>* payload, bool* missing_parent,
      const std::function<void()>& before_tokens) {
  StreamWriter out(*payload);
  // The compressed path tree is the pre-order of all paths sorted by their
  // full text under PathCharRank (`/` < `.` < name characters). That order
  // is derived here from the path table's (stem, name) split without
  // building or globally sorting full path strings: every path's parent is
  // looked up (all ancestors exist; see SynthesizeAncestorPaths), each
  // parent's children are sorted -- child prims ("<p>/<elem>") before
  // properties ("<p>.<name>"), each by element text -- and the tree is
  // walked depth-first. Children of the root "/" (whose child texts do not
  // extend it with a separator) and parentless paths compare full texts.
  //
  // The empty path (SdfPath(), interned for a relocate-to-nothing target
  // `</a>: <>`) must NOT be encoded as a PATHS tree node: pxr excludes it
  // ("we do not write out the empty path", crateFile.cpp) and a real node
  // for it makes pxr reject the whole crate ("spec has empty path"). Keep it
  // in total_paths so its index stays valid; the reader leaves an unencoded
  // index as the empty path, matching pxr.
  const size_t N = paths_.size();
  constexpr uint32_t kNoNode = 0xFFFFFFFF;
  // Per-record state, kept to ~21 bytes per path at the peak (61.8M paths
  // on full-LOD benchmark scene, built concurrently with the other sections): the
  // element is an offset into the record's stem (a property's element is
  // its name), flags share one byte, and every array is released as soon
  // as the next step no longer reads it.
  // kTargetAttr: `.e` below a relationship target (`/A.r[/B].e`). OpenUSD
  // writes such an element with its dot and not as a prim property.
  enum : uint8_t { kEncoded = 1, kProp = 2, kRoot = 4, kSibling = 8,
                   kTargetAttr = 32 };
  std::vector<uint32_t> parent(N, kNoNode);
  std::vector<uint32_t> elem_off(N, 0);
  std::vector<uint8_t> flags(N, uint8_t{0});
  auto elem_of = [&](size_t i) -> std::string_view {
    const PathRec& r = paths_[i];
    if (flags[i] & (kProp | kTargetAttr)) return r.name();
    return std::string_view(r.stem()).substr(elem_off[i]);
  };
  // Parent/element per record: FindPath is a read-only probe, so slices run
  // concurrently (each with its own last-stem cache; the cache only skips a
  // repeated lookup of the same stem, so the results are identical).
  std::vector<size_t> slice_paths(static_cast<size_t>(ResolveThreads()) + 1, 0);
  std::atomic<bool> parent_miss{false};
  ParallelRanges(N, 100000, [&](size_t t, size_t lo, size_t hi) {
    size_t count = 0;
    std::string_view cached_prop_stem;
    uint32_t cached_prop_parent = kNoNode;
    for (size_t i = lo; i < hi; ++i) {
      const PathRec& r = paths_[i];
      if (r.stem().empty() && r.name().empty()) continue;
      flags[i] = kEncoded;
      ++count;
      if (!r.name().empty()) {
        flags[i] |= !r.stem().empty() && r.stem().back() == ']'
                        ? kTargetAttr : kProp;
        if (!r.stem().empty()) {
          if (r.stem() != cached_prop_stem || cached_prop_parent == kNoNode) {
            cached_prop_parent = FindPath(r.stem());
            cached_prop_stem = r.stem();
          }
          parent[i] = cached_prop_parent;
          if (cached_prop_parent == kNoNode && r.stem() != "/")
            parent_miss.store(true, std::memory_order_relaxed);
        }
        continue;
      }
      if (r.stem() == "/") {
        flags[i] |= kRoot;
        continue;
      }
      const size_t target = TargetElemPos(r.stem());
      if (target != std::string_view::npos) {
        elem_off[i] = static_cast<uint32_t>(target);
        parent[i] = FindPath(r.stem().substr(0, target));
        if (parent[i] == kNoNode)
          parent_miss.store(true, std::memory_order_relaxed);
        continue;
      }
      const size_t sl = r.stem().rfind('/');
      if (sl == std::string_view::npos) continue;  // relative: parentless
      elem_off[i] = static_cast<uint32_t>(sl + 1);
      parent[i] =
          FindPath(sl == 0 ? std::string_view("/") : r.stem().substr(0, sl));
      if (parent[i] == kNoNode && sl != 0)
        parent_miss.store(true, std::memory_order_relaxed);
    }
    slice_paths[t] = count;
  });
  if (missing_parent) {
    *missing_parent = parent_miss.load();
    if (*missing_parent) return true;
  }
  size_t num_paths = 0;
  for (size_t c : slice_paths) num_paths += c;

  // Write total paths count AND encoded tree nodes count
  uint64_t total_paths = static_cast<uint64_t>(N);
  out.write_u64(total_paths);
  out.write_u64(static_cast<uint64_t>(num_paths));

  if (num_paths == 0) {
    // No paths other than root, write empty arrays
    std::vector<uint8_t> empty_delta = EncodeDeltaU32(nullptr, 0);
    CompressResult empty_cr = CompressCrateBlob(empty_delta.data(), empty_delta.size());
    out.write_u64(empty_cr.data.size());
    out.write_bytes(empty_cr.data.data(), empty_cr.data.size());
    out.write_u64(empty_cr.data.size());
    out.write_bytes(empty_cr.data.data(), empty_cr.data.size());
    out.write_u64(empty_cr.data.size());
    out.write_bytes(empty_cr.data.data(), empty_cr.data.size());
    return true;
  }

  // Depth-first pre-order of the encoded nodes, plus subtree sizes; the
  // children lists (CSR, slot 0 = parentless nodes, in table order) and the
  // parent links die with this block.
  std::vector<uint32_t> order;
  std::vector<uint32_t> subtree(N, 1);
  {
    // Children lists (CSR). Counting and scattering run in parallel; the
    // order inside a list is irrelevant because every list is sorted below
    // by a total order (siblings have distinct elements).
    std::vector<uint32_t> child_off(N + 2, 0);
    ParallelRanges(N, 1000000, [&](size_t, size_t lo, size_t hi) {
      for (size_t i = lo; i < hi; ++i) {
        if (!(flags[i] & kEncoded)) continue;
        FetchAddRelaxed(
            &child_off[(parent[i] == kNoNode ? 0 : size_t(parent[i]) + 1) + 1],
            1u);
      }
    });
    for (size_t k = 0; k + 1 < child_off.size(); ++k) {
      child_off[k + 1] += child_off[k];
    }
    std::vector<uint32_t> children(num_paths);
    {
      std::vector<uint32_t> cursor(child_off.begin(), child_off.end() - 1);
      ParallelRanges(N, 1000000, [&](size_t, size_t lo, size_t hi) {
        for (size_t i = lo; i < hi; ++i) {
          if (!(flags[i] & kEncoded)) continue;
          const size_t list = parent[i] == kNoNode ? 0 : size_t(parent[i]) + 1;
          children[FetchAddRelaxed(&cursor[list], 1u)] =
              static_cast<uint32_t>(i);
        }
      });
    }
    auto sort_list = [&](size_t list) {
      auto first = children.begin() + child_off[list];
      auto last = children.begin() + child_off[list + 1];
      if (last - first < 2) return;
      const bool full_text = (list == 0) || (flags[list - 1] & kRoot);
      if (full_text) {
        std::sort(first, last, [&](uint32_t a, uint32_t b) {
          return PathRecRankLess(a, b);
        });
      } else {
        std::sort(first, last, [&](uint32_t a, uint32_t b) {
          const bool pa = (flags[a] & kProp) != 0, pb = (flags[b] & kProp) != 0;
          if (pa != pb) return pa < pb;
          return RankLess(elem_of(a), elem_of(b));
        });
      }
    };
    const size_t num_lists = N + 1;
    bool sorted_lists = false;
#if defined(LIGHTUSD_ENABLE_THREAD)
    const int nthreads = ResolveThreads();
    if (nthreads > 1 && num_paths >= 200000) {
      // Lists are disjoint slices; a strided split balances large parents.
      std::vector<std::thread> pool;
      pool.reserve(static_cast<size_t>(nthreads));
      for (int t = 0; t < nthreads; ++t) {
        pool.emplace_back([&, t] {
          for (size_t list = static_cast<size_t>(t); list < num_lists;
               list += static_cast<size_t>(nthreads)) {
            sort_list(list);
          }
        });
      }
      for (auto& th : pool) th.join();
      sorted_lists = true;
    }
#endif
    if (!sorted_lists) {
      for (size_t list = 0; list < num_lists; ++list) sort_list(list);
    }

    // (list, next pos, pre-order position of the list's owner): a node's
    // subtree size is known when its list is exhausted.
    struct Frame {
      uint32_t list, next, pos;
    };
    bool walked = false;
#if defined(LIGHTUSD_ENABLE_THREAD)
    if (nthreads > 1 && num_paths >= (size_t(1) << 20)) {
      // Large trees: split the walk at a frontier of subtree roots (whole
      // levels expanded while fewer than 65536 have children). Their sizes are
      // counted in parallel, a serial walk of the levels above places each
      // frontier subtree in the pre-order, and the subtrees are then walked
      // in parallel into their slots. Same order, sizes and sibling flags.
      constexpr uint8_t kTask = 16;
      // Only nodes with children count (property leaves would fill a level
      // long before a deep subtree is split); leaves above the frontier are
      // emitted by the top walk.
      std::vector<uint32_t> tasks;
      auto add_inner = [&](uint32_t list, std::vector<uint32_t>* to) {
        for (uint32_t k = child_off[list]; k < child_off[list + 1]; ++k) {
          const uint32_t node = children[k];
          if (child_off[node + 1] < child_off[node + 2]) to->push_back(node);
        }
      };
      add_inner(0, &tasks);
      for (int depth = 0; depth < 64 && tasks.size() < 65536; ++depth) {
        std::vector<uint32_t> next;
        for (uint32_t node : tasks) add_inner(node + 1, &next);
        if (next.empty()) break;
        tasks.swap(next);
      }
      for (size_t k = 0; k < tasks.size(); ++k) {
        flags[tasks[k]] |= kTask;
        subtree[tasks[k]] = static_cast<uint32_t>(k);  // task index until placed
      }
      std::vector<uint32_t> task_size(tasks.size(), 0), task_pos(tasks.size(), 0);
      auto run_tasks = [&](auto&& fn) {
        std::atomic<size_t> next_task{0};
        std::vector<std::thread> pool;
        pool.reserve(static_cast<size_t>(nthreads));
        for (int t = 0; t < nthreads; ++t)
          pool.emplace_back([&] {
            for (size_t k; (k = next_task.fetch_add(1, std::memory_order_relaxed)) <
                           tasks.size();)
              fn(k);
          });
        for (auto& th : pool) th.join();
      };
      run_tasks([&](size_t k) {
        std::vector<uint32_t> st{tasks[k]};
        uint32_t count = 0;
        while (!st.empty()) {
          const uint32_t node = st.back();
          st.pop_back();
          ++count;
          st.insert(st.end(), children.begin() + child_off[node + 1],
                    children.begin() + child_off[node + 2]);
        }
        task_size[k] = count;
      });
      order.resize(num_paths);
      uint32_t cursor = 0;
      std::vector<Frame> stack;
      stack.push_back({0u, child_off[0], 0u});
      while (!stack.empty()) {
        Frame& top = stack.back();
        if (top.next >= child_off[top.list + 1]) {
          if (top.list != 0) subtree[top.list - 1] = cursor - top.pos;
          stack.pop_back();
          continue;
        }
        const uint32_t node = children[top.next++];
        if (top.next < child_off[top.list + 1]) flags[node] |= kSibling;
        const uint32_t pos = cursor;
        if (flags[node] & kTask) {
          const uint32_t k = subtree[node];
          task_pos[k] = pos;
          subtree[node] = task_size[k];
          cursor += task_size[k];
          continue;
        }
        order[cursor++] = node;
        const uint32_t list = node + 1;
        if (child_off[list] < child_off[list + 1]) {
          stack.push_back({list, child_off[list], pos});
        }
      }
      run_tasks([&](size_t k) {
        const uint32_t root = tasks[k];
        uint32_t c = task_pos[k];
        order[c++] = root;
        std::vector<Frame> st;
        if (child_off[root + 1] < child_off[root + 2])
          st.push_back({root + 1, child_off[root + 1], task_pos[k]});
        while (!st.empty()) {
          Frame& top = st.back();
          if (top.next >= child_off[top.list + 1]) {
            subtree[top.list - 1] = c - top.pos;
            st.pop_back();
            continue;
          }
          const uint32_t node = children[top.next++];
          if (top.next < child_off[top.list + 1]) flags[node] |= kSibling;
          const uint32_t pos = c;
          order[c++] = node;
          const uint32_t list = node + 1;
          if (child_off[list] < child_off[list + 1]) {
            st.push_back({list, child_off[list], pos});
          }
        }
      });
      order.resize(cursor);
      walked = true;
    }
#endif
    if (!walked) {
    order.reserve(num_paths);
    std::vector<Frame> stack;
    stack.push_back({0u, child_off[0], 0u});
    while (!stack.empty()) {
      Frame& top = stack.back();
      if (top.next >= child_off[top.list + 1]) {
        if (top.list != 0)
          subtree[top.list - 1] =
              static_cast<uint32_t>(order.size() - top.pos);
        stack.pop_back();
        continue;
      }
      const uint32_t node = children[top.next++];
      if (top.next < child_off[top.list + 1]) flags[node] |= kSibling;
      const uint32_t pos = static_cast<uint32_t>(order.size());
      order.push_back(node);
      const uint32_t list = node + 1;
      if (child_off[list] < child_off[list + 1]) {
        stack.push_back({list, child_off[list], pos});
      }
    }
    }
  }
  std::vector<uint32_t>().swap(parent);

  // Build 3 columns: path indices (the pre-order itself), element token
  // indices (negated for a property), jump indices:
  //   jump  > 0 : child (next node) AND sibling (at +jump = subtree size)
  //   jump == 0 : sibling only;  -1: child only;  -2: leaf
  // On large memory-saving writes, reuse the node-indexed offset/subtree
  // arrays for tokens/jumps. Their original entries are dead after this
  // node's token lookup and jump calculation; no node reads another node's
  // entry here. Projecting through order avoids two full preorder copies.
  // Keep small/default writes on the existing contiguous codec path.
  const bool project_paths = num_paths >= kMinLowMemoryDeltaCount &&
      (serial_sections_ || options_.spill_columns_bytes != 0);
  std::vector<uint32_t> element_tokens(project_paths ? 0 : order.size());
  std::vector<uint32_t> jump_indices(project_paths ? 0 : order.size());
  auto& token_nodes = project_paths ? elem_off : element_tokens;
  auto& jump_nodes = project_paths ? subtree : jump_indices;
  // Every element token was registered by RegisterPathElementTokens before
  // TOKENS was built, so the slices only look tokens up (the table is read
  // concurrently by the TOKENS payload build). A miss cannot be encoded.
  std::atomic<bool> token_miss{false};
  if (before_tokens) before_tokens();
  auto build_nodes = [&](size_t lo, size_t hi) {
    for (size_t k = lo; k < hi; ++k) {
      const uint32_t node = order[k];
      const bool root = (flags[node] & kRoot) != 0;
      const std::string_view tok_text = root ? std::string_view() : elem_of(node);
      auto it = (flags[node] & kTargetAttr)
                    ? token_to_index_.find("." + std::string(tok_text))
                    : token_to_index_.find(tok_text);
      if (it == token_to_index_.end()) {
        token_miss.store(true, std::memory_order_relaxed);
        return;
      }
      const uint32_t tok_id = it->second;
      int32_t tok = static_cast<int32_t>(tok_id);
      // Property element tokens are negated (pxr's is_property marker).
      if (!root && (flags[node] & kProp)) tok = -tok;
      const size_t column_index = project_paths ? node : k;
      token_nodes[column_index] = static_cast<uint32_t>(tok);
      const bool has_child = subtree[node] > 1;
      const bool has_sibling = (flags[node] & kSibling) != 0;
      int32_t jump;
      if (has_sibling && has_child) {
        jump = static_cast<int32_t>(subtree[node]);
      } else if (has_sibling) {
        jump = 0;
      } else if (has_child) {
        jump = -1;
      } else {
        jump = -2;
      }
      jump_nodes[column_index] = static_cast<uint32_t>(jump);
    }
  };
  ParallelRanges(order.size(), 100000, [&](size_t, size_t lo, size_t hi) {
    build_nodes(lo, hi);
  });
  if (token_miss.load()) return false;
  std::vector<uint8_t>().swap(flags);

  if (project_paths) {
    // All lookups and node mutations have joined. Codec accessors may now
    // revisit entries concurrently, but see only immutable scalar columns.
    // Serialize these columns to bound codec scratch in the low-memory path.
    // Use exact-size encoding for the preorder too, including columns
    // below the contiguous encoder's large-input threshold.
    WriteCompressedProjectedU32(out, order.size(), [&](size_t k) {
      return order[k];
    });
    WriteCompressedProjectedU32(out, order.size(), [&](size_t k) {
      return elem_off[order[k]];
    });
    std::vector<uint32_t>().swap(elem_off);
    WriteCompressedProjectedU32(out, order.size(), [&](size_t k) {
      return subtree[order[k]];
    });
    return true;
  }
  std::vector<uint32_t>().swap(subtree);
  std::vector<uint32_t>().swap(elem_off);

  // Write 3 compressed arrays using Usd_IntegerCompression (delta + LZ4),
  // each released once written.
  const size_t num_nodes = order.size();
#if defined(LIGHTUSD_ENABLE_THREAD)
  if (num_nodes >= (size_t(1) << 20) && ResolveThreads() > 1) {
    // The three columns compress independently (LZ4 is single-threaded per
    // blob); append them in order.
    std::vector<uint8_t> col[3];
    const uint32_t* data[3] = {order.data(), element_tokens.data(),
                               jump_indices.data()};
    auto compress = [&](int c) {
      StreamWriter w(col[c]);
      WriteCompressedDeltaU32(w, data[c], num_nodes);
    };
    std::thread t1(compress, 1), t2(compress, 2);
    compress(0);
    t1.join();
    t2.join();
    for (const auto& bytes : col) out.write_bytes(bytes.data(), bytes.size());
    return true;
  }
#endif
  WriteCompressedDeltaU32(out, order.data(), num_nodes);
  std::vector<uint32_t>().swap(order);
  WriteCompressedDeltaU32(out, element_tokens.data(), num_nodes);
  std::vector<uint32_t>().swap(element_tokens);
  WriteCompressedDeltaU32(out, jump_indices.data(), num_nodes);
  return true;
}

void CrateWriter::Impl::BuildSpecsSectionPayload(std::vector<uint8_t>* payload) {
  StreamWriter out(*payload);
  uint64_t num_specs = specs_.size();
  out.write_u64(num_specs);

  // Read spilled specs/offsets through file-backed views without allocating
  // a second full-size input array. Single resident chunks keep the alias path.
  SpillVec<CrateSpec>::ReadView spec_view;
  SpillVec<uint32_t>::ReadView fs_view;
  {
    std::string resolve_error;
    if (!specs_.ResolveReadOnly(&spec_view, &resolve_error)) {
      return;  // io flag aborts below
    }
  }
  const CrateSpec* spec_arr = spec_view.data();

  // Project directly from the immutable spec view. The delta encoder sizes
  // its output before filling it, without a full u32 projection or delta
  // scratch array. Keep fieldset offsets live only for their own column.
  WriteCompressedProjectedU32(out, num_specs, [spec_arr](size_t i) {
    return spec_arr[i].path_index.value;
  });

  // Offsets were recorded when each fieldset was appended.
  {
    std::string resolve_error;
    if (!fieldset_offsets_.ResolveReadOnly(&fs_view, &resolve_error)) return;
  }
  const uint32_t* fs_off = fs_view.data();
  const size_t fs_count = fieldset_offsets_.size();
  WriteCompressedProjectedU32(out, num_specs, [spec_arr, fs_off, fs_count](size_t i) {
    // Convert fieldset number → flat array offset
    uint32_t fs_num = spec_arr[i].fieldset_index.value;
    return (fs_num < fs_count) ? fs_off[fs_num] : 0;
  });
  fs_view.Reset();

  WriteCompressedProjectedU32(out, num_specs, [spec_arr](size_t i) {
    return static_cast<uint32_t>(spec_arr[i].spec_type);
  });
}

void CrateWriter::Impl::_PatchTimeSamplesBlock(uint64_t data_idx) {
  // Indirection format header:
  // [i64 fwd1=8][ValueRep times_rep][i64 fwd2=8][u64 count][ValueRep values[N]]
  // times_rep.payload and values[i].payload are block indices to patch to abs offsets.
  if (data_idx >= value_data_.size()) return;
  DataBlock& block = value_data_[data_idx];
  if (block.data.size() < 32) return; // minimum: 2*i64 + 1*u64 + times_rep

  // Patch times_rep at offset 8
  uint64_t vrep_raw;
  std::memcpy(&vrep_raw, block.data.data() + 8, 8);
  {
    ValueRep vrep(vrep_raw);
    if (!vrep.is_inlined()) {
      uint64_t payload = vrep.payload();
      if (payload != 0 && payload < value_offsets_.size()) {
        uint64_t abs_offset = value_start_offset_ + value_offsets_[static_cast<size_t>(payload)];
        vrep_raw = ValueRep::Make(vrep.type_id(), abs_offset,
                                   vrep.is_array(), false,
                                   vrep.is_compressed()).raw();
        std::memcpy(block.data.data() + 8, &vrep_raw, 8);
      }
    }
  }

  // Read num_values at offset 24
  uint64_t num_samples;
  std::memcpy(&num_samples, block.data.data() + 24, 8);
  if (num_samples == 0) return;

  // Patch each sample ValueRep starting at offset 32
  for (size_t i = 0; i < num_samples; i++) {
    size_t voff = 32 + i * 8;
    if (voff + 8 > block.data.size()) break;

    std::memcpy(&vrep_raw, block.data.data() + voff, 8);
    ValueRep vrep(vrep_raw);
    if (vrep.is_inlined()) continue;

    uint64_t payload = vrep.payload();
    if (payload != 0 && payload < value_offsets_.size()) {
      uint64_t abs_offset = value_start_offset_ + value_offsets_[static_cast<size_t>(payload)];
      vrep_raw = ValueRep::Make(vrep.type_id(), abs_offset,
                                 vrep.is_array(), false,
                                 vrep.is_compressed()).raw();
      std::memcpy(block.data.data() + voff, &vrep_raw, 8);
    }
  }
}

void CrateWriter::Impl::_PatchDictBlock(uint64_t data_idx) {
  if (data_idx >= value_data_.size()) return;
  DataBlock& block = value_data_[data_idx];
  if (block.data.size() < 8) return;
  uint64_t count;
  std::memcpy(&count, block.data.data(), 8);
  for (uint64_t i = 0; i < count; ++i) {
    const size_t voff = 8 + static_cast<size_t>(i) * 20 + 12;
    if (voff + 8 > block.data.size()) break;
    uint64_t vrep_raw;
    std::memcpy(&vrep_raw, block.data.data() + voff, 8);
    ValueRep vrep(vrep_raw);
    if (vrep.is_inlined()) continue;
    uint64_t payload = vrep.payload();
    if (payload != 0 && payload < value_offsets_.size()) {
      uint64_t abs_offset =
          value_start_offset_ + value_offsets_[static_cast<size_t>(payload)];
      vrep_raw = ValueRep::Make(vrep.type_id(), abs_offset, vrep.is_array(),
                                false, vrep.is_compressed()).raw();
      std::memcpy(block.data.data() + voff, &vrep_raw, 8);
    }
  }
}

void CrateWriter::Impl::_PatchEmbeddedValueReps(DataBlock* block) {
  if (!block) return;
  for (size_t offset : block->embedded_value_rep_offsets) {
    if (offset + 8 > block->data.size()) continue;
    uint64_t raw = 0;
    std::memcpy(&raw, block->data.data() + offset, 8);
    ValueRep rep(raw);
    if (rep.is_inlined()) continue;
    const uint64_t payload = rep.payload();
    if (payload == 0 || payload >= value_offsets_.size()) continue;
    const uint64_t absolute =
        value_start_offset_ + value_offsets_[static_cast<size_t>(payload)];
    raw = ValueRep::Make(rep.type_id(), absolute, rep.is_array(), false,
                         rep.is_compressed()).raw();
    std::memcpy(block->data.data() + offset, &raw, 8);
  }
}

uint64_t CrateWriter::Impl::ComputeValueLayoutAndPatch() {
  // The VALUE section layout: [Block0][Block1]... each block is raw bytes.
  // Field ValueReps with is_inlined==false hold the offset from the START OF
  // VALUE SECTION to the block's data. Align each block to 8 bytes for
  // memory-mapped zero-copy reads.
  value_offsets_.resize(value_data_.size());
  uint64_t current_offset = 0;
  for (size_t i = 0; i < value_data_.size(); ++i) {
    if (current_offset % 8 != 0) {
      current_offset += 8 - (current_offset % 8);
    }
    value_offsets_[i] = current_offset;
    current_offset += value_data_[i].size();
  }

  // Patch all field ValueReps with actual file offsets (absolute). The
  // columns are chunked containers; spill is inactive on this (non-stream)
  // path, but iterate through chunks regardless of layout.
  fields_.reps.ForEachMut([&](ValueRep& field) {
    if (field.is_inlined()) return;

    CrateTypeId type = field.type_id();
    uint64_t data_idx = field.payload();

    // payload 0 (non-inlined) is the empty-array marker (block 0 is reserved
    // and never referenced) — leave it as 0 so it is not relocated.
    if (data_idx == 0) return;

    if (data_idx < value_data_.size() && data_idx < value_offsets_.size()) {
      uint64_t offset = value_start_offset_ + value_offsets_[data_idx];
      field = ValueRep::Make(type, offset,
                             field.is_array(), false,
                             field.is_compressed(),
                             field.is_array_edit());
    }
    // Patch embedded ValueReps in TimeSamples data blocks
    if (type == CrateTypeId::TimeSamples) {
      _PatchTimeSamplesBlock(data_idx);
    }
  });

  // Patch embedded ValueReps in Dictionary blocks. Nested dictionaries are
  // referenced from other dict blocks (not from fields), so iterate every
  // block rather than only field-referenced ones.
  for (size_t i = 0; i < value_data_.size(); ++i) {
    if (value_data_[i].type == TypeId::Dictionary) {
      _PatchDictBlock(static_cast<uint64_t>(i));
    }
    _PatchEmbeddedValueReps(&value_data_[i]);
  }

  return current_offset;
}

void CrateWriter::Impl::EmitValueBytesToBuffer() {
  // Place every value block at its precomputed 8-byte-aligned offset (from
  // ComputeValueLayoutAndPatch) into a single pre-sized, zero-filled region.
  // The blocks occupy disjoint sub-ranges, so the copies parallelize trivially.
  // Byte-identical to the old align()+append loop (align() also zero-pads).
  const size_t n = value_data_.size();
  if (n == 0) return;
  const size_t base = buffer_.size();  // == value_start_offset_ (post-bootstrap)
  const size_t total = static_cast<size_t>(value_offsets_.back()) +
                       value_data_.back().size();
  buffer_.resize(base + total, 0);
  uint8_t* const out = buffer_.data() + base;
  auto copy_range = [&](size_t lo, size_t hi) {
    for (size_t i = lo; i < hi; ++i) {
      const size_t sz = value_data_[i].size();
      if (sz) std::memcpy(out + value_offsets_[i], value_data_[i].bytes(), sz);
    }
  };
#if defined(LIGHTUSD_ENABLE_THREAD)
  int P = (std::min)(ResolveThreads(), 16);
  if (P > 1 && n >= 4096 && total >= (8u << 20)) {
    // Byte-balanced index boundaries (offsets are ascending).
    std::vector<size_t> ib(P + 1);
    ib[0] = 0;
    ib[P] = n;
    for (int t = 1; t < P; ++t) {
      const uint64_t target = static_cast<uint64_t>(total) * t / P;
      ib[t] = static_cast<size_t>(
          std::lower_bound(value_offsets_.begin(), value_offsets_.end(), target) -
          value_offsets_.begin());
    }
    std::vector<std::thread> pool;
    pool.reserve(P);
    for (int t = 0; t < P; ++t)
      pool.emplace_back([&copy_range, &ib, t] { copy_range(ib[t], ib[t + 1]); });
    for (auto& th : pool) th.join();
    return;
  }
#endif
  copy_range(0, n);
}

bool CrateWriter::Impl::StreamValueBytes(const CrateWriteSink& sink) {
  static const uint8_t kZeros[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  uint64_t pos = value_start_offset_;  // value section begins right after bootstrap
  for (size_t i = 0; i < value_data_.size(); ++i) {
    const uint64_t pad = (8 - (pos % 8)) % 8;
    if (pad) {
      if (!sink(kZeros, static_cast<size_t>(pad))) return false;
      pos += pad;
    }
    const DataBlock& block = value_data_[i];
    const size_t sz = block.size();
    if (sz) {
      if (!sink(block.bytes(), sz)) return false;
      pos += sz;
      DropStreamedSourceRange(block);
    }
  }
  return true;
}

uint32_t CrateWriter::Impl::InternToken(std::string_view s) {
  // TOKENS is a sequence of NUL-terminated byte strings. Retain a valid
  // internal index while recording the error so every writer path aborts
  // rather than reporting a successful, silently truncated crate.
  const auto check_new_token = [&]() {
    if (s.find('\0') != std::string_view::npos)
      WSetError("Embedded NUL cannot be encoded in USDC TOKENS");
  };
  if (frozen_tok_) {  // parallel worker: read-only lookup in the shared table
    auto it = frozen_tok_->find(s);
    if (it != frozen_tok_->end()) return it->second;
    check_new_token();
    frozen_miss_ = true;  // pre-pass incomplete -> driver falls back to serial
    return 0;
  }
  if (WorkerCtx* w = WorkerTLS()) {
    // Workers never probe the live global tables (the commit thread mutates
    // them); every miss logs one ordered event, replayed exactly once in
    // chunk order at commit. Local ids start at the phase-start token count.
    auto it = w->tok_map.find(s);
    if (it != w->tok_map.end()) return it->second;
    check_new_token();
    w->tok_store.emplace_back(s);
    const std::string_view sv(w->tok_store.back());
    const uint32_t id = w_base_tok + (w->ntok++);
    w->tok_map.emplace(sv, id);
    w->events.push_back(InternEvent{sv, id, 0});
    return id;
  }
  auto it = token_to_index_.find(s);
  if (it != token_to_index_.end()) return it->second;
  check_new_token();
  uint32_t idx = static_cast<uint32_t>(tokens_.size());
  tokens_.emplace_back(s);
  token_to_index_.emplace(std::string_view(tokens_.back()), idx);
  return idx;
}

uint32_t CrateWriter::Impl::InternString(std::string_view s) {
  if (frozen_str_) {  // parallel worker: read-only lookup
    auto it = frozen_str_->find(s);
    if (it != frozen_str_->end()) return it->second;
    frozen_miss_ = true;
    return 0;
  }
  if (WorkerCtx* w = WorkerTLS()) {
    // Token first (serial InternString interns the token too), then the
    // string event -- the replay reproduces both tables' first-use order.
    auto it = w->str_map.find(s);
    if (it != w->str_map.end()) return it->second;
    (void)InternToken(s);
    w->str_store.emplace_back(s);
    const std::string_view sv(w->str_store.back());
    const uint32_t id = w_base_str + (w->nstr++);
    w->str_map.emplace(sv, id);
    w->events.push_back(InternEvent{sv, id, 1});
    return id;
  }
  auto it = string_to_index_.find(s);
  if (it != string_to_index_.end()) return it->second;
  uint32_t idx = static_cast<uint32_t>(string_indices_.size());

  // String values in USDC: index into string_indices, which maps to tokens
  uint32_t token_idx = InternToken(s);
  string_indices_.push_back(token_idx);
  string_to_index_.emplace(std::string_view(tokens_[token_idx]), idx);
  return idx;
}

size_t CrateWriter::Impl::PropDotPos(std::string_view p) {
  const size_t slash = p.rfind('/');
  size_t i = (slash == std::string_view::npos) ? 0 : slash + 1;
  if (i < p.size() && p[i] == '{') {
    const size_t close = p.find('}', i);
    if (close == std::string_view::npos) return std::string_view::npos;
    i = close + 1;
  }
  // `/A.r[/B/c.d].e`: only a '.' after the target is the separator.
  // (Looking at the last element only: this runs for every interned path.)
  if (p.find(']', i) == std::string_view::npos) return p.find('.', i);
  return p.find('.', p.rfind(']'));
}

uint32_t CrateWriter::Impl::FindPathKey(std::string_view stem, std::string_view name,
                       uint64_t h, size_t* empty_slot) const {
  const std::vector<uint64_t>& slots = path_shards_[PathShardOf(h)].slots;
  if (slots.empty()) return UINT32_MAX;
  const size_t mask = slots.size() - 1;
  const uint64_t tag = PathSlotTag(h);
  for (size_t i = static_cast<size_t>(h) & mask;; i = (i + 1) & mask) {
    const uint64_t slot = slots[i];
    if (slot == 0) {
      if (empty_slot) *empty_slot = i;
      return UINT32_MAX;
    }
    if ((slot & 0xFFFFFFFF00000000ull) != tag) continue;
    const uint32_t idx = static_cast<uint32_t>(slot) - 1;
    if (path_fingerprints_[idx] != static_cast<uint16_t>(h)) continue;
    if (paths_[idx].stem() == stem && paths_[idx].name() == name) {
      return idx;
    }
  }
}

void CrateWriter::Impl::ReservePathShard(PathShard& sh, size_t n) {
  size_t cap = 16;
  while (PathSlotsFull(n, cap)) cap *= 2;
  if (cap <= sh.slots.size()) return;
  std::vector<uint64_t> old;
  old.swap(sh.slots);
  sh.slots.reserve(cap);
  // A big shard is probed at random: huge pages before the zero fill.
  if (cap >= (size_t(1) << 18)) AdviseHugePages(sh.slots.data(), cap * sizeof(uint64_t));
  sh.slots.assign(cap, 0);
  for (const uint64_t slot : old) {
    if (slot == 0) continue;
    const uint32_t idx = static_cast<uint32_t>(slot) - 1;
    const PathRec& rec = paths_[idx];
    const uint64_t hash = HashPathKey(HashStem(rec.stem()), rec.name());
    PlaceInShard(sh.slots, hash, idx);
  }
}

void CrateWriter::Impl::ReservePaths(size_t n) {
  paths_.reserve(n);
  path_fingerprints_.reserve(n);
  // Hash bits split records evenly; 1/8 slack covers the spread.
  const size_t per = n / kPathShards;
  // The shards are independent zero-filled tables (~1 GB on a 60 M-path
  // write): touch large ones in parallel.
  ParallelRanges(kPathShards, per >= (size_t(1) << 18) ? 1 : kPathShards + 1,
                 [&](size_t, size_t lo, size_t hi) {
                   for (size_t k = lo; k < hi; ++k)
                     ReservePathShard(path_shards_[k], per + per / 8 + 64);
                 });
}

uint32_t CrateWriter::Impl::WorkerInternPathKey(WorkerCtx* w, std::string_view stem,
                               std::string_view name, uint64_t h,
                               std::string_view owned_full) {
  size_t slot = kNoPathSlot;
  const uint32_t hit = w->ptab.Find(stem, name, h, &slot);
  if (hit != UINT32_MAX) return w_base_path + hit;
  PathEvent ev;
  ev.hash = h;
  ev.stem = stem;
  ev.name = name;
  ev.store = kStableText;
  if (!owned_full.empty()) {
    ev.store = static_cast<uint32_t>(w->path_store.size());
    w->path_store.emplace_back(owned_full);
    const PathRec owned = SplitPath(w->path_store.back());
    ev.stem = owned.stem();
    ev.name = owned.name();
  }
  ev.local = w_base_path + static_cast<uint32_t>(w->ptab.recs.size());
  w->ptab.Add(ev.stem, ev.name, h, slot);
  w->pevents.push_back(ev);
  return ev.local;
}

uint32_t CrateWriter::Impl::InternPath(const std::string& path) {
  const PathRec key = SplitPath(path);
  if (!key.stem().empty() && key.stem().back() == ']')
    has_target_paths_.store(true, std::memory_order_relaxed);
  const uint64_t h = HashPathKey(HashStem(key.stem()), key.name());
  if (WorkerCtx* w = WorkerTLS()) {
    return WorkerInternPathKey(w, key.stem(), key.name(), h,
                               std::string_view(path));
  }
  size_t slot = kNoPathSlot;
  const uint32_t hit = FindPathKey(key.stem(), key.name(), h, &slot);
  if (hit != UINT32_MAX) return hit;
  path_owned_.push_back(path);
  const PathRec owned = SplitPath(path_owned_.back());
  return AddPathRec(owned.stem(), owned.name(), h, slot);
}

uint32_t CrateWriter::Impl::InternPathStable(std::string_view path) {
  const PathRec key = SplitPath(path);
  if (!key.stem().empty() && key.stem().back() == ']')
    has_target_paths_.store(true, std::memory_order_relaxed);
  const uint64_t h = HashPathKey(HashStem(key.stem()), key.name());
  if (WorkerCtx* w = WorkerTLS()) {
    return WorkerInternPathKey(w, key.stem(), key.name(), h, std::string_view());
  }
  size_t slot = kNoPathSlot;
  const uint32_t hit = FindPathKey(key.stem(), key.name(), h, &slot);
  if (hit != UINT32_MAX) return hit;
  return AddPathRec(key.stem(), key.name(), h, slot);
}

uint32_t CrateWriter::Impl::InternPropPath(std::string_view prim_path, uint64_t prim_hash,
                          std::string_view name) {
  const uint64_t h = HashPathKey(prim_hash, name);
  if (WorkerCtx* w = WorkerTLS()) {
    return WorkerInternPathKey(w, prim_path, name, h, std::string_view());
  }
  size_t slot = kNoPathSlot;
  const uint32_t hit = FindPathKey(prim_path, name, h, &slot);
  if (hit != UINT32_MAX) return hit;
  return AddPathRec(prim_path, name, h, slot);
}

bool CrateWriter::Impl::PropPathSplitsCleanly(std::string_view prim_path) {
  if (prim_path.empty()) return false;
  const size_t slash = prim_path.rfind('/');
  size_t i = (slash == std::string_view::npos) ? 0 : slash + 1;
  if (i < prim_path.size() && prim_path[i] == '{') {
    const size_t close = prim_path.find('}', i);
    if (close == std::string_view::npos) return false;
    i = close + 1;
  }
  return prim_path.find('.', i) == std::string_view::npos;
}

bool CrateWriter::Impl::SynthesizeAncestorPaths(bool dry_run) {
  auto add = [&](std::string_view v) -> bool {
    const PathRec key = SplitPath(v);
    const uint64_t h = HashPathKey(HashStem(key.stem()), key.name());
    size_t slot = kNoPathSlot;
    if (FindPathKey(key.stem(), key.name(), h, &slot) != UINT32_MAX) return false;
    AddPathRec(key.stem(), key.name(), h, slot);
    return true;
  };
  const size_t orig = paths_.size();
  // Paths of one prim arrive together; a stem already walked needs no
  // second walk (the walk would only re-probe existing ancestors).
  //
  // Known-present range: after a walk, every path from `walked_stem` up to
  // `walked_floor` (inclusive, along its ancestor chain) is in the table --
  // either it was found there or the walk just added it. A later probe of
  // a path inside that range returns "present" and ends the walk, so it is
  // answered here without hashing the (long) stem. Presence only grows, so
  // the range stays valid; the result is identical to probing.
  std::string_view walked_stem;
  std::string_view walked_floor;
  bool have_walked = false;
  auto known_present = [&](std::string_view p) {
    return have_walked && p.size() >= walked_floor.size() &&
           IsSlashPrefix(p, walked_stem);
  };
  // Read-only parallel pre-pass: the walk below stops at the first ancestor
  // already present, so a record can add a path only if its prim part (for a
  // property) or its stem's parent is missing now. Presence only grows, so a
  // record cleared here would add nothing in the ordered walk either.
  std::vector<uint8_t> may_add(orig, uint8_t{0});
  ParallelRanges(orig, 100000, [&](size_t, size_t lo, size_t hi) {
    std::string_view last_stem;
    bool have_last = false, last_add = false;
    // The stem's own presence, probed once per run of records sharing it
    // (a prim's property records arrive together): 0 = not probed yet.
    int last_stem_missing = 0;
    for (size_t i = lo; i < hi; ++i) {
      const PathRec& rec = paths_[i];
      if (!(have_last && rec.stem() == last_stem)) {
        const std::string_view stem = rec.stem();
        bool add_any = false;
        if (stem.size() > 1 && stem.back() == ']') {
          add_any = true;  // a relationship target: left to the ordered walk
        } else if (stem.size() > 1) {
          const size_t sl = stem.rfind('/');
          if (sl != std::string_view::npos && sl != 0 &&
              FindPath(stem.substr(0, sl)) == UINT32_MAX)
            add_any = true;
        }
        last_stem = stem;
        last_add = add_any;
        last_stem_missing = 0;
        have_last = true;
      }
      bool add = last_add;
      if (!add && !rec.name().empty() && !rec.stem().empty() &&
          rec.stem() != "/") {
        if (last_stem_missing == 0)
          last_stem_missing = FindPath(rec.stem()) == UINT32_MAX ? 1 : -1;
        add = last_stem_missing > 0;
      }
      may_add[i] = add ? 1 : 0;
    }
  });
  if (dry_run) {
    for (uint8_t m : may_add)
      if (m) return true;
    return false;
  }
  for (size_t i = 0; i < orig; i++) {
    if (!may_add[i]) continue;
    const PathRec rec = paths_[i];
    if (have_walked && rec.stem() == walked_stem) continue;
    if (!rec.stem().empty() && rec.stem().back() == ']') {
      // `/P/A.r[/B]`: its ancestors are `/P/A.r`, `/P/A` and `/P`.
      std::string_view cur = rec.stem();
      if (!rec.name().empty()) add(cur);
      while (cur.size() > 1) {
        size_t cut = TargetElemPos(cur);
        if (cut == std::string_view::npos) cut = PropDotPos(cur);
        if (cut == std::string_view::npos) cut = cur.rfind('/');
        if (cut == std::string_view::npos || cut == 0) break;
        cur = cur.substr(0, cut);
        add(cur);
      }
      continue;
    }
    std::string_view cur = rec.stem();
    if (!rec.name().empty()) {
      // property path: start from its prim part
      if (!cur.empty() && cur != "/" && !known_present(cur)) add(cur);
    }
    // `floor`: the highest ancestor this walk proves present.
    std::string_view floor = cur;
    while (cur.size() > 1) {
      const size_t sl = cur.rfind('/');
      if (sl == std::string_view::npos || sl == 0) break;
      cur = cur.substr(0, sl);
      if (known_present(cur)) {
        // The previous walk's range continues from here up to its floor.
        floor = walked_floor;
        break;
      }
      floor = cur;
      if (!add(cur)) break;  // rest of the chain already exists
    }
    walked_stem = rec.stem();
    walked_floor = floor;
    have_walked = true;
  }
  return true;
}

bool CrateWriter::Impl::RegisterPathElementTokens(bool dry_run) {
  if (has_target_paths_.load(std::memory_order_relaxed)) {
    if (dry_run) return true;
    for (size_t i = 0; i < paths_.size(); ++i) {
      const std::string_view stem = paths_[i].stem();
      const size_t at = TargetElemPos(stem);
      if (at == std::string_view::npos) continue;
      InternToken(stem.substr(at));
      if (!paths_[i].name().empty())
        InternToken("." + std::string(paths_[i].name()));
    }
  }
  auto intern_components = [&](std::string_view s, size_t start) {
    while (start < s.size()) {
      size_t end = s.size();
      const size_t slash = s.find('/', start);
      const size_t dot = s.find('.', start);
      if (slash != std::string_view::npos) end = std::min(end, slash);
      if (dot != std::string_view::npos) end = std::min(end, dot);
      if (end > start) InternToken(s.substr(start, end - start));
      start = end + 1;
    }
  };
  // Open-addressed (pointer, length) set of names already split. Bounded:
  // when full it stops recording and names are split as before.
  struct NameSeen {
    const char* p;
    size_t n;
  };
  std::vector<NameSeen> seen(size_t(1) << 16, NameSeen{nullptr, 0});
  size_t seen_used = 0;
  constexpr size_t kSeenMax = size_t(1) << 22;
  auto seen_insert = [&](std::string_view v) -> bool {  // true if new
    if (!v.data()) return true;
    auto place = [](std::vector<NameSeen>& t, const char* p, size_t n,
                    bool* found) -> NameSeen* {
      const size_t mask = t.size() - 1;
      size_t i = static_cast<size_t>(
                     (reinterpret_cast<uintptr_t>(p) >> 3) *
                     0x9E3779B97F4A7C15ull >> 20) & mask;
      for (;; i = (i + 1) & mask) {
        if (!t[i].p) { *found = false; return &t[i]; }
        if (t[i].p == p && t[i].n == n) { *found = true; return &t[i]; }
      }
    };
    bool found = false;
    NameSeen* slot = place(seen, v.data(), v.size(), &found);
    if (found) return false;
    if ((seen_used + 1) * 2 > seen.size()) {
      if (seen.size() >= kSeenMax) return true;  // stop recording
      std::vector<NameSeen> grown(seen.size() * 2, NameSeen{nullptr, 0});
      for (const NameSeen& e : seen) {
        if (!e.p) continue;
        bool f = false;
        *place(grown, e.p, e.n, &f) = e;
      }
      seen.swap(grown);
      slot = place(seen, v.data(), v.size(), &found);
    }
    *slot = NameSeen{v.data(), v.size()};
    ++seen_used;
    return true;
  };
  // Read-only parallel pre-pass: flag the records with any component not in
  // the token table yet (same split and longest-common-prefix skip as the
  // ordered pass below, with lookups instead of inserts). Presence only
  // grows, so an unflagged record would intern nothing below.
  const size_t npaths = paths_.size();
  std::vector<uint8_t> may_add(npaths, uint8_t{0});
  auto has_token = [&](std::string_view t) {
    return token_to_index_.find(t) != token_to_index_.end();
  };
  auto components_present = [&](std::string_view s, size_t start) {
    while (start < s.size()) {
      size_t end = s.size();
      const size_t slash = s.find('/', start);
      const size_t dot = s.find('.', start);
      if (slash != std::string_view::npos) end = std::min(end, slash);
      if (dot != std::string_view::npos) end = std::min(end, dot);
      if (end > start && !has_token(s.substr(start, end - start)))
        return false;
      start = end + 1;
    }
    return true;
  };
  auto shared_start = [](std::string_view stem, std::string_view prev) {
    // Longest common prefix, then back off to a '/' that is a component
    // boundary in BOTH stems.
    size_t start = 1;
    const size_t lim = std::min(stem.size(), prev.size());
    size_t k = 0;
    while (k < lim && stem[k] == prev[k]) ++k;
    size_t p = std::string_view::npos;
    if (k == prev.size() && k < stem.size() && stem[k] == '/') {
      p = k;  // stem is under prev
    } else if (k > 0) {
      p = stem.rfind('/', k - 1);  // same char in both below k
    }
    if (p != std::string_view::npos && p >= 1) start = p + 1;
    return start;
  };
  ParallelRanges(npaths, 100000, [&](size_t, size_t lo, size_t hi) {
    std::string_view prev;
    bool have = false;
    const char* last_name = nullptr;
    size_t last_name_len = 0;
    for (size_t i = lo; i < hi; ++i) {
      const PathRec& rec = paths_[i];
      if (rec.name().empty() && (rec.stem().empty() || rec.stem() == "/")) {
        may_add[i] = has_token("") ? 0 : 1;
        continue;
      }
      bool add = false;
      if (!(have && rec.stem() == prev)) {
        add = !components_present(rec.stem(),
                                  have ? shared_start(rec.stem(), prev) : 1);
      }
      if (!add && !rec.name().empty() &&
          !(rec.name().data() == last_name && rec.name().size() == last_name_len)) {
        add = !components_present(rec.name(), 0);
        last_name = rec.name().data();
        last_name_len = rec.name().size();
      }
      if (add) {
        // A flagged record ends this slice's chain of verified stems.
        have = false;
        last_name = nullptr;
      } else {
        prev = rec.stem();
        have = true;
      }
      may_add[i] = add ? 1 : 0;
    }
  });
  if (dry_run) {
    for (uint8_t m : may_add)
      if (m) return true;
    return false;
  }

  std::string_view prev_stem;
  bool have_prev = false;
  for (size_t ri = 0; ri < npaths; ++ri) {
    const PathRec& rec = paths_[ri];
    if (rec.name().empty() && (rec.stem().empty() || rec.stem() == "/")) {
      if (may_add[ri]) InternToken("");  // Token 0 = empty string for root path marker
      continue;
    }
    if (!may_add[ri]) {
      // Every component is interned already: nothing to add, and this
      // stem is a valid shared-prefix reference for the next record.
      prev_stem = rec.stem();
      have_prev = true;
      continue;
    }
    if (!(have_prev && rec.stem() == prev_stem)) {
      size_t start = 1;
      if (have_prev) {
        // Longest common prefix, then back off to a '/' that is a
        // component boundary in BOTH stems.
        const size_t lim = std::min(rec.stem().size(), prev_stem.size());
        size_t k = 0;
        while (k < lim && rec.stem()[k] == prev_stem[k]) ++k;
        size_t p = std::string_view::npos;
        if (k == prev_stem.size() && k < rec.stem().size() &&
            rec.stem()[k] == '/') {
          p = k;  // rec.stem is under prev_stem
        } else if (k > 0) {
          p = rec.stem().rfind('/', k - 1);  // same char in both below k
        }
        if (p != std::string_view::npos && p >= 1) start = p + 1;
      }
      intern_components(rec.stem(), start);
    }
    // A property's name follows its stem's '.'; with an empty stem the
    // skipped first character is that '.' itself.
    if (!rec.name().empty() && seen_insert(rec.name()))
      intern_components(rec.name(), 0);
  }
  return true;
}

bool CrateWriter::Impl::BuildPrimTablesParallel(const Layer& layer, PropNameTable& name_table) {
#if !defined(LIGHTUSD_ENABLE_THREAD)
  (void)layer;
  (void)name_table;
  return false;
#else
#if defined(LIGHTUSD_DEFERRED_FILL)
  // Deferred fill interns each prim's names when it is encoded (its table
  // order differs by design), so there is nothing to pre-collect here.
  if (deferred_filler_) return false;
#endif
  const size_t nprims = layer.prims().size();
  if (nprims < kPrimTablesParallelMinPrims) return false;
  const size_t T = static_cast<size_t>(ResolveThreads());
  if (T < 2) return false;
  const size_t nprop_ids = name_table.size();
  const size_t nprop_words = (nprop_ids + 63) / 64;

  struct Slice {
    std::unordered_set<std::string_view> tok_seen;
    std::unordered_set<std::string_view> str_seen;
    std::vector<std::string_view> tok_events;  // first-use order in this slice
    std::vector<std::string_view> str_events;
    std::vector<uint64_t> prop_seen;  // packed by PropNameId
    // A property id past the snapshot (another layer interned a new name
    // while we scanned): the serial loop must run instead.
    bool prop_overflow = false;
  };
  std::vector<Slice> slices(T);
  for (Slice& s : slices) {
    const size_t token_hint = nprims / T / 4 + 1024;
    s.tok_seen.reserve(token_hint);
    s.tok_events.reserve(token_hint);
    s.str_seen.reserve(64);
    s.str_events.reserve(128);
    s.prop_seen.assign(nprop_words, 0);
  }
  auto note = [](std::unordered_set<std::string_view>& seen,
                 std::vector<std::string_view>& events,
                 std::string_view text) {
    if (seen.insert(text).second) events.push_back(text);
  };
  auto run = [&](size_t t, size_t lo, size_t hi) {
    Slice& sl = slices[t];
    for (size_t i = lo; i < hi; ++i) {
      const PrimSpec& prim = layer.prims()[i];
      const auto tok = [&](std::string_view s) {
        note(sl.tok_seen, sl.tok_events, s);
      };
      // InternString interns the token too, so a string item occupies a
      // position in both tables (same key).
      const auto str = [&](std::string_view s) {
        note(sl.tok_seen, sl.tok_events, s);
        note(sl.str_seen, sl.str_events, s);
      };
      tok(prim.name());
      tok(prim.type_name());
      for (const auto& slot : prim.properties().slots()) {
        const uint32_t id = slot.name_id.id;
        if (id == UINT32_MAX) continue;
        if (id >= nprop_ids) {
          sl.prop_overflow = true;
          continue;
        }
        // Only the first use of a property name occupies a position; the
        // per-slice flag keeps the 51.6 M repeat slots off the hash.
        const uint64_t prop_bit = uint64_t(1) << (id & 63);
        uint64_t& prop_word = sl.prop_seen[id >> 6];
        if (prop_word & prop_bit) continue;
        prop_word |= prop_bit;
        tok(name_table.get(slot.name_id));
      }
      if (prim.meta().doc_authored() || !prim.meta().doc().empty()) {
        str(prim.meta().doc());
      }
      for (const auto& schema : prim.meta().apiSchemas()) tok(schema);
      {
        const StringListOps& edits = prim.meta().apiSchemaEdits();
        const std::vector<std::string>* lists[] = {
            &edits.explicit_items, &edits.added, &edits.prepended,
            &edits.appended, &edits.deleted, &edits.ordered};
        for (const std::vector<std::string>* list : lists)
          for (const std::string& item : *list) tok(item);
      }
      {
        const StringListOps& edits = prim.meta().clipSetEdits();
        const std::vector<std::string>* lists[] = {
            &edits.explicit_items, &edits.added, &edits.prepended,
            &edits.appended, &edits.deleted, &edits.ordered};
        for (const std::vector<std::string>* list : lists)
          for (const std::string& item : *list) tok(item);
      }
      for (const auto& variant_set : prim.meta().variantSets()) {
        str(variant_set.name);
      }
      {
        const StringListOps& edits = prim.meta().variantSetNameEdits();
        const std::vector<std::string>* lists[] = {
            &edits.explicit_items, &edits.added, &edits.prepended,
            &edits.appended, &edits.deleted, &edits.ordered};
        for (const std::vector<std::string>* list : lists)
          for (const std::string& item : *list) str(item);
      }
      for (const auto& ref : prim.meta().references) str(ref);
      for (const auto& inher : prim.meta().inherits) str(inher);
    }
  };
  {
    std::vector<std::thread> pool;
    pool.reserve(T - 1);
    for (size_t t = 1; t < T; ++t) {
      pool.emplace_back([&run, t, nprims, T] {
        run(t, nprims * t / T, nprims * (t + 1) / T);
      });
    }
    run(0, 0, nprims / T);
    for (std::thread& th : pool) th.join();
  }

  for (const Slice& s : slices) {
    if (s.prop_overflow) return false;  // nothing interned yet: safe to bail
  }
  // Each slice visited prims in ascending order, so its event vectors already
  // hold first-use order. The slices cover consecutive prim ranges; replay
  // them in slice order to preserve the global table order. Repeated texts in
  // later slices are harmless because InternToken/InternString deduplicate.
  std::vector<uint64_t> prop_seen(nprop_words, 0);
  for (size_t t = 0; t < T; ++t) {
    for (std::string_view event : slices[t].tok_events) (void)InternToken(event);
    for (size_t word = 0; word < nprop_words; ++word)
      prop_seen[word] |= slices[t].prop_seen[word];
  }
  for (size_t t = 0; t < T; ++t)
    for (std::string_view event : slices[t].str_events) (void)InternString(event);

  // Per-prim / per-property name ids (values are order independent). The
  // token table no longer changes, so the 10 M prim-name lookups may read it
  // concurrently.
  prim_name_tokens_.resize(nprims);
  {
    const auto& table = token_to_index_;
    std::atomic<bool> missing{false};  // cannot happen: the collect covers it
    auto fill = [&](size_t lo, size_t hi) {
      for (size_t i = lo; i < hi; ++i) {
        auto it = table.find(layer.prims()[i].name());
        if (it == table.end()) {
          missing.store(true, std::memory_order_relaxed);
          prim_name_tokens_[i] = 0;
        } else {
          prim_name_tokens_[i] = it->second;
        }
      }
    };
    std::vector<std::thread> pool;
    pool.reserve(T - 1);
    for (size_t t = 1; t < T; ++t) {
      pool.emplace_back([&fill, t, nprims, T] {
        fill(nprims * t / T, nprims * (t + 1) / T);
      });
    }
    fill(0, nprims / T);
    for (std::thread& th : pool) th.join();
    // Defensive only: never leave a wrong token id behind.
    if (missing.load(std::memory_order_relaxed))
      for (size_t i = 0; i < nprims; ++i)
        prim_name_tokens_[i] = InternToken(layer.prims()[i].name());
  }
  if (prop_name_tokens_.size() < nprop_ids)
    prop_name_tokens_.resize(nprop_ids, UINT32_MAX);
  for (size_t word = 0; word < nprop_words; ++word) {
    uint64_t bits = prop_seen[word];
    while (bits) {
#if defined(__GNUC__) || defined(__clang__)
      const unsigned bit = static_cast<unsigned>(__builtin_ctzll(bits));
#else
      unsigned bit = 0;
      while (((bits >> bit) & 1u) == 0) ++bit;
#endif
      const size_t id = word * 64 + bit;
      if (id < nprop_ids) {
        PropNameId pid;
        pid.id = static_cast<uint32_t>(id);
        prop_name_tokens_[id] = InternToken(name_table.get(pid));
      }
      bits &= bits - 1;
    }
  }
  return true;
#endif
}

void CrateWriter::Impl::BuildTables(const Layer& layer) {
  InternFixedTokens(layer);

  // Prim names, type names, property names. Record the prim-name and
  // property-name tokens: BuildOnePrim re-emits them in `primChildren` and
  // `properties`, and a property name shared by millions of prims is hashed
  // once here instead of once per slot.
  prim_name_tokens_.reserve(layer.prims().size());
  PropNameTable& name_table = GetPropNameTable();
  // Large layers build the same tables from a parallel first-use scan.
  if (BuildPrimTablesParallel(layer, name_table)) return;
  for (const auto& prim : layer.prims()) {
    prim_name_tokens_.push_back(InternPrimTables(prim, name_table));
  }
}

void CrateWriter::Impl::InternFixedTokens(const Layer& layer) {
  // Token 0: magic marker expected by pxrUSD's crate reader
  InternToken(";-)");  // software identifier (pxrUSD convention)
  // Token 1: empty string, reserved for root path marker in PATHS
  InternToken("");

  // Common field name tokens
  type_name_token_ = InternToken("typeName");
  specifier_token_ = InternToken("specifier");
  default_token_ = InternToken("default");
  InternToken("active");
  InternToken("hidden");
  InternToken("doc");
  InternToken("documentation");
  InternToken("apiSchemas");
  InternToken("kind");
  InternToken("permission");
  variability_token_ = InternToken("variability");
  InternToken("defaultPrim");
  InternToken("upAxis");
  InternToken("metersPerUnit");
  InternToken("timeCodesPerSecond");
  InternToken("startTimeCode");
  InternToken("endTimeCode");
  InternToken("references");
  InternToken("payload");
  InternToken("inherits");
  InternToken("specializes");
  InternToken("variantSets");
  InternToken("variants");
  InternToken("variantSelection");
  InternToken("customData");
  InternToken("clips");
  InternToken("clipSets");
  InternToken("comment");
  InternToken("subLayers");

  // Common type name tokens
  InternToken("Xform");
  InternToken("Scope");
  InternToken("Mesh");
  InternToken("Material");
  InternToken("Shader");
  InternToken("Camera");
  InternToken("Sphere");
  InternToken("Cube");
  InternToken("Cylinder");
  InternToken("Cone");
  InternToken("Capsule");
  InternToken("Skeleton");
  InternToken("SkelAnimation");
  InternToken("BlendShape");
  InternToken("SkelRoot");

  // Up/down axis tokens
  InternToken("Y");
  InternToken("Z");

  // Intern layer metadata
  if (layer.meta().defaultPrim_set || !layer.meta().defaultPrim.empty()) {
    InternToken(layer.meta().defaultPrim);
  }
  if (layer.meta().doc_set || !layer.meta().doc.empty()) {
    InternString(layer.meta().doc);
  }
}

uint32_t CrateWriter::Impl::InternPrimTables(const PrimSpec& prim, PropNameTable& name_table) {
  const uint32_t name_token = InternToken(prim.name());
#if defined(LIGHTUSD_DEFERRED_FILL)
  // Deferred fill: only the skeleton exists yet; the rest is interned
  // when each prim is encoded (table order differs, content does not).
  if (deferred_filler_) return name_token;
#endif
  InternToken(prim.type_name());

  for (const auto& slot : prim.properties().slots()) {
    const uint32_t id = slot.name_id.id;
    if (id == UINT32_MAX) continue;
    if (id >= prop_name_tokens_.size()) {
      prop_name_tokens_.resize(
          std::max<size_t>(id + 1, prop_name_tokens_.size() * 2),
          UINT32_MAX);
    }
    uint32_t& tok = prop_name_tokens_[id];
    if (tok == UINT32_MAX) tok = InternToken(name_table.get(slot.name_id));
  }

  // Metadata strings
  if (prim.meta().doc_authored() || !prim.meta().doc().empty()) {
    InternString(prim.meta().doc());
  }
  for (const auto& schema : prim.meta().apiSchemas()) {
    InternToken(schema);
  }
  {
    const StringListOps& edits = prim.meta().apiSchemaEdits();
    const std::vector<std::string>* lists[] = {
        &edits.explicit_items, &edits.added, &edits.prepended,
        &edits.appended, &edits.deleted, &edits.ordered};
    for (const std::vector<std::string>* list : lists) {
      for (const std::string& item : *list) InternToken(item);
    }
  }
  {
    const StringListOps& edits = prim.meta().clipSetEdits();
    const std::vector<std::string>* lists[] = {
        &edits.explicit_items, &edits.added, &edits.prepended,
        &edits.appended, &edits.deleted, &edits.ordered};
    for (const std::vector<std::string>* list : lists) {
      for (const std::string& item : *list) InternToken(item);
    }
  }
  for (const auto& variant_set : prim.meta().variantSets()) {
    InternString(variant_set.name);
  }
  {
    const StringListOps& edits = prim.meta().variantSetNameEdits();
    const std::vector<std::string>* lists[] = {
        &edits.explicit_items, &edits.added, &edits.prepended,
        &edits.appended, &edits.deleted, &edits.ordered};
    for (const std::vector<std::string>* list : lists) {
      for (const std::string& item : *list) InternString(item);
    }
  }
  for (const auto& ref : prim.meta().references) {
    InternString(ref);
  }
  for (const auto& inher : prim.meta().inherits) {
    InternString(inher);
  }
  return name_token;
}

}  // namespace lightusd
