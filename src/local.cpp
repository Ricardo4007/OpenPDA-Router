#include "openpda/stage5.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <queue>
#include <stdexcept>
#include <unordered_map>

#include "openpda/geom.hpp"

namespace openpda {
namespace {

using Clock = std::chrono::steady_clock;
using Cost = std::uint64_t;
constexpr Cost infinity = std::numeric_limits<Cost>::max();

struct Raster {
  Grid grid;
  Pt origin{};
  std::vector<std::uint8_t> allowed;

  [[nodiscard]] Pt point(int cell) const {
    return {origin.x + grid.cell * grid.cell_x(cell % grid.N),
            origin.y + grid.cell * grid.cell_y(cell)};
  }

  [[nodiscard]] bool passable(int cell, std::uint8_t layers, std::uint32_t net) const {
    if (((layers >> grid.cell_layer(cell)) & 1u) == 0 || (!allowed.empty() && !allowed[cell])) return false;
    const auto word = grid.cells[cell];
    const auto owner = cell_word_occ(word);
    return owner == net || (owner == kOccFree && !cell_word_fixed(word));
  }

  [[nodiscard]] bool via(int cell, std::uint32_t net, bool permissive) const {
    const int rem = cell % grid.N;
    bool own = false, fixed = false;
    for (int l = 0; l < grid.L; ++l) {
      const auto word = grid.cells[l * grid.N + rem];
      const auto owner = cell_word_occ(word);
      if (owner == kOccConflict) return false;
      own |= owner == net;
      fixed |= cell_word_fixed(word) != 0;
    }
    return grid.via_ok[rem] || (!fixed && ((own && grid.via_ok_fixed[rem]) || permissive));
  }
};

bool on_seam(Rect box, Pt p) {
  return p.x >= box.x0 && p.x <= box.x1 && p.y >= box.y0 && p.y <= box.y1 &&
         (p.x == box.x0 || p.x == box.x1 || p.y == box.y0 || p.y == box.y1);
}

void seed_cells(const Raster& raster, std::span<const Item> items,
                std::span<const std::uint32_t> group, auto&& emit) {
  const auto& g = raster.grid;
  for (const auto i : group) {
    const Item& it = items[i];
    const Rect b = geom::bbox(it);
    const int x0 = static_cast<int>(std::clamp<nm>((b.x0 - raster.origin.x) / g.cell, 0, g.W - 1));
    const int y0 = static_cast<int>(std::clamp<nm>((b.y0 - raster.origin.y) / g.cell, 0, g.H - 1));
    const int x1 = static_cast<int>(std::clamp<nm>((b.x1 - raster.origin.x) / g.cell, 0, g.W - 1));
    const int y1 = static_cast<int>(std::clamp<nm>((b.y1 - raster.origin.y) / g.cell, 0, g.H - 1));
    for (int l = 0; l < g.L; ++l) {
      if (!it.on_layer(l)) continue;
      for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) {
          const int at = g.idx(l, x, y);
          if (geom::point_distance(it, raster.point(at)) <= 0) emit(at);
        }
    }
  }
}

Item make_copper(std::uint32_t net, Pt a, Pt b, int layer, int count,
                 const Rules& rules, nm clearance, bool via) {
  Item it;
  it.kind = via ? Kind::Via : Kind::Segment;
  it.net = net;
  it.a = a;
  it.b = b;
  it.radius = (via ? rules.via_diameter : rules.track_width) / 2;
  it.drill = via ? rules.via_drill : 0;
  it.clearance = clearance;
  it.layer_mask = static_cast<std::uint8_t>(via ? (1u << count) - 1 : 1u << layer);
  return it;
}

}  // namespace

