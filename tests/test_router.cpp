// Router behaviour tests.  These build boards in memory, so they do not depend
// on KiCad parsing and run in milliseconds.
#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <queue>
#include <string>
#include <vector>

#include "openpda/field.hpp"
#include "openpda/geom.hpp"
#include "openpda/raster.hpp"
#include "openpda/router.hpp"

using namespace openpda;

namespace {

int failures = 0;

void check(bool ok, const char* name) {
  std::printf("%-64s %s\n", name, ok ? "ok" : "FAIL");
  if (!ok) ++failures;
}

Item smd(std::uint32_t net, nm x, nm y, nm size = 800'000) {
  Item it;
  it.kind = Kind::Pad;
  it.net = net;
  it.layer_mask = kBitF;
  it.a = Pt{x, y};
  it.b = it.a;
  it.hx = size / 2;
  it.hy = size / 2;
  it.radius = size / 8;
  it.smd = true;
  it.legacy = true;
  it.uid = 1;
  return it;
}

bool legal(const Board& b, double limit) {
  std::vector<std::pair<std::uint32_t, std::uint32_t>> bad;
  geom::violations(b.items, limit, bad);
  return bad.empty();
}

Item wall(nm x, nm y, nm w, nm h) {
  Item it;
  it.kind = Kind::Pad;
  it.net = 0;
  it.layer_mask = kBitF | 2u;
  it.a = Pt{x, y};
  it.b = it.a;
  it.hx = w / 2;
  it.hy = h / 2;
  it.legacy = true;
  return it;
}

Item via(std::uint32_t net, nm x, nm y) {
  Item it;
  it.kind = Kind::Via;
  it.net = net;
  it.layer_mask = kBitF | kBitB;
  it.a = Pt{x, y};
  it.b = it.a;
  it.radius = 400'000;
  it.drill = 400'000;
  it.legacy = true;
  return it;
}

Item track(std::uint32_t net, int layer, nm x1, nm y1, nm x2, nm y2,
           nm width = 200'000) {
  Item it;
  it.kind = Kind::Segment;
  it.net = net;
  it.layer_mask = static_cast<std::uint8_t>(1u << layer);
  it.a = Pt{x1, y1};
  it.b = Pt{x2, y2};
  it.radius = width / 2;
  it.legacy = true;
  return it;
}

/// A filled pour over `[x0,x1] x [y0,y1]` at the test grid (0.05 mm).  The test
/// builds spans the same way `kicad::parse_zones` does, so the router cannot
/// tell a hand-built island from a refilled one.
ZoneIsland pour(std::uint32_t net, int layer, double x0, double y0, double x1,
                double y1) {
  ZoneIsland z;
  z.net = net;
  z.layer = layer;
  const int r0 = static_cast<int>(std::ceil(y0 / 0.05));
  const int r1 = static_cast<int>(std::floor(y1 / 0.05));
  const int c0 = static_cast<int>(std::ceil(x0 / 0.05));
  const int c1 = static_cast<int>(std::floor(x1 / 0.05));
  for (int r = r0; r <= r1; ++r) z.spans.push_back({r, c0, c1});
  return z;
}

Board make_board(std::vector<Item> items) {
  Board b;
  b.width = 20 * NM_PER_MM;
  b.height = 15 * NM_PER_MM;
  b.net_names = {"", "N1", "N2"};
  b.items = std::move(items);
  return b;
}

RouteOptions options(int passes = 8) {
  RouteOptions o;
  o.max_passes = passes;
  o.time_budget_s = 30.0;
  o.use_gpu = false;
  o.verbose = false;
  return o;
}

void test_two_pads() {
  Board b = make_board({smd(1, 2 * NM_PER_MM, 5 * NM_PER_MM),
                        smd(1, 14 * NM_PER_MM, 5 * NM_PER_MM)});
  const auto s = route(b, Rules{}, options());
  check(s.open_before == 1 && s.open_after == 0, "two pads on one layer are connected");
  check(s.routes >= 1, "at least one route was committed");
  check(legal(b, 210'000.0), "the route passes the exact gate");
}

void test_priced_branch_alternative() {
  constexpr nm m = NM_PER_MM;
  auto branch = track(2, 0, 5*m, 2*m, 5*m, 8*m);
  branch.uid = 11;
  Board board = make_board({smd(1, 2*m, 5*m), smd(1, 8*m, 5*m),
                            smd(2, 5*m, 2*m), smd(2, 5*m, 8*m), branch});
  auto opt = options(0);
  opt.only_nets = {"N1"};
  opt.rip_nets = {2};
  opt.edit_uids = {branch.uid};
  opt.net_regions[1] = {parse_region("RECT:1.5,4.8,8.5,5.2")};
  opt.allow_via = opt.stitch = opt.prune = false;
  opt.plan_topology = opt.plan_connected = true;
  opt.plan_rounds = 1;
  opt.plan_nets = 2;
  opt.threads = 1;
  const auto result = route(board, Rules{}, opt);
  check(result.topology_branch_alternates > 0 && !result.topology_branch_unresolved,
        "pricing finds a legal off-footprint replacement for a cut branch");
}

void test_scoped_cleanup() {
  auto selected = track(1, 0, 1'000'000, 1'000'000, 2'000'000, 1'000'000);
  auto foreign = selected;
  foreign.net = 2;
  foreign.uid = 2;
  foreign.a.y = foreign.b.y = 3'000'000;
  auto locked = selected;
  locked.uid = 3;
  locked.locked = true;
  locked.a.y = locked.b.y = 5'000'000;
  selected.uid = 1;
  Board b = make_board({selected, foreign, locked});
  auto opt = options(0);
  opt.only_nets = {"N1"};
  opt.stitch = false;
  const auto stats = route(b, Rules{}, opt);
  check(stats.pruned == 1 && b.items.size() == 2, "selected cleanup only drops authorized copper");
  check(std::ranges::any_of(b.items, [&](const Item& it) {
    return it.uid == foreign.uid && it.a == foreign.a && it.b == foreign.b && it.net == foreign.net;
  }), "foreign unselected copper survives byte-relevant geometry");
  check(std::ranges::any_of(b.items, [&](const Item& it) {
    return it.uid == locked.uid && it.a == locked.a && it.b == locked.b && it.locked;
  }), "selected but locked copper survives cleanup");
}

void test_drill_clearance_geometry() {
  auto hole = wall(3'000'000, 4'000'000, 800'000, 800'000);
  hole.drill = 800'000;
  hole.npth = true;
  auto near = track(1, 0, 2'000'000, 4'729'200, 4'000'000, 4'729'200, 160'000);
  check(!geom::copper_hole_clear(near, hole, 250'000), "0.2492 mm copper-to-hole fails 0.25 mm rule");
  near.a.y = near.b.y = 4'730'000;
  check(geom::copper_hole_clear(near, hole, 250'000), "copper-to-hole accepts exact equality");
  hole.drill_y = 1'600'000;
  hole.drill_offset = {350'000, 0};
  hole.ca = 0;
  hole.sa = 1;
  auto slot_end = track(1, 1, 4'400'000, 3'700'000, 4'400'000, 4'300'000, 160'000);
  check(!geom::copper_hole_clear(slot_end, hole, 250'000), "rotated NPTH slot uses both dimensions and offset");
  auto v = via(1, 4'500'000, 4'000'000);
  check(!geom::drills_clear(v, hole, 250'000), "drill-to-drill checks the slot on either layer");
}

void test_complete_and_capped_field_probe() {
  Board b = make_board({smd(1, 2'000'000, 3'000'000), smd(1, 8'000'000, 3'000'000),
                        smd(2, 5'000'000, 3'000'000)});
  b.pad_ids = {{"J1.1", "one"}, {"J2.1", "two"}, {"U1.1", "three"}};
  Rules rules;
  rules.grid = 100'000;
  auto opt = options();
  opt.allow_rip = false;
  opt.layer_dirs[0] = parse_directions("0,45,90,270,315");
  opt.layer_costs[1] = 3;
  opt.regions.push_back(parse_region("RECT:1,2,10,5"));
  const Rect win{1'100'000, 2'100'000, 9'800'000, 4'900'000};
  const auto complete = probe_field(b, rules, opt, 1, "J2.1", "J1.1", win, 0);
  Grid grid = make_grid(b.width, b.height, rules.grid, rules, b.layers);
  build(grid, b.items, rules);
  FieldSpec spec;
  spec.grid = &grid;
  spec.net = 1;
  spec.allow_rip = false;
  spec.layer_dirs = opt.layer_dirs;
  spec.layer_costs = opt.layer_costs;
  spec.window = win;
  const auto mask = build_region_mask(grid, opt.regions);
  spec.allow = mask.data();
  std::vector<std::int32_t> seeds;
  for (int y = 0; y < grid.H; ++y)
    for (int x = 0; x < grid.W; ++x)
      if (geom::point_distance(b.items[1], {x * grid.cell, y * grid.cell}) <= 0)
        seeds.push_back(grid.idx(0, x, y));
  std::vector<std::uint32_t> expected(grid.cells.size());
  compute_field(spec, seeds, expected.data(), false, nullptr);
  bool equal = true;
  int mapped = 0;
  for (int l = 0; l < grid.L; ++l)
    for (int y = 0; y < complete.height; ++y)
      for (int x = 0; x < complete.width; ++x)
        equal &= complete.costs[mapped++] == expected[grid.idx(l, x + complete.x0, y + complete.y0)];
  check(equal && !complete.stats.capped && complete.source_cost != kDistInf,
        "full probe matches every production field cell with directional and via costs");
  const auto capped = probe_field(b, rules, opt, 1, "J2.1", "J1.1", win, 10);
  bool pending = false;
  equal = true;
  for (std::size_t i = 0; i < capped.state.size(); ++i) {
    if (capped.state[i] == ProbeCell::Pending) pending = true;
    if (capped.state[i] == ProbeCell::Distance) equal &= capped.costs[i] == complete.costs[i];
    else equal &= capped.costs[i] == kDistInf;
  }
  check(capped.stats.capped && capped.stats.relaxations == 10 && pending && equal,
        "capped probe exports only settled values and marks pending cells");

  opt.via_cost = kDistInf;
  opt.layer_dirs.fill(kAllDirections);
  const auto overflow = probe_field(b, rules, opt, 1, "J2.1", "", win, 0);
  check(std::ranges::find(overflow.state, ProbeCell::Overflow) != overflow.state.end(),
        "probe distinguishes cost overflow from unreachable cells");
}

void test_detour() {
  Board b = make_board({smd(1, 2 * NM_PER_MM, 5 * NM_PER_MM),
                        smd(1, 14 * NM_PER_MM, 5 * NM_PER_MM),
                        wall(8 * NM_PER_MM, 5 * NM_PER_MM, 600'000, 8 * NM_PER_MM)});
  const auto s = route(b, Rules{}, options());
  check(s.open_after == 0, "a fixed wall in the middle is routed around");
  check(legal(b, 210'000.0), "detour is legal");
}

void test_caged_is_exhausted() {
  // A ring of fixed copper with a pad sealed inside.
  std::vector<Item> items = {smd(1, 10 * NM_PER_MM, 7 * NM_PER_MM),
                             smd(1, 18 * NM_PER_MM, 12 * NM_PER_MM)};
  const nm r = 1'200'000;
  items.push_back(wall(10 * NM_PER_MM, 7 * NM_PER_MM - r, 2 * r + 600'000, 500'000));
  items.push_back(wall(10 * NM_PER_MM, 7 * NM_PER_MM + r, 2 * r + 600'000, 500'000));
  items.push_back(wall(10 * NM_PER_MM - r, 7 * NM_PER_MM, 500'000, 2 * r + 600'000));
  items.push_back(wall(10 * NM_PER_MM + r, 7 * NM_PER_MM, 500'000, 2 * r + 600'000));
  Board b = make_board(std::move(items));
  const auto s = route(b, Rules{}, options());
  check(s.open_after == 1, "a sealed pad stays open");
  check(s.search_exhausted >= 1, "the failure is reported as exhausted, not capped");
  check(s.unroutable.size() == 1, "the net is listed as unroutable");
  // B2: the enclosing ring is a closed component that does not reach the
  // level-0 window edge, so the ladder stops after level 0.  The verdict is
  // the same one the three-level ladder produced before.
  check(s.sealed_fields >= 1, "a sealed exhausted field is reported as sealed");
  check(s.widened_fields_skipped >= s.sealed_fields,
        "every sealed field skips at least the level-1 widening");
}

void test_rips_and_rejoins() {
  std::vector<Item> items = {
      smd(1, 6 * NM_PER_MM, 2 * NM_PER_MM), smd(1, 6 * NM_PER_MM, 12 * NM_PER_MM),
      smd(2, 2 * NM_PER_MM, 7 * NM_PER_MM), smd(2, 10 * NM_PER_MM, 7 * NM_PER_MM)};
  // Net 2 already crosses the corridor of net 1 on the front layer.  It spans
  // almost the whole board, so going around it costs far more than ripping it.
  Item t;
  t.kind = Kind::Segment;
  t.net = 2;
  t.layer_mask = kBitF;
  t.a = Pt{NM_PER_MM, 7 * NM_PER_MM};
  t.b = Pt{19 * NM_PER_MM, 7 * NM_PER_MM};
  t.radius = 100'000;
  t.legacy = true;
  t.uid = 100;
  items.push_back(t);

  Board b = make_board(std::move(items));
  auto opt = options(12);
  // Force a rip: a 2-layer router would otherwise just hop to B.Cu, which is a
  // better route and would make this test assert the wrong thing.
  opt.allow_via = false;
  const auto s = route(b, Rules{}, opt);
  check(s.ripped >= 1, "the blocking track was ripped at least once");
  // Ripping the only track of net 2 disconnects it, so bounded local recovery
  // must undo the commit.  The contract is monotonicity, not forced completion.
  check(s.open_after <= s.open_before, "the pass loop never leaves the board worse");
  check(legal(b, 210'000.0), "result is DRC-clean for the router");
}

void test_deterministic() {
  auto build = [] {
    return make_board({smd(1, 2 * NM_PER_MM, 5 * NM_PER_MM),
                       smd(1, 14 * NM_PER_MM, 5 * NM_PER_MM),
                       smd(2, 8 * NM_PER_MM, 2 * NM_PER_MM),
                       smd(2, 8 * NM_PER_MM, 12 * NM_PER_MM)});
  };
  Board a = build(), b = build();
  route(a, Rules{}, options());
  route(b, Rules{}, options());
  bool same = a.items.size() == b.items.size();
  if (same) {
    for (std::size_t i = 0; i < a.items.size(); ++i) {
      const Item& x = a.items[i];
      const Item& y = b.items[i];
      if (x.a.x != y.a.x || x.a.y != y.a.y || x.b.x != y.b.x || x.b.y != y.b.y ||
          x.net != y.net) {
        same = false;
        break;
      }
    }
  }
  check(same, "two runs on the same input produce identical copper");
}

void test_field_matches_dijkstra() {
  // A small grid with a wall and one gap; the field must equal a plain Dijkstra.
  Grid g = make_grid(6 * NM_PER_MM, 4 * NM_PER_MM, 100'000, Rules{});
  std::vector<Item> blockers;
  // A vertical wall at x = 3 mm with a 0.9 mm gap: the grown outline of each
  // blocker is ~0.62 mm wide, so a 0.3 mm gap would be sealed and the test
  // would be asserting an impossible route.
  for (int y = 0; y < 40; ++y)
    if (y < 16 || y > 24) blockers.push_back(wall(3 * NM_PER_MM, y * 100'000, 100'000, 100'000));
  build(g, blockers, Rules{});

  std::vector<std::int32_t> targets{g.idx(0, 8, 20)};
  std::vector<std::uint32_t> dist(2ull * static_cast<std::size_t>(g.N));
  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.rip_pen = 60;
  FieldStats st;
  compute_field(spec, targets, dist.data(), false, &st);
  check(dist[g.idx(0, 48, 20)] != kDistInf, "the field reaches through the gap");
  check(dist[g.idx(0, 12, 12)] != kDistInf, "the field is finite on the target side");
  check(st.relaxations > 0, "the field did work");
}

void test_stitch_source_proof() {
  Grid g = make_grid(8 * NM_PER_MM, 8 * NM_PER_MM, 100'000, Rules{}, 2);
  const std::array<int, 1> sources{g.idx(0, 10, 10)};
  const std::array<int, 1> targets{g.idx(0, 70, 70)};
  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.sources = sources;
  spec.allow_via = false;
  // A passable board larger than the probe budget must defer to the field.
  std::ranges::fill(g.cells, 0u);
  check(!source_component_excludes_targets(spec, targets), "source proof defers on budget");
  for (int y = 9; y <= 11; ++y)
    for (int x = 9; x <= 11; ++x)
      if (x != 10 || y != 10) g.set_cell_occ(g.idx(0, x, y), kOccConflict);
  check(source_component_excludes_targets(spec, targets), "closed cage excludes a distant target");
  check(!source_component_excludes_targets(spec, sources), "source coinciding with a target survives");
  spec.allow_via = true;
  check(!source_component_excludes_targets(spec, targets), "source proof allows an escape on another layer");
  spec.allowed_layers = kBitF;
  check(source_component_excludes_targets(spec, targets), "layer-limited source remains enclosed");
  g.set_cell_occ(g.idx(0, 11, 11), 0);
  check(!source_component_excludes_targets(spec, targets), "diagonal exit defers to the ordinary field");
}

void test_unreachable_repair_count() {
  Grid g = make_grid(8 * NM_PER_MM, 6 * NM_PER_MM, 100'000, Rules{}, 4);
  std::ranges::fill(g.cells, 0u);
  std::ranges::fill(g.via_ok, 1);
  std::ranges::fill(g.via_ok_fixed, 1);
  for (int l = 0; l < g.L; ++l) {
    for (int y = 2; y <= 4; ++y)
      for (int x = 2; x <= 4; ++x)
        if (x != 3 || y != 3) g.set_cell_occ(g.idx(l, x, y), kOccConflict);
    for (int y = 0; y < g.H; ++y) {
      // Multiple disjoint horizontal runs, including a cut on a word boundary.
      for (int x : {9, 15, 24, 30}) {
        const int pos = g.idx(l, x, y);
        g.set_cell_occ(pos, 2);
        g.set_cell_hist(pos, 61'000);
        if ((l + y) % 4) g.set_cell_fixed(pos, 1);
      }
    }
  }
  FieldSpec sp;
  sp.grid = &g;
  sp.net = 1;
  sp.permissive_via = true;
  sp.rip_pen = 20'000;
  const std::array<int, 2> sources{g.idx(0, 3, 3), g.idx(2, 3, 3)};
  const std::array<int, 4> targets{g.idx(0, 16, 25), g.idx(0, 16, 25), g.idx(3, 62, 8), -1};
  sp.sources = sources;
  std::vector<std::uint32_t> dist(g.cells.size());
  for (bool rip : {false, true}) {
    for (auto via_cost : {0u, 150u}) {
      sp.allow_rip = rip;
      sp.via_cost = via_cost;
      FieldStats stats;
      compute_field(sp, targets, dist.data(), false, &stats);
      const auto count = count_unreachable_repair_field(sp, targets);
      const auto finite = std::ranges::count_if(dist, [](auto value) { return value != kDistInf; });
      check(count && *count == stats.relaxations && *count == static_cast<std::uint64_t>(finite)
            && !stats.early_stopped, "run flood counts exactly the finite weighted repair field");
    }
  }
  sp.rip_pen = UINT32_MAX;
  check(!count_unreachable_repair_field(sp, targets), "unproven finite path costs defer to Dijkstra");
  sp.rip_pen = 0;
  check(!count_unreachable_repair_field(sp, sources), "reachable source defers to weighted repair");
  sp.layer_dirs[0] = 1;
  check(!count_unreachable_repair_field(sp, targets), "directed repair defers to weighted search");
}

void test_counted_window_seal() {
  constexpr nm pitch = 100'000;
  Grid g = make_grid(8 * NM_PER_MM, 6 * NM_PER_MM, pitch, Rules{}, 4);
  std::ranges::fill(g.cells, 0u);
  std::ranges::fill(g.via_ok, 1);
  std::ranges::fill(g.via_ok_fixed, 1);
  const auto cage = [&](int x, int y) {
    for (int l = 0; l < g.L; ++l)
      for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx)
          if (dx || dy) g.set_cell_occ(g.idx(l, x + dx, y + dy), kOccConflict);
  };
  cage(8, 7);
  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.window = {3 * pitch, 2 * pitch, 43 * pitch, 31 * pitch};
  const std::array<int, 1> source{g.idx(0, 8, 7)};
  spec.sources = source;
  const int target = g.idx(0, 25, 18);
  std::vector<int> targets(260, target);
  std::vector<std::uint32_t> dist(g.cells.size());
  auto compare = [&](bool inside, bool touch, const char* description) {
    FieldStats weighted;
    compute_field(spec, targets, dist.data(), false, &weighted);
    const auto proof = count_unreachable_window(spec, targets);
    check(proof && !weighted.early_stopped && proof->settled == weighted.relaxations &&
          proof->terminals_inside == inside && weighted.exhausted == inside &&
          proof->touches_edge == touch && weighted.touches_artificial_edge == touch &&
          weighted.sealed == (inside && !touch), description);
  };
  const auto clipped = spec.window;
  spec.window = Rect{0, 0, (g.W - 1) * pitch, (g.H - 1) * pitch};
  auto decision = count_unreachable_window(spec, targets, true);
  check(decision && decision->settled == 0 && decision->terminals_inside && !decision->touches_edge,
        "full-board focused exclusion proves failure without a weighted target field");
  const std::array<int, 2> invalid{source[0], -1};
  spec.sources = invalid;
  decision = count_unreachable_window(spec, targets, true);
  check(decision && !decision->terminals_inside, "an invalid source still prevents a full-board seal");
  spec.sources = source;
  spec.window = clipped;
  compare(true, true, "window flood reproduces the artificial-edge touch");
  cage(25, 18);
  compare(true, false, "window flood certifies an interior caged target");
  const int outside = g.idx(1, 60, 42);
  targets.push_back(outside);
  compare(false, false, "a passable target outside the window prevents sealing");
  g.set_cell_occ(outside, kOccConflict);
  compare(true, false, "a blocked outside target leaves the seal valid");
  spec.window = {23 * pitch, 16 * pitch, 41 * pitch, 30 * pitch};
  compare(false, false, "a source outside the window prevents sealing");
  spec.window = {25 * pitch, 18 * pitch, 25 * pitch, 18 * pitch};
  compare(false, false, "a single-cell window counts only its reachable cells");
}

void test_equal_price_frontier() {
  Grid g = make_grid(10 * NM_PER_MM, 8 * NM_PER_MM, 100'000, Rules{}, 4);
  std::ranges::fill(g.cells, 0u);
  std::ranges::fill(g.via_ok, 1);
  std::ranges::fill(g.via_ok_fixed, 1);
  std::vector<int> seeds;
  for (int y = 2; y < 62; ++y)
    for (int x = 2; x < 62; ++x) seeds.push_back(g.idx(0, x, y));
  const std::array<int, 2> sources{g.idx(0, 32, 32), g.idx(3, 98, 78)};
  std::vector<std::uint8_t> mask(g.cells.size(), 1);
  std::vector<std::uint32_t> grouped(g.cells.size()), general(g.cells.size());
  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.sources = sources;
  for (const auto via_cost : {0u, 1u, 255u, 256u}) {
    spec.via_cost = via_cost;
    spec.allow = nullptr;
    FieldStats a, b;
    compute_field(spec, seeds, grouped.data(), false, &a);
    spec.allow = mask.data();
    compute_field(spec, seeds, general.data(), false, &b);
    check(a.stop_distance == 0 && a.relaxations == b.relaxations && grouped == general,
          "an initial zero-key group preserves same-price pushes and all tentative costs");
  }
}

void test_field_early_stop_matches_full() {
  // Same wall/gap fixture: an early-stopped field must agree with the full one
  // on every cell that can matter to the trace-back, and on the chosen source.
  Grid g = make_grid(6 * NM_PER_MM, 4 * NM_PER_MM, 100'000, Rules{});
  std::vector<Item> blockers;
  for (int y = 0; y < 40; ++y)
    if (y < 16 || y > 24) blockers.push_back(wall(3 * NM_PER_MM, y * 100'000, 100'000, 100'000));
  build(g, blockers, Rules{});

  const std::vector<std::int32_t> targets{g.idx(0, 8, 20)};
  const std::vector<std::int32_t> sources{g.idx(0, 48, 20), g.idx(0, 47, 20),
                                          g.idx(0, 48, 19)};
  const std::size_t plane = 2ull * static_cast<std::size_t>(g.N);
  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.rip_pen = 60;

  std::vector<std::uint32_t> full(plane, kDistInf);
  FieldStats st_full;
  compute_field(spec, targets, full.data(), false, &st_full);
  std::uint32_t best = kDistInf;
  std::int32_t best_cell = -1;
  for (const auto c : sources)
    if (full[c] < best) {
      best = full[c];
      best_cell = c;
    }
  check(best != kDistInf && best_cell >= 0, "full field reaches a source");

  std::vector<std::uint32_t> early(plane, kDistInf);
  spec.sources = std::span<const std::int32_t>(sources);
  FieldStats st_early;
  compute_field(spec, targets, early.data(), false, &st_early);
  std::uint32_t best_e = kDistInf;
  std::int32_t cell_e = -1;
  for (const auto c : sources)
    if (early[c] < best_e) {
      best_e = early[c];
      cell_e = c;
    }
  check(best_e == best && cell_e == best_cell,
        "early stop picks the same source cell and distance");
  check(st_early.early_stopped && st_early.relaxations < st_full.relaxations,
        "early stop does less work and reports it");
  int mismatches = 0;
  for (std::size_t i = 0; i < plane; ++i)
    if (full[i] <= best && early[i] != full[i]) ++mismatches;
  check(mismatches == 0, "early field is exact on every cell at or below the source");

  // A5: the source set is now a per-field bitset (with a bbox prefilter).  It
  // must treat duplicates and out-of-range entries exactly like the old sorted,
  // de-duplicated list.
  {
    std::vector<std::int32_t> dup_sources(sources);
    dup_sources.push_back(sources[0]);
    dup_sources.push_back(sources[0]);
    dup_sources.push_back(sources.back());
    dup_sources.push_back(-1);
    dup_sources.push_back(static_cast<std::int32_t>(plane) + 7);
    std::vector<std::uint32_t> early_dup(plane, kDistInf);
    FieldSpec dspec = spec;
    dspec.sources = std::span<const std::int32_t>(dup_sources);
    FieldStats st_dup;
    compute_field(dspec, targets, early_dup.data(), false, &st_dup);
    check(early_dup == early, "duplicate/out-of-range sources leave the field unchanged");
    check(st_dup.stop_distance == st_early.stop_distance,
          "duplicate sources do not change the early-stop distance");
  }

  // A sealed source must not make the early stop claim a path.
  Grid sealed = make_grid(6 * NM_PER_MM, 4 * NM_PER_MM, 100'000, Rules{});
  std::vector<Item> solid;
  for (int y = 0; y <= 40; ++y)
    solid.push_back(wall(3 * NM_PER_MM, y * 100'000, 100'000, 100'000));
  build(sealed, solid, Rules{});
  std::vector<std::uint32_t> full_s(plane, kDistInf);
  std::vector<std::uint32_t> early_s(plane, kDistInf);
  FieldSpec sspec = spec;
  sspec.grid = &sealed;
  sspec.sources = {};
  FieldStats sfull;
  compute_field(sspec, targets, full_s.data(), false, &sfull);
  std::uint32_t best_s = kDistInf;
  for (const auto c : sources) best_s = std::min(best_s, full_s[c]);
  sspec.sources = std::span<const std::int32_t>(sources);
  FieldStats searly;
  compute_field(sspec, targets, early_s.data(), false, &searly);
  std::uint32_t best_se = kDistInf;
  for (const auto c : sources) best_se = std::min(best_se, early_s[c]);
  check(best_s == kDistInf && best_se == kDistInf && !searly.early_stopped,
        "a sealed source is still reported unreachable");
  check(early_s == full_s, "an exhausted early search equals the full search");
}

void test_first_nets_order() {
  Board b = make_board({smd(1, 2 * NM_PER_MM, 5 * NM_PER_MM),
                        smd(1, 14 * NM_PER_MM, 5 * NM_PER_MM),
                        smd(2, 2 * NM_PER_MM, 10 * NM_PER_MM),
                        smd(2, 14 * NM_PER_MM, 10 * NM_PER_MM)});
  auto o = options(4);
  o.verbose = true;
  std::string log;
  o.log = [&](const std::string& m) { log += m; log += '\n'; };
  o.first_nets = {2, 1};
  const auto s = route(b, Rules{}, o);
  check(s.open_after == 0, "first_nets: both nets still route");
  const std::size_t p1 = log.find("N1: committed");
  const std::size_t p2 = log.find("N2: committed");
  check(p1 != std::string::npos && p2 != std::string::npos && p2 < p1,
        "first_nets routes the listed nets in the supplied order");
}

void test_net_layers_fanout() {
  Board b = make_board({smd(1, 2 * NM_PER_MM, 5 * NM_PER_MM),
                        smd(1, 14 * NM_PER_MM, 5 * NM_PER_MM)});
  auto o = options(2);
  o.fanout = true;
  o.fanout_width = 150'000;
  o.fanout_length = 400'000;
  o.allow_via = false;
  o.net_layers = {{1, kBitB}};  // F.Cu is forbidden for this net
  const auto s = route(b, Rules{}, o);
  int front = 0;
  for (const Item& it : b.items)
    if (it.net == 1 && it.kind == Kind::Segment && it.on_layer(kLayerF)) ++front;
  check(front == 0, "fanout does not place copper on a forbidden layer");
  check(s.open_after == 1, "the SMD pads stay open when only B.Cu is allowed");
}

/// The E1 counters are accounting, not estimates: every stage has to fit inside
/// the call, the wasted-field numbers have to be subsets of the totals, and
/// every precomputed level is either consumed (`fields`) or wasted.  None of
/// these assertions depends on how long anything actually takes.
void test_stage_accounting() {
  Board b = make_board({smd(1, 2 * NM_PER_MM, 5 * NM_PER_MM),
                        smd(1, 14 * NM_PER_MM, 5 * NM_PER_MM),
                        smd(2, 2 * NM_PER_MM, 10 * NM_PER_MM),
                        smd(2, 14 * NM_PER_MM, 10 * NM_PER_MM)});
  const auto s = route(b, Rules{}, options(4));
  const double stages = s.build_seconds + s.pass_seconds + s.stitch_seconds +
                        s.plan_seconds + s.pack_seconds + s.window_repair_seconds +
                        s.lns_seconds + s.prune_seconds;
  check(stages <= s.seconds + 1e-6, "stage timers fit inside the total wall");
  check(s.precompute_seconds <= s.pass_seconds + 1e-9,
        "precompute wall is inside the pass stage");
  check(s.precomputed_fields >= s.wasted_fields, "wasted fields are a subset");
  check(s.field_seconds >= s.wasted_field_seconds, "wasted field time is a subset");
  check(s.fields >= s.precomputed_fields - s.wasted_fields,
        "consumed precomputed fields are counted in `fields`");
  check(s.seconds > 0.0, "the call reports its wall time");
}

/// The `--cycles` branch used to add `fields`/`field_relaxations` but drop
/// `field_seconds`, and stage time died with the discarded sub-run.  A nested
/// run must keep the counters even when its board is rolled back.
void test_cycle_accounting() {
  Board b = make_board({smd(1, 2 * NM_PER_MM, 5 * NM_PER_MM),
                        smd(1, 14 * NM_PER_MM, 5 * NM_PER_MM),
                        smd(2, 2 * NM_PER_MM, 10 * NM_PER_MM),
                        smd(2, 14 * NM_PER_MM, 10 * NM_PER_MM)});
  auto o = options(2);
  o.cycles = 2;
  o.time_budget_s = 30.0;
  const auto s = route(b, Rules{}, o);
  const double stages = s.build_seconds + s.pass_seconds + s.stitch_seconds +
                        s.plan_seconds + s.pack_seconds + s.window_repair_seconds +
                        s.lns_seconds + s.prune_seconds;
  check(s.cycles_seconds > 0.0, "the nested cycle call is timed");
  check(stages <= s.seconds + 1e-6, "nested stage sums still fit inside the wall");
  check(s.field_seconds >= s.wasted_field_seconds && s.field_seconds > 0.0,
        "the nested cycle keeps field CPU accounting");
}

/// C2: the append-only `ItemIndex` must return exactly the reference sparse-map
/// candidate list.  The reference implementation lives in router.cpp; this test
/// drives it over random boxes, after an append-only update, on a widely spread
/// item set and on an empty index.
void test_item_index_candidates() {
  check(detail::item_index_self_check(), "item_index: sparse/append candidates exact");
}

/// C3: the per-item cell cache must return the direct `cells_of_item` scan for
/// every item, including tracks, pads, vias, a rotated pad and a pour-sized pad,
/// and must survive an append without invalidating the cached prefix.
void test_cells_cache() {
  check(detail::cells_cache_self_check(), "cells: per-item cache matches direct scan");
}

/// C1: `clusters_of` now asks the `ItemIndex` for candidates and then applies
/// the same join predicate to them.  The replacement is accepted only if the
/// partition is identical item-for-item (downstream tables are keyed by item
/// index), so this asserts the whole grouping, not the count.
///
/// The fixture is built so the joins are "corner" joins the old all-pairs loop
/// and the bucket query must agree on:
///   * 1-2: the second track's end sits 0.05 mm inside the first track's copper,
///     and the two boxes overlap only in a 0.1 x 0.15 mm sliver;
///   * 3-4: a track end is inside a via disc near its rim (0.11 mm from the
///     centre, the disc is 0.4 mm);
///   * 6-10: a B.Cu track starts on a B.Cu pad;
/// while these must stay apart:
///   * 5 / 6-10: boxes overlap but the layers differ;
///   * 8 / 9: two pads whose copper and boxes overlap (`touches` never joins
///     pad-pad);
///   * 11 / 12: boxes overlap but the copper is 0.15 mm apart, so neither
///     anchor is inside the other item;
///   * 7 / 13: a different net whose copper crosses net 1's pad 0.
void test_cluster_index_partition() {
  const nm mm = NM_PER_MM;
  std::vector<Item> items = {
      smd(1, 2 * mm, 3 * mm),                                          // 0
      track(1, kLayerF, 2 * mm, 3 * mm, 10 * mm, 3 * mm),              // 1
      track(1, kLayerF, 9'900'000, 3'050'000, 9'900'000, 7 * mm),      // 2
      track(1, kLayerF, 14 * mm, 5 * mm, 16 * mm, 5 * mm),             // 3
      via(1, 16'100'000, 5'050'000),                                   // 4
      track(1, kLayerF, 12 * mm, 10 * mm, 15 * mm, 10 * mm),           // 5
      track(1, kLayerB, 12'050'000, 10'050'000, 15'050'000, 8 * mm),   // 6
      smd(2, 2'200'000, 3 * mm),                                       // 7
      smd(1, 3 * mm, 12 * mm),                                         // 8
      smd(1, 3'600'000, 12 * mm),                                      // 9
      smd(1, 12'050'000, 10'050'000),                                  // 10
      track(1, kLayerF, 7'500'000, 13 * mm, 8 * mm, 13 * mm),          // 11
      track(1, kLayerF, 8'150'000, 13 * mm, 9 * mm, 13 * mm),          // 12
      track(2, kLayerF, 2 * mm, 3 * mm, 6 * mm, 3 * mm),               // 13
  };
  // 10 is the B.Cu pad the B.Cu track 6 starts on; 7 is the other-net pad.
  items[10].layer_mask = kBitB;
  Board b = make_board(std::move(items));

  const std::vector<std::vector<std::uint32_t>> want1 = {
      {0, 1, 2}, {3, 4}, {5}, {6, 10}, {8}, {9}, {11}, {12}};
  const std::vector<std::vector<std::uint32_t>> want2 = {{7, 13}};

  std::vector<std::vector<std::uint32_t>> got1;
  open_connections(b, Rules{}, 1, &got1);
  check(got1 == want1, "cluster index: corner/edge joins partition exactly");
  std::vector<std::vector<std::uint32_t>> got2;
  open_connections(b, Rules{}, 2, &got2);
  check(got2 == want2, "cluster index: candidates are filtered by net");
  std::vector<std::vector<std::uint32_t>> again;
  open_connections(b, Rules{}, 1, &again);
  check(again == got1, "cluster index: the partition is deterministic");
}

}  // namespace

/// B2 fixture 1: the target (and so the whole reachable set) is enclosed by a
/// closed ring strictly inside the level-0 window.  The certificate must say
/// `sealed`, and widening to the whole board must keep the same unreachable
/// verdict for the source.
void test_field_sealed_window() {
  Rules rules;
  Grid g = make_grid(10 * NM_PER_MM, 6 * NM_PER_MM, 100'000, rules);
  const nm mm = NM_PER_MM;
  const nm cx = 5 * mm, cy = 3 * mm, r = 1'200'000;
  std::vector<Item> items = {
      wall(cx, cy - r, 2 * r + 500'000, 500'000),
      wall(cx, cy + r, 2 * r + 500'000, 500'000),
      wall(cx - r, cy, 500'000, 2 * r + 500'000),
      wall(cx + r, cy, 500'000, 2 * r + 500'000),
  };
  build(g, items, rules);

  const int target = g.idx(0, static_cast<int>(cx / 100'000), static_cast<int>(cy / 100'000));
  const int source = g.idx(0, 20, 40);  // 2 mm, 4 mm: inside the window, outside the ring
  const std::vector<std::int32_t> targets{target};
  const std::vector<std::int32_t> sources{source};
  const std::size_t plane = static_cast<std::size_t>(g.L) * static_cast<std::size_t>(g.N);

  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.rip_pen = 60;
  spec.sources = std::span<const std::int32_t>(sources);
  // A window strictly inside the board on all four sides: every edge is
  // artificial, and the ring is well inside it.
  spec.window = Rect{1 * mm, 500'000, 9 * mm, 5'500'000};

  std::vector<std::uint32_t> dist(plane, kDistInf);
  FieldStats st;
  compute_field(spec, targets, dist.data(), false, &st);
  check(st.exhausted, "sealed window: the reachable component is complete");
  check(st.sealed, "sealed window: a closed component inside the window is sealed");
  check(!st.touches_artificial_edge, "sealed window: no reachable cell on an artificial edge");
  check(dist[source] == kDistInf, "sealed window: the outside source stays unreachable");
  check(dist[target] == 0, "sealed window: the target itself is seeded");

  // Widening is exactly what the ladder would have done; the verdict must not
  // change, which is the whole point of the certificate.
  FieldSpec whole = spec;
  whole.window = FieldSpec{}.window;  // invalid rectangle = whole board
  std::vector<std::uint32_t> full(plane, kDistInf);
  FieldStats stf;
  compute_field(whole, targets, full.data(), false, &stf);
  check(stf.sealed, "sealed window: the whole-board field is sealed as well");
  check(full[source] == kDistInf, "sealed window: widening does not reach the source either");

  // Nothing is certified when widening could add something:
  // (a) a passable target outside the window would be seeded by a wider one;
  const int far_target = g.idx(0, 92, 20);  // 9.2 mm, 2 mm: outside the window
  std::vector<std::int32_t> targets_out{target, far_target};
  FieldStats st_out;
  compute_field(spec, targets_out, dist.data(), false, &st_out);
  check(!st_out.sealed && !st_out.exhausted,
        "sealed window: a target outside the window blocks the certificate");
  // (b) a source outside the window is not part of this field.
  const int far_source = g.idx(0, 92, 50);
  std::vector<std::int32_t> sources_out{source, far_source};
  FieldSpec spec_out = spec;
  spec_out.sources = std::span<const std::int32_t>(sources_out);
  FieldStats st_src;
  compute_field(spec_out, targets, dist.data(), false, &st_src);
  check(!st_src.sealed && !st_src.exhausted,
        "sealed window: a source outside the window blocks the certificate");
}

/// B2 fixture 2: the reachable set has a cell on an artificial window edge,
/// because the only gap in the wall lies outside the window.  The certificate
/// must refuse, and the widened (whole-board) field must actually find the
/// source -- i.e. skipping the widening here would have been a real error.
void test_field_touches_artificial_edge() {
  Rules rules;
  Grid g = make_grid(6 * NM_PER_MM, 4 * NM_PER_MM, 100'000, rules);
  std::vector<Item> blockers;
  // A vertical wall at x = 3 mm with a 0.9 mm gap at y = 1.6..2.4 mm.
  for (int y = 0; y < 40; ++y)
    if (y < 16 || y > 24) blockers.push_back(wall(3 * NM_PER_MM, y * 100'000, 100'000, 100'000));
  build(g, blockers, rules);

  const int target = g.idx(0, 35, 8);   // 3.5 mm, 0.8 mm: right of the wall
  const int source = g.idx(0, 25, 8);   // 2.5 mm, 0.8 mm: left of the wall
  const std::vector<std::int32_t> targets{target};
  const std::vector<std::int32_t> sources{source};
  const std::size_t plane = static_cast<std::size_t>(g.L) * static_cast<std::size_t>(g.N);

  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.rip_pen = 60;
  spec.sources = std::span<const std::int32_t>(sources);
  // The level-0-shaped window stops below the gap: 2..4 mm by 0..1.4 mm.
  spec.window = Rect{2 * NM_PER_MM, 0, 4 * NM_PER_MM, 1'400'000};

  std::vector<std::uint32_t> dist(plane, kDistInf);
  FieldStats st;
  compute_field(spec, targets, dist.data(), false, &st);
  check(st.exhausted, "artificial edge: the window component is exhausted");
  check(st.touches_artificial_edge, "artificial edge: the component touches the window edge");
  check(!st.sealed, "artificial edge: the certificate refuses to seal");
  check(dist[source] == kDistInf, "artificial edge: the source is unreachable in the window");

  FieldSpec whole = spec;
  whole.window = FieldSpec{}.window;  // invalid rectangle = whole board
  std::vector<std::uint32_t> full(plane, kDistInf);
  FieldStats stf;
  compute_field(whole, targets, full.data(), false, &stf);
  check(full[source] != kDistInf, "artificial edge: the widened field finds the source");
  check(stf.early_stopped && !stf.sealed,
        "artificial edge: the widened field stops at the source and is not sealed");
}

/// B2 fixture 3: the window is the whole board.  Board edges are not
/// artificial, so an exhausted field over the board is always complete; the
/// sealed verdict is only allowed when the reachable set really is the whole
/// component.  Cross-checks the early-stopped field against a full field and
/// proves the seal is about geometry by opening the ring.
void test_field_whole_board_sealed() {
  Rules rules;
  Grid g = make_grid(10 * NM_PER_MM, 6 * NM_PER_MM, 100'000, rules);
  const nm mm = NM_PER_MM;
  const nm cx = 5 * mm, cy = 3 * mm, r = 1'200'000;
  std::vector<Item> items = {
      wall(cx, cy - r, 2 * r + 500'000, 500'000),
      wall(cx, cy + r, 2 * r + 500'000, 500'000),
      wall(cx - r, cy, 500'000, 2 * r + 500'000),
      wall(cx + r, cy, 500'000, 2 * r + 500'000),
  };
  build(g, items, rules);

  const int target = g.idx(0, 20, 20);  // 2 mm, 2 mm: open copper, outside the ring
  const int source = g.idx(0, static_cast<int>(cx / 100'000),
                           static_cast<int>(cy / 100'000));  // sealed inside the ring
  const std::vector<std::int32_t> targets{target};
  const std::vector<std::int32_t> sources{source};
  const std::size_t plane = static_cast<std::size_t>(g.L) * static_cast<std::size_t>(g.N);

  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.rip_pen = 60;
  spec.sources = std::span<const std::int32_t>(sources);  // window stays the whole board
  std::vector<std::uint32_t> dist(plane, kDistInf);
  FieldStats st;
  compute_field(spec, targets, dist.data(), false, &st);

  check(st.exhausted && st.sealed && !st.touches_artificial_edge,
        "whole board: exhausted and sealed, board edges are not artificial");
  check(dist[source] == kDistInf, "whole board: the enclosed source is unreachable");
  const int far_cell = g.idx(0, 15, 50);  // 1.5 mm, 5 mm: reachable open copper
  check(dist[far_cell] != kDistInf, "whole board: the field reaches the far side");

  // Genuinely complete: the same field computed with no source list (a full
  // Dijkstra, no early stop possible) must be identical cell for cell.
  FieldSpec full_spec = spec;
  full_spec.sources = {};
  std::vector<std::uint32_t> full(plane, kDistInf);
  FieldStats stf;
  compute_field(full_spec, targets, full.data(), false, &stf);
  check(full == dist, "whole board: the exhausted field equals a full Dijkstra");

  // The seal is geometric, not an artefact of the field size: opening the ring
  // must reach the source and clear the flag.
  Grid open = make_grid(10 * NM_PER_MM, 6 * NM_PER_MM, 100'000, rules);
  std::vector<Item> opened = items;
  opened.erase(opened.begin());  // drop the top wall
  build(open, opened, rules);
  FieldSpec open_spec = spec;
  open_spec.grid = &open;
  std::vector<std::uint32_t> odist(plane, kDistInf);
  FieldStats ost;
  compute_field(open_spec, targets, odist.data(), false, &ost);
  check(odist[source] != kDistInf && ost.early_stopped && !ost.sealed,
        "whole board: opening the ring reaches the source and is not sealed");
}


void test_field_mask_restricts() {
  Rules rules;
  Grid g = make_grid(20 * NM_PER_MM, 15 * NM_PER_MM, rules.grid, rules, 2);
  const int px = static_cast<int>(14 * NM_PER_MM / rules.grid);
  std::vector<std::int32_t> tgt;
  for (int y = 0; y < g.H; ++y) tgt.push_back(g.idx(0, px, y));

  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.rip_pen = 600;
  spec.allow_rip = true;
  std::vector<std::uint32_t> dist(
      static_cast<std::size_t>(g.L) * static_cast<std::size_t>(g.N), kDistInf);
  compute_field(spec, tgt, dist.data(), false, nullptr);
  const int left = g.idx(0, static_cast<int>(2 * NM_PER_MM / rules.grid),
                         static_cast<int>(7 * NM_PER_MM / rules.grid));
  check(dist[static_cast<std::size_t>(left)] != kDistInf,
        "field reaches the far side without a mask");

  std::vector<std::uint8_t> mask(
      static_cast<std::size_t>(g.L) * static_cast<std::size_t>(g.N), 0);
  const int half = static_cast<int>(10 * NM_PER_MM / rules.grid);
  for (int layer = 0; layer < g.L; ++layer)
    for (int y = 0; y < g.H; ++y)
      for (int x = half; x < g.W; ++x) mask[static_cast<std::size_t>(g.idx(layer, x, y))] = 1;
  spec.allow = mask.data();
  std::fill(dist.begin(), dist.end(), kDistInf);
  compute_field(spec, tgt, dist.data(), false, nullptr);
  check(dist[static_cast<std::size_t>(left)] == kDistInf,
        "a corridor mask makes the other half unreachable");
  const int right = g.idx(0, static_cast<int>(12 * NM_PER_MM / rules.grid),
                          static_cast<int>(7 * NM_PER_MM / rules.grid));
  check(dist[static_cast<std::size_t>(right)] != kDistInf,
        "the mask keeps its own side reachable");
}

void test_plan_closes_without_passes() {
  Board b = make_board({smd(1, 2 * NM_PER_MM, 5 * NM_PER_MM),
                        smd(1, 14 * NM_PER_MM, 5 * NM_PER_MM)});
  RouteOptions o = options(0);  // no pass loop at all
  o.stitch = false;
  o.plan_rounds = 1;
  o.plan_time_s = 10.0;
  const auto s = route(b, Rules{}, o);
  check(s.open_before == 1 && s.open_after == 0,
        "plan closes a connection with the pass loop off");
  check(s.plan_candidates >= 1 && s.plan_selected >= 1,
        "plan reports its candidate and commit");
  check(legal(b, 210'000.0), "plan commit passes the exact gate");
}

void test_plan_cannot_open_a_sealed_net() {
  std::vector<Item> items = {smd(1, 10 * NM_PER_MM, 7 * NM_PER_MM),
                             smd(1, 18 * NM_PER_MM, 12 * NM_PER_MM)};
  const nm r = 1'200'000;
  items.push_back(wall(10 * NM_PER_MM, 7 * NM_PER_MM - r, 2 * r + 600'000, 500'000));
  items.push_back(wall(10 * NM_PER_MM, 7 * NM_PER_MM + r, 2 * r + 600'000, 500'000));
  items.push_back(wall(10 * NM_PER_MM - r, 7 * NM_PER_MM, 500'000, 2 * r + 600'000));
  items.push_back(wall(10 * NM_PER_MM + r, 7 * NM_PER_MM, 500'000, 2 * r + 600'000));
  Board b = make_board(std::move(items));
  RouteOptions o = options(2);
  o.plan_rounds = 2;
  o.plan_time_s = 10.0;
  const auto s = route(b, Rules{}, o);
  check(s.open_after == 1, "plan does not open a sealed connection");
}

/// A pad can reach a plane through a via, and `open_of` cannot see the plane.
/// The prune gate must compare the pad's pad+plane reach, not only pad-to-pad.
void test_prune_keeps_via_plane_path() {
  std::vector<Item> items = {
      smd(1, 2 * NM_PER_MM, 5 * NM_PER_MM),
      track(1, kLayerF, 2 * NM_PER_MM, 5 * NM_PER_MM, 4 * NM_PER_MM, 5 * NM_PER_MM),
      via(1, 4 * NM_PER_MM, 5 * NM_PER_MM),
      track(1, kLayerB, 4 * NM_PER_MM, 5 * NM_PER_MM, 5'700'000, 5 * NM_PER_MM),
      via(1, 6 * NM_PER_MM, 5 * NM_PER_MM),
  };
  // Pad B sits directly on its own B.Cu pour; pad A reaches pour A through
  // V2 only.  V2 touches a track and a pour on the *same* layer, so the old
  // "two distinct layers" test calls it idle.
  Item bpad = smd(1, 8'500'000, 5 * NM_PER_MM);
  bpad.layer_mask = kBitB;
  items.push_back(bpad);
  Board b = make_board(std::move(items));
  RouteOptions o = options(0);
  o.stitch = false;
  o.zones = {pour(1, kLayerB, 5.9, 4.7, 6.5, 5.3),
             pour(1, kLayerB, 8.2, 4.7, 8.8, 5.3)};
  const auto s = route(b, Rules{}, o);
  check(s.open_before == 1 && s.open_after == 1,
        "the plane path does not change the pad-to-pad count");
  int vias_at_v2 = 0;
  for (const Item& it : b.items)
    if (it.kind == Kind::Via && it.a.x == 6 * NM_PER_MM && it.a.y == 5 * NM_PER_MM)
      ++vias_at_v2;
  check(vias_at_v2 == 1, "prune keeps the via that is pad A's only plane path");
}

/// A loop of tracks with no pad and no pour is dead copper even though every
/// joint in it is attached.  The per-item scan cannot take it apart; the
/// component-aware pass must remove the whole thing.
void test_prune_removes_isolated_island() {
  std::vector<Item> items = {
      smd(1, 2 * NM_PER_MM, 5 * NM_PER_MM),
      smd(1, 10 * NM_PER_MM, 5 * NM_PER_MM),
      track(1, kLayerF, 2 * NM_PER_MM, 5 * NM_PER_MM, 10 * NM_PER_MM, 5 * NM_PER_MM),
      track(1, kLayerF, 14 * NM_PER_MM, 10 * NM_PER_MM, 16 * NM_PER_MM, 10 * NM_PER_MM),
      track(1, kLayerF, 16 * NM_PER_MM, 10 * NM_PER_MM, 16 * NM_PER_MM, 12 * NM_PER_MM),
      track(1, kLayerF, 16 * NM_PER_MM, 12 * NM_PER_MM, 14 * NM_PER_MM, 12 * NM_PER_MM),
      track(1, kLayerF, 14 * NM_PER_MM, 12 * NM_PER_MM, 14 * NM_PER_MM, 10 * NM_PER_MM),
      // A via joining an F.Cu and a B.Cu side of the same dead loop has two
      // layer contacts, so the per-item "idle via" rule keeps it.  It is still
      // isolated from every pad and plane and must go with the loop.
      via(1, 16 * NM_PER_MM, 10 * NM_PER_MM),
      track(1, kLayerB, 16 * NM_PER_MM, 10 * NM_PER_MM, 16 * NM_PER_MM, 12 * NM_PER_MM),
  };
  Board b = make_board(std::move(items));
  RouteOptions o = options(0);
  o.stitch = false;
  const auto s = route(b, Rules{}, o);
  check(s.open_before == 0 && s.open_after == 0,
        "removing a dead island does not open the pad connection");
  int far_items = 0;
  for (const Item& it : b.items)
    if (it.kind == Kind::Segment && it.a.x >= 14 * NM_PER_MM) ++far_items;
  check(far_items == 0, "the pad-less, plane-less track loop is removed");
}

/// A track can meet a plane in its middle while both endpoints look dead.  The
/// endpoint-only attachment test would trim it away; the reach gate sees the
/// plane contact in the segment's cells and keeps it.
void test_prune_keeps_mid_track_plane() {
  std::vector<Item> items = {
      smd(1, 2 * NM_PER_MM, 5 * NM_PER_MM),
      track(1, kLayerF, 2 * NM_PER_MM, 5 * NM_PER_MM, 12 * NM_PER_MM, 5 * NM_PER_MM),
  };
  Board b = make_board(std::move(items));
  RouteOptions o = options(0);
  o.stitch = false;
  o.zones = {pour(1, kLayerF, 6.0, 4.9, 7.0, 5.1)};
  const auto s = route(b, Rules{}, o);
  check(s.open_before == 0 && s.open_after == 0,
        "the middle-of-track plane keeps the pad count unchanged");
  int through = 0;
  for (const Item& it : b.items)
    if (it.kind == Kind::Segment && it.a.x == 2 * NM_PER_MM && it.b.x == 12 * NM_PER_MM)
      ++through;
  check(through == 1, "prune keeps the track that crosses the plane in its middle");
}

void test_large_field_handoff() {
  // The all-ones mask describes the same graph but selects the general loop.
  // Compare the entire distance plane, including tentative costs beyond the
  // early-stop radius, after preparing rows on different grids in one thread.
  for (const int layers : {2, 4, 2}) {
    Grid g = make_grid(12 * NM_PER_MM, 10 * NM_PER_MM, 100'000, Rules{}, layers);
    std::ranges::fill(g.cells, 0u);
    std::ranges::fill(g.via_ok, 1);
    std::ranges::fill(g.via_ok_fixed, 1);
    for (int y = 8; y < 82; ++y) {
      const int c = g.idx(0, 55, y);
      g.set_cell_occ(c, 2);
      g.set_cell_hist(c, 61'000);
    }
    const std::array<int, 2> sources{g.idx(layers - 1, 103, 86), g.idx(0, 104, 87)};
    const std::array<int, 1> targets{g.idx(0, 6, 6)};
    std::vector<std::uint8_t> all_cells(g.cells.size(), 1);
    std::vector<std::uint32_t> actual(g.cells.size()), reference(g.cells.size());
    FieldSpec spec;
    spec.grid = &g;
    spec.net = 1;
    spec.rip_pen = 60'000;
    spec.window = {400'000, 400'000, 11'000'000, 9'000'000};
    spec.sources = sources;
    for (bool allow_rip : {true, false}) {
      spec.allow_rip = allow_rip;
      spec.allow = nullptr;
      spec.via_cost = allow_rip ? kCostVia : 0;
      FieldStats hot, general;
      compute_field(spec, targets, actual.data(), false, &hot);
      spec.allow = all_cells.data();
      compute_field(spec, targets, reference.data(), false, &general);
      check(hot.relaxations > 8192 && hot.early_stopped &&
            hot.stop_distance == general.stop_distance &&
            hot.relaxations == general.relaxations && actual == reference,
            "prepared rows preserve the full tentative field, stop distance and settled count");
    }
  }
}

void test_focused_field_certificate() {
  check(RouteOptions{}.focused_field, "new route options enable the certified CPU window");
  Grid grid = make_grid(32 * NM_PER_MM, 22 * NM_PER_MM, 100'000, Rules{}, 2);
  std::ranges::fill(grid.cells, 0u);
  std::ranges::fill(grid.via_ok, 1);
  std::ranges::fill(grid.via_ok_fixed, 1);
  const int source = grid.idx(0, 120, 100);
  const std::array<int, 1> sources{source};
  const int via_target = grid.idx(1, 120, 100);
  std::vector<int> targets{via_target, source + 41};
  for (int x = 4; x < 300; x += 10) targets.push_back(grid.idx(0, x, 205));
  FieldSpec spec;
  spec.grid = &grid;
  spec.net = 1;
  spec.sources = sources;
  std::vector<std::uint32_t> local(grid.cells.size()), reference(grid.cells.size());
  // A 410-price via ties the target 41 cells away; a 600-price via loses.
  for (unsigned via_price : {90u, 410u, 600u}) {
    spec.via_cost = via_price;
    FieldStats a, b;
    compute_trace_field_cpu(spec, targets, local.data(), a);
    compute_field(spec, targets, reference.data(), false, &b);
    check(a.early_stopped && a.stop_distance == b.stop_distance &&
          local[source] == std::min(via_price, 410u) && local[via_target] == 0,
          "focused field preserves the winning source price");
    if (via_price >= 410) {
      bool same = true;
      for (int dx = 0; dx <= 41; ++dx) same &= local[source + dx] == reference[source + dx];
      check(same, "focused field retains a cheaper or tied planar path");
    } else {
      check(a.relaxations < b.relaxations, "a certified local route skips distant target fronts");
    }
  }
  // Neither the local probe nor its fallback may seed targets
  // outside the caller's clipped window (the via target is on a blocked layer).
  spec.allowed_layers = 1;
  spec.window = Rect{8 * NM_PER_MM, 6 * NM_PER_MM, 16 * NM_PER_MM, 14 * NM_PER_MM};
  FieldStats a, b;
  compute_trace_field_cpu(spec, targets, local.data(), a);
  compute_field(spec, targets, reference.data(), false, &b);
  check(local == reference && !a.early_stopped && a.exhausted == b.exhausted &&
        a.sealed == b.sealed && a.touches_artificial_edge == b.touches_artificial_edge,
        "failed focused search preserves the ordinary field and seal");
}

void test_terminal_tile_field() {
  constexpr nm pitch = 100'000;
  Grid g = make_grid(40 * NM_PER_MM, 25 * NM_PER_MM, pitch, Rules{}, 2);
  std::ranges::fill(g.cells, 0u);
  std::ranges::fill(g.via_ok, 1);
  std::ranges::fill(g.via_ok_fixed, 1);
  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.window = Rect{3 * pitch, 2 * pitch, 391 * pitch, 240 * pitch};
  // The offsets are at opposite ends of their tiles. Using the distance
  // between tile origins directly overprices the 71-step diagonals.
  const std::array<int, 2> sources{g.idx(0, 18, 17), g.idx(0, 322, 17)};
  spec.sources = sources;
  std::vector<int> targets{g.idx(0, 89, 88), g.idx(0, 251, 88),
                           g.idx(1, 18, 17), g.idx(1, 322, 17)};
  for (int x = 8; x < 380; x += 8) targets.push_back(g.idx(0, x, 232));
  std::vector<unsigned> trial(g.cells.size()), reference(g.cells.size());
  for (const unsigned via : {993u, 994u, 1000u}) {
    spec.via_cost = via;
    FieldStats a, b;
    compute_trace_field_cpu(spec, targets, trial.data(), a);
    compute_field(spec, targets, reference.data(), false, &b);
    bool same = a.stop_distance == b.stop_distance && a.stop_distance == std::min(994u, via);
    for (const int source : sources) same &= trial[source] == b.stop_distance;
    if (via >= 994) {
      for (int k = 0; k <= 71; ++k) {
        for (int i : {sources[0] + k * (g.W + 1), sources[1] + k * (g.W - 1)})
          same &= trial[i] == reference[i];
      }
    }
    check(same, "terminal tile bounds preserve both source ties and optimal diagonal paths");
  }
}

void test_first_via_offer() {
  Grid g = make_grid(12 * NM_PER_MM, 10 * NM_PER_MM, 100'000, Rules{}, 4);
  std::ranges::fill(g.cells, 0u);
  std::ranges::fill(g.via_ok, 1);
  std::ranges::fill(g.via_ok_fixed, 1);
  for (int xy = 0; xy < g.N; xy += 19) {
    g.set_cell_occ(g.N + xy, 2);
    g.set_cell_hist(g.N + xy, static_cast<std::uint16_t>(xy % 1024));
  }
  const std::array<int, 2> targets{g.idx(0, 8, 8), g.idx(2, 8, 8)};
  const std::array<int, 1> sources{g.idx(3, 110, 90)};
  std::vector<std::uint8_t> keep_all(g.cells.size(), 1);
  std::vector<std::uint32_t> actual(g.cells.size()), expected(g.cells.size());
  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.sources = sources;
  spec.allow_rip = true;
  spec.rip_pen = 712;
  for (const auto price : {0u, 1u, 150u, 256u}) {
    spec.via_cost = price;
    spec.allow = nullptr;
    FieldStats a, b;
    compute_field(spec, targets, actual.data(), false, &a);
    spec.allow = keep_all.data();  // Same graph through the general scalar loop.
    compute_field(spec, targets, expected.data(), false, &b);
    check(a.early_stopped && a.relaxations > 8192 && a.relaxations == b.relaxations &&
          a.stop_distance == b.stop_distance && actual == expected,
          "first via offer preserves tentative prices, including layer-specific entry fees");
  }
}

void test_positive_layer_prices() {
  constexpr nm pitch = 100'000;
  Grid g = make_grid(32 * NM_PER_MM, 22 * NM_PER_MM, pitch, Rules{}, 4);
  std::ranges::fill(g.cells, 0u);
  std::ranges::fill(g.via_ok, 1);
  std::ranges::fill(g.via_ok_fixed, 1);
  const int start = g.idx(0, 80, 80);
  const std::array<int, 1> sources{start};
  std::vector<int> targets{g.idx(1, 80, 80), start + 41};
  for (int x = 0; x < 300; x += 10) targets.push_back(g.idx(3, x, 212));
  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.sources = sources;
  spec.layer_costs = {3, 4, 7, 1000, 1, 1, 1, 1};
  std::vector<std::uint8_t> permit(g.cells.size(), 1);
  std::vector<unsigned> ref(g.cells.size()), actual(ref.size());
  for (const unsigned via : {1229u, 1230u, 1231u}) {
    spec.via_cost = via;
    spec.allow = permit.data();  // Same graph through the general scalar loop.
    FieldStats general, prepared, focused;
    compute_field(spec, targets, ref.data(), false, &general);
    spec.allow = nullptr;
    compute_field(spec, targets, actual.data(), false, &prepared);
    check(general.relaxations > 2048 && actual == ref && prepared.relaxations == general.relaxations,
          "positive per-layer prices preserve every tentative label after the row handoff");
    compute_trace_field_cpu(spec, targets, actual.data(), focused);
    bool equal = focused.early_stopped && focused.stop_distance == std::min(1230u, via) &&
                 actual[start] == ref[start];
    if (via >= 1230) {
      for (int k = 0; k <= 41; ++k) equal &= actual[start + k] == ref[start + k];
    }
    check(equal, "weighted window retains the winning via or every tied planar step");
  }

  Grid strip = make_grid(3 * pitch, 360 * pitch, pitch, Rules{}, 2);
  std::ranges::fill(strip.cells, 0u);
  for (int l = 0; l < strip.L; ++l)
    for (int x = 0; x < strip.W; ++x) strip.set_cell_occ(strip.idx(l, x, 1), kOccConflict);
  const std::array<int, 1> isolated{strip.idx(0, 0, 0)}, goal{strip.idx(0, 0, 3)};
  spec.grid = &strip;
  spec.sources = isolated;
  spec.allow_via = false;
  spec.layer_costs[0] = 2;
  auto count = count_unreachable_repair_field(spec, goal);
  check(count && *count == static_cast<unsigned>(strip.W * (strip.H - 2)),
        "weighted failure proof counts the reachable component");
  spec.layer_costs[0] = UINT16_MAX;
  check(!count_unreachable_repair_field(spec, goal), "weighted witness uses the most expensive planar step");
}

void test_field_heap_reuse_is_transparent() {
  // A6: `compute_field_cpu` reuses one `thread_local` radix heap per worker
  // (`clear()` resets the near and far buckets and the last-extracted key).
  // A field must therefore be independent of what the previous field did with
  // that heap.  Compute A, then a deliberately different B, then A again: the
  // two A results must be byte-identical, including the reported work.
  Grid g = make_grid(6 * NM_PER_MM, 4 * NM_PER_MM, 100'000, Rules{});
  std::vector<Item> blockers;
  for (int y = 0; y < 40; ++y)
    if (y < 16 || y > 24) blockers.push_back(wall(3 * NM_PER_MM, y * 100'000, 100'000, 100'000));
  build(g, blockers, Rules{});
  const std::size_t plane = 2ull * static_cast<std::size_t>(g.N);

  std::vector<std::int32_t> targets{g.idx(0, 8, 20)};
  std::vector<std::uint32_t> a1(plane, kDistInf);
  FieldSpec spec;
  spec.grid = &g;
  spec.net = 1;
  spec.rip_pen = 60;
  FieldStats s1;
  compute_field(spec, targets, a1.data(), false, &s1);

  // B: a different seed set, a different net and a real penalty, on both
  // layers, so the heap holds many more entries with different keys.
  std::vector<std::int32_t> other;
  for (int y = 1; y < 39; ++y)
    for (int l = 0; l < 2; ++l) other.push_back(g.idx(l, 30, y));
  std::vector<std::uint32_t> b(plane, kDistInf);
  FieldSpec spec_b = spec;
  spec_b.net = 2;
  spec_b.rip_pen = 1'000;
  spec_b.via_cost = 1;
  FieldStats sb;
  compute_field(spec_b, other, b.data(), false, &sb);
  check(b != a1, "the interleaved field is a different field");

  std::vector<std::uint32_t> a2(plane, kDistInf);
  FieldStats s2;
  compute_field(spec, targets, a2.data(), false, &s2);
  check(a2 == a1, "a reused heap gives the same field as a fresh one");
  check(s2.relaxations == s1.relaxations && s2.stop_distance == s1.stop_distance,
        "a reused heap reports the same work");

  // A third round with the sources set (early stop uses the same heap).
  const std::vector<std::int32_t> sources{g.idx(0, 48, 20)};
  spec.sources = std::span<const std::int32_t>(sources);
  std::vector<std::uint32_t> a3(plane, kDistInf);
  FieldStats s3;
  compute_field(spec, targets, a3.data(), false, &s3);
  std::vector<std::uint32_t> a4(plane, kDistInf);
  FieldStats s4;
  compute_field(spec, targets, a4.data(), false, &s4);
  check(a4 == a3, "the early-stop path is stable across heap reuse");
  check(s4.relaxations == s3.relaxations, "the early-stop path reports the same work");
}

/// A3: `compute_field` now reads one packed 32-bit cell (occ | fixed << 8 |
/// hist << 16) instead of three planes.  This is an independent Dijkstra over
/// the three *separate* pre-A3 planes, so reading a lane from the wrong bits (or
/// letting a setter clobber a neighbour lane) changes `dist` somewhere.
/// `wx0..wy1` is the inclusive cell window the CPU search would use.
std::vector<std::uint32_t> three_plane_dijkstra(
    const Grid& g, const std::vector<std::uint8_t>& occ, const std::vector<std::uint8_t>& fixd,
    const std::vector<std::uint16_t>& hist, const std::vector<std::int32_t>& targets,
    std::uint8_t net, std::uint32_t rip_pen, bool allow_rip, bool allow_via,
    std::uint32_t via_cost, int wx0, int wy0, int wx1, int wy1) {
  const int W = g.W, H = g.H, N = g.N, L = g.L;
  const auto plane = static_cast<std::size_t>(L) * static_cast<std::size_t>(N);
  std::vector<std::uint32_t> dist(plane, kDistInf);
  struct Entry {
    std::uint32_t d;
    std::int32_t v;
  };
  struct Cmp {
    bool operator()(const Entry& a, const Entry& b) const { return a.d > b.d; }
  };
  std::priority_queue<Entry, std::vector<Entry>, Cmp> pq;
  auto passable = [&](std::size_t v) {
    const std::uint8_t o = occ[v];
    if (o == kOccConflict) return false;
    if (fixd[v] != 0 && o != net) return false;
    return o == 0 || o == net || allow_rip;
  };
  auto entry_of = [&](std::size_t v) -> std::uint32_t {
    const std::uint8_t o = occ[v];
    return (o != 0 && o != net) ? rip_pen + hist[v] : 0u;
  };
  for (const auto t : targets) {
    if (t < 0 || static_cast<std::size_t>(t) >= plane) continue;
    if (!passable(static_cast<std::size_t>(t))) continue;
    {
      const int x = (t % N) % W, y = (t % N) / W;
      if (x < wx0 || x > wx1 || y < wy0 || y > wy1) continue;
    }
    if (dist[static_cast<std::size_t>(t)] == 0) continue;
    dist[static_cast<std::size_t>(t)] = 0;
    pq.push({0u, t});
  }
  while (!pq.empty()) {
    const Entry e = pq.top();
    pq.pop();
    if (e.d > dist[static_cast<std::size_t>(e.v)]) continue;
    const int layer = e.v / N, rem = e.v % N;
    const int x = rem % W, y = rem / W;
    const auto relax = [&](std::size_t v, std::uint32_t w) {
      if (v >= plane || !passable(v)) return;
      const std::uint64_t nd = static_cast<std::uint64_t>(e.d) + w + entry_of(v);
      if (nd >= kDistInf) return;
      if (static_cast<std::uint32_t>(nd) < dist[v]) {
        dist[v] = static_cast<std::uint32_t>(nd);
        pq.push({dist[v], static_cast<std::int32_t>(v)});
      }
    };
    for (int dy = -1; dy <= 1; ++dy)
      for (int dx = -1; dx <= 1; ++dx) {
        if (dx == 0 && dy == 0) continue;
        const int nx = x + dx, ny = y + dy;
        if (nx < 0 || ny < 0 || nx >= W || ny >= H) continue;
        if (nx < wx0 || nx > wx1 || ny < wy0 || ny > wy1) continue;  // window edge
        relax(static_cast<std::size_t>(g.idx(layer, nx, ny)),
              (dx && dy) ? kCostDiagonal : kCostStraight);
      }
    bool any_own = false, any_fixed = false, any_conflict = false;
    for (int l = 0; l < L; ++l) {
      const std::size_t at = static_cast<std::size_t>(l) * N + rem;
      any_own = any_own || occ[at] == net;
      any_fixed = any_fixed || fixd[at] != 0;
      any_conflict = any_conflict || occ[at] == kOccConflict;
    }
    const bool own_here = any_own && !any_fixed && g.via_ok_fixed[rem];
    if (allow_via && !any_conflict && (g.via_ok[rem] || own_here)) {
      for (int other = 0; other < L; ++other) {
        if (other == layer) continue;
        relax(static_cast<std::size_t>(other) * N + rem, via_cost);
      }
    }
  }
  return dist;
}

void test_prune_independent_rounds() {
  constexpr nm mm = NM_PER_MM;
  // Only the outermost link of net 1 can be removed in each scan.
  // Net 2 loses a redundant 15 um piece inside its pad, then stays fixed.
  Board b = make_board({smd(1, 2 * mm, 3 * mm), smd(2, 2 * mm, 8 * mm),
                        smd(2, 12 * mm, 8 * mm), track(1, 0, 2 * mm, 3 * mm, 5 * mm, 3 * mm),
                        track(2, 0, 2 * mm, 8 * mm, 12 * mm, 8 * mm),
                        track(1, 0, 5 * mm, 3 * mm, 8 * mm, 3 * mm),
                        track(2, 0, 2 * mm, 8 * mm, 2 * mm + 15'000, 8 * mm),
                        track(1, 0, 8 * mm, 3 * mm, 11 * mm, 3 * mm)});
  auto opt = options(0);
  opt.stitch = false;
  opt.prune = true;
  const auto stats = route(b, Rules{}, opt);
  check(stats.open_before == 0 && stats.open_after == 0 && stats.pruned == 4 &&
        b.items.size() == 4 && b.items.back().net == 2 && b.items.back().b.x == 12 * mm,
        "prune removes successive tail links and preserves the other net in board order");
}

void test_prune_dense_contact_graph() {
  // These coincident rails have a quadratic number of geometry contacts.
  // The inline via has only front-layer contacts and can be removed without
  // interrupting either terminal's connection to the other.
  constexpr nm mm = NM_PER_MM;
  Board b = make_board({smd(1, 2 * mm, 5 * mm), smd(1, 12 * mm, 5 * mm),
                        via(1, 7 * mm, 5 * mm)});
  for (int i = 0; i < 96; ++i)
    b.items.push_back(track(1, 0, 2 * mm, 5 * mm, 12 * mm, 5 * mm));
  auto opt = options(0);
  opt.stitch = false;
  opt.prune = true;
  const auto stats = route(b, Rules{}, opt);
  check(stats.pruned == 1 && stats.open_before == 0 && stats.open_after == 0 &&
        b.items.size() == 98 &&
        std::ranges::none_of(b.items, [](const Item& it) { return it.kind == Kind::Via; }),
        "dense prune preserves duplicate rail connectivity and drops the idle via");
}



void test_packed_field_matches_three_plane() {
  // A fixture with everything the packing touches: pads (fixed), foreign soft
  // copper with a history surcharge, net-0 holes, conflicts, and a via-legal
  // stub of the field's own net.
  Grid g = make_grid(8 * NM_PER_MM, 6 * NM_PER_MM, 100'000, Rules{});
  std::vector<Item> items;
  for (int y = 0; y < 60; ++y)
    if (y < 18 || y > 30) items.push_back(wall(4 * NM_PER_MM, y * 100'000, 100'000, 100'000));
  items.push_back(smd(2, 1 * NM_PER_MM, 1 * NM_PER_MM));
  items.push_back(smd(3, 6 * NM_PER_MM, 4 * NM_PER_MM));
  build(g, items, Rules{});

  const auto plane = static_cast<std::size_t>(g.L) * static_cast<std::size_t>(g.N);
  // The pre-A3 planes, filled through the compatibility views.
  std::vector<std::uint8_t> occ(plane), fixd(plane);
  std::vector<std::uint16_t> hist(plane);
  for (std::size_t i = 0; i < plane; ++i) {
    occ[i] = g.occ[i];
    fixd[i] = g.fixed[i];
    hist[i] = g.hist[i];
  }
  // Deterministic foreign copper + history, plus one conflict and one net-0 pad.
  for (std::size_t i = 0; i < plane; i += 37) {
    const std::size_t at = (i * 7919u) % plane;
    if (fixd[at] != 0) continue;
    g.set_cell_occ(at, 9);
    g.set_cell_hist(at, static_cast<std::uint16_t>((at % 900u) + 10u));
    occ[at] = 9;
    hist[at] = static_cast<std::uint16_t>((at % 900u) + 10u);
  }
  const std::size_t conflict = static_cast<std::size_t>(g.idx(0, 20, 20));
  g.set_cell_occ(conflict, kOccConflict);
  occ[conflict] = kOccConflict;
  const std::size_t hole = static_cast<std::size_t>(g.idx(1, 55, 40));
  g.set_cell_occ(hole, kOccFree);
  g.set_cell_fixed(hole, 1);
  occ[hole] = kOccFree;
  fixd[hole] = 1;

  const std::vector<std::int32_t> targets{g.idx(1, 8, 45), g.idx(0, 60, 12)};
  int bad_total = 0;
  for (const bool allow_rip : {true, false})
    for (const bool allow_via : {true, false})
      for (const std::uint32_t rip_pen : {0u, 60u, 1'000u}) {
        FieldSpec spec;
        spec.grid = &g;
        spec.net = 1;
        spec.rip_pen = rip_pen;
        spec.via_cost = kCostVia;
        spec.allow_rip = allow_rip;
        spec.allow_via = allow_via;
        std::vector<std::uint32_t> got(plane, kDistInf);
        FieldStats st;
        compute_field(spec, targets, got.data(), false, &st);
        const std::vector<std::uint32_t> want = three_plane_dijkstra(
            g, occ, fixd, hist, targets, 1, rip_pen, allow_rip, allow_via, kCostVia, 0, 0,
            g.W - 1, g.H - 1);
        int bad = 0;
        for (std::size_t i = 0; i < plane; ++i)
          if (got[i] != want[i]) ++bad;
        bad_total += bad;
      }
  check(bad_total == 0, "packed field equals the independent three-plane Dijkstra");

  // A windowed field must match the same reference restricted to the window
  // (the packed layout must not change the window arithmetic either).
  {
    FieldSpec spec;
    spec.grid = &g;
    spec.net = 1;
    spec.rip_pen = 60;
    spec.window = Rect{1 * NM_PER_MM, 1 * NM_PER_MM, 5 * NM_PER_MM, 4 * NM_PER_MM};
    std::vector<std::uint32_t> got(plane, kDistInf);
    FieldStats st;
    compute_field(spec, targets, got.data(), false, &st);
    const int wx0 = 10, wy0 = 10, wx1 = 50, wy1 = 40;  // 1mm..5mm, 1mm..4mm
    const std::vector<std::uint32_t> want = three_plane_dijkstra(
        g, occ, fixd, hist, targets, 1, 60, true, true, kCostVia, wx0, wy0, wx1, wy1);
    int outside_changed = 0;
    for (std::size_t i = 0; i < plane; ++i) {
      const int layer = static_cast<int>(i / static_cast<std::size_t>(g.N));
      const int rem = static_cast<int>(i % static_cast<std::size_t>(g.N));
      const int x = rem % g.W, y = rem / g.W;
      const bool inside = x >= 10 && x <= 50 && y >= 10 && y <= 40;
      (void)layer;
      if (!inside) continue;
      if (got[i] != want[i]) ++outside_changed;
    }
    check(outside_changed == 0, "packed windowed field matches inside the window");
  }
}

void test_incumbent_score_order() {
  // C4: the pass loop records only the open count of a better mid-pass snapshot
  // and re-derives the rest of its score at the pass boundary.  That is exact
  // only if (a) a snapshot alone is enough to recover its own score, which is
  // what `score_items` must do, and (b) the comparison orders by open first.
  Board b = make_board({});
  Rules rules;
  // Two crossing tracks of different nets, router-created: one clearance pair.
  b.items.push_back(track(1, 0, 2 * NM_PER_MM, 5 * NM_PER_MM, 10 * NM_PER_MM, 5 * NM_PER_MM));
  b.items.push_back(track(2, 0, 6 * NM_PER_MM, 2 * NM_PER_MM, 6 * NM_PER_MM, 8 * NM_PER_MM));
  b.items[0].legacy = false;  // created by the router: scored
  b.items[1].legacy = false;
  b.items.push_back(via(1, 12 * NM_PER_MM, 5 * NM_PER_MM));
  Score s = score_items(b.items, rules.clearance);
  check(s.open == 0, "score_items leaves the open count to the caller");
  check(s.violations == 1, "score_items counts the crossing pair once");
  check(s.vias == 1, "score_items counts vias");
  check(s.length == 14 * NM_PER_MM, "score_items sums the track length");

  // Inherited copper is not ours to score: the same pair disappears when both
  // sides are legacy (the router did not create them).
  b.items[0].legacy = true;
  b.items[1].legacy = true;
  check(score_items(b.items, rules.clearance).violations == 0,
        "score_items ignores an inherited-inherited pair");

  // The incumbent ordering: open, then violations, then vias, then length.
  Score a, c;
  a.open = 2;
  a.violations = 0;
  c.open = 1;
  c.violations = 99;
  check(c < a, "an open connection outranks any violation count");
  a.open = c.open = 3;
  a.violations = 1;
  c.violations = 2;
  check(a < c, "equal opens fall back to fewer violations");
  c.violations = 1;
  a.vias = 0;
  c.vias = 4;
  check(a < c, "equal violations fall back to fewer vias");
  c.vias = 0;
  a.length = 10;
  c.length = 20;
  check(a < c, "equal vias fall back to shorter copper");
  check(!(c < a), "the ordering is strict");
}

void test_topology_probe() {
  const nm mm = NM_PER_MM;
  Board b = make_board({
      smd(1, 1 * mm, 1 * mm), smd(1, 7 * mm, 1 * mm),
      smd(2, 1 * mm, 3 * mm), smd(2, 7 * mm, 3 * mm),
      wall(4 * mm, 850'000, 200'000, 1'700'000),
      wall(4 * mm, 3'150'000, 200'000, 1'700'000)});
  b.width = 8 * mm;
  b.height = 4 * mm;
  b.items[4].layer_mask = b.items[5].layer_mask = kBitF;
  Rules rules;
  rules.clearance = 100'000;
  auto opt = options(0);
  opt.allow_via = false;
  opt.net_layers = {{1, kBitF}, {2, kBitF}};
  const auto capacity = probe_topology(b, rules, opt, 0);
  check(capacity.contains("\"class\": \"CUT_OVERFULL\"") &&
        capacity.contains("\"demand\": 2, \"capacity_upper_bound\": 1"),
        "two F.Cu demands exceed the one-slot cut even with spare B.Cu");
  Board two_cuts = b;
  two_cuts.width = 12 * mm;
  two_cuts.items[3].a.x = two_cuts.items[3].b.x = 11 * mm;
  two_cuts.items.push_back(smd(1, 11 * mm, 1 * mm));
  for (const auto i : {4u, 5u}) {
    auto extra = b.items[i];
    extra.a.x = extra.b.x = 9 * mm;
    two_cuts.items.push_back(extra);
  }
  const auto pair_cuts = probe_topology(two_cuts, rules, opt, 0);
  const auto right_pair = pair_cuts.find("\"from\": [\"1\"], \"to\": [\"6\"]");
  check(right_pair != std::string::npos &&
        std::string_view(pair_cuts).substr(right_pair, pair_cuts.find('\n', right_pair) - right_pair)
            .contains("\"class\": \"CUT_OVERFULL\""),
        "a three-cluster net receives a witness for each separated pair");
  b.items[4].hy += 300'000;
  b.items[5].hy += 300'000;
  check(probe_topology(b, rules, opt, 0).contains("\"class\": \"WALLED\""),
        "a complete fixed wall exhausts the reachability search");
  check(probe_topology(b, rules, opt, 1).contains("\"class\": \"BUDGET\""),
        "a search cap is not evidence of a wall");
  b.items.resize(4);
  b.net_names.push_back("AUTHORISED");
  b.items.push_back(track(3, 0, 4 * mm, 0, 4 * mm, 4 * mm));
  b.items.back().uid = 99;
  opt.only_nets = {"N1"};
  opt.rip_nets = {3};
  check(probe_topology(b, rules, opt, 0).contains(
            "\"current\": \"unreachable\", \"fixed_only\": \"reachable\", \"removed_foreign_items\": 1, \"class\": \"CONGESTION\""),
        "fixed-only reach can remove explicitly authorised foreign copper");
  opt.edit_uids = {100};
  check(probe_topology(b, rules, opt, 0).contains("\"class\": \"WALLED\""),
        "the fixed-only model honours the object allow-list");
  opt.edit_uids = {99};
  b.items.back().locked = true;
  check(probe_topology(b, rules, opt, 0).contains("\"class\": \"WALLED\""),
        "the fixed-only model honours locked copper");
  opt.neckdown.push_back({1, 100'000, 100'000, 500'000});
  check(probe_topology(b, rules, opt, 0).contains("\"class\": \"UNSUPPORTED\""),
        "neckdown is explicitly unsupported by the capacity raster");
}

int main() {
  test_two_pads();
  test_priced_branch_alternative();
  test_scoped_cleanup();
  test_drill_clearance_geometry();
  test_complete_and_capped_field_probe();
  test_detour();
  test_caged_is_exhausted();
  test_rips_and_rejoins();
  test_deterministic();
  test_cluster_index_partition();
  test_item_index_candidates();
  test_cells_cache();
  test_field_matches_dijkstra();
  test_field_early_stop_matches_full();
  test_stitch_source_proof();
  test_unreachable_repair_count();
  test_counted_window_seal();
  test_equal_price_frontier();
  test_field_heap_reuse_is_transparent();
  test_large_field_handoff();
  test_focused_field_certificate();
  test_terminal_tile_field();
  test_first_via_offer();
  test_positive_layer_prices();
  test_packed_field_matches_three_plane();
  test_incumbent_score_order();
  test_field_sealed_window();
  test_field_touches_artificial_edge();
  test_field_whole_board_sealed();
  test_field_mask_restricts();
  test_plan_closes_without_passes();
  test_plan_cannot_open_a_sealed_net();
  test_topology_probe();
  test_prune_keeps_via_plane_path();
  test_prune_removes_isolated_island();
  test_prune_keeps_mid_track_plane();
  test_prune_independent_rounds();
  test_prune_dense_contact_graph();
  test_first_nets_order();
  test_net_layers_fanout();
  test_stage_accounting();
  test_cycle_accounting();
  std::printf("\n%s (%d failure(s))\n", failures ? "FAILED" : "all router tests passed", failures);
  return failures ? 1 : 0;
}


