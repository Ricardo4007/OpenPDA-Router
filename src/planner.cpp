#include "openpda/planner.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <functional>
#include <queue>

#include "openpda/region.hpp"

namespace openpda {
namespace {

using PqItem = std::pair<std::uint32_t, int>;
constexpr std::uint32_t kCoarseInf = 0xFFFFFFFFu;
constexpr std::array<int, 8> move_x{1, 1, 0, -1, -1, -1, 0, 1};
constexpr std::array<int, 8> move_y{0, 1, 1, 1, 0, -1, -1, -1};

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

PortalGrid make_portals(const Grid& grid, const Rules& rules,
                        std::span<const std::uint8_t> passable,
                        std::span<const std::uint8_t> via_sites,
                        const std::array<std::uint8_t, kMaxLayers>& directions, bool connected) {
  PortalGrid out;
  auto& cg = out.coarse;
  cg.cell = std::max<nm>(NM_PER_MM, grid.cell);
  cg.fine_cell = static_cast<int>(grid.cell);
  cg.W = static_cast<int>((grid.W - 1) * grid.cell / cg.cell) + 1;
  cg.H = static_cast<int>((grid.H - 1) * grid.cell / cg.cell) + 1;
  cg.L = grid.L;
  cg.free_cells.resize(cg.size());
  cg.capacity.resize(cg.size());
  cg.hist.resize(cg.size());
  cg.usage.resize(cg.size());
  out.moves.resize(cg.size());
  out.vias.resize(cg.size());
  const nm pitch = rules.track_width + 2 * rules.clearance;
  const auto ratio = static_cast<double>(pitch) / grid.cell;
  cg.cells_per_track = static_cast<std::uint32_t>(std::clamp(std::ceil(ratio * ratio), 1.0, 65535.0));
  std::vector<int> cols(grid.W), rows(grid.H);
  for (int x = 0; x < grid.W; ++x) cols[x] = static_cast<int>(x * grid.cell / cg.cell);
  for (int y = 0; y < grid.H; ++y) rows[y] = static_cast<int>(y * grid.cell / cg.cell);
  const auto tile_of = [&](int l, int x, int y) { return cg.idx(l, cols[x], rows[y]); };
  if (connected) out.component_at.assign(grid.cells.size(), -1);
  std::vector<int> queue;
  for (int l = 0; connected && l < grid.L; ++l) {
    const unsigned dirs = directions[l];
    const unsigned reversible = dirs & ((dirs << 4) | (dirs >> 4));
    for (int y = 0; y < grid.H; ++y) {
      for (int x = 0; x < grid.W; ++x) {
        const int start = grid.idx(l, x, y);
        if (!passable[start] || out.component_at[start] >= 0) continue;
        const int tile = tile_of(l, x, y);
        const int id = static_cast<int>(out.tile_of.size());
        out.tile_of.push_back(tile);
        out.component_at[start] = id;
        queue.assign(1, start % grid.N);
        for (std::size_t head = 0; head < queue.size(); ++head) {
          const int xx = queue[head] % grid.W, yy = queue[head] / grid.W;
          for (unsigned bits = reversible; bits; bits &= bits - 1) {
            const auto d = std::countr_zero(bits);
            const int nx = xx + move_x[d], ny = yy + move_y[d];
            if (nx < 0 || ny < 0 || nx >= grid.W || ny >= grid.H ||
                cols[nx] != cols[x] || rows[ny] != rows[y]) continue;
            const int next = grid.idx(l, nx, ny);
            if (!passable[next] || out.component_at[next] >= 0) continue;
            out.component_at[next] = id;
            queue.push_back(next % grid.N);
          }
        }
      }
    }
  }
  out.edges.resize(out.tile_of.size());
  const auto add_edge = [&](int from, int to) {
    if (to < 0 || to == from) return;
    auto& edges = out.edges[from];
    if (std::ranges::find(edges, to) == edges.end()) edges.push_back(to);
  };
  for (int y = 0; y < grid.H; ++y) {
    for (int x = 0; x < grid.W; ++x) {
      const int rem = y * grid.W + x;
      const int cx = cols[x], cy = rows[y];
      const bool boundary = (x > 0 && cols[x - 1] != cx) || (x + 1 < grid.W && cols[x + 1] != cx) ||
                            (y > 0 && rows[y - 1] != cy) || (y + 1 < grid.H && rows[y + 1] != cy);
      unsigned via_layers = 0;
      for (int layer = 0; layer < grid.L; ++layer) {
        if (!passable[layer * grid.N + rem]) continue;
        const int tile = cg.idx(layer, cx, cy);
        if (cg.free_cells[tile] != 65535) ++cg.free_cells[tile];
        via_layers |= 1u << layer;
        const unsigned dirs = directions[layer];
        unsigned bits = boundary ? dirs : (connected ? dirs & ~((dirs << 4) | (dirs >> 4)) : 0);
        for (; bits; bits &= bits - 1) {
          const auto d = std::countr_zero(bits);
          const int nx = x + move_x[d], ny = y + move_y[d];
          if (nx < 0 || ny < 0 || nx >= grid.W || ny >= grid.H) continue;
          const int next = grid.idx(layer, nx, ny);
          if (!passable[next]) continue;
          if (connected) add_edge(out.component_at[layer * grid.N + rem], out.component_at[next]);
          const int tx = cols[nx], ty = rows[ny];
          if (tx != cx || ty != cy)
            out.moves[tile] |= static_cast<std::uint8_t>(1u << direction_of(tx - cx, ty - cy));
        }
      }
      if (via_sites.empty() || !via_sites[rem] || std::popcount(via_layers) < 2) continue;
      for (int layer = 0; layer < grid.L; ++layer) {
        if (!(via_layers & (1u << layer))) continue;
        unsigned other = via_layers & ~(1u << layer);
        out.vias[cg.idx(layer, cx, cy)] |= static_cast<std::uint8_t>(other);
        if (connected)
          for (; other; other &= other - 1)
            add_edge(out.component_at[layer * grid.N + rem],
                     out.component_at[std::countr_zero(other) * grid.N + rem]);
      }
    }
  }
  for (int t = 0; t < cg.size(); ++t)
    if (cg.free_cells[t])
      cg.capacity[t] = static_cast<std::uint8_t>(
          std::clamp<std::uint32_t>(cg.free_cells[t] / cg.cells_per_track, 1, 255));

  std::vector<bool> seen(cg.size());
  std::vector<int> component;
  for (int start = 0; start < cg.size(); ++start) {
    if (seen[start] || cg.free_cells[start]) continue;
    bool exterior = false;
    seen[start] = true;
    component.assign(1, start);
    for (std::size_t i = 0; i < component.size(); ++i) {
      int l, x, y;
      cg.decode(component[i], l, x, y);
      exterior |= x == 0 || y == 0 || x == cg.W - 1 || y == cg.H - 1;
      for (const auto [dx, dy] : {std::pair{1, 0}, {-1, 0}, {0, 1}, {0, -1}}) {
        const int xx = x + dx, yy = y + dy;
        if (xx < 0 || yy < 0 || xx >= cg.W || yy >= cg.H) continue;
        const int next = cg.idx(l, xx, yy);
        if (seen[next] || cg.free_cells[next]) continue;
        seen[next] = true;
        component.push_back(next);
      }
    }
    if (!exterior) out.obstacle_anchors.push_back(start);
  }
  return out;
}

bool portal_route(const PortalGrid& portals, std::span<const int> sources,
                  std::span<const int> targets, std::uint32_t via_cost,
                  const std::array<std::uint16_t, kMaxLayers>& layer_costs, CoarsePath& out) {
  const auto& cg = portals.coarse;
  const int plane = cg.W * cg.H;
  std::vector<std::uint32_t> dist(portals.tile_of.size(), kCoarseInf);
  std::vector<int> previous(dist.size(), -1);
  std::vector<bool> target(dist.size());
  std::priority_queue<PqItem, std::vector<PqItem>, std::greater<PqItem>> heap;
  for (const int cell : sources) {
    const int at = portals.component_at[cell];
    if (at < 0 || dist[at] == 0) continue;
    dist[at] = 0;
    heap.emplace(0, at);
  }
  for (const int cell : targets) {
    const int at = portals.component_at[cell];
    if (at >= 0) target[at] = true;
  }
  while (!heap.empty()) {
    const auto [cost, from] = heap.top();
    heap.pop();
    if (dist[from] != cost) continue;
    if (target[from]) {
      out = {};
      out.cost = cost;
      for (int at = from; at >= 0; at = previous[at]) {
        out.components.push_back(at);
        if (out.cells.empty() || out.cells.back() != portals.tile_of[at])
          out.cells.push_back(portals.tile_of[at]);
      }
      std::ranges::reverse(out.cells);
      std::ranges::reverse(out.components);
      return true;
    }
    const int a = portals.tile_of[from];
    const int layer = a / plane;
    for (const int to : portals.edges[from]) {
      const int b = portals.tile_of[to];
      const bool diagonal = a % cg.W != b % cg.W && (a % plane) / cg.W != (b % plane) / cg.W;
      const unsigned step = layer != b / plane ? via_cost : step_cost(diagonal) * layer_costs[layer];
      const auto use = static_cast<int>(cg.usage[b]) - cg.capacity[b] + 1;
      const std::uint64_t next = std::uint64_t{cost} + step + cg.hist[b] + std::max(0, use) * 50;
      if (next >= dist[to]) continue;
      dist[to] = static_cast<std::uint32_t>(next);
      previous[to] = from;
      heap.emplace(dist[to], to);
    }
  }
  return false;
}

std::vector<int> topology_signature(const PortalGrid& portals, std::span<const int> path) {
  const auto& cg = portals.coarse;
  std::vector<int> signature;
  std::vector<int> crossings;
  for (std::size_t i = 1; i < path.size(); ++i) {
    int l, x, y, nl, nx, ny;
    cg.decode(path[i - 1], l, x, y);
    cg.decode(path[i], nl, nx, ny);
    if (l != nl) {
      signature.push_back(cg.size() + path[i - 1] * cg.L + nl + 1);
      continue;
    }
    if (y == ny) continue;
    crossings.clear();
    for (const int anchor : portals.obstacle_anchors) {
      int al, ax, ay;
      cg.decode(anchor, al, ax, ay);
      // The ray lies half a tile below its anchor. Double coordinates keep
      // diagonal crossings exact, including crossings with tied ray heights.
      if (al == l && ay == std::min(y, ny) && x + nx < 2 * ax)
        crossings.push_back(anchor + 1);
    }
    if (ny < y) std::ranges::reverse(crossings);
    for (const int id : crossings) {
      const int signed_id = ny > y ? id : -id;
      if (!signature.empty() && signature.back() == -signed_id) signature.pop_back();
      else signature.push_back(signed_id);
    }
  }
  return signature;
}

bool coarse_route(const CoarseGrid& cg, std::span<const int> sources,
                  std::span<const int> targets, std::uint8_t allowed_layers,
                  std::uint32_t via_cost, CoarsePath& out, const PortalGrid* portals,
                  const std::array<std::uint16_t, kMaxLayers>* layer_costs) {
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
        if (portals && !direction_allowed(portals->moves[u], dx, dy)) continue;
        const int v = layer_base + ny * cg.W + nx;
        const std::uint64_t nd = static_cast<std::uint64_t>(d) + enter_cost(v) +
            step_cost(dx != 0 && dy != 0) * (layer_costs ? (*layer_costs)[layer] : 1u);
        if (nd < dist[static_cast<std::size_t>(v)]) {
          dist[static_cast<std::size_t>(v)] = static_cast<std::uint32_t>(nd);
          prev[static_cast<std::size_t>(v)] = u;
          pq.emplace(nd, v);
        }
      }
    }

