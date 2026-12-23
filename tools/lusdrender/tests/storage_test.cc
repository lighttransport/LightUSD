// SPDX-License-Identifier: Apache-2.0
// Compact storage must return exactly what was stored: the packed environment
// map (EnvImage) and the per-run triangle materials (TriStoreRuns).
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "build_gate.hh"
#include "lusdr_types.hh"

namespace {

int g_failures = 0;
void Check(bool ok, const char *what) {
  if (ok) return;
  std::fprintf(stderr, "FAIL: %s\n", what);
  ++g_failures;
}

// `spread`: how far a tile's half-float codes range (0: constant tiles).
void TestEnv(int width, int height, unsigned spread, unsigned base) {
  std::mt19937 rng(unsigned(width * 31 + height) ^ spread);
  lusdr::EnvImage img;
  img.width = width;
  img.height = height;
  img.half_scale = lusdr::Vec3{1.5f, 0.25f, 3.0f};
  const size_t n = size_t(width) * size_t(height);
  std::vector<uint16_t> codes(n * 3);
  for (uint16_t &c : codes) c = uint16_t(base + (spread ? rng() % (spread + 1) : 0));
  // A reference holding the same codes in tiles of one pixel: 0 bits each.
  img.half = codes;
  img.pixels.resize(n);
  img.DropFloatPixels();
  Check(img.pixels.empty() && img.half.empty(), "source arrays are released");
  Check(img.PixelCount() == n, "pixel count");
  for (size_t i = 0; i < n; ++i) {
    lusdr::EnvImage one;
    one.width = one.height = 1;
    one.half_scale = img.half_scale;
    one.half.assign(&codes[i * 3], &codes[i * 3] + 3);
    one.pixels.resize(1);
    one.DropFloatPixels();
    if (one.packed_tiles[0].low[0] != codes[i * 3] || one.packed_tiles[0].bits[0]) {
      Check(false, "one-pixel tile stores its code");
      return;
    }
    const lusdr::Vec3 a = img.Pixel(i), b = one.Pixel(0);
    if (std::memcmp(&a, &b, sizeof(a)) != 0) {
      std::fprintf(stderr, "%dx%d spread %u pixel %zu\n", width, height, spread, i);
      Check(false, "packed pixel equals the stored one");
      return;
    }
  }
}

void TestRuns() {
  std::mt19937 rng(7);
  lusdr::TriStoreRuns runs;
  std::vector<uint32_t> expected;
  Check(runs.empty() && runs.size() == 0, "empty");
  for (int r = 0; r < 500; ++r) {
    lusdr::TriStore t{};
    t.mat_id = rng() % 4;
    const size_t count = rng() % 6;  // 0 appends nothing
    runs.Append(t, count);
    expected.insert(expected.end(), count, t.mat_id);
  }
  Check(runs.size() == expected.size(), "size");
  for (size_t i = 0; i < expected.size(); ++i)
    if (runs[i].mat_id != expected[i]) {
      Check(false, "lookup");
      break;
    }
  size_t at = 0;
  uint32_t last = UINT32_MAX;
  bool ok = true;
  runs.ForEachRun([&](uint32_t mat, size_t first, size_t end) {
    ok = ok && first == at && end > first && mat != last;
    for (size_t i = first; i < end; ++i) ok = ok && expected[i] == mat;
    at = end;
    last = mat;
  });
  Check(ok && at == expected.size(), "runs cover everything once, merged");
}

// Four builds of 100 bytes with room for 250: never more than two at once, all
// admitted; one of 300 does not fit even alone.
void TestGate() {
  lusdr::BuildGate gate;
  auto fits = [](size_t n) { return n <= 250; };
  std::atomic<int> running{0}, most{0}, admitted{0};
  std::vector<std::thread> pool;
  for (int t = 0; t < 4; ++t)
    pool.emplace_back([&] {
      const auto slot = gate.Enter(100, fits);
      if (!slot) return;
      ++admitted;
      const int now = ++running;
      int seen = most;
      while (now > seen && !most.compare_exchange_weak(seen, now)) {}
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      --running;
    });
  for (std::thread &t : pool) t.join();
  Check(admitted == 4, "builds wait for room");
  Check(most <= 2, "builds share the limit");
  Check(!gate.Enter(300, fits), "a build that never fits is refused");
  Check(bool(gate.Enter(250, fits)), "slots are returned");
}

}  // namespace

int main() {
  TestGate();
  for (unsigned spread : {0u, 1u, 6u, 200u, 900u, 5000u, 40000u, 65535u})
    TestEnv(37, 21, spread, spread > 20000 ? 0 : 0x3800);
  TestEnv(8, 8, 65535, 0);
  TestEnv(1, 9, 77, 100);
  TestRuns();
  if (g_failures == 0) std::puts("storage_test: ok");
  return g_failures ? 1 : 0;
}
