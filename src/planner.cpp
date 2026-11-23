#include "openpda/planner.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <queue>

namespace openpda {
namespace {

using PqItem = std::pair<std::uint32_t, int>;
constexpr std::uint32_t kCoarseInf = 0xFFFFFFFFu;

[[nodiscard]] std::uint32_t step_cost(bool diagonal) {
  return diagonal ? kCostDiagonal : kCostStraight;
}

}  // namespace

CoarseGrid make_coarse(const Grid& grid, nm pitch, const Rules& rules) {
  CoarseGrid cg;
  cg.cell = std::max<nm>(pitch, grid.cell);
  cg.fine_cell = grid.cell;
  cg.L = grid.L;
  const nm board_w = static_cast<nm>(grid.W) * grid.cell;
  const nm board_h = static_cast<nm>(grid.H) * grid.cell;
  cg.W = std::max(1, static_cast<int>((board_w + cg.cell - 1) / cg.cell));
  cg.H = std::max(1, static_cast<int>((board_h + cg.cell - 1) / cg.cell));
  const std::size_t total = static_cast<std::size_t>(cg.L) * cg.W * cg.H;
  cg.free_cells.assign(total, 0);
  cg.hist.assign(total, 0);
  cg.usage.assign(total, 0);
  cg.capacity.assign(total, 0);

  for (int layer = 0; layer < grid.L; ++layer) {
    for (int y = 0; y < grid.H; ++y) {
      const int cy = std::min(cg.H - 1, static_cast<int>(static_cast<nm>(y) * grid.cell / cg.cell));
      for (int x = 0; x < grid.W; ++x) {
        const int cx = std::min(cg.W - 1, static_cast<int>(static_cast<nm>(x) * grid.cell / cg.cell));
        const int at = grid.idx(layer, x, y);
        const std::uint8_t o = grid.occ[static_cast<std::size_t>(at)];
        if (o == kOccConflict) continue;
        // Soft copper is counted: the corridor is allowed to plan through it.
        // A pad or hole is not, even when `occ` paints it free (net-0 holes do).
        if (grid.fixed[static_cast<std::size_t>(at)] != 0) continue;
        std::uint16_t& v = cg.free_cells[static_cast<std::size_t>(cg.idx(layer, cx, cy))];
        if (v != 0xFFFF) ++v;
      }
    }
  }

  // One track needs its own width plus the clearance on both sides; that area,
  // expressed in fine cells, is the capacity unit.  Packing is imperfect, so the
  // division already errs on the optimistic side.
  const double need = static_cast<double>(rules.track_width + 2 * rules.clearance) /
                      static_cast<double>(grid.cell);
  const double area = std::max(1.0, need * need);
  cg.cells_per_track = static_cast<std::uint32_t>(std::ceil(area));
  for (std::size_t i = 0; i < total; ++i) {
    const std::uint32_t cap = cg.free_cells[i] / cg.cells_per_track;
    cg.capacity[i] = static_cast<std::uint8_t>(std::min<std::uint32_t>(cap, 255));
  }
  return cg;
}

int coarse_of(const CoarseGrid& cg, const Grid& grid, int fine) {
  const int layer = fine / grid.N;
  const int rem = fine % grid.N;
  const int x = rem % grid.W;
  const int y = rem / grid.W;
  const int cx = std::min(cg.W - 1, static_cast<int>(static_cast<nm>(x) * grid.cell / cg.cell));
  const int cy = std::min(cg.H - 1, static_cast<int>(static_cast<nm>(y) * grid.cell / cg.cell));
  return cg.idx(std::clamp(layer, 0, cg.L - 1), cx, cy);
}

void coarse_of_cells(const CoarseGrid& cg, const Grid& grid,
                     std::span<const std::int32_t> fine, std::vector<int>& out) {
  for (const std::int32_t f : fine) {
    const int c = coarse_of(cg, grid, f);
    if (std::find(out.begin(), out.end(), c) == out.end()) out.push_back(c);
  }
}

bool coarse_route(const CoarseGrid& cg, std::span<const int> sources,
                  std::span<const int> targets, std::uint8_t allowed_layers,
                  std::uint32_t via_cost, CoarsePath& out) {
  const int n = cg.size();
  if (n <= 0) return false;
  std::vector<std::uint32_t> dist(static_cast<std::size_t>(n), kCoarseInf);
  std::vector<int> prev(static_cast<std::size_t>(n), -1);
  std::vector<char> is_target(static_cast<std::size_t>(n), 0);
  std::vector<char> is_source(static_cast<std::size_t>(n), 0);
  const int plane = cg.W * cg.H;
  for (const int s : sources) {
    if (s < 0 || s >= n) continue;
    if (((allowed_layers >> (s / plane)) & 1u) == 0) continue;
    is_source[static_cast<std::size_t>(s)] = 1;
  }
  for (const int t : targets) {
    if (t < 0 || t >= n) continue;
    if (((allowed_layers >> (t / plane)) & 1u) == 0) continue;
    // A cell that is already a source yields a zero-length corridor.  The
    // traceback would emit one cell and the caller would fall back to the full
    // board anyway; skip it here so the corridor stays useful.
    if (is_source[static_cast<std::size_t>(t)]) continue;
    is_target[static_cast<std::size_t>(t)] = 1;
  }

  std::priority_queue<PqItem, std::vector<PqItem>, std::greater<PqItem>> pq;
  for (const int s : sources) {
    if (s < 0 || s >= n) continue;
    if (!is_source[static_cast<std::size_t>(s)]) continue;
    if (dist[static_cast<std::size_t>(s)] == 0) continue;
    dist[static_cast<std::size_t>(s)] = 0;
    pq.emplace(0u, s);
  }
  if (pq.empty()) return false;

  auto enter_cost = [&](int at) -> std::uint32_t {
    const std::size_t i = static_cast<std::size_t>(at);
    std::uint32_t c = cg.hist[i];
    const std::uint32_t cap = cg.capacity[i];
    const std::uint32_t use = cg.usage[i];
    if (cap == 0) {
      // A cell with no room for a track is still enterable at its own
      // endpoints (pads sit in such cells); elsewhere it is effectively a wall,
      // otherwise a long detour around a connector field never wins.
      if (!is_source[i] && !is_target[i]) c += 2000;
    } else if (use >= cap) {
      c += (use - cap + 1) * 50;
    }
    return c;
  };

  while (!pq.empty()) {
    const auto [d, u] = pq.top();
    pq.pop();
    if (d > dist[static_cast<std::size_t>(u)]) continue;
    int layer = 0, x = 0, y = 0;
    cg.decode(u, layer, x, y);
    const int layer_base = layer * cg.W * cg.H;

    for (int dy = -1; dy <= 1; ++dy) {
      const int ny = y + dy;
      if (ny < 0 || ny >= cg.H) continue;
      for (int dx = -1; dx <= 1; ++dx) {
        if (!dx && !dy) continue;
        const int nx = x + dx;
        if (nx < 0 || nx >= cg.W) continue;
        const int v = layer_base + ny * cg.W + nx;
        const std::uint32_t nd = d + step_cost(dx != 0 && dy != 0) + enter_cost(v);
        if (nd < dist[static_cast<std::size_t>(v)]) {
          dist[static_cast<std::size_t>(v)] = nd;
          prev[static_cast<std::size_t>(v)] = u;
          pq.emplace(nd, v);
        }
      }
    }

    for (int ol = 0; ol < cg.L; ++ol) {
      if (ol == layer) continue;
      if (((allowed_layers >> ol) & 1u) == 0) continue;
      const int v = ol * cg.W * cg.H + y * cg.W + x;
      const std::uint32_t nd = d + via_cost + enter_cost(v);
      if (nd < dist[static_cast<std::size_t>(v)]) {
        dist[static_cast<std::size_t>(v)] = nd;
        prev[static_cast<std::size_t>(v)] = u;
        pq.emplace(nd, v);
      }
    }
  }

  int best = -1;
  std::uint32_t best_d = kCoarseInf;
  for (int t = 0; t < n; ++t) {
    if (!is_target[static_cast<std::size_t>(t)]) continue;
    const std::uint32_t d = dist[static_cast<std::size_t>(t)];
    if (d < best_d) {
      best_d = d;
      best = t;
    }
  }
  if (best < 0 || best_d == kCoarseInf) return false;

  out.cells.clear();
  for (int v = best; v >= 0; v = prev[static_cast<std::size_t>(v)]) {
    out.cells.push_back(v);
    if (is_source[static_cast<std::size_t>(v)]) break;
  }
  std::reverse(out.cells.begin(), out.cells.end());
  if (out.cells.size() < 2) return false;
  out.cost = best_d;
  return true;
}

void coarse_add_history(CoarseGrid& cg, std::span<const int> cells, std::uint16_t amount) {
  for (const int c : cells) {
    if (c < 0 || static_cast<std::size_t>(c) >= cg.hist.size()) continue;
    const unsigned v = static_cast<unsigned>(cg.hist[static_cast<std::size_t>(c)]) + amount;
    cg.hist[static_cast<std::size_t>(c)] = static_cast<std::uint16_t>(std::min(v, 60000u));
    if (cg.usage[static_cast<std::size_t>(c)] != 0xFFFF)
      ++cg.usage[static_cast<std::size_t>(c)];
  }
}

void corridor_mask(const CoarseGrid& cg, const Grid& grid, const CoarsePath& path,
                   int radius, std::vector<std::uint8_t>& mask) {
  const std::size_t total =
      static_cast<std::size_t>(grid.L) * static_cast<std::size_t>(grid.N);
  mask.assign(total, 0);
  if (path.cells.empty()) return;
  const double r = static_cast<double>(std::max(0, radius)) * static_cast<double>(cg.cell);

  auto mark_cell = [&](int layer, int cx, int cy) {
    const double centre_x = (static_cast<double>(cx) + 0.5) * static_cast<double>(cg.cell);
    const double centre_y = (static_cast<double>(cy) + 0.5) * static_cast<double>(cg.cell);
    const double rr = std::max(r, static_cast<double>(cg.cell) * 0.75);
    const int x0 = std::max(0, static_cast<int>((centre_x - rr) / grid.cell));
    const int x1 = std::min(grid.W - 1, static_cast<int>((centre_x + rr) / grid.cell));
    const int y0 = std::max(0, static_cast<int>((centre_y - rr) / grid.cell));
    const int y1 = std::min(grid.H - 1, static_cast<int>((centre_y + rr) / grid.cell));
    for (int y = y0; y <= y1; ++y)
      for (int x = x0; x <= x1; ++x) {
        const double dx = static_cast<double>(x) * grid.cell - centre_x;
        const double dy = static_cast<double>(y) * grid.cell - centre_y;
        if (dx * dx + dy * dy > rr * rr) continue;
        mask[static_cast<std::size_t>(grid.idx(layer, x, y))] = 1;
      }
  };

  for (const int c : path.cells) {
    if (c < 0 || c >= cg.size()) continue;
    int layer = 0, x = 0, y = 0;
    cg.decode(c, layer, x, y);
    mark_cell(layer, x, y);
  }
}

}  // namespace openpda