    for (int ol = 0; ol < cg.L; ++ol) {
      if (ol == layer) continue;
      if (((allowed_layers >> ol) & 1u) == 0) continue;
      if (portals && !(portals->vias[u] & (1u << ol))) continue;
      const int v = ol * cg.W * cg.H + y * cg.W + x;
      const std::uint64_t nd = static_cast<std::uint64_t>(d) + via_cost + enter_cost(v);
      if (nd < dist[static_cast<std::size_t>(v)]) {
        dist[static_cast<std::size_t>(v)] = static_cast<std::uint32_t>(nd);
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
  out.components.clear();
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

void portal_mask(const PortalGrid& portals, const Grid& grid, const CoarsePath& path,
                 std::vector<std::uint8_t>& mask, std::vector<std::uint8_t>& via_mask) {
  const auto& cg = portals.coarse;
  mask.assign(grid.cells.size(), 0);
  via_mask.assign(grid.N, 0);
  std::vector<bool> components(portals.tile_of.size());
  for (const int at : path.components) components[at] = true;
  const auto bounds = [&](int tile, int fine_limit) {
    return std::pair{static_cast<int>((tile * cg.cell + grid.cell - 1) / grid.cell),
                     std::min(fine_limit, static_cast<int>(((tile + 1) * cg.cell + grid.cell - 1) / grid.cell))};
  };
  for (std::size_t i = 0; i < path.cells.size(); ++i) {
    int l, x, y;
    cg.decode(path.cells[i], l, x, y);
    const auto [x0, x1] = bounds(x, grid.W);
    const auto [y0, y1] = bounds(y, grid.H);
    const bool via = i && path.cells[i - 1] / (cg.W * cg.H) != l;
    for (int yy = y0; yy < y1; ++yy) {
      const int start = grid.idx(l, x0, yy);
      if (path.components.empty()) std::fill_n(mask.begin() + start, x1 - x0, std::uint8_t{1});
      else for (int i = start; i < start + x1 - x0; ++i) {
        const int component = portals.component_at[i];
        mask[i] = component >= 0 && components[component];
      }
      if (via) std::fill_n(via_mask.begin() + grid.idx(0, x0, yy), x1 - x0, std::uint8_t{1});
    }
  }
}

}  // namespace openpda
