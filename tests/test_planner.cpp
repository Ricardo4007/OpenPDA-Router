// Tests for the coarse planner.  These pin the properties the routing stage
// relies on: capacity is in tracks, a route exists between the connection's own
// pads, the corridor contains both endpoints, and congestion history steers the
// next route away.

#include <cstdint>
#include <cstdio>
#include <vector>

#include "openpda/planner.hpp"

namespace {

using namespace openpda;

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond, name)                                                \
  do {                                                                   \
    ++g_checks;                                                          \
    if (cond) {                                                          \
      std::printf("PASS  %s\n", (name));                                 \
    } else {                                                             \
      ++g_failures;                                                      \
      std::printf("FAIL  %s  (%s:%d)\n", (name), __FILE__, __LINE__);     \
    }                                                                    \
  } while (0)

CoarseGrid empty_board(Grid& grid, int layers = 2) {
  Rules rules;
  grid = make_grid(4 * NM_PER_MM, 4 * NM_PER_MM, rules.grid, rules, layers);
  return make_coarse(grid, NM_PER_MM, rules);
}

}  // namespace

int main() {
  {
    Grid grid;
    const CoarseGrid cg = empty_board(grid);
    CHECK(cg.W == 5 && cg.H == 5 && cg.L == 2,
          "coarse grid covers the board (81 fine cells round up to 5 mm)");
    CHECK(cg.cells_per_track == 154, "track area is width plus two clearances");
    const int at = cg.idx(0, 2, 2);
    CHECK(cg.free_cells[static_cast<std::size_t>(at)] == 400, "a 1 mm cell holds 400 fine cells");
    CHECK(cg.capacity[static_cast<std::size_t>(at)] == 2, "capacity counts tracks, not cells");
  }
  {
    Grid grid;
    CoarseGrid cg = empty_board(grid, 4);
    std::vector<int> src{cg.idx(0, 0, 0)};
    std::vector<int> dst{cg.idx(0, 3, 3)};
    CoarsePath path;
    CHECK(coarse_route(cg, src, dst, 0xFF, kCostVia, path), "coarse route found");
    CHECK(path.cells.size() >= 2, "path has at least two cells");
    CHECK(path.cells.front() == src[0] && path.cells.back() == dst[0],
          "path starts at the source and ends at the target");
    CHECK(path.cost <= 60, "diagonal steps keep the coarse cost low");

    std::vector<std::uint8_t> mask;
    corridor_mask(cg, grid, path, 1, mask);
    CHECK(mask.size() == static_cast<std::size_t>(grid.L) * grid.N, "mask has one byte per cell");
    const int src_fine = grid.idx(0, 0, 0);
    const int dst_fine = grid.idx(0, 79, 79);
    CHECK(mask[static_cast<std::size_t>(src_fine)] != 0, "corridor covers the source pad");
    CHECK(mask[static_cast<std::size_t>(dst_fine)] != 0, "corridor covers the target pad");

    std::size_t inside = 0;
    for (const auto v : mask) inside += v != 0;
    CHECK(inside > 0 && inside < mask.size(), "corridor is a band, not the whole board");
  }
  {
    // Layer change: target only reachable on layer 1.
    Grid grid;
    CoarseGrid cg = empty_board(grid, 2);
    std::vector<int> src{cg.idx(0, 0, 0)};
    std::vector<int> dst{cg.idx(1, 0, 0)};
    CoarsePath path;
    CHECK(coarse_route(cg, src, dst, 0x03, 150, path), "layer change is routed");
    CHECK(path.cells.size() == 2, "one via is one extra cell");
    CHECK(path.cost == 150, "layer change costs exactly via_cost");
  }
  {
    // Congestion: the second route over the same corridor is more expensive.
    Grid grid;
    CoarseGrid cg = empty_board(grid, 2);
    std::vector<int> src{cg.idx(0, 0, 0)};
    std::vector<int> dst{cg.idx(0, 3, 3)};
    CoarsePath first, second;
    CHECK(coarse_route(cg, src, dst, 0xFF, kCostVia, first), "first route exists");
    coarse_add_history(cg, first.cells);
    CHECK(coarse_route(cg, src, dst, 0xFF, kCostVia, second), "second route exists");
    CHECK(second.cost > first.cost, "history makes the reused corridor dearer");
  }
  {
    // A pad-filled column on layer 0 forces a via: capacity 0 alone is not a
    // wall, but a cell with no free area at all is.
    Grid grid;
    Rules rules;
    grid = make_grid(4 * NM_PER_MM, 4 * NM_PER_MM, rules.grid, rules, 2);
    for (int y = 0; y < grid.H; ++y)
      for (int x = 40; x < 60; ++x) {
        const int at = grid.idx(0, x, y);
        grid.occ[static_cast<std::size_t>(at)] = 7;      // foreign net
        grid.fixed[static_cast<std::size_t>(at)] = 1;    // a pad, not rippable
      }
    CoarseGrid cg = make_coarse(grid, NM_PER_MM, rules);
    CHECK(cg.capacity[static_cast<std::size_t>(cg.idx(0, 2, 1))] == 0,
          "a pad-filled coarse cell has no capacity");
    std::vector<int> src{cg.idx(0, 0, 1)};
    std::vector<int> dst{cg.idx(0, 3, 1)};
    CoarsePath path;
    CHECK(coarse_route(cg, src, dst, 0xFF, kCostVia, path), "route exists around the column");
    bool used_layer1 = false;
    for (const int c : path.cells) used_layer1 = used_layer1 || c / (cg.W * cg.H) == 1;
    CHECK(used_layer1, "a blocked column is crossed on another layer");
  }

  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
