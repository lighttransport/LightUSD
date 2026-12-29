// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
#include "cache-internal.hh"
#include <iterator>
#include <queue>
#include <string_view>
#include <tuple>
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <immintrin.h>  // _mm_pause
#elif defined(_MSC_VER) && defined(_M_ARM64)
#include <intrin.h>  // __yield
#endif

namespace lightusd { namespace pcp {

// First-claim registry for instance keys during the parallel structure walk.
// A rank is a prim's DFS position: the item indices from the top list down
// through nested tasks, compared lexicographically. The lowest claim of a key
// is its prototype candidate. Only commit-order registration is authoritative;
// claims from subtrees later discarded by commit remain speculative hints.
struct Cache::Impl::WalkClaims {
  static constexpr size_t kShards = 64;
  struct Claim {
    std::vector<uint32_t> rank;
    bool committed = false;
  };
  struct Shard {
    std::mutex m;
    std::unordered_map<std::string, Claim> rank;
  };
  Shard shards[kShards];
  // Keys whose prototype an earlier batch owns (batched build): every claim
  // in this walk is a later member.
  const std::unordered_set<std::string> *seeded = nullptr;
  // True when an earlier rank already claimed `key`; otherwise records `rank`
  // as the lowest claim and returns false.
  bool EarlierOrClaim(const std::string &key, const std::vector<uint32_t> &rank) {
    if (seeded && seeded->count(key)) return true;
    Shard &sh = shards[std::hash<std::string>()(key) % kShards];
    std::lock_guard<std::mutex> lk(sh.m);
    auto it = sh.rank.find(key);
    if (it == sh.rank.end()) {
      sh.rank.emplace(key, Claim{rank, false});
      return false;
    }
    if (it->second.committed) return true;
    const std::vector<uint32_t> &held = it->second.rank;
    // A held rank that is a proper prefix of ours is the same position: a
    // prim re-walked at commit (CommitWalk) under its own rank.
    const bool prefix = held.size() < rank.size() &&
                        std::equal(held.begin(), held.end(), rank.begin());
    if (prefix) return false;
    if (held < rank) return true;
    it->second.rank = rank;
    return false;
  }
  // Called only after AssignPrototype establishes a prototype in DFS order.
  // Publish in the same entry so no second owning key set is needed.
  void ConfirmPrototype(const std::string &key) {
    if (seeded && seeded->count(key)) return;
    Shard &sh = shards[std::hash<std::string>()(key) % kShards];
    std::lock_guard<std::mutex> lk(sh.m);
    Claim &claim = sh.rank[key];
    claim.committed = true;
    std::vector<uint32_t>().swap(claim.rank);
  }
};

// Committing-thread side of the parallel structure walk: task results,
// worker pause control and what a re-walk at commit needs.
struct Cache::Impl::WalkCommitCtx {
  std::function<std::vector<WalkItem> *(int32_t)> task_items;
  // Commit output, in final prim order: the walked item of each prim, its
  // parent's index (UINT32_MAX for a root) and the root indices. Items stay
  // where they are (task results / rewalks) until MaterializeWalk.
  uint32_t base = 0;
  std::vector<WalkItem *> nodes;
  std::vector<uint32_t> parents;
  std::vector<uint32_t> roots;
  std::deque<std::vector<WalkItem>> rewalks;
  // Commit-thread-only diagnostics. These count attempted re-walks; a failed
  // repair can still send the whole build through the serial fallback.
  size_t speculative_rewalks = 0;
  size_t seed_rewalks = 0;
  size_t source_rewalks = 0;
  WalkPause *pause = nullptr;
  WalkCanDonate can_donate;
  WalkDonate donate;
  WalkClaims *claims = nullptr;
  std::string *warn = nullptr;
  std::string *err = nullptr;
  void Pause() {
    std::unique_lock<std::mutex> lk(pause->m);
    pause->req.store(true, std::memory_order_seq_cst);
    pause->cv.wait(lk, [&] {
      return pause->parked.load(std::memory_order_seq_cst) ==
             pause->running.load(std::memory_order_seq_cst);
    });
  }
  void Resume() {
    {
      std::lock_guard<std::mutex> lk(pause->m);
      pause->req.store(false, std::memory_order_seq_cst);
    }
    pause->cv.notify_all();
  }
};

// The structure walk's per-prim work, done speculatively and without
// mutating shared state (worker threads install a read-only spec store).
// Items are appended in the serial walk's pre-order. A prim whose instance
// key was seen earlier in this walk, or claimed at an earlier DFS rank, is
// walked as an instance (children not expanded). Any entry may be handed to
// `donate` at the point the serial walk would reach it; a placeholder item
// then stands in for that subtree. Anything that would need a mutation
// (source-cache miss, unseeded prototype child, depth limit) marks the item
// kWalkMiss, kWalkSeed or kWalkFail and stops that branch. Commit repairs the
// first two; failures retain the serial fallback.
void Cache::Impl::SpeculativeWalk(const BuildStageWork &root,
                                  const std::vector<uint32_t> &rank_prefix,
                                  std::vector<WalkItem> *items,
                                  const WalkCanDonate &can_donate,
                                  const WalkDonate &donate, WalkClaims *claims,
                                  std::unordered_set<std::string> *local_keys,
                                  WalkPause *pause, bool force_root_prototype) {
    struct Entry {
      BuildStageWork w;
      uint32_t parent;
    };
    std::vector<Entry> stack;
    const size_t first = items->size();
    std::vector<uint32_t> rank = rank_prefix;
    rank.push_back(0);
    stack.push_back({root, UINT32_MAX});
    bool at_root = true;
    while (!stack.empty()) {
      if (pause) pause->Checkpoint();
      Entry e = std::move(stack.back());
      stack.pop_back();
      const uint32_t idx = static_cast<uint32_t>(items->size());
      rank.back() = idx;
      if (!at_root && !e.w.is_root) {
        if (can_donate(e.w)) {
          constexpr size_t kSiblingBundleSize = 16;
          std::vector<BuildStageWork> bundle;
          bundle.reserve(kSiblingBundleSize);
          const uint32_t parent = e.parent;
          const uint32_t depth = e.w.depth;
          bundle.push_back(std::move(e.w));
          while (bundle.size() < kSiblingBundleSize && !stack.empty() &&
                 stack.back().parent == parent &&
                 !stack.back().w.is_root && stack.back().w.depth == depth) {
            bundle.push_back(std::move(stack.back().w));
            stack.pop_back();
          }
          const int32_t tid = donate(std::move(bundle), rank);
          WalkItem ph;
          ph.task = tid;
          ph.parent = parent;
          items->push_back(std::move(ph));
          continue;
        }
      }
      const bool force_prototype = at_root && force_root_prototype;
      at_root = false;
      WalkItem it;
      it.parent = e.parent;
      it.depth = e.w.depth;
      if (e.w.is_root) it.flags |= kWalkRoot;
      const std::vector<Src> *srcs =
          e.w.depth > options.max_namespace_depth
              ? nullptr
              : FindCachedSources(e.w.out_path.str());
      if (!srcs) {
        it.flags |= e.w.depth > options.max_namespace_depth ? kWalkFail
                                                            : kWalkMiss;
        it.path = std::move(e.w.out_path);
        items->push_back(std::move(it));
        continue;
      }
      // Same decisions as the serial walk (BuildStage above).
      std::vector<std::string> children;
      bool children_filtered = false;
      std::vector<Src> shared_srcs;
      bool subtree_filtered = false;
      const bool instanceable = IsInstanceableSources(*srcs);
      if (instanceable) {
        shared_srcs.reserve(srcs->size());
        for (const Src &s : *srcs) {
          if (!s.variant && Mapping(s.map_idx).MapsFrom(s.site)) {
            shared_srcs.push_back(s);
            shared_srcs.back().spec_state.v = s.spec_state.v;
          }
        }
        if (!shared_srcs.empty()) {
          subtree_filtered = true;
          children = ComposeChildNames(shared_srcs);
          children_filtered = true;
        }
      }
      if (!children_filtered) children = ComposeChildNames(*srcs);
      if (batch_scope_ && batch_scope_->Masks(e.w.out_path.str()))
        batch_scope_->Filter(e.w.out_path.str(), &children);
      const bool composed_active = ComposedActive(*srcs);
      bool walked_as_instance = false;
      if (composed_active && instanceable && options.detect_instances) {
        it.flags |= kWalkRegistered;
        it.ikey.reset(new std::string(ComputeInstanceKeyImpl(*srcs)));
        if (!force_prototype &&
            (local_keys->count(*it.ikey) || claims->EarlierOrClaim(*it.ikey, rank))) {
          walked_as_instance = true;
          it.flags |= kWalkSpecInstance;
        } else {
          local_keys->insert(*it.ikey);
        }
      }
      it.path = std::move(e.w.out_path);
      it.srcs = srcs;
      items->push_back(std::move(it));
      if (walked_as_instance || !composed_active) continue;
      const Path &here = items->back().path;
      if (subtree_filtered) {
        // The serial walk seeds a prototype's child sources when absent; here
        // that would be a mutation, left to the commit (kWalkSeed).
        bool seeded = true;
        for (const std::string &cn : children) {
          const Path child = here.append_child_unchecked(cn);
          if (!HasCachedSources(SourcesKey(0, child.str()))) {
            seeded = false;
            break;
          }
        }
        if (!seeded) {
          items->back().flags |= kWalkSeed;
          continue;
        }
      }
      for (auto cit = children.rbegin(); cit != children.rend(); ++cit) {
        stack.push_back({BuildStageWork{Path(), here.append_child_unchecked(*cit),
                                        0, false, e.w.depth + 1},
                         idx});
      }
    }
    // Pre-order: an item's subtree ends one past its last descendant.
    for (size_t k = first; k < items->size(); ++k)
      (*items)[k].end = static_cast<uint32_t>(k + 1);
    for (size_t k = items->size(); k-- > first;) {
      const uint32_t p = (*items)[k].parent;
      if (p != UINT32_MAX && (*items)[p].end < (*items)[k].end)
        (*items)[p].end = (*items)[k].end;
    }
  }

// Replay walked items in order, with the serial walk's exact instance
// registration, assigning each kept prim its final index (bookkeeping only:
// the PrimSpecs are built afterwards, in parallel, by MaterializeWalk). A
// prim walked as a prototype that registration makes an instance drops its
// walked subtree. Items the walk left to the commit are resolved here, at
// their DFS position, exactly where the serial walk does the same mutation:
// with the workers parked, a source-cache miss resolves its sources, a
// prototype seeds its children's sources; then that prim's subtree is walked
// again (ranked at this position) and committed in place. A prim walked as
// an instance that turns out to be a prototype is repaired the same way,
// ignoring speculative claims for that root. Unresolved repairs and depth
// limits return false (the caller falls back to the serial walk).
bool Cache::Impl::CommitWalk(std::vector<WalkItem> &items, uint32_t outer_parent,
                             const std::vector<uint32_t> &rank_prefix,
                             WalkCommitCtx &ctx) {
    std::vector<uint32_t> gidx(items.size(), UINT32_MAX);
    std::vector<uint32_t> rank = rank_prefix;
    rank.push_back(0);
    auto rewalk = [&](const WalkItem &it, uint32_t parent_g,
                      bool force_root_prototype) {
      ctx.rewalks.emplace_back();
      std::vector<WalkItem> &again = ctx.rewalks.back();
      std::unordered_set<std::string> local;
      SpecReadOnlyStore store;
      SpecReadOnlyTLS() = &store;
      SpeculativeWalk(BuildStageWork{Path(), it.path, 0,
                                     (it.flags & kWalkRoot) != 0, it.depth},
                      rank, &again, ctx.can_donate, ctx.donate, ctx.claims,
                      &local, nullptr, force_root_prototype);
      SpecReadOnlyTLS() = nullptr;
      // A resolved source miss can expose an unseeded prototype: commit may
      // seed it once before a forced re-walk. Repeated misses, or a forced
      // prototype whose children are still unseeded, cannot make progress.
      if (again.empty() || (again[0].flags & kWalkMiss) ||
          (force_root_prototype && (again[0].flags & kWalkSeed)))
        return false;
      return CommitWalk(again, parent_g, rank, ctx);
    };
    size_t k = 0;
    while (k < items.size()) {
      WalkItem &it = items[k];
      rank.back() = static_cast<uint32_t>(k);
      const uint32_t parent_g =
          it.parent == UINT32_MAX ? outer_parent : gidx[it.parent];
      if (it.task >= 0) {
        std::vector<WalkItem> *sub = ctx.task_items(it.task);
        if (!sub || !CommitWalk(*sub, parent_g, rank, ctx)) return false;
        ++k;
        continue;
      }
      if (it.flags & kWalkFail) return false;
      if (it.flags & kWalkMiss) {
        ++ctx.source_rewalks;
        ctx.Pause();
        (void)SourcesForPath(it.path, ctx.warn, ctx.err);
        ctx.Resume();
        if (!rewalk(it, parent_g, false)) return false;
        ++k;
        continue;
      }
      const bool registered = (it.flags & kWalkRegistered) != 0;
      const bool walked_as_instance = (it.flags & kWalkSpecInstance) != 0;
      bool is_instance = false;
      if (registered) {
        const std::string &path = it.path.str();
        AssignPrototype(path, *it.ikey, false);
        auto pit = prototype_of.find(path);
        is_instance = pit != prototype_of.end() && pit->second.proto != path;
        if (pit != prototype_of.end() && !is_instance)
          ctx.claims->ConfirmPrototype(*it.ikey);
        it.ikey.reset();  // the prototype maps keep their own copy
      }
      if (((it.flags & kWalkSeed) || walked_as_instance) && !is_instance) {
        if (walked_as_instance) ++ctx.speculative_rewalks;
        else ++ctx.seed_rewalks;
        // A prototype whose child sources are not seeded yet: seed them as
        // the serial walk does (its registration above is idempotent when
        // the re-walk registers it again), then walk its subtree. A speculative
        // instance may have relied on a claim from a discarded subtree; its
        // children need the same seeding before the forced prototype re-walk.
        ctx.Pause();
        std::vector<Src> shared_srcs;
        for (const Src &s : *it.srcs) {
          if (!s.variant && Mapping(s.map_idx).MapsFrom(s.site)) {
            shared_srcs.push_back(s);
            shared_srcs.back().spec_state.v = s.spec_state.v;
          }
        }
        const std::vector<std::string> children = ComposeChildNames(shared_srcs);
        for (const std::string &cn : children) {
          const Path child = it.path.append_child_unchecked(cn);
          const std::string ck = SourcesKey(0, child.str());
          if (!sources_cache.contains(ck)) {
            std::vector<Src> base = DeriveChildSources(shared_srcs, cn, child.str(),
                                                       ctx.warn, ctx.err);
            GetOrCreateCachedSources(ck) =
                ExpandList(base, child.str(), ctx.warn, ctx.err);
          }
        }
        ctx.Resume();
        if (!rewalk(it, parent_g, true)) return false;
        ++k;
        continue;
      }
      const uint32_t idx = ctx.base + static_cast<uint32_t>(ctx.nodes.size());
      if (is_instance) it.flags |= kWalkIsInstance;
      ctx.nodes.push_back(&it);
      if (it.flags & kWalkRoot) {
        ctx.parents.push_back(UINT32_MAX);
        ctx.roots.push_back(idx);
      } else {
        ctx.parents.push_back(parent_g);
      }
      if (registered) RecordInstanceIndex(it.path.str(), idx);
      fill_.push_back({idx, it.srcs});
      gidx[k] = idx;
      k = (is_instance && !walked_as_instance) ? it.end : k + 1;
    }
    return true;
  }

// Build the committed prims into `out` in parallel: each PrimSpec at its
// index (name, path, instance prototype) with its children in commit order
// (ascending index, as the serial walk's set_parent appends them), then the
// roots in commit order.
void Cache::Impl::MaterializeWalk(Layer *out, WalkCommitCtx &ctx, int threads) {
    const size_t n = ctx.nodes.size();
    const size_t base = ctx.base;
    // Children (CSR over parent index), filled in commit order.
    std::vector<uint32_t> off(n + 1, 0);
    for (size_t i = 0; i < n; ++i) {
      const uint32_t p = ctx.parents[i];
      if (p != UINT32_MAX) ++off[p - base + 1];
    }
    for (size_t i = 0; i < n; ++i) off[i + 1] += off[i];
    std::vector<uint32_t> kids(off[n]);
    // Parent indices are strictly earlier than their children. Once an item
    // has been visited, its parent entry is dead and can hold its own child
    // cursor. This avoids copying `off` into a separate cursor vector.
    for (size_t i = 0; i < n; ++i) {
      const uint32_t p = ctx.parents[i];
      if (p != UINT32_MAX)
        kids[ctx.parents[p - base]++] = static_cast<uint32_t>(base + i);
      ctx.parents[i] = off[i];
    }
    out->resize_prims(base + n);
    auto build = [&](size_t lo, size_t hi) {
      for (size_t i = lo; i < hi; ++i) {
        WalkItem &it = *ctx.nodes[i];
        PrimSpec &ps = *out->prim_mutable(static_cast<uint32_t>(base + i));
        ps.set_name(it.path.name());
        if (it.flags & kWalkIsInstance) {
          // prototype_of no longer changes (prefer_min=false assignments
          // never demote a prototype): the same value the commit saw.
          ps.meta().instance_prototype() = prototype_of.find(it.path.str())->second.proto.str();
        }
        ps.set_path(std::move(it.path));
        if (off[i + 1] > off[i])
          ps.mutable_child_indices().assign(kids.begin() + off[i],
                                            kids.begin() + off[i + 1]);
      }
    };
    const size_t T = std::max<size_t>(1, std::min<size_t>(static_cast<size_t>(threads), 64));
    if (T == 1 || n < 65536) {
      build(0, n);
    } else {
      std::vector<std::thread> pool;
      pool.reserve(T - 1);
      for (size_t t = 1; t < T; ++t)
        pool.emplace_back([&build, t, n, T]() { build(n * t / T, n * (t + 1) / T); });
      build(0, n / T);
      for (std::thread &th : pool) th.join();
    }
    for (uint32_t r : ctx.roots) out->add_root(r);
  }

// Subtree-parallel structure walk with the serial walk's exact output.
// This thread walks the roots, handing every depth-2 entry to the task queue;
// worker threads walk tasks and, whenever some worker is idle with nothing
// queued, hand off entries of their own walk as new tasks (so one huge
// subtree still spreads over all threads). This thread then commits the top
// items in DFS order, splicing each task's items in as soon as it is done
// (CommitWalk) and freeing them. Returns false -- with `out`, fill_ and the
// instancing maps reset to earlier-batch seeds -- when a commit hits a failed
// item or cannot repair a speculative result; the caller runs the serial walk.
bool Cache::Impl::ParallelStructureWalk(Layer *out,
                                        const std::vector<std::string> &root_names,
                                        int threads,
                                        const std::function<void()> &before_materialize,
                                        std::string *warn, std::string *err) {
    if (threads < 2) return false;
    struct TaskRec {
      std::vector<BuildStageWork> roots;  // same-parent sibling bundle
      std::vector<uint32_t> rank;  // DFS rank of the placeholder
      std::vector<WalkItem> items;
      std::atomic<bool> done{false};
    };
    std::unique_ptr<WalkClaims> claims(new WalkClaims());
    if (batch_scope_) claims->seeded = &batch_scope_->seeded_keys;
    std::deque<TaskRec> recs;    // grows only (stable element addresses)
    // Task ids not yet taken, DFS-earliest first: the commit consumes tasks
    // in DFS order, so the earliest pending one is always the most urgent.
    auto later = [&recs](int32_t a, int32_t b) {
      return recs[static_cast<size_t>(b)].rank < recs[static_cast<size_t>(a)].rank;
    };
    std::priority_queue<int32_t, std::vector<int32_t>, decltype(later)> queue(later);
    std::mutex mu;
    std::condition_variable cv;
    // Set once the commit is over: until then its re-walks can add tasks.
    bool stop = false;
    std::atomic<int> idle{0};
    std::atomic<int> queued{0};
    size_t bundled_roots = 0;  // extra sibling entries per queued task
    WalkPause pause;
    // Task lookup by id without the queue lock: a fixed two-level table whose
    // entries are written (under `mu`) before the id is published. The
    // committing thread reaches a placeholder only after the task that made it
    // is done (acquire), so it always sees the entry.
    constexpr size_t kTaskChunk = size_t(1) << 16;
    std::vector<std::unique_ptr<TaskRec *[]>> task_table(size_t(1) << 14);
    // Completion handoff to the committing thread (see ctx.task_items).
    std::mutex cmu;
    std::condition_variable ccv;
    std::atomic<bool> commit_waiting{false};

    auto add_task = [&](std::vector<BuildStageWork> &&roots,
                        const std::vector<uint32_t> &rank) {
      // Every donating worker and the popping ones share `mu`: copy the rank
      // before taking it, and wake a worker after releasing it (a waiter
      // woken under the lock only blocks on it again).
      std::vector<uint32_t> rank_copy(rank);
      int32_t id;
      {
        std::lock_guard<std::mutex> lk(mu);
        id = static_cast<int32_t>(recs.size());
        if (!roots.empty()) bundled_roots += roots.size() - 1;
        recs.emplace_back();
        recs.back().roots = std::move(roots);
        recs.back().rank = std::move(rank_copy);
        std::unique_ptr<TaskRec *[]> &chunk = task_table[size_t(id) / kTaskChunk];
        if (!chunk) chunk.reset(new TaskRec *[kTaskChunk]);
        chunk[size_t(id) % kTaskChunk] = &recs.back();
        queue.push(id);
        queued.fetch_add(1);
      }
      cv.notify_one();
      return id;
    };

    std::vector<std::thread> pool;
    pool.reserve(static_cast<size_t>(threads));
    for (int t = 0; t < threads; ++t) {
      pool.emplace_back([&]() {
        SpecReadOnlyStore store;
        SpecReadOnlyTLS() = &store;
        // Hand off work whenever a worker idles with nothing queued: the
        // commit consumes in DFS order, so short tasks keep it fed (coarser
        // hand-off measured slower: long tasks stall the in-order commit).
        const WalkCanDonate can_donate = [&](const BuildStageWork &) {
          return idle.load(std::memory_order_relaxed) >
                 queued.load(std::memory_order_relaxed);
        };
        const WalkDonate donate = [&](std::vector<BuildStageWork> &&roots,
                                      const std::vector<uint32_t> &rank) {
          return add_task(std::move(roots), rank);
        };
        for (;;) {
          int32_t id;
          TaskRec *cur = nullptr;
          {
            std::unique_lock<std::mutex> lk(mu);
            idle.fetch_add(1);
            cv.wait(lk, [&] {
              return stop || !queue.empty();
            });
            idle.fetch_sub(1);
            if (stop) break;
            id = queue.top();
            queue.pop();
            queued.fetch_sub(1);
            // (deque growth may move its block map: index under the lock;
            // the element itself never moves)
            cur = &recs[static_cast<size_t>(id)];
          }
          TaskRec &rec = *cur;
          pause.Enter();  // parks right away while a pause is held
          std::unordered_set<std::string> local;
          for (const BuildStageWork &root : rec.roots) {
            SpeculativeWalk(root, rec.rank, &rec.items, can_donate, donate,
                            claims.get(), &local, &pause);
          }
          // Items live until MaterializeWalk; drop the push_back growth slack
          // now, before the commit takes pointers into the vector.
          if (rec.items.capacity() > rec.items.size() + rec.items.size() / 8) {
            std::vector<WalkItem>(std::make_move_iterator(rec.items.begin()),
                                  std::make_move_iterator(rec.items.end()))
                .swap(rec.items);
          }
          store.vals.clear();
          pause.Leave();
          rec.done.store(true, std::memory_order_seq_cst);
          if (commit_waiting.load(std::memory_order_seq_cst)) {
            std::lock_guard<std::mutex> lk(cmu);
            ccv.notify_one();
          }
        }
        SpecReadOnlyTLS() = nullptr;
      });
    }

    // Top phase on this thread (normal spec resolution; workers only read).
    std::vector<WalkItem> top;
    std::unordered_set<std::string> top_keys;
    {
      SpecReadOnlyStore store;
      SpecReadOnlyTLS() = &store;
      const WalkCanDonate top_can_donate = [&](const BuildStageWork &w) {
        return w.depth >= 2;
      };
      const WalkDonate top_donate = [&](std::vector<BuildStageWork> &&roots,
                                        const std::vector<uint32_t> &rank) {
        return add_task(std::move(roots), rank);
      };
      for (const std::string &nm : root_names) {
        SpeculativeWalk({Path("/" + nm), Path("/" + nm), 0, true, 1}, {},
                        &top, top_can_donate, top_donate, claims.get(),
                        &top_keys, nullptr);
      }
      SpecReadOnlyTLS() = nullptr;
    }
    WalkCommitCtx ctx;
    // The commit appends about one entry per cached source set (the warm
    // cached ~one per composed prim): reserve once instead of doubling
    // these through ~10 M serial appends.
    ctx.nodes.reserve(sources_cache.size());
    ctx.parents.reserve(sources_cache.size());
    fill_.reserve(fill_.size() + sources_cache.size());
    ctx.task_items = [&](int32_t j) -> std::vector<WalkItem> * {
      TaskRec &rec = *task_table[size_t(j) / kTaskChunk][size_t(j) % kTaskChunk];
      // Tasks are mostly done by the time the commit reaches them: check,
      // spin briefly, and only then block (workers notify only a waiter).
      for (int spin = 0; spin < 4096 && !rec.done.load(std::memory_order_acquire);
           ++spin) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
        _mm_pause();
#elif defined(_MSC_VER) && defined(_M_ARM64)
        __yield();
#endif
      }
      if (!rec.done.load(std::memory_order_acquire)) {
        commit_waiting.store(true, std::memory_order_seq_cst);
        std::unique_lock<std::mutex> lk(cmu);
        ccv.wait(lk, [&] { return rec.done.load(std::memory_order_seq_cst); });
        commit_waiting.store(false, std::memory_order_relaxed);
      }
      return &rec.items;
    };
    ctx.pause = &pause;
    // A re-walk on this thread hands entries to idle workers like they do.
    ctx.can_donate = [&](const BuildStageWork &) {
      return idle.load(std::memory_order_relaxed) >
             queued.load(std::memory_order_relaxed);
    };
    ctx.donate = [&](std::vector<BuildStageWork> &&roots,
                     const std::vector<uint32_t> &rank) {
      return add_task(std::move(roots), rank);
    };
    ctx.claims = claims.get();
    ctx.warn = warn;
    ctx.err = err;
    ctx.base = static_cast<uint32_t>(out->prim_count());
    const bool ok = CommitWalk(top, UINT32_MAX, {}, ctx);
    {
      std::lock_guard<std::mutex> lk(mu);
      stop = true;
    }
    cv.notify_all();
    for (std::thread &th : pool) th.join();
    if (ok) {
      before_materialize();
      MaterializeWalk(out, ctx, threads);
    }
    if (!ok) {
      *out = Layer();
      fill_.clear();
      prototype_by_key.clear();
      prototype_of.clear();
      instances_by_prototype.clear();
      instance_key_order.clear();
      instance_prim_index_.clear();
      // Discard this attempt's registrations, but retain earlier batches'
      // authoritative prototypes. The serial fallback must start with the
      // same seeds as BuildStage did before the speculative walk.
      if (batch_scope_) {
        for (const auto &kp : batch_scope_->seeded_protos) {
          prototype_by_key[kp.first] = PathStr(kp.second);
          instance_key_order.push_back(kp.first);
        }
      }
    }
    if (options.enable_timing)
      LIGHTUSD_LOG_I("[next_walk] tasks=" + UIntToStr(recs.size()) +
                     " bundled_roots=" + UIntToStr(bundled_roots) +
                     " speculative_rewalks=" + UIntToStr(ctx.speculative_rewalks) +
                     " seed_rewalks=" + UIntToStr(ctx.seed_rewalks) +
                     " source_rewalks=" + UIntToStr(ctx.source_rewalks) +
                     " serial_fallback=" + UIntToStr(ok ? 0 : 1));
    return ok;
  }

}}  // namespace lightusd::pcp
