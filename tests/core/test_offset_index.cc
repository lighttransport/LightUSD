// SPDX-License-Identifier: Apache-2.0
#include "core/offset-index.hh"
#include "layer/layer.hh"
#include "pcp/cache-internal.hh"
#include <cassert>
#include <utility>

using namespace lightusd;

static int SameRow(const void*, uint32_t i, const void* key) {
  return i == *static_cast<const uint32_t*>(key);
}

static void TestProbes() {
  static_assert(sizeof(lu_offset_slot) == 8);
  assert(lu_offset_capacity(SIZE_MAX) == 0);
  assert(lu_offset_capacity(3) == 4);
  assert(lu_offset_capacity(4) == 8);
  detail::OffsetIndex index;
  // Every tag maps near the end of the table. Include identical tags and
  // overlapping clusters with different homes across growth and deletion.
  auto hash = [](uint32_t i) { return UINT32_MAX - i % 5; };
  for (uint32_t i = 0; i < 512; ++i) index.assign(hash(i), i);
  auto copy = index;
  for (uint32_t i = 0; i < 512; i += 3) {
    index.erase(hash(i), SameRow, nullptr, &i);
    index.erase(hash(i), SameRow, nullptr, &i);
  }
  auto moved = std::move(index);
  assert(index.empty());
  for (uint32_t i = 0; i < 512; ++i) {
    assert(copy.find(hash(i), SameRow, nullptr, &i) == i);
    assert(moved.find(hash(i), SameRow, nullptr, &i) ==
           (i % 3 ? i : UINT32_MAX));
  }
  index.reserve(SIZE_MAX);
  index.assign(1, 0);
  const uint32_t zero = 0;
  assert(index.find(1, SameRow, nullptr, &zero) == 0);
}

static void TestBuilder() {
  Layer layer;
  LayerBuilder builder(layer);
  for (uint32_t i = 0; i < 512; ++i) {
    assert(builder.begin_prim("P" + std::to_string(i), "Xform") == i);
    builder.end_prim();
  }
  for (uint32_t i = 512; i-- > 0;) {
    assert(builder.begin_prim("P" + std::to_string(i), "Xform") == i);
    builder.end_prim();
  }
  assert(layer.prim_count() == 512);

  PrimSpec duplicate("P0", "Xform");
  duplicate.set_path(Path("/P0"));
  layer.add_prim(std::move(duplicate));
  assert(builder.begin_prim("P0", "Xform") == 0);
  builder.end_prim();
  layer.finalize();
  assert(layer.index_at_path("/P0") == 512);
}

static void TestStackCache() {
  pcp::cache_detail::StackSpecCache cache;
  using namespace pcp::cache_detail;
  std::deque<PrimSpec> prims;
  auto insert = [&](const std::string &path, size_t count) {
    prims.emplace_back("P");
    prims.back().set_path(Path(path));
    std::vector<SpecRef> refs(count);
    for (size_t i = 0; i < count; ++i) {
      refs[i].spec = &prims.back();
      refs[i].layer_offset.offset = static_cast<double>(i);
    }
    return &cache.insert(7, refs);  // Force collisions across every block.
  };
  const auto *first = insert("/First", 1);
  const auto *full = insert("/Full", SpecStore::kBlock);
  const auto *large = insert("/Large", SpecStore::kBlock + 1);
  for (int i = 0; i < 256; ++i) insert("/P" + std::to_string(i), 3);
  assert(cache.find("/First", 7) == first);
  assert(cache.find("/Full", 7) == full);
  assert(cache.find("/Large", 7) == large);
  assert(!cache.find("/Absent", 7));
  auto pinned = cache.take_values();
  assert(&pinned.lists[0] == first);
  assert(!cache.find("/First", 7));
  assert(cache.slots_.bytes() == 0 && cache.values.bytes() == 0);
  insert("/Again", 1);
  assert(full->rbegin()->layer_offset.offset == SpecStore::kBlock - 1);
  assert((*large)[SpecStore::kBlock].layer_offset.offset == SpecStore::kBlock);
  assert(first->front().spec == &prims.front());
  assert(cache.entry_count() == 1);
}

