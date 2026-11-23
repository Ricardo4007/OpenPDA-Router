// Self-contained test for src/field_gpu.cpp.
//
//   * builds grids by hand (no raster.cpp needed: make_grid/build are unused),
//   * computes the field with the GPU delta-stepping kernel,
//   * computes the same field with a plain std::priority_queue Dijkstra written
//     below straight from docs/contracts + field.hpp, and
//   * requires every single cell to agree.
//
// The reference below is deliberately independent: it is a textbook Dijkstra
// over the documented cost model, not a call into field_cpu.cpp.  Its window
// rule mirrors `compute_field_cpu` (the semantic reference) exactly, including
// the degenerate-but-valid one-cell rectangle and the off-board clamp.
//
// Build (see build/build_tests_llvm.ps1):
//   clang-cl /std:c++latest /O2 /MT /EHsc /arch:AVX2
//       /Iinclude tests/test_field_gpu.cpp src/field_gpu.cpp ...
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <queue>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "openpda/field_gpu.hpp"

using namespace openpda;

namespace {

int g_failures = 0;

void fail(const std::string& why) {
  std::printf("  FAIL: %s\n", why.c_str());
  ++g_failures;
}

void check(bool ok, const std::string& why) {
  if (!ok) fail(why);
}

// ---------------------------------------------------------------- grid setup
Grid make_test_grid(int w, int h, int L = 2) {
  Grid g;
  g.W = w;
  g.H = h;
  g.N = w * h;
  g.L = L;
  g.cell = 50'000;
  const size_t n = (size_t)g.N;
  g.occ.assign((size_t)L * n, kOccFree);
  g.fixed.assign((size_t)L * n, 0);
  g.via_ok.assign(n, 1);
  g.via_ok_fixed.assign(n, 1);
  g.pad_near.assign(n, 0);
  g.hist.assign((size_t)L * n, 0);
  return g;
}

void block_cell(Grid& g, int layer, int x, int y) {
  if (x < 0 || y < 0 || x >= g.W || y >= g.H) return;
  g.fixed[(size_t)g.idx(layer, x, y)] = 1;
}

/// Make (x,y) a clean, via-legal start on every layer.
void clear_cell(Grid& g, int x, int y) {
  if (x < 0 || y < 0 || x >= g.W || y >= g.H) return;
  for (int l = 0; l < g.L; ++l) {
    const size_t v = (size_t)g.idx(l, x, y);
    g.occ[v] = kOccFree;
    g.fixed[v] = 0;
    g.hist[v] = 0;
  }
  const size_t rem = (size_t)(y * g.W + x);
  g.via_ok[rem] = 1;
  g.via_ok_fixed[rem] = 1;
}

// Deterministic pseudo-random numbers: the test must be reproducible.
struct Lcg {
  std::uint64_t s = 0x9E3779B97F4A7C15ull;
  std::uint32_t next() {
    s = s * 6364136223846793005ull + 1442695040888963407ull;
    return (std::uint32_t)(s >> 33);
  }
  std::uint32_t below(std::uint32_t n) { return n ? next() % n : 0; }
};

/// A rich but deterministic pattern: pads/holes, foreign soft copper with
/// history, conflict cells, net-0 mounting holes, the net's own copper and
/// via-forbidden columns.  Covers every branch of `fg_prep`.
void build_pattern(Grid& g, std::uint8_t net, std::uint32_t seed) {
  Lcg rng;
  rng.s = seed;
  const int W = g.W, H = g.H, L = g.L;
  for (int i = 0; i < 18; ++i) block_cell(g, (int)rng.below((std::uint32_t)L),
                                          (int)rng.below((std::uint32_t)W),
                                          (int)rng.below((std::uint32_t)H));
  for (int i = 0; i < 24; ++i) {   // foreign soft copper with history
    const int x = (int)rng.below((std::uint32_t)W), y = (int)rng.below((std::uint32_t)H);
    const int v = g.idx((int)rng.below((std::uint32_t)L), x, y);
    g.occ[(size_t)v] = (std::uint8_t)(10u + rng.below(4));   // never `net`
    g.hist[(size_t)v] = (std::uint16_t)rng.below(5);
  }
  for (int i = 0; i < 4; ++i) {    // conflict: two nets claim the cell
    const int x = (int)rng.below((std::uint32_t)W), y = (int)rng.below((std::uint32_t)H);
    for (int l = 0; l < L; ++l) g.occ[(size_t)g.idx(l, x, y)] = kOccConflict;
  }
  for (int i = 0; i < 3; ++i) {    // net-0 pad: fixed, painted free
    const int x = (int)rng.below((std::uint32_t)W), y = (int)rng.below((std::uint32_t)H);
    for (int l = 0; l < L; ++l) {
      const size_t v = (size_t)g.idx(l, x, y);
      g.occ[v] = kOccFree;
      g.fixed[v] = 1;
    }
  }
  for (int i = 0; i < 6; ++i) {    // the routed net's own copper
    const int x = (int)rng.below((std::uint32_t)W), y = (int)rng.below((std::uint32_t)H);
    g.occ[(size_t)g.idx((int)rng.below((std::uint32_t)L), x, y)] = net;
  }
  for (int i = 0; i < 10; ++i) g.via_ok[(size_t)rng.below((std::uint32_t)g.N)] = 0;
}

// ------------------------------------------------------------- CPU reference
// Straight from the contract in field.hpp / field_gpu.hpp: entry cost applies to
// planar moves only; a via needs every layer cell unfixed and a legal via site.
struct CpuField {
  std::vector<std::uint32_t> d;
  unsigned long long pops = 0;
  unsigned long long updates = 0;
};

/// Cost of entering `v`, or kDistInf when it may not be entered.  Mirrors
/// `passable()` + `enter_cost()` in field_cpu.cpp.
std::uint32_t enter_cost(const Grid& g, std::uint8_t net, std::uint32_t rip, bool allow_rip, int v) {
  const std::uint8_t o = g.occ[(size_t)v];
  if (o == kOccConflict) return kDistInf;
  if (o == net) return 0u;          // own copper, including its own pads
  if (g.fixed[(size_t)v]) return kDistInf;
  if (o == 0) return 0u;
  if (!allow_rip) return kDistInf;
  return rip + (std::uint32_t)g.hist[(size_t)v];
}

/// Inclusive cell window, mirroring `compute_field_cpu`.  A rectangle that is
/// `valid()` but zero-width is a legitimate one-cell window; an off-board one is
/// clamped to the last row/column rather than refused.
struct CellWin {
  int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};

CellWin window_cells(const Grid& g, const Rect* win) {
  CellWin w{0, 0, g.W - 1, g.H - 1};
  if (win == nullptr || !win->valid()) return w;
  const auto cf = [&](nm v, int lim) -> int {
    const long long c = (long long)(v / g.cell);
    return (int)std::clamp<long long>(c, 0, lim);
  };
  w.x0 = cf(win->x0, g.W - 1);
  w.y0 = cf(win->y0, g.H - 1);
  w.x1 = cf(win->x1, g.W - 1);
  w.y1 = cf(win->y1, g.H - 1);
  if (w.x1 < w.x0 || w.y1 < w.y0) w = CellWin{0, 0, g.W - 1, g.H - 1};
  return w;
}

CpuField cpu_dijkstra(const Grid& g, std::span<const std::int32_t> targets, std::uint8_t net,
                      std::uint32_t rip, std::uint32_t via, bool allow_via, bool allow_rip,
                      const Rect* win) {
  const size_t n = (size_t)g.N;
  const int L = g.L;
  CpuField out;
  out.d.assign((size_t)L * n, kDistInf);

  const CellWin w = window_cells(g, win);
  const auto in_win = [&](int v) {
    const int x = v % g.W;
    const int y = (v % g.N) / g.W;
    return x >= w.x0 && x <= w.x1 && y >= w.y0 && y <= w.y1;
  };

  using QE = std::pair<std::uint32_t, int>;
  std::priority_queue<QE, std::vector<QE>, std::greater<QE>> pq;
  for (const std::int32_t t : targets) {
    if (t < 0 || (size_t)t >= (size_t)L * n) continue;
    if (!in_win((int)t)) continue;
    if (enter_cost(g, net, rip, allow_rip, (int)t) == kDistInf) continue;   // impassable seed
    if (out.d[(size_t)t] != 0) {
      out.d[(size_t)t] = 0;
      pq.push({0u, (int)t});
    }
  }

  const int dx8[8] = {1, -1, 0, 0, 1, 1, -1, -1};
  const int dy8[8] = {0, 0, 1, -1, 1, -1, 1, -1};
  const std::uint32_t w8[8] = {kCostStraight, kCostStraight, kCostStraight, kCostStraight,
                               kCostDiagonal, kCostDiagonal, kCostDiagonal, kCostDiagonal};

  while (!pq.empty()) {
    const auto [du, u] = pq.top();
    pq.pop();
    if (du != out.d[(size_t)u]) continue;   // stale entry
    ++out.pops;
    const int layer = u / g.N;
    const int rem = u % g.N;
    const int y = rem / g.W;
    const int x = rem % g.W;
    const int base = layer * g.N;
    for (int e = 0; e < 8; ++e) {
      const int px = x + dx8[e], py = y + dy8[e];
      if (px < 0 || py < 0 || px >= g.W || py >= g.H) continue;
      const int v = base + py * g.W + px;
      if (!in_win(v)) continue;
      const std::uint32_t c = enter_cost(g, net, rip, allow_rip, v);
      if (c == kDistInf) continue;
      const std::uint32_t nd = du + w8[e] + c;
      if (nd < out.d[(size_t)v]) {
        out.d[(size_t)v] = nd;
        pq.push({nd, v});
        ++out.updates;
      }
    }
    if (allow_via && in_win(rem)) {
      bool any_fixed = false, own = false, conflict = false;
      for (int l = 0; l < L; ++l) {
        const size_t at = (size_t)l * n + (size_t)rem;
        any_fixed = any_fixed || g.fixed[at] != 0;
        own = own || g.occ[at] == net;
        conflict = conflict || g.occ[at] == kOccConflict;
      }
      const bool own_ok = own && g.via_ok_fixed[(size_t)rem] != 0;
      if (!any_fixed && !conflict && (g.via_ok[(size_t)rem] || own_ok)) {
        for (int l = 0; l < L; ++l) {
          if (l == layer) continue;
          const int v = l * g.N + rem;
          const std::uint32_t c = enter_cost(g, net, rip, allow_rip, v);
          if (c == kDistInf) continue;
          const std::uint32_t nd = du + via + c;
          if (nd < out.d[(size_t)v]) {
            out.d[(size_t)v] = nd;
            pq.push({nd, v});
            ++out.updates;
          }
        }
      }
    }
  }
  return out;
}

// ------------------------------------------------------------------- compare
struct Diff {
  size_t mismatches = 0;
  size_t first = SIZE_MAX;
  std::uint32_t gpu = 0, cpu = 0;
};

/// Every cell of every layer -- never a sample.
Diff compare(const std::vector<std::uint32_t>& gpu, const std::vector<std::uint32_t>& cpu,
             const Grid& g) {
  Diff diff;
  const size_t total = (size_t)g.L * (size_t)g.N;
  for (size_t v = 0; v < total; ++v) {
    if (gpu[v] != cpu[v]) {
      if (diff.mismatches == 0) {
        diff.first = v;
        diff.gpu = gpu[v];
        diff.cpu = cpu[v];
      }
      ++diff.mismatches;
    }
  }
  return diff;
}

/// Cells outside the window that are not kDistInf.  Must always be 0.
size_t outside_set(const std::vector<std::uint32_t>& d, const Grid& g, const CellWin& w) {
  size_t bad = 0;
  for (int layer = 0; layer < g.L; ++layer) {
    for (int y = 0; y < g.H; ++y) {
      for (int x = 0; x < g.W; ++x) {
        if (x >= w.x0 && x <= w.x1 && y >= w.y0 && y <= w.y1) continue;
        if (d[(size_t)g.idx(layer, x, y)] != kDistInf) ++bad;
      }
    }
  }
  return bad;
}

void report_diff(const Diff& d, const Grid& g, const char* label) {
  if (d.mismatches == 0) {
    std::printf("  %-22s all cells equal\n", label);
    return;
  }
  const int layer = (int)(d.first / (size_t)g.N);
  const int rem = (int)(d.first % (size_t)g.N);
  std::printf("  %-22s %zu mismatches, first at layer %d (%d,%d): gpu=%u cpu=%u\n", label,
              d.mismatches, layer, rem % g.W, rem / g.W, d.gpu, d.cpu);
}

double now_ms() {
  using clk = std::chrono::steady_clock;
  static const auto t0 = clk::now();
  return std::chrono::duration<double, std::milli>(clk::now() - t0).count();
}

/// Re-read `OPENPDA_GPU_DELTA`.  `delta == 0` clears the override, so the
/// built-in bucket width applies again.  The delta is read once at session
/// init, hence the shutdown/re-init; the cubin blob makes that cheap.
void set_gpu_delta_for_test(unsigned delta) {
  char buf[32] = {};
  if (delta != 0) std::snprintf(buf, sizeof buf, "%u", delta);
  _putenv_s("OPENPDA_GPU_DELTA", buf);
  gpu_shutdown();
  check(gpu_available(), "GPU re-initialised after a delta change");
}

// ------------------------------------------------------------- parity driver
struct Params {
  std::uint8_t net = 1;
  std::uint32_t rip = 11;
  std::uint32_t via = kCostVia;
  bool allow_via = true;
  bool allow_rip = true;
};

struct CaseResult {
  bool ok = true;
  size_t mismatches = 0;
  size_t outside = 0;
};

/// One exhaustive GPU-vs-reference comparison.  `win` may be null (whole board).
CaseResult parity_case(const std::string& name, const Grid& g, const Params& p,
                       std::span<const std::int32_t> targets, const Rect* win) {
  const size_t total = (size_t)g.L * (size_t)g.N;
  std::vector<std::uint32_t> gpu(total, kDistInf);

  FieldSpec spec;
  spec.grid = &g;
  spec.net = p.net;
  spec.rip_pen = p.rip;
  spec.via_cost = p.via;
  spec.allow_via = p.allow_via;
  spec.allow_rip = p.allow_rip;
  if (win != nullptr) spec.window = *win;

  FieldStats st;
  CaseResult r;
  if (!compute_field_gpu(spec, targets, gpu.data(), &st)) {
    fail(name + ": compute_field_gpu returned false");
    r.ok = false;
    return r;
  }
  const CpuField cpu =
      cpu_dijkstra(g, targets, p.net, p.rip, p.via, p.allow_via, p.allow_rip, win);
  const Diff d = compare(gpu, cpu.d, g);
  const CellWin w = window_cells(g, win);
  r.mismatches = d.mismatches;
  r.outside = outside_set(gpu, g, w);
  if (d.mismatches != 0) {
    const int layer = (int)(d.first / (size_t)g.N);
    const int rem = (int)(d.first % (size_t)g.N);
    std::printf("  %s: %zu mismatches, first L%d (%d,%d): gpu=%u cpu=%u\n", name.c_str(),
                d.mismatches, layer, rem % g.W, rem / g.W, d.gpu, d.cpu);
  }
  if (r.outside != 0) std::printf("  %s: %zu cells leaked outside the window\n", name.c_str(), r.outside);
  check(d.mismatches == 0, name + ": every cell matches the CPU field");
  check(r.outside == 0, name + ": nothing outside the window");
  r.ok = d.mismatches == 0 && r.outside == 0;
  return r;
}

// ---------------------------------------------------------------- test cases
// A few obstacles plus a wall with a single gap: forces a long detour and makes
// half the board unreachable from the source.
void test_wall() {
  std::printf("test 1: 200x120 grid, obstacles + wall with one gap\n");
  Grid g = make_test_grid(200, 120);
  Lcg rng;
  for (int i = 0; i < 40; ++i) {
    const int x = (int)rng.below(200), y = (int)rng.below(120);
    for (int layer = 0; layer < 2; ++layer) block_cell(g, layer, x, y);
  }
  for (int y = 0; y < 120; ++y) {
    if (y >= 58 && y <= 61) continue;   // the only gap
    for (int layer = 0; layer < 2; ++layer) block_cell(g, layer, 100, y);
  }
  // some foreign copper with history cost, on both layers
  for (int i = 0; i < 60; ++i) {
    const int x = (int)rng.below(200), y = (int)rng.below(120);
    for (int layer = 0; layer < 2; ++layer) {
      const int v = g.idx(layer, x, y);
      g.occ[(size_t)v] = (std::uint8_t)(1 + rng.below(4));
      g.hist[(size_t)v] = (std::uint16_t)rng.below(4);
    }
  }
  const std::int32_t target = g.idx(0, 10, 10);

  FieldSpec spec;
  spec.grid = &g;
  spec.net = 2;
  spec.rip_pen = 37;
  spec.via_cost = kCostVia;
  spec.allow_via = true;

  std::vector<std::uint32_t> gpu(2 * (size_t)g.N, kDistInf);
  FieldStats st;
  const bool ok = compute_field_gpu(spec, std::span<const std::int32_t>(&target, 1), gpu.data(), &st);
  check(ok, "compute_field_gpu returned true");
  if (!ok) return;

  const CpuField cpu = cpu_dijkstra(g, std::span<const std::int32_t>(&target, 1), spec.net,
                                    spec.rip_pen, spec.via_cost, spec.allow_via, spec.allow_rip,
                                    nullptr);
  const Diff d = compare(gpu, cpu.d, g);
  report_diff(d, g, "gpu vs cpu");
  check(d.mismatches == 0, "every cell matches the CPU field");
  check(gpu[(size_t)target] == 0, "target distance is 0");

  size_t unreachable = 0;
  std::uint32_t far = 0;
  for (size_t v = 0; v < gpu.size(); ++v) {
    if (gpu[v] == kDistInf) ++unreachable;
    else far = std::max(far, gpu[v]);
  }
  std::printf("  max dist %u, %zu unreachable cells, %llu cpu pops, %llu cpu improvements\n", far,
              unreachable, cpu.pops, cpu.updates);
  check(unreachable > 0, "the wall leaves cells unreachable");
  std::printf("  gpu %.2f ms (%llu relaxations, backend=%s)\n", st.ms, st.relaxations, st.backend);
}

// Real board size: 1301 x 901 cells (65.05 x 45.05 mm at 0.05 mm).
void test_board(const bool full_compare) {
  std::printf("test 2: 1301x901 grid (2.34 M cells), 2500 random obstacles\n");
  Grid g = make_test_grid(1301, 901);
  Lcg rng;
  rng.s = 12345;
  for (int i = 0; i < 2500; ++i) {
    const int x = (int)rng.below(1301), y = (int)rng.below(901);
    const int layer = (int)rng.below(2);
    block_cell(g, layer, x, y);
  }
  for (int i = 0; i < 900; ++i) {   // foreign copper on both layers
    const int x = (int)rng.below(1301), y = (int)rng.below(901);
    for (int layer = 0; layer < 2; ++layer) {
      const int v = g.idx(layer, x, y);
      g.occ[(size_t)v] = (std::uint8_t)(1 + rng.below(6));
      g.hist[(size_t)v] = (std::uint16_t)rng.below(5);
    }
  }
  // vias only where the DRC would allow them: drop a few, keep most
  for (int i = 0; i < 4000; ++i) g.via_ok[(size_t)rng.below((std::uint32_t)g.N)] = 0;

  const std::int32_t t0 = g.idx(0, 40, 40);
  const std::int32_t t1 = g.idx(1, 1200, 850);
  const std::int32_t targets[2] = {t0, t1};

  FieldSpec spec;
  spec.grid = &g;
  spec.net = 3;
  spec.rip_pen = 20;
  spec.via_cost = kCostVia;
  spec.allow_via = true;

  std::vector<std::uint32_t> gpu(2 * (size_t)g.N, kDistInf);
  FieldStats st;
  const double tGpu0 = now_ms();
  const bool ok = compute_field_gpu(spec, std::span<const std::int32_t>(targets, 2), gpu.data(), &st);
  const double tGpu1 = now_ms();
  check(ok, "compute_field_gpu returned true");
  if (!ok) return;

  const double tCpu0 = now_ms();
  const CpuField cpu =
      cpu_dijkstra(g, std::span<const std::int32_t>(targets, 2), spec.net, spec.rip_pen,
                   spec.via_cost, spec.allow_via, spec.allow_rip, nullptr);
  const double tCpu1 = now_ms();

  // The stated requirement: a 400x300 sub-window must agree exactly.
  const int sx0 = 500, sy0 = 300;
  Diff sub;
  sub.mismatches = 0;
  for (int layer = 0; layer < 2; ++layer) {
    for (int y = sy0; y < sy0 + 300; ++y) {
      for (int x = sx0; x < sx0 + 400; ++x) {
        const size_t v = (size_t)g.idx(layer, x, y);
        if (gpu[v] != cpu.d[v]) ++sub.mismatches;
      }
    }
  }
  std::printf("  sub-window 400x300     %s\n",
              sub.mismatches == 0 ? "all cells equal" : "MISMATCH");
  check(sub.mismatches == 0, "400x300 sub-window matches the CPU field");

  const Diff all = compare(gpu, cpu.d, g);
  report_diff(all, g, "whole board");
  if (full_compare) check(all.mismatches == 0, "whole board matches the CPU field");
  else if (all.mismatches != 0) std::printf("  (whole-board check informative only)\n");

  std::uint32_t far = 0;
  size_t unreachable = 0;
  for (size_t v = 0; v < gpu.size(); ++v) {
    if (gpu[v] == kDistInf) ++unreachable;
    else far = std::max(far, gpu[v]);
  }
  std::printf("  cells %d x 2, max dist %u, unreachable %zu\n", g.N, far, unreachable);
  std::printf("  gpu: %.2f ms (stats %.2f ms, %llu relaxations, %s)\n", tGpu1 - tGpu0, st.ms,
              st.relaxations, st.backend);

  // A real windowed computation on the big grid (not just a sub-region of the
  // whole-board field): the window is 400x300 cells, the board is 1301x901, so
  // the list sizing, the seed filter and the outside-window invariant all run
  // at production scale.
  {
    Rect win;
    win.x0 = 400 * g.cell;
    win.y0 = 250 * g.cell;
    win.x1 = 799 * g.cell;
    win.y1 = 549 * g.cell;
    const std::int32_t wt[2] = {g.idx(0, 610, 400), g.idx(1, 650, 420)};
    const CaseResult r =
        parity_case("big board, 400x300 window", g, Params{3, 20, kCostVia, true, true},
                    std::span<const std::int32_t>(wt, 2), &win);
    std::printf("  windowed 400x300 on the big board: %zu mismatches, %zu leaks\n", r.mismatches,
                r.outside);
  }

  // Second call on the same grid: the device buffers and the pinned staging
  // area are already sized, so this is the steady-state number.
  std::vector<std::uint32_t> warm(2 * (size_t)g.N, kDistInf);
  FieldStats st2;
  const double tWarm0 = now_ms();
  const bool ok2 = compute_field_gpu(spec, std::span<const std::int32_t>(targets, 2), warm.data(), &st2);
  const double tWarm1 = now_ms();
  check(ok2, "warm second call returned true");
  check(std::memcmp(warm.data(), gpu.data(), gpu.size() * sizeof(std::uint32_t)) == 0,
        "the warm call reproduces the same field");
  std::printf("  gpu (warm, buffers already sized): %.2f ms\n", tWarm1 - tWarm0);
  std::printf("  cpu: %.2f ms (%.1fx slower than warm gpu), %llu pops, %llu improvements\n",
              tCpu1 - tCpu0, (tCpu1 - tCpu0) / std::max(1e-9, tWarm1 - tWarm0), cpu.pops,
              cpu.updates);
}

// Window restriction, plus determinism of a repeated call.
void test_window_and_determinism() {
  std::printf("test 3: 200x120 grid, window restriction\n");
  Grid g = make_test_grid(200, 120);
  Lcg rng;
  rng.s = 777;
  for (int i = 0; i < 50; ++i) {
    block_cell(g, (int)rng.below(2), (int)rng.below(200), (int)rng.below(120));
  }
  const std::int32_t target = g.idx(0, 60, 50);

  Rect win;
  win.x0 = 20 * g.cell;
  win.y0 = 10 * g.cell;
  win.x1 = 121 * g.cell;
  win.y1 = 91 * g.cell;

  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.rip_pen = 11;
  spec.allow_via = true;
  spec.window = win;

  std::vector<std::uint32_t> gpu(2 * (size_t)g.N, kDistInf);
  std::vector<std::uint32_t> gpu2(2 * (size_t)g.N, kDistInf);
  FieldStats st;
  const bool ok = compute_field_gpu(spec, std::span<const std::int32_t>(&target, 1), gpu.data(), &st);
  check(ok, "compute_field_gpu (window) returned true");
  if (!ok) return;
  check(compute_field_gpu(spec, std::span<const std::int32_t>(&target, 1), gpu2.data(), &st),
        "second call returned true");
  check(std::memcmp(gpu.data(), gpu2.data(), gpu.size() * sizeof(std::uint32_t)) == 0,
        "the field is deterministic");

  const CpuField cpu = cpu_dijkstra(g, std::span<const std::int32_t>(&target, 1), spec.net,
                                    spec.rip_pen, spec.via_cost, spec.allow_via, spec.allow_rip,
                                    &win);
  const Diff d = compare(gpu, cpu.d, g);
  report_diff(d, g, "gpu vs cpu (window)");
  check(d.mismatches == 0, "windowed field matches the CPU field");

  // every cell outside the window must still be unreachable
  const CellWin w = window_cells(g, &win);
  const size_t outside = outside_set(gpu, g, w);
  std::printf("  cells outside the window with a finite value: %zu (must be 0)\n", outside);
  check(outside == 0, "nothing leaks outside the window");
  std::printf("  gpu %.2f ms (%llu relaxations)\n", st.ms, st.relaxations);
}

// Vias disabled must also match, and must differ from the via-enabled field.
void test_no_via() {
  std::printf("test 4: 120x90 grid, vias disabled\n");
  Grid g = make_test_grid(120, 90);
  // make layer 0 and layer 1 each a dead end on their own: any path needs a via
  for (int y = 0; y < 90; ++y) {
    if (y == 45) continue;
    block_cell(g, 0, 60, y);
  }
  const std::int32_t target = g.idx(0, 10, 10);
  const std::int32_t probe = g.idx(0, 100, 10);

  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;  // net 0 is the "no net" id; a fixed pad is passable for it
  spec.rip_pen = 0;
  spec.allow_via = false;

  std::vector<std::uint32_t> gpu(2 * (size_t)g.N, kDistInf);
  FieldStats st;
  check(compute_field_gpu(spec, std::span<const std::int32_t>(&target, 1), gpu.data(), &st),
        "compute_field_gpu (no via) returned true");
  const CpuField cpu = cpu_dijkstra(g, std::span<const std::int32_t>(&target, 1), spec.net,
                                    spec.rip_pen, spec.via_cost, spec.allow_via, spec.allow_rip,
                                    nullptr);
  const Diff d = compare(gpu, cpu.d, g);
  report_diff(d, g, "gpu vs cpu");
  check(d.mismatches == 0, "no-via field matches the CPU field");
  check(gpu[(size_t)probe] != gpu[(size_t)g.idx(1, 100, 10)],
        "the two layers are reached separately");
  std::printf("  gpu %.2f ms\n", st.ms);
}

// `gpu_shutdown()` frees the device buffers.  The upload cache must not survive
// it: the next call reallocates a buffer at a different address but the old
// cached (grid pointer, version) pair could still match and skip the upload.
void test_shutdown_reuse() {
  std::printf("test 5: shutdown then reuse\n");
  Grid g = make_test_grid(80, 60);
  for (int i = 0; i < 30; ++i) block_cell(g, i % 2, 10 + i, 20);
  const std::int32_t target = g.idx(0, 5, 5);
  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.rip_pen = 7;
  spec.allow_via = true;

  std::vector<std::uint32_t> first(2 * (size_t)g.N, kDistInf);
  std::vector<std::uint32_t> second(2 * (size_t)g.N, kDistInf);
  FieldStats st;
  check(compute_field_gpu(spec, std::span<const std::int32_t>(&target, 1), first.data(), &st),
        "first call before shutdown returned true");
  gpu_shutdown();
  check(compute_field_gpu(spec, std::span<const std::int32_t>(&target, 1), second.data(), &st),
        "call after shutdown returned true");
  check(std::memcmp(first.data(), second.data(), first.size() * sizeof(std::uint32_t)) == 0,
        "the field after shutdown is identical");
}

// The plane upload cache used to key on `(Grid address, Grid::version)`.  Every
// fresh Grid starts at version 0, and two Grid objects of the same shape land at
// the same address (a reused stack slot here, a second `route()` call in
// production), so the second grid silently kept reading the first grid's
// occupancy planes.  This is the regression test, made deterministic: the same
// Grid object at the same address with the same (unchanged) version gets
// different planes, which is exactly what the old key could not see.
void test_upload_cache_identity() {
  std::printf("test 6: upload cache identity (same object, same version, new planes)\n");
  const int W = 64, H = 48;
  Grid g = make_test_grid(W, H);
  std::vector<std::uint32_t> field((size_t)g.L * g.N, kDistInf);
  std::int32_t spec_target = 0;

  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.rip_pen = 5;
  spec.allow_via = true;

  const auto run = [&](const char* what) {
    const std::span<const std::int32_t> targets(&spec_target, 1);
    FieldStats st;
    check(compute_field_gpu(spec, targets, field.data(), &st),
          std::string(what) + ": compute_field_gpu returned true");
    const CpuField cpu = cpu_dijkstra(g, targets, spec.net, spec.rip_pen, spec.via_cost,
                                      spec.allow_via, spec.allow_rip, nullptr);
    const Diff d = compare(field, cpu.d, g);
    report_diff(d, g, what);
    check(d.mismatches == 0, std::string(what) + ": every cell matches the CPU field");
  };

  // Pattern A: a vertical wall on layer 0.  `version` stays 0 throughout.
  for (int y = 0; y < H; y += 3) block_cell(g, 0, 20, y);
  spec_target = g.idx(0, 2, 2);
  run("pattern A");

  // Pattern B on the *same* object: different walls, different target, same
  // address, same version.  The upload cache must notice the content change.
  g.fixed.assign((size_t)g.L * g.N, 0);
  for (int x = 0; x < W; ++x) block_cell(g, 1, x, 30);
  spec_target = g.idx(0, 40, 40);
  run("pattern B");

  // And a third pattern that only changes one plane byte near the target (a
  // single pad), which a coarser "did anything change" check would miss.
  g.fixed.assign((size_t)g.L * g.N, 0);
  block_cell(g, 0, 41, 40);   // right next to the (40,40) target
  spec_target = g.idx(0, 40, 40);
  run("pattern C (one pad)");
}

// A via may sit on the net's own copper when `via_ok_fixed` clears pads and
// holes, even though `via_ok` (which is net-agnostic) forbids it; and
// `via_ok_fixed` alone is *not* enough when the cell is not the net's copper.
void test_via_exemptions() {
  std::printf("test 7: via site exemptions (own copper / foreign pad)\n");

  struct SiteCase {
    const char* name;
    bool own_copper;      // paint occ = net on layer 0 at the via site
    bool foreign_pad;     // paint fixed = 1 on layer 1 at the via site
    bool expect_crosses;  // right half reachable -> the via was legal
  };
  const SiteCase cases[] = {
      {"own copper + via_ok_fixed", true, false, true},
      {"free cell, via_ok=0", false, false, false},
      {"foreign pad on the far layer", true, true, false},
  };

  for (const SiteCase& c : cases) {
    Grid g = make_test_grid(17, 13, 2);
    for (int y = 0; y < 13; ++y) block_cell(g, 0, 8, y);   // wall on layer 0
    // No via anywhere except (4,6), and only via the own-copper exemption:
    // `via_ok` is net-agnostic and forbids a via next to any copper, so the
    // net's own track is the only way through.
    g.via_ok.assign((size_t)g.N, 0);
    g.via_ok_fixed.assign((size_t)g.N, 1);
    if (c.own_copper) {
      g.occ[(size_t)g.idx(0, 4, 6)] = 1;   // net == 1
    }
    if (c.foreign_pad) {
      g.fixed[(size_t)g.idx(1, 4, 6)] = 1;
      g.occ[(size_t)g.idx(1, 4, 6)] = 7;   // another net's pad
    }
    const std::int32_t target = g.idx(0, 1, 6);
    const std::int32_t right = g.idx(1, 15, 6);   // the far side, on layer 1

    Params p;
    const CaseResult r =
        parity_case(c.name, g, p, std::span<const std::int32_t>(&target, 1), nullptr);
    if (!r.ok) continue;

    FieldSpec spec;
    spec.grid = &g;
    spec.net = p.net;
    spec.rip_pen = p.rip;
    spec.allow_via = true;
    std::vector<std::uint32_t> field(2 * (size_t)g.N, kDistInf);
    FieldStats st;
    if (!compute_field_gpu(spec, std::span<const std::int32_t>(&target, 1), field.data(), &st)) {
      fail(std::string(c.name) + ": GPU declined");
      continue;
    }
    const bool crosses = field[(size_t)right] != kDistInf;
    std::printf("  %-30s right side %s (expected %s)\n", c.name,
                crosses ? "reachable" : "unreachable", c.expect_crosses ? "reachable" : "unreachable");
    check(crosses == c.expect_crosses, std::string(c.name) + ": via legality");
  }
}

// The embedded SASS blob and the NVRTC-compiled kernel must produce the same
// field; a stale blob (kernel edited, cubin not regenerated) would show up here
// as a difference even though the hash gate should have rejected it.
void test_kernel_paths() {
  std::printf("test 9: embedded cubin vs NVRTC vs PTX kernel path\n");
  Grid g = make_test_grid(129, 97, 4);
  build_pattern(g, 2, 31'337);
  const std::int32_t targets[2] = {g.idx(0, 20, 20), g.idx(2, 100, 70)};
  Rect win;
  win.x0 = 10 * g.cell;
  win.y0 = 10 * g.cell;
  win.x1 = 110 * g.cell;
  win.y1 = 80 * g.cell;

  FieldSpec spec;
  spec.grid = &g;
  spec.net = 2;
  spec.rip_pen = 13;
  spec.allow_via = true;
  spec.window = win;

  const size_t total = (size_t)g.L * (size_t)g.N;
  std::vector<std::vector<std::uint32_t>> fields;
  const char* modes[] = {"blob", "nvrtc", "ptx"};
  for (const char* mode : modes) {
    _putenv_s("OPENPDA_GPU_KERNEL", mode);
    gpu_shutdown();
    if (!gpu_available()) {
      std::printf("  %-6s unavailable: %s\n", mode, gpu_description());
      fields.emplace_back(total, kDistInf);   // marker; compared below
      continue;
    }
    std::vector<std::uint32_t> f(total, kDistInf);
    FieldStats st;
    const bool ok = compute_field_gpu(spec, std::span<const std::int32_t>(targets, 2), f.data(), &st);
    check(ok, std::string("kernel path ") + mode + ": compute_field_gpu returned true");
    std::printf("  %-6s %s\n", mode, gpu_description());
    fields.push_back(std::move(f));
  }
  _putenv_s("OPENPDA_GPU_KERNEL", "");   // back to the default (blob preferred)
  gpu_shutdown();
  check(gpu_available(), "GPU re-initialised on the default kernel path");

  for (size_t i = 1; i < fields.size(); ++i) {
    check(fields[i].size() == fields[0].size() &&
              std::memcmp(fields[i].data(), fields[0].data(),
                          fields[0].size() * sizeof(std::uint32_t)) == 0,
          std::string("kernel path ") + modes[i] + " matches the embedded cubin");
  }
}

// The exhaustive matrix: every cell of every layer, small deterministic grids,
// every window shape.  Two delta values: the default (the whole field fits in
// one bucket on these grids) and a tiny one, which forces many promotions
// through the loose list and the "last block promotes" handshake.
void run_window_matrix(int L, const Params& p, const char* mode_tag, const char* delta_tag) {
  const int W = 17, H = 13;
  const nm c = 50'000;
  struct WinSpec {
    const char* name;
    nm x0, y0, x1, y1;
    bool whole;   // ignore the rectangle, use the whole board
  };
  const WinSpec wins[] = {
      {"whole board", 0, 0, 0, 0, true},
      {"window == board", 0, 0, 16 * c, 12 * c, false},
      {"edge left 0..3", 0, 0, 3 * c, 12 * c, false},
      {"edge right 13..16", 13 * c, 0, 16 * c, 12 * c, false},
      {"edge top 0..3", 0, 0, 16 * c, 3 * c, false},
      {"edge bottom 9..12", 0, 9 * c, 16 * c, 12 * c, false},
      {"corner TL 3x3", 0, 0, 2 * c, 2 * c, false},
      {"corner TR 3x3", 14 * c, 0, 16 * c, 2 * c, false},
      {"corner BL 3x3", 0, 10 * c, 2 * c, 12 * c, false},
      {"corner BR 3x3", 14 * c, 10 * c, 16 * c, 12 * c, false},
      {"1x1 centre (8,6)", 8 * c, 6 * c, 8 * c, 6 * c, false},
      {"1xN column x=4", 4 * c, 0, 4 * c, 12 * c, false},
      {"Nx1 row y=5", 0, 5 * c, 16 * c, 5 * c, false},
      {"partly outside left/top", -2 * c, -2 * c, 6 * c, 6 * c, false},
      {"partly outside right/bot", 11 * c, 8 * c, 30 * c, 30 * c, false},
      {"fully outside right/bot", 40 * c, 40 * c, 50 * c, 50 * c, false},
      {"non-cell-aligned", 3 * c + 1234, 2 * c + 2345, 9 * c + 4321, 7 * c + 999, false},
  };

  size_t cases = 0, bad = 0, mismatches = 0, leaks = 0;
  for (const WinSpec& ws : wins) {
    Grid g = make_test_grid(W, H, L);
    build_pattern(g, p.net, 0xC0FFEEu + (std::uint32_t)L * 17u);
    Rect win{ws.x0, ws.y0, ws.x1, ws.y1};

    // Put the seeds inside the window, on two different layers, so the case is
    // never vacuous: a 1x1 window still computes a (one-cell) field.
    const CellWin cw = window_cells(g, ws.whole ? nullptr : &win);
    const int sx = (cw.x0 + cw.x1) / 2;
    const int sy = (cw.y0 + cw.y1) / 2;
    clear_cell(g, sx, sy);
    std::int32_t targets[2] = {g.idx(0, sx, sy), g.idx(L > 1 ? 1 : 0, sx, sy)};
    const std::span<const std::int32_t> ts(targets, L > 1 ? 2u : 1u);

    const CaseResult r = parity_case(std::string(mode_tag) + "/" + ws.name, g, p, ts,
                                     ws.whole ? nullptr : &win);
    ++cases;
    mismatches += r.mismatches;
    leaks += r.outside;
    if (!r.ok) ++bad;
  }
  std::printf("  %-24s L=%d via=%d rip=%d %-11s %2zu cases, %zu bad, %zu mismatch cells, %zu leaks\n",
              mode_tag, L, (int)p.allow_via, (int)p.allow_rip, delta_tag, cases, bad, mismatches,
              leaks);
}

/// Cost values at the edges of the integer model: free ripping, a rip penalty
/// far above any real distance, a huge via cost and large history values.  A
/// wrap or a saturation difference shows up as a mismatch here.
void run_cost_matrix(const char* delta_tag) {
  struct CostCase {
    const char* name;
    std::uint32_t rip;
    std::uint32_t via;
    bool big_hist;
  };
  const CostCase cases[] = {
      {"rip=0", 0u, kCostVia, false},
      {"rip=1e6", 1'000'000u, kCostVia, false},
      {"rip=100e6", 100'000'000u, kCostVia, false},
      {"via=1e6", 11u, 1'000'000u, false},
      {"hist=60000", 11u, kCostVia, true},
  };
  for (const CostCase& c : cases) {
    Grid g = make_test_grid(17, 13, 2);
    build_pattern(g, 1, 4242);
    if (c.big_hist) {
      Lcg rng;
      rng.s = 5150;
      for (int i = 0; i < 40; ++i) {
        const int v = g.idx((int)rng.below(2), (int)rng.below(17), (int)rng.below(13));
        g.occ[(size_t)v] = (std::uint8_t)(10u + rng.below(4));
        g.hist[(size_t)v] = (std::uint16_t)(50'000u + rng.below(10'000));
      }
    }
    clear_cell(g, 8, 6);
    const std::int32_t targets[2] = {g.idx(0, 8, 6), g.idx(1, 8, 6)};
    Params p;
    p.rip = c.rip;
    p.via = c.via;
    const CaseResult r =
        parity_case(std::string("cost/") + c.name, g, p, std::span<const std::int32_t>(targets, 2),
                    nullptr);
    std::printf("  %-24s %-11s %zu mismatches\n", c.name, delta_tag, r.mismatches);
  }
}

void test_parity_matrix() {
  std::printf("test 8: exhaustive parity matrix (17x13, L=2/4/8, every window shape)\n");

  // Default bucket width first, then a tiny one: on a 17x13 board the whole
  // field fits in a single 1024-wide bucket, so only the small delta exercises
  // the loose list, the promotion and the multi-level handshake.
  for (int pass = 0; pass < 2; ++pass) {
    const char* delta_tag = pass == 0 ? "default-bkt" : "delta=7";
    if (pass == 1) set_gpu_delta_for_test(7u);
    for (int L : {2, 4, 8}) {
      for (int mode = 0; mode < 3; ++mode) {
        Params p;
        p.allow_via = (mode != 1);
        p.allow_rip = (mode != 2);
        const char* tag = mode == 0 ? "via+rip" : mode == 1 ? "no via" : "no rip";
        run_window_matrix(L, p, delta_tag, tag);
      }
    }
    run_cost_matrix(delta_tag);
  }
  set_gpu_delta_for_test(0);   // back to the built-in default

  // Empty seed set and an impassable seed must both produce the all-INF field
  // on both backends, not a crash or a partially seeded field.
  {
    Grid g = make_test_grid(17, 13, 4);
    build_pattern(g, 1, 99);
    Params p;
    std::vector<std::uint32_t> field((size_t)g.L * g.N, kDistInf);
    FieldSpec spec;
    spec.grid = &g;
    spec.net = p.net;
    spec.rip_pen = p.rip;
    spec.allow_via = true;
    FieldStats st;
    check(compute_field_gpu(spec, std::span<const std::int32_t>(), field.data(), &st),
          "empty seed set: returned true");
    size_t finite = 0;
    for (std::uint32_t v : field) finite += v != kDistInf;
    check(finite == 0, "empty seed set: every cell stays kDistInf");

    const std::int32_t pad = g.idx(0, 0, 0);
    g.fixed[(size_t)pad] = 1;   // net-0 pad: impassable for net 1
    check(compute_field_gpu(spec, std::span<const std::int32_t>(&pad, 1), field.data(), &st),
          "impassable seed: returned true");
    finite = 0;
    for (std::uint32_t v : field) finite += v != kDistInf;
    check(finite == 0, "impassable seed: every cell stays kDistInf");

    Rect tiny;
    tiny.x0 = 14 * g.cell;
    tiny.y0 = 10 * g.cell;
    tiny.x1 = 14 * g.cell;
    tiny.y1 = 10 * g.cell;
    spec.window = tiny;
    const std::int32_t outside = g.idx(0, 1, 1);
    check(compute_field_gpu(spec, std::span<const std::int32_t>(&outside, 1), field.data(), &st),
          "seed outside a 1x1 window: returned true");
    finite = 0;
    for (std::uint32_t v : field) finite += v != kDistInf;
    check(finite == 0, "seed outside a 1x1 window: every cell stays kDistInf");
  }
}

}  // namespace

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);   // keep partial output on a crash
  std::printf("== field_gpu test ==\n");
  if (!gpu_available()) {
    std::printf("GPU path unavailable, nothing to test.\n  %s\n", gpu_description());
    return 2;
  }
  std::printf("device: %s\n\n", gpu_description());

  test_wall();
  std::printf("\n");
  test_window_and_determinism();
  std::printf("\n");
  test_no_via();
  std::printf("\n");
  test_board(true);
  std::printf("\n");
  test_shutdown_reuse();
  std::printf("\n");
  test_upload_cache_identity();
  std::printf("\n");
  test_via_exemptions();
  std::printf("\n");
  test_kernel_paths();
  std::printf("\n");
  test_parity_matrix();

  gpu_shutdown();
  std::printf("\n%s (%d failure%s)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures,
              g_failures == 1 ? "" : "s");
  return g_failures == 0 ? 0 : 1;
}
