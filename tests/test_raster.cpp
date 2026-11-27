// Tests for the rasteriser in src/raster.cpp.
//
// One executable, no framework.  Every check is counted; the process exits
// non-zero when any failed, so ctest sees it.  The suite covers:
//   1. a single SMD pad against an independent distance oracle (the grown
//      outline, and nothing just outside it),
//   2. layer isolation: a track stays on its own layer, a via reaches both,
//   3. `via_ok`: the pad keepout ring and the hole-to-hole reach,
//   4. byte-for-byte equality of the parallel build and a sequential mark loop,
//   5. the wall clock of a full 0.05 mm build with ~2500 items.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "openpda/field.hpp"
#include "openpda/raster.hpp"

namespace {

using namespace openpda;

constexpr double kPi = 3.14159265358979323846;
constexpr double kCellMm = 0.05;  // the default Rules::grid, in mm

int g_checks = 0;
int g_failures = 0;

void check(bool ok, const char* what, int line) {
  ++g_checks;
  if (ok) return;
  ++g_failures;
  if (g_failures <= 25) std::printf("FAIL line %d: %s\n", line, what);
}

void check_eq(long long got, long long want, const char* what, int line) {
  ++g_checks;
  if (got == want) return;
  ++g_failures;
  if (g_failures <= 25) {
    std::printf("FAIL line %d: %s\n  got %lld, want %lld\n", line, what, got, want);
  }
}

#define CHECK(cond) check((cond), #cond, __LINE__)
#define CHECK_EQ(got, want) check_eq(static_cast<long long>(got), static_cast<long long>(want), #got, __LINE__)

nm mm(double value) { return static_cast<nm>(std::llround(value * 1.0e6)); }

double mm_of(nm value) { return static_cast<double>(value) / 1.0e6; }

Item track(std::uint32_t net, std::uint8_t mask, double xa, double ya, double xb, double yb,
           double width) {
  Item it;
  it.kind = Kind::Segment;
  it.net = net;
  it.layer_mask = mask;
  it.a = {mm(xa), mm(ya)};
  it.b = {mm(xb), mm(yb)};
  it.radius = mm(width / 2.0);
  return it;
}

Item via(std::uint32_t net, double x, double y, double diameter, double drill) {
  Item it;
  it.kind = Kind::Via;
  it.net = net;
  it.layer_mask = static_cast<std::uint8_t>(kBitF | kBitB);
  it.a = it.b = {mm(x), mm(y)};
  it.radius = mm(diameter / 2.0);
  it.drill = mm(drill);
  it.smd = false;
  return it;
}

Item pad(std::uint32_t net, std::uint8_t mask, double x, double y, double sx, double sy,
         double corner, double rotation_deg, double drill) {
  Item it;
  it.kind = Kind::Pad;
  it.net = net;
  it.layer_mask = mask;
  it.a = it.b = {mm(x), mm(y)};
  it.radius = mm(corner);
  it.hx = mm(sx / 2.0);
  it.hy = mm(sy / 2.0);
  const double rad = rotation_deg * kPi / 180.0;
  it.ca = std::cos(rad);
  it.sa = std::sin(rad);
  it.drill = mm(drill);
  it.smd = drill <= 0.0;
  return it;
}

/// Compare the five grid planes cell by cell.  A3: the packed cell word is
/// compared as a whole *and* lane by lane, so a lane that moved inside the word
/// shows up as an error instead of cancelling out.
void compare_planes(const Grid& a, const Grid& b) {
  CHECK_EQ(a.N, b.N);
  const std::size_t n = static_cast<std::size_t>(a.N);
  int occ_bad = 0;
  int fixed_bad = 0;
  int hist_bad = 0;
  int word_bad = 0;
  int via_bad = 0;
  int first = -1;
  for (std::size_t i = 0; i < 2 * n; ++i) {
    if (a.cells[i] != b.cells[i]) ++word_bad;
    if (a.cell_occ(i) != b.cell_occ(i)) {
      if (first < 0) first = static_cast<int>(i);
      ++occ_bad;
    }
    if (a.cell_fixed(i) != b.cell_fixed(i)) ++fixed_bad;
    if (a.cell_hist(i) != b.cell_hist(i)) ++hist_bad;
  }
  for (std::size_t i = 0; i < n; ++i) {
    if (a.via_ok[i] != b.via_ok[i]) ++via_bad;
  }
  if (occ_bad + fixed_bad + via_bad + hist_bad != 0 && first >= 0) {
    std::printf("  first occ difference at idx %d (layer %d, cell %d,%d): %d vs %d\n", first,
                a.cell_layer(first), a.cell_x(first), a.cell_y(first),
                static_cast<int>(a.cell_occ(static_cast<std::size_t>(first))),
                static_cast<int>(b.cell_occ(static_cast<std::size_t>(first))));
  }
  CHECK_EQ(word_bad, 0);
  CHECK_EQ(occ_bad, 0);
  CHECK_EQ(fixed_bad, 0);
  CHECK_EQ(hist_bad, 0);
  CHECK_EQ(via_bad, 0);
}

/// Every occupancy/fixed lane of `[from, to)` is equal in both grids.
bool lanes_equal(const Grid& a, const Grid& b, std::size_t from, std::size_t to) {
  for (std::size_t i = from; i < to; ++i)
    if (a.cell_occ(i) != b.cell_occ(i) || a.cell_fixed(i) != b.cell_fixed(i)) return false;
  return true;
}

void compare_all_planes(const Grid& a, const Grid& b) {
  compare_planes(a, b);
  CHECK_EQ(a.via_ok_fixed.size(), b.via_ok_fixed.size());
  CHECK_EQ(a.pad_near.size(), b.pad_near.size());
  int guard_bad = 0;
  int near_bad = 0;
  for (std::size_t i = 0; i < a.via_ok_fixed.size() && i < b.via_ok_fixed.size(); ++i)
    guard_bad += a.via_ok_fixed[i] != b.via_ok_fixed[i] ? 1 : 0;
  for (std::size_t i = 0; i < a.pad_near.size() && i < b.pad_near.size(); ++i)
    near_bad += a.pad_near[i] != b.pad_near[i] ? 1 : 0;
  CHECK_EQ(guard_bad, 0);
  CHECK_EQ(near_bad, 0);
}

// --------------------------------------------------------------------- 1. pad

/// A pad's grown outline is exactly the set of cell centres whose distance to the
/// rounded rectangle is <= clearance + track_width/2 + RASTER_MARGIN.
void test_pad_outline() {
  const Rules rules;
  Grid grid = make_grid(mm(65.0), mm(45.0), rules.grid, rules);

  const double px = 5.0, py = 5.0;
  const double hx = 1.0, hy = 0.5, r = 0.25;
  const Item p = pad(1, kBitF, px, py, 2.0 * hx, 2.0 * hy, r, 0.0, 0.0);
  mark(grid, p, rules);

  auto distance_mm = [&](double x, double y) {
    const double qx = std::abs(x - px) - (hx - r);
    const double qy = std::abs(y - py) - (hy - r);
    return std::hypot(std::max(qx, 0.0), std::max(qy, 0.0)) + std::min(std::max(qx, qy), 0.0) - r;
  };
  const double grow = mm_of(rules.clearance) + mm_of(rules.track_width) / 2.0 + 0.005;

  int mismatches = 0;
  int inside = 0;
  for (int iy = 40; iy <= 160; ++iy) {
    for (int ix = 40; ix <= 160; ++ix) {
      const double d = distance_mm(ix * kCellMm, iy * kCellMm);
      if (std::abs(d - grow) < 1.0e-6) continue;  // a centre exactly on the outline
      const bool want = d <= grow;
      const bool got = grid.cell_fixed(static_cast<std::size_t>(grid.idx(kLayerF, ix, iy))) != 0;
      if (want != got) {
        if (mismatches == 0) {
          std::printf("  first pad mismatch at cell (%d,%d): distance %.4f mm, grow %.4f mm, "
                      "fixed %d\n", ix, iy, d, grow, static_cast<int>(got));
        }
        ++mismatches;
      }
      if (want) ++inside;
    }
  }
  CHECK_EQ(mismatches, 0);
  CHECK(inside > 1400);  // the grown outline holds ~1600 cells in this window

  // The copper itself is the pad's net and may not be ripped.
  CHECK_EQ(grid.cell_occ(static_cast<std::size_t>(grid.idx(kLayerF, 100, 100))), 1);
  CHECK_EQ(grid.cell_fixed(static_cast<std::size_t>(grid.idx(kLayerF, 100, 100))), 1);

  // Nothing just outside the grown outline: 6.30 mm is inside (0.30 < 0.315),
  // 6.35 mm is outside (0.35 > 0.315); likewise in y at 5.80 / 5.85.
  CHECK_EQ(grid.cell_fixed(static_cast<std::size_t>(grid.idx(kLayerF, 126, 100))), 1);
  CHECK_EQ(grid.cell_fixed(static_cast<std::size_t>(grid.idx(kLayerF, 127, 100))), 0);
  CHECK_EQ(grid.cell_occ(static_cast<std::size_t>(grid.idx(kLayerF, 127, 100))), 0);
  CHECK_EQ(grid.cell_fixed(static_cast<std::size_t>(grid.idx(kLayerF, 100, 116))), 1);
  CHECK_EQ(grid.cell_fixed(static_cast<std::size_t>(grid.idx(kLayerF, 100, 117))), 0);
  // The rounded corner, diagonally: (6.05, 5.55) is inside, (6.25, 5.75) is not.
  CHECK_EQ(grid.cell_fixed(static_cast<std::size_t>(grid.idx(kLayerF, 121, 111))), 1);
  CHECK_EQ(grid.cell_fixed(static_cast<std::size_t>(grid.idx(kLayerF, 125, 115))), 0);
  // The B.Cu side of the grid never hears about the pad.
  CHECK_EQ(grid.cell_fixed(static_cast<std::size_t>(grid.idx(kLayerB, 100, 100))), 0);
}

// ------------------------------------------------------------------ 2. layers

void test_layer_isolation() {
  const Rules rules;
  const Grid pristine = make_grid(mm(65.0), mm(45.0), rules.grid, rules);

  // An F.Cu track must leave the B.Cu plane exactly as it was.
  Grid f_only = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  mark(f_only, track(2, kBitF, 10.0, 10.0, 20.0, 10.0, 0.2), rules);
  CHECK(lanes_equal(pristine, f_only, static_cast<std::size_t>(pristine.N),
                    static_cast<std::size_t>(2 * pristine.N)));
  CHECK(!lanes_equal(pristine, f_only, 0, static_cast<std::size_t>(pristine.N)));

  // ... and a B.Cu track must leave the F.Cu plane alone.
  Grid b_only = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  mark(b_only, track(4, kBitB, 10.0, 15.0, 20.0, 15.0, 0.2), rules);
  CHECK(lanes_equal(pristine, b_only, 0, static_cast<std::size_t>(pristine.N)));
  CHECK(!lanes_equal(pristine, b_only, static_cast<std::size_t>(pristine.N),
                     static_cast<std::size_t>(2 * pristine.N)));

  CHECK_EQ(f_only.cell_occ(static_cast<std::size_t>(f_only.idx(kLayerF, 300, 200))), 2);  // 15, 10 mm
  CHECK_EQ(f_only.cell_occ(static_cast<std::size_t>(f_only.idx(kLayerB, 300, 200))), 0);
  CHECK_EQ(b_only.cell_occ(static_cast<std::size_t>(b_only.idx(kLayerB, 300, 300))), 4);  // 15, 15 mm
  CHECK_EQ(b_only.cell_occ(static_cast<std::size_t>(b_only.idx(kLayerF, 300, 300))), 0);

  // A via reaches both layers, and it is soft copper (never fixed).
  Grid with_via = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  mark(with_via, via(3, 30.0, 20.0, mm_of(rules.via_diameter), mm_of(rules.via_drill)), rules);
  const int centre_f = with_via.idx(kLayerF, 600, 400);  // 30.0, 20.0 mm
  const int centre_b = with_via.idx(kLayerB, 600, 400);
  CHECK_EQ(with_via.cell_occ(static_cast<std::size_t>(centre_f)), 3);
  CHECK_EQ(with_via.cell_occ(static_cast<std::size_t>(centre_b)), 3);
  CHECK_EQ(with_via.cell_fixed(static_cast<std::size_t>(centre_f)), 0);
  CHECK_EQ(with_via.cell_fixed(static_cast<std::size_t>(centre_b)), 0);
  // Track plane: grow = 0.21 + 0.1 + 0.005 -> radius 0.615 mm, so 0.60 mm is in
  // and 0.65 mm is out, on both layers.
  CHECK_EQ(with_via.cell_occ(static_cast<std::size_t>(with_via.idx(kLayerF, 612, 400))), 3);
  CHECK_EQ(with_via.cell_occ(static_cast<std::size_t>(with_via.idx(kLayerB, 612, 400))), 3);
  CHECK_EQ(with_via.cell_occ(static_cast<std::size_t>(with_via.idx(kLayerF, 613, 400))), 0);
  CHECK_EQ(with_via.cell_occ(static_cast<std::size_t>(with_via.idx(kLayerB, 613, 400))), 0);
  // Via plane: grow = 0.21 + 0.3 + 0.005 -> radius 0.815 mm.
  CHECK_EQ(with_via.via_ok[static_cast<std::size_t>(400 * with_via.W + 616)], 0);
  CHECK_EQ(with_via.via_ok[static_cast<std::size_t>(400 * with_via.W + 617)], 1);
}

// ---------------------------------------------------------------- 3. via_ok

void test_via_keepout() {
  const Rules rules;
  Grid grid = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  mark(grid, pad(1, kBitF, 5.0, 5.0, 2.0, 1.0, 0.25, 0.0, 0.0), rules);

  // Blocked at the pad centre and inside clearance + via radius + margin.
  CHECK_EQ(grid.via_ok[static_cast<std::size_t>(100 * grid.W + 100)], 0);
  CHECK_EQ(grid.via_ok[static_cast<std::size_t>(100 * grid.W + 107)], 0);  // 5.35 mm
  // The pad's own keepout radius is via_diameter/2 + via_to_own_pad = 0.40 mm
  // from the copper edge; the general via ring (0.515 mm) covers it here.
  CHECK_EQ(grid.via_ok[static_cast<std::size_t>(100 * grid.W + 128)], 0);  // 6.40 mm
  // Far away a via is fine.
  const int far = grid.idx(0, 200, 200);  // 10.0, 10.0 mm
  CHECK_EQ(grid.via_ok[static_cast<std::size_t>(far)], 1);
  const int far2 = grid.idx(0, 400, 300);
  CHECK_EQ(grid.via_ok[static_cast<std::size_t>(far2)], 1);

  // Make the pad keepout dominate the general via ring, so the test really
  // exercises `via_to_own_pad` and not just `clearance + via_diameter/2`.
  Rules wide;
  wide.clearance = 10'000;      // 0.01 mm
  wide.via_to_own_pad = 2'000'000;  // 2 mm
  Grid ring = make_grid(mm(65.0), mm(45.0), wide.grid, wide);
  mark(ring, pad(1, kBitF, 5.0, 5.0, 2.0, 1.0, 0.25, 0.0, 0.0), wide);
  // Copper edge at x = 6.0 mm; blocked to 8.3 mm, free from 8.35 mm.
  CHECK_EQ(ring.via_ok[static_cast<std::size_t>(100 * ring.W + 164)], 0);  // 8.20 mm
  CHECK_EQ(ring.via_ok[static_cast<std::size_t>(100 * ring.W + 167)], 1);  // 8.35 mm
  CHECK_EQ(ring.via_ok[static_cast<std::size_t>(100 * ring.W + 126)], 0);  // 6.30 mm

  // Hole-to-hole: a plated pad keeps a new via hole `drill/2 + via_drill/2 +
  // hole_to_hole` away even where the copper rules are narrower.
  Rules holed;
  holed.clearance = 10'000;
  holed.hole_to_hole = 2'000'000;  // 2 mm
  Grid holes = make_grid(mm(65.0), mm(45.0), holed.grid, holed);
  // 1 mm round THT pad with a 0.8 mm drill: hole reach = 0.4 + 0.15 + 2 + 0.005.
  mark(holes, pad(1, static_cast<std::uint8_t>(kBitF | kBitB), 5.0, 5.0, 1.0, 1.0, 0.5, 0.0,
                  0.8),
       holed);
  CHECK_EQ(holes.via_ok[static_cast<std::size_t>(100 * holes.W + 149)], 0);  // 7.45 mm
  CHECK_EQ(holes.via_ok[static_cast<std::size_t>(100 * holes.W + 153)], 1);  // 7.65 mm
  // The same pad without a drill has no hole ring at all.
  Grid plain = make_grid(mm(65.0), mm(45.0), holed.grid, holed);
  mark(plain, pad(1, static_cast<std::uint8_t>(kBitF | kBitB), 5.0, 5.0, 1.0, 1.0, 0.5, 0.0, 0.0),
       holed);
  CHECK_EQ(plain.via_ok[static_cast<std::size_t>(100 * plain.W + 149)], 1);
}

// --------------------------------------------------------------- 4. conflicts

void test_conflicts() {
  const Rules rules;
  Grid grid = make_grid(mm(65.0), mm(45.0), rules.grid, rules);

  mark(grid, pad(1, kBitF, 20.0, 20.0, 2.0, 2.0, 0.0, 0.0, 0.0), rules);
  const int centre = grid.idx(kLayerF, 400, 400);
  CHECK_EQ(grid.cell_occ(static_cast<std::size_t>(centre)), 1);
  CHECK_EQ(grid.cell_fixed(static_cast<std::size_t>(centre)), 1);

  // Another net on top of it: a conflict, still fixed.
  mark(grid, track(2, kBitF, 15.0, 20.0, 25.0, 20.0, 0.2), rules);
  CHECK_EQ(grid.cell_occ(static_cast<std::size_t>(centre)), kOccConflict);
  CHECK_EQ(grid.cell_fixed(static_cast<std::size_t>(centre)), 1);

  // The same net on top of its own copper: no conflict.
  Grid same = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  mark(same, pad(1, kBitF, 20.0, 20.0, 2.0, 2.0, 0.0, 0.0, 0.0), rules);
  mark(same, track(1, kBitF, 15.0, 20.0, 25.0, 20.0, 0.2), rules);
  CHECK_EQ(same.cell_occ(static_cast<std::size_t>(same.idx(kLayerF, 400, 400))), 1);
  CHECK_EQ(same.cell_fixed(static_cast<std::size_t>(same.idx(kLayerF, 400, 400))), 1);

  // Copper without a net blocks every net.
  Grid unowned = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  mark(unowned, pad(1, kBitF, 20.0, 20.0, 2.0, 2.0, 0.0, 0.0, 0.0), rules);
  mark(unowned, pad(0, kBitF, 20.0, 20.0, 1.0, 1.0, 0.0, 0.0, 0.0), rules);
  CHECK_EQ(unowned.cell_occ(static_cast<std::size_t>(unowned.idx(kLayerF, 400, 400))), kOccConflict);

  // `block` is the keepout door and marks the cell fixed for every net.
  Grid blocked = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  block(blocked, kLayerB, 700, 500);
  CHECK_EQ(blocked.cell_occ(static_cast<std::size_t>(blocked.idx(kLayerB, 700, 500))), kOccConflict);
  CHECK_EQ(blocked.cell_fixed(static_cast<std::size_t>(blocked.idx(kLayerB, 700, 500))), 1);
  CHECK_EQ(blocked.cell_occ(static_cast<std::size_t>(blocked.idx(kLayerF, 700, 500))), 0);
  block(blocked, kLayerB, -5, 500);  // out of range: ignored, no crash
  block(blocked, 7, 700, 500);
}

// ----------------------------------------------------------------- 5. borders

void test_grid_shape() {
  const Rules rules;
  const Grid grid = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  CHECK_EQ(grid.W, 1301);
  CHECK_EQ(grid.H, 901);
  CHECK_EQ(grid.N, 1'172'201);
  CHECK_EQ(grid.cell, rules.grid);
  // A3: one packed plane, `L*N` words of 4 bytes instead of three lanes of
  // 1+1+2 bytes in separate vectors.
  CHECK_EQ(grid.cells.size(), static_cast<std::size_t>(2 * grid.N));
  CHECK_EQ(sizeof(Grid::cells[0]), static_cast<std::size_t>(4));
  CHECK_EQ(grid.occ.size(), grid.cells.size());
  CHECK_EQ(grid.fixed.size(), grid.cells.size());
  CHECK_EQ(grid.hist.size(), grid.cells.size());
  CHECK_EQ(grid.via_ok.size(), static_cast<std::size_t>(grid.N));

  // `N` fits an int but `L*N` must too: every field index is an int.  This
  // board has N ~ 269 M and L=8, so the old code would overflow `plane`; the
  // guard must reject it before allocating.
  bool rejected_layer_cells = false;
  try {
    (void)make_grid(mm(820.0), mm(820.0), rules.grid, rules, 8);
  } catch (const std::invalid_argument&) {
    rejected_layer_cells = true;
  }
  CHECK(rejected_layer_cells);

  // Track border: ceil((0.5 + 0.1 + 0.005) / 0.05) = 13 cells.
  for (int layer = 0; layer < grid.L; ++layer) {
    CHECK_EQ(grid.cell_occ(static_cast<std::size_t>(grid.idx(layer, 12, 400))), kOccConflict);
    CHECK_EQ(grid.cell_fixed(static_cast<std::size_t>(grid.idx(layer, 12, 400))), 1);
    CHECK_EQ(grid.cell_occ(static_cast<std::size_t>(grid.idx(layer, 13, 400))), 0);
    CHECK_EQ(grid.cell_fixed(static_cast<std::size_t>(grid.idx(layer, 13, 400))), 0);
    CHECK_EQ(grid.cell_occ(static_cast<std::size_t>(grid.idx(layer, 650, 12))), kOccConflict);
    CHECK_EQ(grid.cell_occ(static_cast<std::size_t>(grid.idx(layer, 650, 13))), 0);
    CHECK_EQ(grid.cell_occ(static_cast<std::size_t>(grid.idx(layer, grid.W - 13, 400))), kOccConflict);
    CHECK_EQ(grid.cell_occ(static_cast<std::size_t>(grid.idx(layer, grid.W - 14, 400))), 0);
  }
  // Via border: ceil((0.5 + 0.3 + 0.005) / 0.05) = 17 cells.
  CHECK_EQ(grid.via_ok[static_cast<std::size_t>(400 * grid.W + 16)], 0);
  CHECK_EQ(grid.via_ok[static_cast<std::size_t>(400 * grid.W + 17)], 1);
  CHECK_EQ(grid.via_ok[static_cast<std::size_t>(16 * grid.W + 400)], 0);
  CHECK_EQ(grid.via_ok[static_cast<std::size_t>(17 * grid.W + 400)], 1);
  CHECK_EQ(grid.via_ok[static_cast<std::size_t>((grid.H - 17) * grid.W + 400)], 0);
  CHECK_EQ(grid.via_ok[static_cast<std::size_t>((grid.H - 18) * grid.W + 400)], 1);
}

/// An explicit clearance on an item replaces the board default even when it is
/// smaller.  That is what lets a neckdown escape corridor exist in the raster;
/// legality is still decided pairwise by the exact check at commit time.
void test_item_clearance() {
  const Rules rules;
  const int ix = static_cast<int>(std::lround(5.0 / kCellMm));
  const int iy = static_cast<int>(std::lround(5.3 / kCellMm));

  Grid narrow = make_grid(mm(10.0), mm(10.0), rules.grid, rules);
  Item t = track(1, kBitF, 2.0, 5.0, 8.0, 5.0, 0.2);
  t.clearance = mm(0.05);
  mark(narrow, t, rules);
  // The raster grows a segment by radius + clearance + track_width/2 + margin,
  // i.e. 0.255 mm here: 0.3 mm above the centreline must be free.
  CHECK_EQ(narrow.cell_occ(static_cast<std::size_t>(narrow.idx(kLayerF, ix, iy))), 0);

  Grid dflt = make_grid(mm(10.0), mm(10.0), rules.grid, rules);
  mark(dflt, track(1, kBitF, 2.0, 5.0, 8.0, 5.0, 0.2), rules);
  CHECK(dflt.cell_occ(static_cast<std::size_t>(dflt.idx(kLayerF, ix, iy))) != 0);
}

/// Items far outside the board, zero-size pads and rotations must not crash and
/// must not leak marks into the wrong rows or columns.
void test_degenerate_items() {
  const Rules rules;
  Grid grid = make_grid(mm(65.0), mm(45.0), rules.grid, rules);

  // Far off the board: every span is clipped away, nothing changes.
  std::vector<Item> far;
  far.push_back(track(1, kBitF, 500.0, 500.0, 600.0, 600.0, 0.2));
  far.push_back(pad(1, static_cast<std::uint8_t>(kBitF | kBitB), -300.0, -200.0, 1.0, 1.0, 0.0,
                    0.0, 0.8));
  far.push_back(via(2, 0.0, 1.0e6, 0.6, 0.3));
  build(grid, far, rules);
  const Grid pristine = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  compare_planes(grid, pristine);

  // A zero-size pad is a point of copper with the ordinary growth around it.
  Grid dot = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  mark(dot, pad(5, kBitF, 20.0, 20.0, 0.0, 0.0, 0.0, 0.0, 0.0), rules);
  CHECK_EQ(dot.cell_occ(static_cast<std::size_t>(dot.idx(kLayerF, 400, 400))), 5);
  CHECK_EQ(dot.cell_fixed(static_cast<std::size_t>(dot.idx(kLayerF, 400, 400))), 1);
  CHECK_EQ(dot.cell_occ(static_cast<std::size_t>(dot.idx(kLayerF, 406, 400))), 5);  // 0.30 <= 0.315
  CHECK_EQ(dot.cell_occ(static_cast<std::size_t>(dot.idx(kLayerF, 407, 400))), 0);  // 0.35 > 0.315

  // A 2 x 0.4 mm pad rotated by 90 degrees is tall and thin.
  Grid rot = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  mark(rot, pad(7, kBitF, 20.0, 20.0, 2.0, 0.4, 0.0, 90.0, 0.0), rules);
  CHECK_EQ(rot.cell_occ(static_cast<std::size_t>(rot.idx(kLayerF, 400, 410))), 7);  // +0.5 mm in y
  CHECK_EQ(rot.cell_occ(static_cast<std::size_t>(rot.idx(kLayerF, 412, 400))), 0);  // +0.6 mm in x
  CHECK_EQ(rot.cell_occ(static_cast<std::size_t>(rot.idx(kLayerF, 400, 426))), 7);  // +1.30 mm, inside
  CHECK_EQ(rot.cell_occ(static_cast<std::size_t>(rot.idx(kLayerF, 400, 427))), 0);  // +1.35 mm, outside
}

// ------------------------------------------------------- 6. synthetic board

std::vector<Item> synthetic_board(int count, std::uint32_t seed) {
  std::mt19937 rng(seed);
  auto unit = [&]() { return static_cast<double>(rng() % 1'000'001) / 1'000'000.0; };
  std::vector<Item> items;
  items.reserve(static_cast<std::size_t>(count));
  for (int i = 0; i < count; ++i) {
    const unsigned pick = rng() % 10;
    const std::uint32_t net = 1u + rng() % 8u;
    const double x = 3.0 + unit() * 59.0;
    const double y = 3.0 + unit() * 39.0;
    if (pick < 6) {
      // Pad: 0.6 .. 2.6 mm on a side, half of them rotated THT.
      const double sx = 0.6 + unit() * 2.0;
      const double sy = 0.6 + unit() * 2.0;
      const double corner = unit() * std::min(sx, sy) / 2.0;
      const double rot = (rng() % 4) * 45.0;
      const double drill = (rng() % 2) != 0 ? 0.4 + unit() * 0.4 : 0.0;
      const std::uint8_t mask = static_cast<std::uint8_t>(drill > 0.0 ? (kBitF | kBitB) : kBitF);
      items.push_back(pad(net, mask, x, y, sx, sy, corner, rot, drill));
    } else if (pick < 9) {
      const double xb = x + (unit() - 0.5) * 6.0;
      const double yb = y + (unit() - 0.5) * 6.0;
      const std::uint8_t mask = static_cast<std::uint8_t>((rng() % 2) != 0 ? kBitF : kBitB);
      items.push_back(track(net, mask, x, y, xb, yb, 0.15 + unit() * 0.25));
    } else {
      items.push_back(via(net, x, y, 0.5 + unit() * 0.3, 0.25 + unit() * 0.1));
    }
  }
  return items;
}

/// The parallel build must reproduce a plain sequential mark loop byte for byte.
void test_parallel_matches_sequential(const std::vector<Item>& items) {
  const Rules rules;
  const auto start = std::chrono::steady_clock::now();
  Grid sequential = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  for (const Item& item : items) mark(sequential, item, rules);
  const double sequential_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

  Grid parallel = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  build(parallel, items, rules);

  compare_planes(parallel, sequential);

  // A second sequential build from a dirty grid must land in the same place:
  // `build` resets the planes, so it is idempotent.
  build(parallel, items, rules);
  compare_planes(parallel, sequential);

  // A single item takes the sequential fallback inside `build`.
  if (!items.empty()) {
    Grid one = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
    build(one, std::span<const Item>(items.data(), 1), rules);
    Grid one_seq = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
    mark(one_seq, items.front(), rules);
    compare_planes(one, one_seq);
  }

  std::printf("  sequential mark loop: %.1f ms over %zu items\n", sequential_ms, items.size());
}

/// Wall clock of a full 0.05 mm build.
void test_build_timing(const std::vector<Item>& items) {
  const Rules rules;
  Grid grid = make_grid(mm(65.0), mm(45.0), rules.grid, rules);

  build(grid, items, rules);  // warm the allocator and the caches

  constexpr int kRuns = 3;
  double best = 1.0e30;
  double total = 0.0;
  for (int run = 0; run < kRuns; ++run) {
    const auto start = std::chrono::steady_clock::now();
    build(grid, items, rules);
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    best = std::min(best, ms);
    total += ms;
  }

  std::size_t claimed = 0;
  std::size_t conflicts = 0;
  std::size_t fixed = 0;
  std::size_t via_blocked = 0;
  for (std::size_t i = 0; i < grid.cells.size(); ++i) {
    claimed += grid.cell_occ(i) != 0 ? 1 : 0;
    conflicts += grid.cell_occ(i) == kOccConflict ? 1 : 0;
    fixed += grid.cell_fixed(i) != 0 ? 1 : 0;
  }
  for (std::size_t i = 0; i < grid.via_ok.size(); ++i) via_blocked += grid.via_ok[i] == 0 ? 1 : 0;

  std::printf(
      "  full build: %.1f ms best of %d (%.1f ms mean), %zu items, %d x %d cells, "
      "hardware_concurrency %u\n",
      best, kRuns, total / kRuns, items.size(), grid.W, grid.H,
      std::thread::hardware_concurrency());
  std::printf("  grid: %zu claimed cells, %zu conflicts, %zu fixed, %zu no-via\n", claimed,
              conflicts, fixed, via_blocked);

  CHECK(claimed > 100'000);
  CHECK(via_blocked > 10'000);
  CHECK(best < 200.0);
}

void test_polygon_border() {
  Rules rules;
  rules.edge_clearance = mm(0.5);
  rules.track_width = mm(0.25);
  rules.via_diameter = mm(0.8);
  // L-shaped board: full width for y in [0,5], right half for y in [5,10].
  std::vector<std::vector<Pt>> outline{{Pt{0, 0}, Pt{mm(10), 0}, Pt{mm(10), mm(10)},
                                        Pt{mm(5), mm(10)}, Pt{mm(5), mm(5)}, Pt{0, mm(5)}}};
  Grid grid = make_grid(mm(10), mm(10), rules.grid, rules, 2, &outline);
  const int cx = static_cast<int>(mm(2.5) / grid.cell);
  const int cy_low = static_cast<int>(mm(2.5) / grid.cell);
  const int cy_high = static_cast<int>(mm(7.5) / grid.cell);
  const int cx_right = static_cast<int>(mm(7.5) / grid.cell);
  const int idx_notch = grid.idx(0, cx, cy_high);
  const int idx_low = grid.idx(0, cx, cy_low);
  const int idx_right = grid.idx(0, cx_right, cy_high);
  CHECK(grid.cell_occ(idx_notch) == kOccConflict);
  CHECK(grid.cell_fixed(idx_notch) != 0);
  CHECK(grid.cell_occ(idx_low) == kOccFree);
  CHECK(grid.cell_occ(idx_right) == kOccFree);
  CHECK(grid.via_ok[static_cast<std::size_t>(cy_high) * grid.W + cx] == 0);
  CHECK(grid.via_ok[static_cast<std::size_t>(cy_high) * grid.W + cx_right] == 1);

  // A rebuild must re-apply the polygon border, not fall back to the rectangle.
  Item far;
  far.kind = Kind::Segment;
  far.net = 1;
  far.layer_mask = kBitF;
  far.a = Pt{mm(7.0), mm(7.0)};
  far.b = Pt{mm(8.0), mm(7.0)};
  far.radius = mm(0.1);
  build(grid, std::span<const Item>(&far, 1), rules);
  CHECK(grid.cell_occ(idx_notch) == kOccConflict);
  CHECK(grid.cell_occ(idx_low) == kOccFree);

  // make_grid paints the outline directly. Rebuilding the same-sized grid
  // must replay the same planes after either an outline or a rule change.
  const auto compare_border = [&] {
    auto reference = make_grid(mm(10), mm(10), rules.grid, rules, 2, &grid.outline);
    grid.set_cell_hist(idx_notch, 42);
    reference.set_cell_hist(idx_notch, 42);
    build(grid, {}, rules);
    CHECK(grid.cells == reference.cells);
    CHECK(grid.via_ok == reference.via_ok);
  };
  compare_border();
  rules.track_width = mm(0.7);
  compare_border();
  rules.via_diameter = mm(1.2);
  compare_border();
  grid.outline.front()[3].x = mm(6);
  compare_border();
  compare_border();
}

/// C6: `build` copies a cached pad/hole base and paints only non-pad guards.
/// The result must be byte-identical to painting every item from scratch, on a
/// fresh grid, after appends, and after a pre-existing via is ripped (it must
/// not have been baked into the base).
void test_guard_base() {
  Rules rules;
  rules.clearance = mm(0.15);
  rules.track_width = mm(0.25);
  rules.via_diameter = mm(0.8);
  rules.via_drill = mm(0.4);
  rules.hole_to_hole = mm(0.25);
  rules.edge_clearance = mm(0.5);
  std::vector<Item> items = synthetic_board(1500, 0xC6C6C6u);
  // Mark a few "pre-existing" vias with uid != 0 so the list has both kinds.
  int legacy = 0;
  for (Item& it : items)
    if (it.kind == Kind::Via && legacy < 20) it.uid = static_cast<std::uint32_t>(++legacy);

  auto compare_old_path = [&](const Grid& built) {
    Grid reference = built;
    paint_via_guards_all(reference, items, rules);
    int guard_bad = 0;
    int near_bad = 0;
    for (std::size_t i = 0; i < built.via_ok_fixed.size(); ++i)
      guard_bad += built.via_ok_fixed[i] != reference.via_ok_fixed[i] ? 1 : 0;
    for (std::size_t i = 0; i < built.pad_near.size(); ++i)
      near_bad += built.pad_near[i] != reference.pad_near[i] ? 1 : 0;
    CHECK_EQ(guard_bad, 0);
    CHECK_EQ(near_bad, 0);
  };

  Grid grid = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  build(grid, items, rules);
  Grid fresh = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  build(fresh, items, rules);
  compare_all_planes(grid, fresh);
  compare_old_path(grid);

  // A commit appends copper; the pad base must still be reused correctly.
  items.push_back(track(1, kBitF, 2.0, 2.0, 22.0, 18.0, 0.2));
  items.push_back(via(2, 18.0, 7.0, 0.6, 0.3));
  build(grid, items, rules);
  build(fresh, items, rules);
  compare_all_planes(grid, fresh);
  compare_old_path(grid);

  // A pre-existing via is rippable.  Removing it must drop its hole guard; a
  // base that had baked it in would leave a stale blocked cell here.
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (items[i].kind != Kind::Via || items[i].uid == 0) continue;
    items.erase(items.begin() + static_cast<long>(i));
    break;
  }
  build(grid, items, rules);
  build(fresh, items, rules);
  compare_all_planes(grid, fresh);
  compare_old_path(grid);
}

// ------------------------------------------------------- 9. packed cell (A3)

/// The pre-A3 representation: three separate planes.  Kept in the test so the
/// packed word can be compared against it lane by lane.
struct ThreePlanes {
  std::vector<std::uint8_t> occ;
  std::vector<std::uint8_t> fixed;
  std::vector<std::uint16_t> hist;
};

/// Read the grid through the compatibility views -- the same `grid.occ[i]` /
/// `grid.fixed[i]` / `grid.hist[i]` access path the pre-A3 code used.
[[nodiscard]] ThreePlanes snapshot_lanes(const Grid& g) {
  ThreePlanes p;
  p.occ.resize(g.cells.size());
  p.fixed.resize(g.cells.size());
  p.hist.resize(g.cells.size());
  for (std::size_t i = 0; i < g.cells.size(); ++i) {
    p.occ[i] = g.occ[i];
    p.fixed[i] = g.fixed[i];
    p.hist[i] = g.hist[i];
  }
  return p;
}

/// Count lanes that differ between the packed grid and the three-plane model,
/// plus words that are not exactly the concatenation of the three lanes.
[[nodiscard]] int packed_mismatches(const Grid& g, const ThreePlanes& p) {
  int bad = 0;
  for (std::size_t i = 0; i < p.occ.size(); ++i) {
    if (g.cell_occ(i) != p.occ[i]) ++bad;
    if (g.cell_fixed(i) != p.fixed[i]) ++bad;
    if (g.cell_hist(i) != p.hist[i]) ++bad;
    if (g.cells[i] != pack_cell(p.occ[i], p.fixed[i], p.hist[i])) ++bad;
  }
  return bad;
}

/// A3: one 32-bit word must hold exactly the three old planes, every mutation
/// path must touch only its own lane, and a copied Grid must not share lanes
/// with its source (the views hold a pointer into `cells`).
void test_packed_cell_lanes() {
  // 1. Word layout: every value round-trips and the lanes do not overlap.
  int round_trip_bad = 0;
  const std::uint8_t fixeds[] = {0, 1, 255};
  const std::uint16_t hists[] = {0, 1, 4000, 60000, 65535};
  for (unsigned o = 0; o < 256; ++o)
    for (const std::uint8_t f : fixeds)
      for (const std::uint16_t h : hists) {
        const std::uint32_t w = pack_cell(static_cast<std::uint8_t>(o), f, h);
        round_trip_bad += cell_word_occ(w) == o ? 0 : 1;
        round_trip_bad += cell_word_fixed(w) == f ? 0 : 1;
        round_trip_bad += cell_word_hist(w) == h ? 0 : 1;
        round_trip_bad += with_cell_occ(w, 0x5A) == pack_cell(0x5A, f, h) ? 0 : 1;
        round_trip_bad += with_cell_fixed(w, 0x7E) == pack_cell(static_cast<std::uint8_t>(o), 0x7E, h) ? 0 : 1;
        round_trip_bad += with_cell_hist(w, 0x1234) == pack_cell(static_cast<std::uint8_t>(o), f, 0x1234) ? 0 : 1;
      }
  CHECK_EQ(round_trip_bad, 0);

  // 2. A real grid: build, mark, block, poison and history decay must leave the
  //    three-plane model and the packed word in agreement.
  Rules rules;
  rules.clearance = mm(0.15);
  rules.track_width = mm(0.25);
  rules.via_diameter = mm(0.8);
  rules.via_drill = mm(0.4);
  rules.hole_to_hole = mm(0.25);
  rules.edge_clearance = mm(0.5);
  std::vector<Item> items = synthetic_board(300, 0xA3A3A3u);

  Grid grid = make_grid(mm(65.0), mm(45.0), rules.grid, rules);
  ThreePlanes model = snapshot_lanes(grid);
  CHECK_EQ(packed_mismatches(grid, model), 0);
  CHECK_EQ(model.hist.size(), grid.cells.size());

  // History is seeded before the build: a rebuild must not clear it.
  for (std::size_t i = 0; i < model.hist.size(); ++i) {
    const auto h = static_cast<std::uint16_t>((i * 37u) % 5000u);
    grid.hist[i] = h;
    model.hist[i] = h;
  }
  CHECK_EQ(packed_mismatches(grid, model), 0);

  build(grid, items, rules);
  {
    const ThreePlanes after = snapshot_lanes(grid);
    int hist_changed = 0;
    for (std::size_t i = 0; i < after.hist.size(); ++i)
      hist_changed += after.hist[i] != model.hist[i] ? 1 : 0;
    CHECK_EQ(hist_changed, 0);           // build never touches history
    CHECK_EQ(packed_mismatches(grid, after), 0);
    model = after;
  }

  mark(grid, track(1, kBitF, 2.0, 2.0, 22.0, 18.0, 0.2), rules);
  {
    const ThreePlanes after = snapshot_lanes(grid);
    int hist_changed = 0;
    for (std::size_t i = 0; i < after.hist.size(); ++i)
      hist_changed += after.hist[i] != model.hist[i] ? 1 : 0;
    CHECK_EQ(hist_changed, 0);           // mark only paints occ/fixed
    CHECK_EQ(packed_mismatches(grid, after), 0);
    model = after;
  }

  // `block` is the keepout door: occ = conflict, fixed = 1, history untouched.
  const int blocked_cell = grid.idx(kLayerB, 700, 500);
  block(grid, kLayerB, 700, 500);
  {
    const ThreePlanes after = snapshot_lanes(grid);
    CHECK_EQ(after.occ[static_cast<std::size_t>(blocked_cell)], kOccConflict);
    CHECK_EQ(after.fixed[static_cast<std::size_t>(blocked_cell)], 1);
    CHECK_EQ(after.hist[static_cast<std::size_t>(blocked_cell)],
             model.hist[static_cast<std::size_t>(blocked_cell)]);
    CHECK_EQ(packed_mismatches(grid, after), 0);
    model = after;
  }

  // Poison/restore (the router's rejected-path wall): occ only.
  const std::int32_t poison_cell = grid.idx(kLayerF, 1000, 700);
  const std::uint8_t saved = grid.cell_occ(static_cast<std::size_t>(poison_cell));
  grid.set_cell_occ(static_cast<std::size_t>(poison_cell), kOccConflict);
  {
    const ThreePlanes after = snapshot_lanes(grid);
    CHECK_EQ(after.occ[static_cast<std::size_t>(poison_cell)], kOccConflict);
    CHECK_EQ(after.fixed[static_cast<std::size_t>(poison_cell)],
             model.fixed[static_cast<std::size_t>(poison_cell)]);
    CHECK_EQ(after.hist[static_cast<std::size_t>(poison_cell)],
             model.hist[static_cast<std::size_t>(poison_cell)]);
    CHECK_EQ(packed_mismatches(grid, after), 0);
    model = after;
  }
  grid.set_cell_occ(static_cast<std::size_t>(poison_cell), saved);
  model.occ[static_cast<std::size_t>(poison_cell)] = saved;
  CHECK_EQ(packed_mismatches(grid, model), 0);

  // History decay exactly as the pass loop does it, applied to both models.
  for (std::size_t i = 0; i < grid.cells.size(); ++i) {
    const auto h =
        static_cast<std::uint16_t>(static_cast<double>(grid.cell_hist(i)) * 0.5);
    grid.set_cell_hist(i, h);
  }
  {
    int decay_bad = 0;
    for (std::size_t i = 0; i < model.hist.size(); ++i) {
      const auto want = static_cast<std::uint16_t>(static_cast<double>(model.hist[i]) * 0.5);
      decay_bad += grid.cell_hist(i) == want ? 0 : 1;
      decay_bad += grid.cell_occ(i) == model.occ[i] ? 0 : 1;
      decay_bad += grid.cell_fixed(i) == model.fixed[i] ? 0 : 1;
      model.hist[i] = want;
    }
    CHECK_EQ(decay_bad, 0);
    CHECK_EQ(packed_mismatches(grid, model), 0);
  }

  // 3. Copy semantics: the lane views must be rebound to the copy's own plane.
  Grid copy = grid;
  CHECK_EQ(packed_mismatches(copy, model), 0);
  const std::size_t sample = static_cast<std::size_t>(grid.idx(kLayerF, 500, 400));
  copy.hist[sample] = static_cast<std::uint16_t>(grid.cell_hist(sample) + 1234u);
  CHECK_EQ(grid.cell_hist(sample), model.hist[sample]);   // source untouched
  copy.hist[sample] = model.hist[sample];
  CHECK_EQ(packed_mismatches(copy, model), 0);
}

}  // namespace

int main() {
  const std::vector<Item> items = synthetic_board(2500, 0x5eed1234u);

  std::printf("raster: unit tests\n");
  test_grid_shape();
  test_pad_outline();
  test_layer_isolation();
  test_via_keepout();
  test_conflicts();
  test_item_clearance();
  test_degenerate_items();
  test_polygon_border();
  test_guard_base();
  test_packed_cell_lanes();

  std::printf("raster: parallel vs sequential\n");
  test_parallel_matches_sequential(items);

  std::printf("raster: timing\n");
  test_build_timing(items);

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