MixedRoute route_auto_refine(const Board& board, const Rules& rules, const RouteOptions& options,
                              std::uint32_t net, bool fewest_turns) {
  MixedRoute result;
  result.result = "needs_two_pad_clusters";
  std::vector<std::vector<std::uint32_t>> groups;
  open_connections(board, rules, net, &groups);
  std::erase_if(groups, [&](const auto& group) {
    return std::ranges::none_of(group, [&](auto i) { return board.items[i].kind == Kind::Pad; });
  });
  if (groups.size() != 2) return result;
  result.result = "no_local_candidate";
  if (rules.grid < 10'000 || (rules.grid & 1)) return result;
  const auto end = Clock::now() + std::chrono::duration<double>(options.time_budget_s);
  std::vector<std::pair<int, std::uint32_t>> terminals;
  for (const auto& group : groups) {
    for (const auto i : group) {
      const auto& pad = board.items[i];
      if (pad.kind != Kind::Pad) continue;
      const auto crowd = std::ranges::count_if(board.items, [&](const Item& foreign) {
        return foreign.kind == Kind::Pad && foreign.net != net &&
               std::abs(foreign.a.x - pad.a.x) <= NM_PER_MM &&
               std::abs(foreign.a.y - pad.a.y) <= NM_PER_MM;
      });
      terminals.emplace_back(-static_cast<int>(crowd), i);
    }
  }
  std::ranges::sort(terminals);
  const auto align = [&](nm x) { return x / rules.grid * rules.grid; };
  for (const nm radius : {2'500'000, 4'000'000}) {
    for (const auto& [_, id] : std::span(terminals).first(std::min<std::size_t>(4, terminals.size()))) {
      auto attempt = options;
      attempt.time_budget_s = std::chrono::duration<double>(end - Clock::now()).count();
      if (attempt.time_budget_s <= 0) {
        result.capped = true;
        result.result = "budget";
        return result;
      }
      const Pt p = board.items[id].a;
      const Rect window{align(std::max<nm>(0, p.x - radius)), align(std::max<nm>(0, p.y - radius)),
                        align(std::min(board.width, p.x + radius)), align(std::min(board.height, p.y + radius))};
      if (window.width() <= 0 || window.height() <= 0) continue;
      const auto total = (board.width / rules.grid + 2) * (board.height / rules.grid + 2) +
          (window.width() / (rules.grid / 2) + 2) * (window.height() / (rules.grid / 2) + 2);
      if (total > 24'000'000 / board.layers) continue;
      result = route_mixed_window(board, rules, attempt, net, window, fewest_turns);
      if (result.result == "found" || result.capped) return result;
    }
  }
  return result;
}

MixedRoute route_mixed_window(const Board& board, const Rules& rules,
                              const RouteOptions& options, std::uint32_t net, Rect window, bool fewest_turns) {
  if (rules.grid < 10'000 || (rules.grid & 1) || (window.x0 < 0 || window.y0 < 0) ||
      window.x1 > board.width || window.y1 > board.height || window.width() <= 0 ||
      window.height() <= 0 || window.x0 % rules.grid || window.y0 % rules.grid ||
      window.x1 % rules.grid || window.y1 % rules.grid)
    throw std::invalid_argument("mixed window needs an interior rectangle aligned to the coarse grid");
  if (!net || net >= board.net_names.size() || net > 254 || options.allow_rip)
    throw std::invalid_argument("mixed window requires one net and additive routing");
  if (std::ranges::any_of(options.neckdown, [&](const auto& r) { return !r.net || r.net == net; }))
    throw std::invalid_argument("mixed window requires a single trace width");

  const auto deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(
      std::chrono::duration<double>(options.time_budget_s));
  MixedRoute result;
  result.window = window;
  std::vector<std::vector<std::uint32_t>> groups;
  open_connections(board, rules, net, &groups);
  std::erase_if(groups, [&](const auto& group) {
    return std::ranges::none_of(group, [&](auto i) { return board.items[i].kind == Kind::Pad; });
  });
  if (groups.size() != 2) {
    result.result = "needs_two_pad_clusters";
    return result;
  }

  auto outline = board.outlines;
  if (outline.empty())
    outline.push_back({{0,0}, {board.width,0}, {board.width,board.height}, {0,board.height}});
  auto fine_outline = outline;
  for (auto& loop : fine_outline)
    for (auto& p : loop) { p.x -= window.x0; p.y -= window.y0; }
  const auto grid_size = [&](nm w, nm h, nm pitch) {
    return (std::llround(static_cast<double>(w) / pitch) + 1) *
           (std::llround(static_cast<double>(h) / pitch) + 1) * board.layers;
  };
  constexpr std::uint64_t max_cells = 24'000'000;
  if (grid_size(board.width, board.height, rules.grid) +
          grid_size(window.width(), window.height(), rules.grid / 2) > max_cells)
    throw std::invalid_argument("mixed window exceeds the raster cell limit");

  Raster coarse{make_grid(board.width, board.height, rules.grid, rules, board.layers, &board.outlines)};
  Raster fine{make_grid(window.width(), window.height(), rules.grid / 2, rules, board.layers, &fine_outline),
              {window.x0, window.y0}};
  build(coarse.grid, board.items, rules);
  std::vector<Item> local = board.items;
  for (auto& it : local) {
    it.a.x -= fine.origin.x;
    it.b.x -= fine.origin.x;
    it.a.y -= fine.origin.y;
    it.b.y -= fine.origin.y;
  }
  Rules fine_rules = rules;
  fine_rules.grid /= 2;
  build(fine.grid, local, fine_rules);

  const auto region = options.net_regions.find(net);
  const auto& regions = region == options.net_regions.end() ? options.regions : region->second;
  if (!regions.empty()) {
    coarse.allowed = build_region_mask(coarse.grid, regions);
    fine.allowed.resize(fine.grid.cells.size());
    for (int i = 0; i < static_cast<int>(fine.allowed.size()); ++i)
      fine.allowed[i] = std::ranges::any_of(regions, [&](const auto& r) { return region_contains(r, fine.point(i)); });
  }
  std::uint8_t layers = 0xff;
  for (const auto& [n, mask] : options.net_layers) if (n == net) { layers = mask; break; }
  const auto dir = options.net_layer_dirs.find(net);
  const auto& dirs = dir == options.net_layer_dirs.end() ? options.layer_dirs : dir->second;
  result.coarse_cells = coarse.grid.cells.size();
  result.fine_cells = fine.grid.cells.size();
  const int offset = static_cast<int>(result.coarse_cells);
  const int count = offset + static_cast<int>(result.fine_cells);
  const auto active = [&](bool refined, int cell) {
    const Raster& r = refined ? fine : coarse;
    if (!r.passable(cell, layers, net)) return false;
    const Pt p = r.point(cell);
    return refined || p.x <= window.x0 || p.x >= window.x1 || p.y <= window.y0 || p.y >= window.y1;
  };
  std::vector<Cost> distance(count, infinity);
  std::vector<int> prev(count, -1);
  std::vector<bool> target(count);
  using QueueEntry = std::pair<Cost, int>;
  std::priority_queue<QueueEntry, std::vector<QueueEntry>, std::greater<>> queue;
  for (bool refined : {false, true}) {
    const Raster& r = refined ? fine : coarse;
    const int base = refined ? offset : 0;
    seed_cells(r, board.items, groups[0], [&](int i) {
      if (active(refined, i) && distance[base + i] == infinity) {
        distance[base + i] = 0;
        queue.emplace(0, base + i);
      }
    });
    seed_cells(r, board.items, groups[1], [&](int i) { target[base + i] = active(refined, i); });
  }

  const auto edges_of = [&](int id, bool reverse, auto&& emit) {
    const bool refined = id >= offset;
    const Raster& r = refined ? fine : coarse;
    const auto& g = r.grid;
    const int base = refined ? offset : 0;
    const int at = id - base, rem = at % g.N, x = rem % g.W, y = rem / g.W;
    const int l = g.cell_layer(at);
    for (int dy = -1; dy <= 1; ++dy) {
      for (int dx = -1; dx <= 1; ++dx) {
        if ((!dx && !dy) || !direction_allowed(dirs[l], reverse ? -dx : dx, reverse ? -dy : dy) ||
            x + dx < 0 || x + dx >= g.W || y + dy < 0 || y + dy >= g.H) continue;
        // A diagonal across a patch corner must stay on its raster side.
        if (!refined && dx && dy && on_seam(window, r.point(at)) &&
            on_seam(window, r.point(g.idx(l, x + dx, y + dy)))) {
          const Pt middle{r.point(at).x + dx * g.cell / 2, r.point(at).y + dy * g.cell / 2};
          if (middle.x > window.x0 && middle.x < window.x1 &&
              middle.y > window.y0 && middle.y < window.y1) continue;
        }
        const int next = g.idx(l, x + dx, y + dy);
        if (active(refined, next))
          emit(base + next, (dx && dy ? kCostDiagonal : kCostStraight) *
                                (refined ? 1u : 2u) * options.layer_costs[l],
               direction_of(reverse ? -dx : dx, reverse ? -dy : dy));
      }
    }
    if (options.allow_via && r.via(at, net, options.permissive_via)) {
      for (int other = 0; other < g.L; ++other)
        if (l != other && active(refined, other * g.N + rem))
          emit(base + other * g.N + rem, options.via_cost, 8);
    }
    const Pt p = r.point(at);
    if (on_seam(window, p) && p.x % rules.grid == 0 && p.y % rules.grid == 0) {
      const Raster& peer = refined ? coarse : fine;
      const int ix = static_cast<int>((p.x - peer.origin.x) / peer.grid.cell);
      const int iy = static_cast<int>((p.y - peer.origin.y) / peer.grid.cell);
      const int next = peer.grid.idx(l, ix, iy);
      if (active(!refined, next)) emit((refined ? 0 : offset) + next, 0, 9);
    }
  };
  int end = -1;
  while (!queue.empty()) {
    const auto [d, id] = queue.top();
    queue.pop();
    if (d != distance[id]) continue;
    if (((result.coarse_settled + result.fine_settled) & 1023) == 0 && Clock::now() >= deadline) {
      result.capped = true;
      break;
    }
    ++(id >= offset ? result.fine_settled : result.coarse_settled);
    if (target[id]) { end = id; break; }
    edges_of(id, false, [&](int next, Cost weight, int) {
      if (d + weight >= distance[next]) return;
      distance[next] = d + weight;
      prev[next] = id;
      queue.emplace(distance[next], next);
    });
  }
  if (end < 0) {
    result.result = result.capped ? "capped" : "unreachable";
    return result;
  }

  std::vector<int> ordered;
  for (int at = end; at >= 0; at = prev[at]) ordered.push_back(at);
  std::ranges::reverse(ordered);
  if (fewest_turns) {
    // Search backwards through shortest edges only. A state retains the next
    // planar heading and whether its straight run is one fine step long.
    using State = std::int64_t;
    using Penalty = std::array<int, 3>;  // bends, short runs, number of hops
    struct Label { Penalty penalty; State next = -1; };
    const auto state = [](int cell, int dir, bool short_run) {
      return static_cast<State>(cell) * 20 + dir * 2 + short_run;
    };
    std::unordered_map<State, Label> labels;
    using Entry = std::pair<Penalty, State>;
    std::priority_queue<Entry, std::vector<Entry>, std::greater<>> paths;
    const State goal = state(end, 9, false);
    labels.emplace(goal, Label{{0,0,0}});
    paths.emplace(Penalty{0,0,0}, goal);
    Penalty best{std::numeric_limits<int>::max(), 0, 0};
    State source = -1;
    constexpr std::size_t limit = 1'000'000;
    while (!paths.empty() && labels.size() < limit && Clock::now() < deadline) {
      const auto [penalty, current] = paths.top();
      paths.pop();
      if (penalty != labels.at(current).penalty) continue;
      if (penalty >= best) break;
      const int at = static_cast<int>(current / 20);
      const int then = static_cast<int>((current % 20) / 2);
      const bool short_run = (current & 1) != 0;
      if (distance[at] == 0 && prev[at] == -1) {
        auto final = penalty;
        final[1] += short_run;
        if (final < best) { best = final; source = current; }
        continue;
      }
      edges_of(at, true, [&](int next, Cost weight, int dir) {
        if (distance[next] == infinity || distance[next] > distance[at] ||
            distance[at] - distance[next] != weight) return;
        auto score = penalty;
        ++score[2];
        const bool bend = dir < 8 && then < 8 && dir != then;
        score[0] += bend;
        score[1] += short_run && dir != then && dir != 9;
        const int new_dir = dir == 9 ? then : dir;
        const bool new_short = dir == 9 ? short_run : dir < 8 && dir != then && at >= offset && next >= offset;
        const State key = state(next, new_dir, new_short);
        auto [it, added] = labels.try_emplace(key, Label{score, current});
        if (!added && score >= it->second.penalty) return;
        if (!added) it->second = {score, current};
        paths.emplace(score, key);
      });
    }
    if (source >= 0) {
      std::vector<int> alternative;
      for (State at = source; at >= 0; at = labels.at(at).next)
        alternative.push_back(static_cast<int>(at / 20));
      ordered = std::move(alternative);
      result.turn_search_complete = paths.empty() || (labels.size() < limit && Clock::now() < deadline);
    }
  }

  const auto decode = [&](int id) {
    const auto& raster = id < offset ? coarse : fine;
    const int at = id < offset ? id : id - offset;
    return std::pair{raster.point(at), raster.grid.cell_layer(at)};
  };
  nm clearance = 0;
  for (const auto& [n, c] : options.net_clearance) if (n == net) clearance = c;
  const auto heading = [](Pt a, Pt b) {
    return Pt{(b.x > a.x) - (b.x < a.x), (b.y > a.y) - (b.y < a.y)};
  };
  const auto emit_copper = [&] {
    result.copper.clear();
    result.seams.clear();
    result.tracks_cost = result.vias_cost = 0;
    for (std::size_t i = 1; i < ordered.size(); ++i) {
      const auto [a, l] = decode(ordered[i - 1]);
      const auto [b, m] = decode(ordered[i]);
      if ((ordered[i] < offset) != (ordered[i - 1] < offset)) {
        result.seams.emplace_back(a, l);
        continue;
      }
      const bool via = l != m;
      (via ? result.vias_cost : result.tracks_cost) += distance[ordered[i]] - distance[ordered[i - 1]];
      if (!via && !result.copper.empty()) {
        Item& tail = result.copper.back();
        if (tail.kind == Kind::Segment && tail.on_layer(l) && tail.b == a &&
            heading(tail.a, tail.b) == heading(a, b)) {
          tail.b = b;
          continue;
        }
      }
      result.copper.push_back(make_copper(net, a, b, l, board.layers, rules, clearance, via));
    }
  };
  emit_copper();
  Board candidate = board;
  candidate.items.insert(candidate.items.end(), result.copper.begin(), result.copper.end());
  bool improved = false;
  const std::array nets{net};
  result.result = "found";
  if (!valid_candidate_geometry(candidate, fine_rules, options) && fewest_turns) {
    ordered.clear();
    for (int at = end; at >= 0; at = prev[at]) ordered.push_back(at);
    std::ranges::reverse(ordered);
    emit_copper();
    candidate.items = board.items;
    candidate.items.insert(candidate.items.end(), result.copper.begin(), result.copper.end());
    result.turn_search_complete = false;
  }
  if (!valid_candidate_geometry(candidate, fine_rules, options)) result.result = "geometry";
  else if (!preserves_connections(board, candidate, rules, options, nets, &improved) || !improved)
    result.result = "connectivity";
  for (std::size_t i = 0; i < result.copper.size(); ++i) {
    const auto& trace = result.copper[i];
    if (trace.kind != Kind::Segment) continue;
    result.short_segments += std::hypot(static_cast<double>(trace.b.x - trace.a.x),
                                        static_cast<double>(trace.b.y - trace.a.y)) <= std::sqrt(2.0) * fine.grid.cell;
    if (!i || result.copper[i - 1].kind != Kind::Segment) continue;
    const auto& previous = result.copper[i - 1];
    result.turns += trace.layer_mask == previous.layer_mask && trace.a == previous.b &&
                    heading(previous.a, previous.b) != heading(trace.a, trace.b);
  }
  return result;
}

}  // namespace openpda
