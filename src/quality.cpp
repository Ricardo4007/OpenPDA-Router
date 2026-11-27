#include "openpda/stage5.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <queue>
#include <stdexcept>

#include "openpda/geom.hpp"

namespace openpda {

std::vector<Item> reuse_mapped_copper(std::span<const Item> items, const Item& from_a,
                                      const Item& from_b, const Item& to_a, const Item& to_b,
                                      std::string_view orientation, bool anchor_only) {
  struct Transform {
    std::string_view name;
    int xx, xy, yx, yy;
  };
  constexpr Transform transforms[] = {
    {"R0",1,0,0,1}, {"R90",0,-1,1,0}, {"R180",-1,0,0,-1}, {"R270",0,1,-1,0},
    {"MX",-1,0,0,1}, {"MY",1,0,0,-1}, {"MD",0,1,1,0}, {"MA",0,-1,-1,0}
  };
  const auto transform = std::ranges::find(transforms, orientation, &Transform::name);
  if (transform == std::end(transforms))
    throw std::invalid_argument("reuse: invalid orthogonal transform");
  if (from_a.kind != Kind::Pad || from_b.kind != Kind::Pad || to_a.kind != Kind::Pad ||
      to_b.kind != Kind::Pad || !from_a.net || !to_a.net || from_a.net != from_b.net ||
      to_a.net != to_b.net || from_a.net == to_a.net || from_a.a == from_b.a || items.empty())
    throw std::invalid_argument("reuse: a pattern needs two pad pairs and distinct source and target nets");
  const auto position = [&](Pt p) {
    const nm x = p.x - from_a.a.x, y = p.y - from_a.a.y;
    return Pt{to_a.a.x + transform->xx*x + transform->xy*y,
              to_a.a.y + transform->yx*x + transform->yy*y};
  };
  if (!anchor_only && position(from_b.a) != to_b.a)
    throw std::invalid_argument("reuse: mapped pin positions do not match");
  const auto matches = [&](const Item& a, const Item& b) {
    if (a.layer_mask != b.layer_mask || a.radius != b.radius) return false;
    const double x = transform->xx*a.ca + transform->xy*a.sa;
    const double y = transform->yx*a.ca + transform->yy*a.sa;
    const double dot = std::abs(x*b.ca + y*b.sa);
    const bool circular = a.hx == a.hy && a.radius == a.hx && b.hx == a.hx && b.hy == a.hy &&
                          !a.drill_y && !b.drill_y;
    const bool parallel = dot > 1 - 1e-9 && a.hx == b.hx && a.hy == b.hy &&
                          a.drill == b.drill && a.drill_y == b.drill_y;
    const bool swapped = dot < 1e-9 && a.hx == b.hy && a.hy == b.hx &&
                         (a.drill_y ? a.drill_y == b.drill && a.drill == b.drill_y :
                                      !b.drill_y && a.drill == b.drill);
    const Pt offset{transform->xx*a.drill_offset.x + transform->xy*a.drill_offset.y,
                    transform->yx*a.drill_offset.x + transform->yy*a.drill_offset.y};
    return (parallel || swapped || (circular && a.drill == b.drill)) && offset == b.drill_offset;
  };
  if (!matches(from_a, to_a) || (!anchor_only && !matches(from_b, to_b)))
    throw std::invalid_argument("reuse: pad shape or copper side differs");
  std::vector<Item> copper;
  for (const auto& item : items) {
    if (item.net != from_a.net || item.kind == Kind::Pad)
      throw std::invalid_argument("reuse: pattern contains copper from a different net");
    Item mapped = item;
    mapped.uid = 0;
    mapped.replaces = 0;
    mapped.net = to_a.net;
    mapped.a = position(item.a);
    mapped.b = position(item.b);
    mapped.locked = mapped.legacy = false;
    mapped.clearance = 0;
    copper.push_back(mapped);
  }
  return copper;
}

OutletResult evaluate_outlets(const Board& board, const Rules& rules,
                              const RouteOptions& options, const Item& source, Rect window,
                              std::span<const Pt> outlets) {
  if (source.kind != Kind::Pad || !source.net || source.net > 254 || !source.on_layer(0) ||
      !window.valid() || outlets.empty())
    throw std::invalid_argument("outlets require a top-layer source pad and a search window");
  const double cells = (static_cast<double>(board.width) / rules.grid + 2) *
                       (static_cast<double>(board.height) / rules.grid + 2) * board.layers;
  if (cells > 24'000'000) throw std::invalid_argument("outlet raster cell limit exceeded");
  auto grid = make_grid(board.width, board.height, rules.grid, rules, board.layers, &board.outlines);
  build(grid, board.items, rules);
  const auto rs = options.net_regions.find(source.net);
  const auto mask = build_region_mask(grid, rs == options.net_regions.end() ? options.regions : rs->second);
  FieldSpec spec;
  spec.grid = &grid;
  spec.net = static_cast<std::uint8_t>(source.net);
  spec.allowed_layers = kBitF;
  for (const auto& [net, layers] : options.net_layers)
    if (net == source.net) { spec.allowed_layers &= layers; break; }
  spec.allow_via = spec.allow_rip = false;
  spec.allow = mask.empty() ? nullptr : mask.data();
  spec.window = window;
  const auto dir = options.net_layer_dirs.find(source.net);
  spec.layer_dirs = dir == options.net_layer_dirs.end() ? options.layer_dirs : dir->second;
  // The solver traverses edges in reverse. For a source-seeded field, flip
  // the heading masks to evaluate outward travel.
  for (auto& d : spec.layer_dirs) d = static_cast<std::uint8_t>((d << 4) | (d >> 4));
  spec.layer_costs = options.layer_costs;
  const Rect box = geom::bbox(source);
  std::vector<std::int32_t> seeds;
  for (int y = static_cast<int>(std::max<nm>(0, box.y0 / rules.grid));
       y <= std::min<nm>(grid.H - 1, box.y1 / rules.grid); ++y)
    for (int x = static_cast<int>(std::max<nm>(0, box.x0 / rules.grid));
         x <= std::min<nm>(grid.W - 1, box.x1 / rules.grid); ++x)
      if (geom::point_distance(source, {rules.grid * x, rules.grid * y}) <= 0)
        seeds.push_back(grid.idx(0, x, y));
  std::vector<std::uint32_t> dist(grid.cells.size());
  FieldStats stats;
  compute_field(spec, seeds, dist.data(), false, &stats);
  OutletResult result;
  result.settled = stats.relaxations;
  result.ms = stats.ms;
  for (const Pt p : outlets) {
    if (p.x < window.x0 || p.x > window.x1 || p.y < window.y0 || p.y > window.y1 ||
        p.x < 0 || p.y < 0 || p.x > board.width || p.y > board.height ||
        p.x % rules.grid || p.y % rules.grid)
      throw std::invalid_argument("outlet must be a coarse-aligned cell inside the search window");
    result.costs.push_back(dist[grid.idx(0, static_cast<int>(p.x / rules.grid),
                                       static_cast<int>(p.y / rules.grid))]);
  }
  return result;
}

OutletImpact outlet_impact(const OutletResult& before, const OutletResult& after, bool perimeter) {
  const auto count = [&](std::span<const std::uint32_t> costs) -> std::uint64_t {
    if (costs.empty()) return 0;
    const auto reachable = std::ranges::count_if(costs, [](auto c) { return c != kDistInf; });
    if (!perimeter || !reachable) return reachable;
    bool previous = costs.back() != kDistInf;
    std::uint64_t arcs = 0;
    for (const auto cost : costs) {
      const bool current = cost != kDistInf;
      if (current && !previous) ++arcs;
      previous = current;
    }
    return std::max<std::uint64_t>(1, arcs);
  };
  const auto old_count = count(before.costs), new_count = count(after.costs);
  if (!old_count) return {};
  OutletImpact impact{new_count == 0, old_count > new_count ? old_count - new_count : 0, 0};
  for (std::size_t i = 0; i < std::min(before.costs.size(), after.costs.size()); ++i) {
    const auto a = before.costs[i], b = after.costs[i];
    if (a != kDistInf && b != kDistInf && b > a) impact.extra_cost = std::max(impact.extra_cost, std::uint64_t{b - a});
  }
  return impact;
}

OutletImpact nearby_outlet_impact(const Board& original, const Board& candidate,
                              const Rules& rules, const RouteOptions& options,
                              std::span<const std::uint32_t> touched_nets) {
  const nm radius = std::max<nm>(8 * rules.grid, 1'500'000);
  const auto align = [&](nm value) { return value / rules.grid * rules.grid; };
  std::vector<Rect> changed;
  for (const auto& item : candidate.items)
    if (!item.uid && !item.fixed() && item.on_layer(0) &&
        std::ranges::find(touched_nets, item.net) != touched_nets.end())
      changed.push_back(geom::bbox(item));
  std::vector<int> opens(original.net_names.size(), -1);
  OutletImpact total;
  for (const auto& item : original.items) {
    if (item.kind != Kind::Pad || !item.net || !item.on_layer(0) ||
        std::ranges::find(touched_nets, item.net) != touched_nets.end()) continue;
    const Pt p = item.a;
    const Rect window{align(std::max<nm>(0, p.x - radius)), align(std::max<nm>(0, p.y - radius)),
                      align(std::min(original.width, p.x + radius)), align(std::min(original.height, p.y + radius))};
    if (window.width() <= 0 || window.height() <= 0 ||
        std::ranges::none_of(changed, [&](const Rect& r) { return r.overlaps(window); })) continue;
    if (opens[item.net] < 0) opens[item.net] = open_connections(original, rules, item.net);
    if (!opens[item.net]) continue;
    std::vector<Pt> exits;
    for (nm x = window.x0; x < window.x1; x += rules.grid) exits.push_back({x, window.y0});
    for (nm y = window.y0; y < window.y1; y += rules.grid) exits.push_back({window.x1, y});
    for (nm x = window.x1; x > window.x0; x -= rules.grid) exits.push_back({x, window.y1});
    for (nm y = window.y1; y > window.y0; y -= rules.grid) exits.push_back({window.x0, y});
    const auto before = evaluate_outlets(original, rules, options, item, window, exits);
    const auto after = evaluate_outlets(candidate, rules, options, item, window, exits);
    const auto impact = outlet_impact(before, after, true);
    total.blocked |= impact.blocked;
    total.lost += impact.lost;
    total.extra_cost += impact.extra_cost;
  }
  return total;
}

ReturnCorridor measure_return_corridor(const Board& board, const Rules& rules,
                                      const RouteOptions& options, const Item& from,
                                      const Item& to, std::span<const std::pair<Pt, Pt>> projection,
                                      std::uint8_t layers, nm max_width) {
  if (projection.empty() || !from.net || from.net != to.net || !layers || max_width <= 0)
    throw std::invalid_argument("return corridor needs a path, two pads on the same reference net and a width bound");
  Rect bounds{projection.front().first.x, projection.front().first.y,
              projection.front().first.x, projection.front().first.y};
  for (const auto& [a, b] : projection) {
    bounds.x0 = std::min({bounds.x0, a.x, b.x});
    bounds.y0 = std::min({bounds.y0, a.y, b.y});
    bounds.x1 = std::max({bounds.x1, a.x, b.x});
    bounds.y1 = std::max({bounds.y1, a.y, b.y});
  }
  const nm step = rules.grid;
  bounds.grow(max_width + step);
  const int x0 = static_cast<int>(std::max<nm>(0, bounds.x0 / step));
  const int y0 = static_cast<int>(std::max<nm>(0, bounds.y0 / step));
  const int x1 = static_cast<int>(std::min(board.width, bounds.x1) / step);
  const int y1 = static_cast<int>(std::min(board.height, bounds.y1) / step);
  const int w = x1 - x0 + 1, h = y1 - y0 + 1;
  if (w <= 0 || h <= 0 || 1ll * w * h * board.layers > 8'000'000)
    throw std::invalid_argument("return corridor exceeds the window cell limit");

  ReturnCorridor result;
  result.origin = {step * x0, step * y0};
  result.width = w;
  result.height = h;
  result.pitch = step;
  const int n = w * h, count = n * board.layers;
  result.pixels.assign(count, 0);
  std::vector<std::uint8_t> barrels(n);
  const auto enabled = [&](int l) { return l >= 0 && l < board.layers && (layers & (1u << l)); };
  const auto at = [&](int l, int x, int y) { return l * n + (y - y0) * w + (x - x0); };
  for (bool keepout : {false, true}) {
    for (const auto& z : options.zones) {
      if (z.keepout != keepout || (!keepout && z.net != from.net) || !enabled(z.layer)) continue;
      for (const auto& [y, a, b] : z.spans) {
        if (y < y0 || y > y1) continue;
        for (int x = std::max(a, x0); x <= std::min(b, x1); ++x)
          result.pixels[at(z.layer, x, y)] = keepout ? 0 : 1;
      }
    }
  }

  std::vector<int> sources;
  std::vector<bool> targets(count);
  const auto paint = [&](const Item& item, bool start, bool end) {
    const Rect box = geom::bbox(item);
    for (int y = std::max(y0, static_cast<int>(box.y0 / step)); y <= std::min(y1, static_cast<int>(box.y1 / step)); ++y) {
      for (int x = std::max(x0, static_cast<int>(box.x0 / step)); x <= std::min(x1, static_cast<int>(box.x1 / step)); ++x) {
        if (geom::point_distance(item, {step * x, step * y}) > 0) continue;
        for (int l = 0; l < board.layers; ++l) {
          if (!enabled(l) || !item.on_layer(l)) continue;
          const int i = at(l, x, y);
          result.pixels[i] = 1;
          if (start) sources.push_back(i);
          if (end) targets[i] = true;
          if (item.drill > 0) barrels[i % n] |= item.layer_mask & layers;
        }
      }
    }
  };
  // A plated pad or via is the only cross-layer edge. Ground traces and pads
  // remain usable even where the refill left a thermal gap.
  for (const auto& item : board.items)
    if (item.net == from.net) paint(item, false, false);
  paint(from, true, false);
  paint(to, false, true);

  std::vector<nm> width(n, max_width + step);
  for (const auto& [a, b] : projection) {
    Rect box{std::min(a.x,b.x), std::min(a.y,b.y), std::max(a.x,b.x), std::max(a.y,b.y)};
    box.grow(max_width);
    const int lx = std::max(x0, static_cast<int>(box.x0 / step));
    const int ly = std::max(y0, static_cast<int>(box.y0 / step));
    const int hx = std::min(x1, static_cast<int>(box.x1 / step));
    const int hy = std::min(y1, static_cast<int>(box.y1 / step));
    for (int y = ly; y <= hy; ++y)
      for (int x = lx; x <= hx; ++x) {
        const auto distance = static_cast<nm>(std::ceil(geom::point_segment({step*x, step*y}, a, b)));
        const int i = at(0, x, y);
        width[i] = std::min(width[i], distance);
      }
  }
  std::vector<nm> cost(count, max_width + step);
  std::vector<int> previous(count, -1);
  using Entry = std::pair<nm, int>;
  std::priority_queue<Entry, std::vector<Entry>, std::greater<>> queue;
  for (const auto i : sources) {
    if (width[i % n] > max_width || width[i % n] >= cost[i]) continue;
    cost[i] = width[i % n];
    queue.emplace(cost[i], i);
  }
  int finish = -1;
  while (!queue.empty()) {
    const auto [d, i] = queue.top();
    queue.pop();
    if (d != cost[i]) continue;
    ++result.settled;
    if (targets[i]) { finish = i; break; }
    const int l = i / n, rem = i % n, x = rem % w, y = rem / w;
    const auto relax = [&](int next) {
      const nm proposed = std::max(d, width[next % n]);
      if (result.pixels[next] != 1 || proposed > max_width || proposed >= cost[next]) return;
      cost[next] = proposed;
      previous[next] = i;
      queue.emplace(proposed, next);
    };
    if (x > 0) relax(i - 1);
    if (x + 1 < w) relax(i + 1);
    if (y > 0) relax(i - w);
    if (y + 1 < h) relax(i + w);
    if (barrels[rem] & (1u << l))
      for (int other = 0; other < board.layers; ++other)
        if (l != other && (barrels[rem] & (1u << other))) relax(other*n + rem);
  }

  for (int l = 0; l < board.layers; ++l) {
    if (!enabled(l)) continue;
    for (int i = 0; i < n; ++i)
      if (width[i] <= step / 2) result.pixels[l*n + i] = 2;
  }
  if (finish < 0) return result;

  result.half_width = cost[finish];
  const auto point = [&](int i) {
    return Pt{result.origin.x + i % n % w * step, result.origin.y + (i % n / w) * step};
  };
  int begin = -1, end = -1;
  for (int i = finish; i >= 0; i = previous[i]) {
    const bool peak = width[i % n] + step / 2 >= cost[finish];
    result.pixels[i] = peak ? 4 : 3;
    if (peak) {
      if (begin == -1) begin = i;
      end = i;
    } else if (begin >= 0) {
      result.bottlenecks.emplace_back(point(end), point(begin));
      begin = end = -1;
    }
  }
  if (begin >= 0) result.bottlenecks.emplace_back(point(end), point(begin));
  return result;
}

}  // namespace openpda