static void TestSamples() {
  TimeSampleBlock samples;
  const PropNameId id{1};
  auto asset = [](const char* path) { return Value::MakeAssetPath(path); };
  auto row = samples.add_dedup(id, 2, asset("a"));
  assert(samples.add_dedup(id, 1, asset("a")) == row);
  assert(samples.add(id, 3, asset("b")) != row);
  auto copy = samples;
  assert(samples.remap_asset_paths({{"a", "c"}, {"b", "d"}}) == 2);
  assert(samples.add_dedup(id, 4, asset("c")) == row);
  assert(samples.add_dedup(id, 5, asset("a")) != row);
  assert(samples.add_dedup(id, 6, asset("d")) != 1);
  assert(copy.add_dedup(id, 4, asset("a")) == row);
  assert(copy.get(id)->front().first == 1);
  assert(copy.stats().unique_values == 2);
  samples.release_payloads();
  assert(samples.add_dedup(id, 7, asset("c")) != row);
  samples.clear();
  assert(samples.empty());
  assert(samples.add_dedup(id, 1, asset("c")) == 0);
}

static void TestValueBlocks() {
  ValueBlockStorage pool;
  pool.reserve(3);
  for (int i = 0; i < 3; ++i) pool.store(Value(std::to_string(i)));
  // The source is in the pool being grown.
  assert(pool.store(*pool.get(2)) == 3);
  assert(*pool.get(3) == Value("2"));
  pool.reserve(1024);
  auto* pinned = pool.get(0);
  for (int i = 4; i < 4100; ++i)
    assert(pool.store(Value(std::to_string(i))) == static_cast<uint32_t>(i));
  assert(pool.get(0) == pinned);
  assert(pool.get(4100) == nullptr);
  auto copy = pool;
  pool.clear();
  assert(copy.count() == 4100 && !pool.count());
  for (uint32_t row : {1023u, 1024u, 2048u, 4099u})
    assert(*copy.get(row) == Value(std::to_string(row)));
  pool = copy;
  copy.release_payloads();
  assert(*pool.get(1024) == Value("1024"));
  assert(copy.get(1024)->is_empty());
  TimeSampleBlock samples;
  const PropNameId id{1};
  for (uint32_t i = 0; i < 2050; ++i)
    samples.add_dedup(id, i, Value::MakeAssetPath(std::to_string(i)));
  assert(samples.remap_asset_paths({{"2048", "mapped"}}) == 1);
  assert(samples.add_dedup(id, 3000, Value::MakeAssetPath("mapped")) == 2048);
}

static void TestSegmentedPrims() {
  Layer layer;
  layer.reserve(SIZE_MAX);
  layer.resize_prims(SIZE_MAX);
  assert(layer.prim_count() == 0);
  layer.reserve(256);
  const PrimSpec* first = nullptr;
  for (uint32_t i = 0; i < 1025; ++i) {
    const auto name = "P" + std::to_string(10000 + (i * 257) % 1025);
    PrimSpec prim(name, "Xform");
    prim.set_path(Path("/" + name));
    assert(layer.add_prim(std::move(prim)) == i);
    if (!i) first = layer.prim(0);
    assert(layer.prim(0) == first);
  }
  assert(layer.prims().capacity() == 1280);
  layer.sort_prims_by_path();
  uint32_t row = 0;
  for (const PrimSpec& prim : layer.prims()) {
    const auto name = "P" + std::to_string(10000 + row);
    assert(prim.name() == name);
    assert(layer.index_at_path("/" + name) == row++);
  }
  assert(row == 1025);
  Layer moved = std::move(layer);
  assert(layer.prim_count() == 0);
  moved.resize_prims(1550);
  assert(moved.prim(1024)->name() == "P11024");
  moved.release_prims();
  assert(moved.prims().capacity() == 0);
}

static void TestSourceRetirement() {
  pcp::cache_detail::SrcCache sources;
  auto* first = &sources.get_or_create("/First");
  first->emplace_back();
  first->front().site = "/First";
  for (int i = 0; i < 1024; ++i)
    sources.get_or_create("/S" + std::to_string(i));
  assert(sources.find("/First") == first);
  auto owner = sources.take_values();
  assert(!sources.size() && sources.vals_.bytes() == 0);
  assert(&owner[0] == first && first->front().site == "/First");
  auto moved = std::move(owner);
  assert(owner.empty() && &moved[0] == first);
  sources.get_or_create("/Other");
  assert(first->front().site == "/First");
}

int main() {
  TestSegmentedPrims();
  TestSourceRetirement();
  TestValueBlocks();
  TestProbes();
  TestBuilder();
  TestSamples();
  TestStackCache();
}
