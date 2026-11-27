#include "openpda/stage5.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <queue>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

#include "openpda/geom.hpp"

namespace openpda {
namespace {

struct PathLength {
  double mm = std::numeric_limits<double>::infinity();
  std::set<std::uint32_t> uids;
  std::vector<std::pair<Pt, Pt>> projection;
};

double length(Pt a, Pt b) {
  return std::hypot(static_cast<double>(b.x - a.x), static_cast<double>(b.y - a.y));
}

const Item& pad(const Board& board, const std::string& name) {
  const Item* found = nullptr;
  for (std::size_t i = 0; i < board.pad_ids.size(); ++i) {
    if (board.pad_ids[i].endpoint != name && board.pad_ids[i].uuid != name) continue;
    if (found) throw std::invalid_argument("repair group: ambiguous pad " + name);
    found = &board.items[i];
  }
  if (!found) throw std::invalid_argument("repair group: unknown pad " + name);
  return *found;
}

struct AxisPoint {
  double x, y, along;
};

std::pair<AxisPoint, AxisPoint> closest_axes(const Item& a, const Item& b) {
  const auto interpolate = [](const Item& it, double t) {
    return AxisPoint{it.a.x + t * (it.b.x - it.a.x), it.a.y + t * (it.b.y - it.a.y),
                     t * length(it.a, it.b)};
  };
  const double ax = static_cast<double>(a.b.x - a.a.x), ay = static_cast<double>(a.b.y - a.a.y);
  const double bx = static_cast<double>(b.b.x - b.a.x), by = static_cast<double>(b.b.y - b.a.y);
  const double dx = static_cast<double>(b.a.x - a.a.x), dy = static_cast<double>(b.a.y - a.a.y);
  const double det = ax * by - ay * bx;
  if (det != 0) {
    const double ta = (dx * by - dy * bx) / det;
    const double tb = (dx * ay - dy * ax) / det;
    if (ta >= 0 && ta <= 1 && tb >= 0 && tb <= 1)
      return {interpolate(a, ta), interpolate(b, tb)};
  }
  const auto project = [&](const Item& it, const AxisPoint& p, double vx, double vy) {
    const double squared = vx * vx + vy * vy;
    const double t = squared ? ((p.x - it.a.x) * vx + (p.y - it.a.y) * vy) / squared : 0;
    return interpolate(it, std::clamp(t, 0.0, 1.0));
  };
  const auto a0 = interpolate(a, 0), a1 = interpolate(a, 1);
  const auto b0 = interpolate(b, 0), b1 = interpolate(b, 1);
  const auto candidates = std::array{
      std::pair{a0, project(b, a0, bx, by)}, std::pair{a1, project(b, a1, bx, by)},
      std::pair{project(a, b0, ax, ay), b0}, std::pair{project(a, b1, ax, ay), b1}};
  return std::ranges::min(candidates, {}, [](const auto& pair) {
    return std::hypot(pair.first.x - pair.second.x, pair.first.y - pair.second.y);
  });
}

PathLength measure(const Board& board, const Item& source, const Item& target, double via_nm) {
  if (!source.net || source.net != target.net)
    throw std::invalid_argument("repair group: each copper leg must have two pads of the same net");
  std::vector<const Item*> copper;
  for (const Item& item : board.items)
    if (item.net == source.net) copper.push_back(&item);

  struct Edge {
    int to;
    double nm;
    std::uint32_t uid, other_uid;
  };
  std::vector<std::vector<Edge>> graph;
  std::vector<std::pair<Pt, int>> locations;
  std::vector<std::array<std::map<nm, int>, kMaxLayers>> axes(copper.size());
  const auto node = [&](std::size_t i, int layer, double s) {
    auto [entry, inserted] = axes[i][layer].try_emplace(std::llround(s * 10.0),
                                                       static_cast<int>(graph.size()));
    if (inserted) {
      graph.emplace_back();
      const Item& item = *copper[i];
      const double span = length(item.a, item.b);
      const double t = span ? s / span : 0;
      locations.emplace_back(Pt{std::llround(item.a.x + t * (item.b.x - item.a.x)),
                                 std::llround(item.a.y + t * (item.b.y - item.a.y))}, layer);
    }
    return entry->second;
  };
  const auto link = [&](int a, int b, double cost, std::uint32_t uid, std::uint32_t other = 0) {
    if (a == b) return;
    graph[a].push_back({b, cost, uid, other});
    graph[b].push_back({a, cost, uid, other});
  };

  std::vector<int> starts, ends;
  constexpr nm touch_nm = 100;
  for (std::size_t i = 0; i < copper.size(); ++i) {
    const Item& it = *copper[i];
    for (int l = 0; l < board.layers; ++l) {
      if (!it.on_layer(l)) continue;
      const int anchor = node(i, l, 0);
      if (&it == &source) starts.push_back(anchor);
      if (&it == &target) ends.push_back(anchor);
      if (it.kind != Kind::Segment && it.drill > 0) {
        const double pitch = via_nm / (board.layers - 1);
        for (int next = l + 1; next < board.layers; ++next)
          if (it.on_layer(next)) link(anchor, node(i, next, 0), (next - l) * pitch, it.uid);
      }
    }
    Rect box = geom::bbox(it);
    box.grow(touch_nm);
    for (std::size_t j = 0; j < i; ++j) {
      const Item& other = *copper[j];
      if (!geom::shares_layer(it, other) || !box.overlaps(geom::bbox(other)) ||
          geom::clearance(it, other) > touch_nm) continue;
      const auto [a, b] = closest_axes(it, other);
      for (int l = 0; l < board.layers; ++l)
        if (it.on_layer(l) && other.on_layer(l))
          link(node(i, l, a.along), node(j, l, b.along), std::hypot(a.x - b.x, a.y - b.y),
               it.uid, other.uid);
    }
  }
  for (std::size_t i = 0; i < axes.size(); ++i) {
    for (const auto& splits : axes[i]) {
      if (splits.empty()) continue;
      for (auto a = splits.begin(), b = std::next(a); b != splits.end(); ++a, ++b)
        link(a->second, b->second, (b->first - a->first) / 10.0, copper[i]->uid);
    }
  }

  using QueueEntry = std::pair<double, int>;
  std::priority_queue<QueueEntry, std::vector<QueueEntry>, std::greater<>> queue;
  std::vector<double> dist(graph.size(), std::numeric_limits<double>::infinity());
  struct Step { int previous = -1; std::uint32_t uid = 0, other_uid = 0; };
  std::vector<Step> previous(graph.size());
  for (const int i : starts) {
    dist[i] = 0;
    queue.emplace(0, i);
  }
  while (!queue.empty()) {
    const auto [d, i] = queue.top();
    queue.pop();
    if (d != dist[i]) continue;
    if (std::ranges::find(ends, i) != ends.end()) {
      PathLength result;
      result.mm = d / NM_PER_MM;
      for (int at = i; previous[at].previous != -1; at = previous[at].previous) {
        if (previous[at].uid) result.uids.insert(previous[at].uid);
        if (previous[at].other_uid) result.uids.insert(previous[at].other_uid);
        const auto& [a, la] = locations[previous[at].previous];
        const auto& [b, lb] = locations[at];
        if (la == lb && a != b) result.projection.emplace_back(a, b);
      }
      std::ranges::reverse(result.projection);
      return result;
    }
    for (const auto& e : graph[i]) {
      if (d + e.nm >= dist[e.to]) continue;
      dist[e.to] = d + e.nm;
      previous[e.to] = {i, e.uid, e.other_uid};
      queue.emplace(dist[e.to], e.to);
    }
  }
  return {};
}

struct Plan {
  struct Path {
    std::string name;
    double extra_mm = 0;
    std::vector<std::pair<std::string, std::string>> legs;
  };
  struct Spread {
    std::string name;
    double max_mm = 0;
    std::vector<std::string> paths;
  };
  double thickness_mm = 0;
  double max_bridge_mm = 3;
  std::vector<Path> paths;
  std::vector<Spread> spreads;
  std::map<std::string, std::size_t> ground_via_purposes;
  struct Underpass {
    std::string uuid;
    double from_mm = 0, to_mm = 0;
  };
  struct Corridor {
    std::string name;
    RouteRegion area;
  };
  std::vector<std::string> protected_paths, lifts, reroutes, connects;
  std::vector<Underpass> underpasses;
  std::vector<Corridor> corridors;
  struct Return {
    std::string name, path, start, end, layers;
    double bound_mm = 0;
  };
  std::vector<Return> returns;
  struct Outlet {
    std::string name, source;
    RouteRegion area;
    std::vector<Pt> exits;
  };
  std::vector<Outlet> outlets;
  struct Reuse {
    std::string transform, from_a, to_a, from_b, to_b;
    std::vector<std::string> objects;
    nm prefix = 0;
  };
  std::vector<Reuse> reuse;
  struct Escape {
    std::string pad;
    Pt direction;
    nm first, last, step;
  };
  std::vector<Escape> escapes;
  std::string reference_net, reference_layer;
  bool scan = false;
  bool detour = false;
  bool auto_reroute = false;
};

Plan read_plan(const std::string& file) {
  std::ifstream input(file);
  if (!input) throw std::invalid_argument("repair group: cannot read " + file);
  Plan plan;
  std::string line;
  int number = 0;
  while (std::getline(input, line)) {
    ++number;
    std::istringstream row(line.substr(0, line.find('#')));
    std::string type;
    if (!(row >> type)) continue;
    const auto bad = [&] {
      throw std::invalid_argument("repair group: invalid " + type + " on line " +
                                  std::to_string(number));
    };
    if (type == "path") {
      Plan::Path path;
      if (!(row >> path.name >> path.extra_mm) || !std::isfinite(path.extra_mm) || path.extra_mm < 0)
        bad();
      std::string a, b;
      while (row >> std::quoted(a)) {
        if (!(row >> std::quoted(b))) bad();
        path.legs.emplace_back(a, b);
      }
      if (path.legs.empty() || std::ranges::any_of(plan.paths, [&](const auto& p) {
            return p.name == path.name;
          })) bad();
      plan.paths.push_back(std::move(path));
      continue;
    }
    if (type == "reuse" || type == "reuse-fit") {
      Plan::Reuse pattern;
      if (!(row >> pattern.transform)) bad();
      if (type == "reuse-fit") {
        double mm = 0;
        if (!(row >> mm) || !std::isfinite(mm) || mm < 0.001 || mm > 100) bad();
        pattern.prefix = std::llround(mm * NM_PER_MM);
      }
      if (!(row >> std::quoted(pattern.from_a) >> std::quoted(pattern.to_a)
               >> std::quoted(pattern.from_b) >> std::quoted(pattern.to_b))) bad();
      std::string object;
      while (row >> object) pattern.objects.push_back(object);
      if (pattern.objects.empty()) bad();
      plan.reuse.push_back(std::move(pattern));
      continue;
    }
    if (type == "outlet") {
      Plan::Outlet guard;
      std::string rect, token;
      if (!(row >> guard.name >> std::quoted(guard.source) >> rect)) bad();
      guard.area = parse_region(rect);
      if (guard.area.shape != RegionShape::Rect) bad();
      while (row >> token) {
        const auto point = parse_region("CIRCLE:" + token + ",1");
        guard.exits.push_back({point.cx, point.cy});
      }
      if (guard.exits.empty() || std::ranges::any_of(plan.outlets, [&](const auto& g) {
            return g.name == guard.name;
          })) bad();
      plan.outlets.push_back(std::move(guard));
      continue;
    }
    if (type == "spread") {
      Plan::Spread spread;
      if (!(row >> spread.name >> spread.max_mm) || !std::isfinite(spread.max_mm) || spread.max_mm < 0)
        bad();
      std::string path;
      while (row >> path) spread.paths.push_back(path);
      if (spread.paths.size() < 2) bad();
      plan.spreads.push_back(std::move(spread));
      continue;
    }
    if (type == "via-length") {
      if (!(row >> plan.thickness_mm) || !std::isfinite(plan.thickness_mm) || plan.thickness_mm <= 0)
        bad();
    } else if (type == "max-bridge") {
      if (!(row >> plan.max_bridge_mm) || !std::isfinite(plan.max_bridge_mm) || plan.max_bridge_mm <= 0)
        bad();
    } else if (type == "escape-via") {
      Plan::Escape escape;
      std::string heading;
      double first = 0, last = 0, step = 0;
      if (!(row >> std::quoted(escape.pad) >> heading >> first >> last >> step) ||
          !std::isfinite(first) || !std::isfinite(last) || !std::isfinite(step) ||
          first < .05 || last > 5 || first > last || step < .025) bad();
      if (heading == "E") escape.direction = {1, 0};
      else if (heading == "W") escape.direction = {-1, 0};
      else if (heading == "N") escape.direction = {0, -1};
      else if (heading == "S") escape.direction = {0, 1};
      else bad();
      escape.first = std::llround(first * NM_PER_MM);
      escape.last = std::llround(last * NM_PER_MM);
      escape.step = std::llround(step * NM_PER_MM);
      if (std::ranges::any_of(plan.escapes, [&](const auto& other) { return other.pad == escape.pad; }))
        bad();
      plan.escapes.push_back(std::move(escape));
    } else if (type == "underpass") {
      Plan::Underpass pass;
      if (!(row >> pass.uuid >> pass.from_mm >> pass.to_mm) ||
          !std::isfinite(pass.from_mm) || !std::isfinite(pass.to_mm) ||
          pass.from_mm <= 0 || pass.to_mm <= pass.from_mm) bad();
      plan.underpasses.push_back(std::move(pass));
    } else if (type == "corridor") {
      std::string name, spec;
      if (!(row >> name >> spec)) bad();
      auto area = parse_region(spec);
      if (area.shape != RegionShape::Rect) bad();
      plan.corridors.push_back({std::move(name), std::move(area)});
    } else if (type == "lift" || type == "reroute" || type == "preserve" || type == "connect") {
      std::string id;
      if (!(row >> id)) bad();
      auto& list = type == "lift" ? plan.lifts : type == "reroute" ? plan.reroutes :
                   type == "connect" ? plan.connects : plan.protected_paths;
      list.push_back(id);
    } else if (type == "return-corridor") {
      Plan::Return probe;
      if (!(row >> probe.name >> probe.path >> std::quoted(probe.start) >>
            std::quoted(probe.end) >> probe.bound_mm) ||
          !std::isfinite(probe.bound_mm) || probe.bound_mm <= 0 || probe.bound_mm > 100 ||
          std::ranges::any_of(probe.name, [](unsigned char c) { return !std::isalnum(c) && c != '-'; }) ||
          std::ranges::any_of(plan.returns, [&](const auto& r) { return r.name == probe.name; })) bad();
      if (!(row >> probe.layers)) row.clear();
      plan.returns.push_back(std::move(probe));
    } else if (type == "ground-via-purpose") {
      constexpr std::array purposes{"decoupling-return", "interface-discharge", "plane-stitching"};
      std::string purpose, uuid;
      if (!(row >> purpose >> uuid)) bad();
      const auto index = std::ranges::find(purposes, purpose) - purposes.begin();
      if (index == purposes.size() || !plan.ground_via_purposes.emplace(uuid, index).second) bad();
    } else if (type == "reference-plane") {
      if (!(row >> std::quoted(plan.reference_net) >> plan.reference_layer)) bad();
    } else if (type == "scan" || type == "detour" || type == "auto-reroute") {
      (type == "scan" ? plan.scan : type == "detour" ? plan.detour : plan.auto_reroute) = true;
    } else {
      bad();
    }
    std::string extra;
    if (row >> extra) bad();
  }
  if (!plan.paths.empty() && plan.thickness_mm <= 0)
    throw std::invalid_argument("repair group: path measurement requires via-length MM");
  if (!plan.returns.empty() && plan.reference_net.empty())
    throw std::invalid_argument("return-corridor requires reference-plane");
  if (!plan.reference_net.empty() && (plan.paths.empty() || !plan.lifts.empty() ||
      plan.auto_reroute || !plan.reroutes.empty() || !plan.connects.empty() ||
      !plan.underpasses.empty() || !plan.reuse.empty() || !plan.escapes.empty()))
    throw std::invalid_argument("reference-plane requires path measurements on a single refilled board");
  return plan;
}

struct Bridge {
  std::vector<std::size_t> tracks;
  std::array<std::size_t, 2> vias{};
  double length_mm = 0;
};

Bridge find_bridge(const Board& board, std::size_t start, double max_length) {
  const Item& entry = board.items[start];
  if (entry.kind != Kind::Via) return {};
  const int bottom = board.layers - 1;
  const auto at = [&](const Item& it, Pt point) {
    return it.a == point || (it.kind == Kind::Segment && it.b == point);
  };
  Bridge bridge;
  bridge.vias[0] = start;
  Pt current = entry.a;
  std::size_t previous = board.items.size();
  for (;;) {
    std::vector<std::size_t> bottom_tracks, vias;
    bool top = false;
    for (std::size_t i = 0; i < board.items.size(); ++i) {
      const Item& it = board.items[i];
      if (it.net != entry.net || i == previous) continue;
      if (it.kind == Kind::Segment) {
        if (it.on_layer(0) && geom::point_distance(it, current) <= 0) top = true;
        if (!it.on_layer(bottom)) continue;
        if (at(it, current)) bottom_tracks.push_back(i);
        else if (geom::point_segment(current, it.a, it.b) <= 1) return {};
      } else if (it.kind == Kind::Via && it.a == current) {
        vias.push_back(i);
      } else if (it.kind == Kind::Pad && it.on_layer(bottom) && geom::point_distance(it, current) <= 0) {
        return {};
      }
    }
    if (previous != board.items.size() && !vias.empty()) {
      if (vias.size() != 1 || vias.front() == start || !bottom_tracks.empty() || !top) return {};
      bridge.vias[1] = vias.front();
      return bridge;
    }
    if (bottom_tracks.size() != 1 || (previous == board.items.size() && !top) ||
        std::ranges::find(bridge.tracks, bottom_tracks.front()) != bridge.tracks.end()) return {};
    previous = bottom_tracks.front();
    const Item& track = board.items[previous];
    bridge.tracks.push_back(previous);
    bridge.length_mm += length(track.a, track.b) / NM_PER_MM;
    if (bridge.length_mm > max_length) return {};
    current = track.a == current ? track.b : track.a;
  }
}

std::map<std::string, PathLength> lengths(const Plan& plan, const Board& board) {
  std::map<std::string, PathLength> all;
  for (const auto& path : plan.paths) {
    PathLength total;
    total.mm = path.extra_mm;
    for (const auto& [from, to] : path.legs) {
      auto leg = measure(board, pad(board, from), pad(board, to), plan.thickness_mm * NM_PER_MM);
      total.mm += leg.mm;
      total.uids.merge(leg.uids);
      total.projection.insert(total.projection.end(), leg.projection.begin(), leg.projection.end());
    }
    all.emplace(path.name, std::move(total));
  }
  return all;
}

void reference_projection(std::ostream& json, const Plan& plan, const Board& board,
                          const Rules& rules, const RouteOptions& options,
                          const std::map<std::string, PathLength>& paths) {
  const auto name = std::ranges::find(board.net_names, plan.reference_net);
  if (name == board.net_names.end() || name == board.net_names.begin())
    throw std::invalid_argument("reference-plane: unknown net " + plan.reference_net);
  int layer = 0;
  while (layer < board.layers && copper_layer(layer, board.layers) != plan.reference_layer) ++layer;
  if (layer == board.layers) throw std::invalid_argument("reference-plane: unknown layer " + plan.reference_layer);
  using Row = std::map<int, std::vector<std::pair<int, int>>>;
  Row fill, holes;
  const auto id = static_cast<std::uint32_t>(name - board.net_names.begin());
  for (const auto& island : options.zones) {
    if (island.layer != layer || (!island.keepout && island.net != id)) continue;
    auto& rows = island.keepout ? holes : fill;
    for (const auto& [y, x0, x1] : island.spans) rows[y].emplace_back(x0, x1);
  }
  json << ",\n  \"reference_plane\": {\"net\": " << json_string(plan.reference_net)
       << ", \"layer\": " << json_string(plan.reference_layer) << ", \"sample_pitch_nm\": " << rules.grid / 2
       << ", \"status\": " << json_string(fill.empty() ? "no_fill" : "measured") << ", \"paths\": {";
  const auto covers = [](const Row& rows, int x, int y) {
    const auto it = rows.find(y);
    return it != rows.end() && std::ranges::any_of(it->second, [&](const auto& span) {
      return x >= span.first && x <= span.second;
    });
  };
  bool first_path = true;
  if (!fill.empty()) {
    for (const auto& [path, info] : paths) {
      if (!std::isfinite(info.mm)) continue;
      double total = 0, uncovered = 0;
      std::ostringstream gaps;
      bool first_gap = true;
      for (const auto& [a, b] : info.projection) {
        const double span = length(a, b);
        const int n = std::max(1, static_cast<int>(std::ceil(span * 2 / rules.grid)));
        const auto point = [&](double step) {
          return Pt{std::llround(a.x + step * (b.x - a.x) / n), std::llround(a.y + step * (b.y - a.y) / n)};
        };
        total += span;
        int open = -1;
        for (int s = 0; s <= n; ++s) {
          const Pt p = point(s + 0.5);
          const int x = static_cast<int>(std::llround(static_cast<double>(p.x) / rules.grid));
          const int y = static_cast<int>(std::llround(static_cast<double>(p.y) / rules.grid));
          const bool missing = s < n && (!covers(fill, x, y) || covers(holes, x, y));
          if (missing && open == -1) open = s;
          if (missing || open == -1) continue;
          const Pt from = point(open), to = point(s);
          const double gap = (s - open) * span / n;
          uncovered += gap;
          gaps << (first_gap ? "" : ",") << "{\"from_nm\":[" << from.x + board.origin_x << ','
               << from.y + board.origin_y << "],\"to_nm\":[" << to.x + board.origin_x << ','
               << to.y + board.origin_y << "],\"length_mm\":" << gap / NM_PER_MM << '}';
          first_gap = false;
          open = -1;
        }
      }
      json << (first_path ? "" : ",") << '\n' << json_string(path) << ":{\"measured_mm\":" << total / NM_PER_MM
           << ",\"uncovered_mm\":" << uncovered / NM_PER_MM << ",\"gaps\":[" << gaps.str() << "]}";
      first_path = false;
    }
  }
  json << "}}";
}

void return_corridors(std::ostream& json, const Plan& plan, const Board& board,
                      const Rules& rules, const RouteOptions& options,
                      const std::map<std::string, PathLength>& paths,
                      const std::string& report) {
  json << ",\n  \"return_corridors\": {";
  bool first = true;
  for (const auto& probe : plan.returns) {
    const auto path = paths.find(probe.path);
    if (path == paths.end() || path->second.projection.empty())
      throw std::invalid_argument("return-corridor: unknown or disconnected path " + probe.path);
    const Item& from = pad(board, probe.start);
    const Item& to = pad(board, probe.end);
    if (board.net_names[from.net] != plan.reference_net || board.net_names[to.net] != plan.reference_net)
      throw std::invalid_argument("return-corridor: endpoints must use the reference net");
    std::uint8_t layers = 0;
    std::istringstream names(probe.layers.empty() ? plan.reference_layer : probe.layers);
    std::string one;
    while (std::getline(names, one, ',')) {
      int l = 0;
      while (l < board.layers && copper_layer(l, board.layers) != one) ++l;
      if (l == board.layers) throw std::invalid_argument("return-corridor: unknown layer " + one);
      layers |= static_cast<std::uint8_t>(1u << l);
    }
    const auto metric = measure_return_corridor(board, rules, options, from, to, path->second.projection,
                                               layers, std::llround(probe.bound_mm * NM_PER_MM));
    const std::string prefix = report + "-return-" + probe.name;
    write_return_overlay(board, metric, prefix, layers);
    json << (first ? "" : ",") << "\n    " << json_string(probe.name) << ": {\"path\": " << json_string(probe.path)
         << ", \"half_width_mm\": ";
    if (metric.half_width < 0) json << "null";
    else json << static_cast<double>(metric.half_width) / NM_PER_MM;
    json << ", \"max_width_mm\": " << probe.bound_mm << ", \"settled\": " << metric.settled
         << ", \"grid_nm\": " << metric.pitch << ", \"origin_nm\": ["
         << metric.origin.x + board.origin_x << ',' << metric.origin.y + board.origin_y << ']'
         << ", \"bottlenecks\": [";
    for (std::size_t i = 0; i < metric.bottlenecks.size(); ++i) {
      const auto& [a,b] = metric.bottlenecks[i];
      json << (i ? "," : "") << "[[" << a.x + board.origin_x << ',' << a.y + board.origin_y << "],["
           << b.x + board.origin_x << ',' << b.y + board.origin_y << "]]";
    }
    json << "], \"overlays\": [";
    bool first_layer = true;
    for (int l = 0; l < board.layers; ++l) {
      if (!(layers & (1u << l))) continue;
      json << (first_layer ? "" : ",") << json_string(std::filesystem::path(prefix).filename().string() +
                                                  "-" + copper_layer(l, board.layers) + ".png");
      first_layer = false;
    }
    json << "]}";
    first = false;
  }
  json << "\n  }";
}

struct Metrics {
  int vias = 0;
  double bottom_mm = 0;
  double longest_bottom_mm = 0;
  double longest_bottom_path_mm = 0;
};

// Measure centreline paths on one layer. A tee or crossing splits the graph;
// the longest shortest path does not sum all the side branches of a component.
double bottom_path_diameter(const std::vector<std::pair<Pt, Pt>>& tracks) {
  using Node = std::pair<nm, nm>;
  std::vector<std::vector<Pt>> splits;
  for (const auto& [a, b] : tracks) splits.push_back({a, b});
  const auto add = [&](std::size_t i, std::size_t j, Pt p) {
    splits[i].push_back(p);
    splits[j].push_back(p);
  };
  const auto on_axis = [](Pt a, Pt b, Pt p) {
    return p.x >= std::min(a.x, b.x) && p.x <= std::max(a.x, b.x) &&
           p.y >= std::min(a.y, b.y) && p.y <= std::max(a.y, b.y) &&
           static_cast<long double>(b.x - a.x) * (p.y - a.y) ==
               static_cast<long double>(b.y - a.y) * (p.x - a.x);
  };
  for (std::size_t i = 0; i < tracks.size(); ++i) {
    const auto [a, b] = tracks[i];
    for (std::size_t j = 0; j < i; ++j) {
      const auto [c, d] = tracks[j];
      const Rect box_a{std::min(a.x,b.x), std::min(a.y,b.y), std::max(a.x,b.x), std::max(a.y,b.y)};
      const Rect box_b{std::min(c.x,d.x), std::min(c.y,d.y), std::max(c.x,d.x), std::max(c.y,d.y)};
      if (!box_a.overlaps(box_b)) continue;
      for (const auto p : {a, b})
        if (on_axis(c, d, p)) add(i, j, p);
      for (const auto p : {c, d})
        if (on_axis(a, b, p)) add(i, j, p);
      const auto [p, q] = closest_axes(Item{.a = a, .b = b}, Item{.a = c, .b = d});
      if (std::hypot(p.x - q.x, p.y - q.y) < 0.1)
        add(i, j, {std::llround(p.x), std::llround(p.y)});
    }
  }
  std::map<Node, int> ids;
  using Edge = std::pair<double, int>;
  std::vector<std::vector<Edge>> graph;
  const auto vertex = [&](Pt p) {
    const auto [it, added] = ids.try_emplace(Node{p.x, p.y}, static_cast<int>(graph.size()));
    if (added) graph.emplace_back();
    return it->second;
  };
  for (auto& split : splits) {
    std::ranges::sort(split, {}, [](Pt p) { return Node{p.x, p.y}; });
    split.erase(std::unique(split.begin(), split.end()), split.end());
    for (std::size_t j = 1; j < split.size(); ++j) {
      const int a = vertex(split[j - 1]), b = vertex(split[j]);
      const double weight = length(split[j - 1], split[j]);
      graph[a].emplace_back(weight, b);
      graph[b].emplace_back(weight, a);
    }
  }
  double best = 0;
  std::vector<double> distance(graph.size());
  for (int source = 0; source < static_cast<int>(graph.size()); ++source) {
    std::ranges::fill(distance, std::numeric_limits<double>::infinity());
    distance[source] = 0;
    std::priority_queue<Edge, std::vector<Edge>, std::greater<>> queue;
    queue.emplace(0, source);
    while (!queue.empty()) {
      const auto [cost, node] = queue.top();
      queue.pop();
      if (cost != distance[node]) continue;
      best = std::max(best, cost);
      for (const auto [weight, next] : graph[node]) {
        if (cost + weight >= distance[next]) continue;
        distance[next] = cost + weight;
        queue.emplace(distance[next], next);
      }
    }
  }
  return best / NM_PER_MM;
}

std::array<Metrics, 3> metrics(const Board& board) {
  std::array<Metrics, 3> result{};
  using Track = std::pair<Pt, Pt>;
  std::map<std::uint32_t, std::vector<Track>> tracks_by_net;
  const auto group = [&](std::uint32_t net) {
    const auto& name = board.net_names[net];
    if (name == "GND") return 2;
    if (name.starts_with('+') || name == "VDDA" || name == "VDD" || name == "/VDDA" ||
        name == "/VDD" || name.starts_with("/VDD_") || name.starts_with("/VIN_") ||
        name.starts_with("/VBUS")) return 1;
    return 0;
  };
  for (const Item& it : board.items) {
    auto& counter = result[group(it.net)];
    if (it.kind == Kind::Via) ++counter.vias;
    if (it.kind == Kind::Segment && it.on_layer(board.layers - 1)) {
      counter.bottom_mm += length(it.a, it.b) / NM_PER_MM;
      tracks_by_net[it.net].emplace_back(it.a, it.b);
    }
  }
  for (const auto& [net, tracks] : tracks_by_net) {
    auto& path = result[group(net)].longest_bottom_path_mm;
    path = std::max(path, bottom_path_diameter(tracks));
    std::vector<bool> seen(tracks.size());
    for (std::size_t start = 0; start < tracks.size(); ++start) {
      if (seen[start]) continue;
      std::vector<std::size_t> pending{start};
      seen[start] = true;
      double sum = 0;
      while (!pending.empty()) {
        const auto i = pending.back();
        pending.pop_back();
        const auto [a, b] = tracks[i];
        sum += length(a, b) / NM_PER_MM;
        for (std::size_t j = 0; j < tracks.size(); ++j) {
          const auto [c, d] = tracks[j];
          if (seen[j] || (a != c && a != d && b != c && b != d)) continue;
          seen[j] = true;
          pending.push_back(j);
        }
      }
      auto& longest = result[group(net)].longest_bottom_mm;
      longest = std::max(sum, longest);
    }
  }
  return result;
}

}  // namespace

bool valid_candidate_geometry(const Board& board, const Rules& rules, const RouteOptions& options) {
  std::vector<std::pair<std::uint32_t, std::uint32_t>> violations;
  geom::violations(board.items, rules.clearance, violations);
  for (const auto& [i, j] : violations)
    if (!board.items[i].uid || !board.items[j].uid) {
      if ((board.items[i].kind != Kind::Pad && !board.items[i].uid) ||
          (board.items[j].kind != Kind::Pad && !board.items[j].uid)) return false;
    }
  for (const auto& it : board.items) {
    if (it.kind == Kind::Pad || it.uid) continue;
    if (it.kind == Kind::Via && !options.allow_via) return false;
    if (!geom::outline_clear(it, board.outlines, board.width, board.height, rules.edge_clearance))
      return false;
    for (const auto& [net, mask] : options.net_layers)
      if (it.net == net && it.kind == Kind::Segment && (it.layer_mask & mask) != it.layer_mask)
        return false;
    const auto dirs = options.net_layer_dirs.find(it.net);
    const auto& masks = dirs == options.net_layer_dirs.end() ? options.layer_dirs : dirs->second;
    for (int l = 0; l < board.layers; ++l) {
      if (!it.on_layer(l) || it.kind != Kind::Segment || masks[l] == kAllDirections) continue;
      if (!direction_allowed(masks[l], static_cast<int>((it.b.x > it.a.x) - (it.b.x < it.a.x)),
                                      static_cast<int>((it.b.y > it.a.y) - (it.b.y < it.a.y)))) return false;
    }
    const auto region = options.net_regions.find(it.net);
    const auto& regions = region == options.net_regions.end() ? options.regions : region->second;
    if (!regions.empty()) {
      const int samples = std::max(1, static_cast<int>(std::ceil(length(it.a, it.b) / rules.grid)));
      for (int s = 0; s <= samples; ++s) {
        const Pt p{it.a.x + (it.b.x - it.a.x) * s / samples, it.a.y + (it.b.y - it.a.y) * s / samples};
        if (std::ranges::none_of(regions, [&](const RouteRegion& r) { return region_contains(r, p); }))
          return false;
      }
    }
    for (const auto& other : board.items) {
      if (&it == &other) continue;
      if (!geom::copper_hole_clear(it, other, rules.copper_to_hole)) return false;
      if (!geom::drills_clear(it, other, rules.hole_to_hole)) return false;
    }
  }
  return true;
}

bool repair_group(kicad::ParsedBoard& parsed, const Rules& rules, const RouteOptions& options,
                  const std::string& config, const std::string& report, bool require_improvement) {
  const Plan plan = read_plan(config);
  const Board& original = parsed.board;
  const auto before = lengths(plan, original);
  std::set<std::uint32_t> protected_uids;
  std::set<std::uint32_t> drop;
  std::set<std::uint32_t> lift_nets;
  std::vector<std::uint32_t> affected;
  std::vector<Item> replacements, underpasses, copies;
  std::vector<std::string> errors;
  for (const auto& name : plan.protected_paths) {
    const auto entry = before.find(name);
    if (entry == before.end() || !std::isfinite(entry->second.mm))
      throw std::invalid_argument("repair group: cannot preserve path " + name);
    protected_uids.insert(entry->second.uids.begin(), entry->second.uids.end());
  }
  const auto item_index = [&](const std::string& uuid) {
    std::size_t found = original.items.size();
    for (const auto& span : parsed.spans) {
      if (span.uuid != uuid) continue;
      if (found != original.items.size())
        throw std::invalid_argument("repair group: ambiguous copper UUID " + uuid);
      found = original.pad_ids.size() + span.uid - 1;
    }
    if (found == original.items.size()) throw std::invalid_argument("repair group: unknown UUID " + uuid);
    return found;
  };
  std::map<std::uint32_t, std::size_t> via_purposes;
  for (const auto& [uuid, purpose] : plan.ground_via_purposes) {
    const auto& item = original.items[item_index(uuid)];
    if (item.kind != Kind::Via || original.net_names[item.net] != "GND")
      throw std::invalid_argument("ground-via-purpose requires a GND via UUID: " + uuid);
    via_purposes.emplace(item.uid, purpose);
  }
  const auto purpose_counts = [&](const Board& board) {
    std::array<int, 4> counts{};
    for (const auto& item : board.items) {
      if (item.kind != Kind::Via || board.net_names[item.net] != "GND") continue;
      const auto role = via_purposes.find(item.uid);
      ++counts[role == via_purposes.end() ? 3 : role->second];
    }
    return counts;
  };
  const auto authorized_net = [&](std::uint32_t n) {
    return n && (options.only_nets.empty() ||
        std::ranges::find(options.only_nets, original.net_names[n]) != options.only_nets.end() ||
        std::ranges::find(options.rip_nets, n) != options.rip_nets.end());
  };
  const auto stage = [&](std::size_t i) {
    const Item& it = original.items[i];
    if (it.fixed() || protected_uids.contains(it.uid) || !authorized_net(it.net) ||
        (!options.edit_uids.empty() && std::ranges::find(options.edit_uids, it.uid) == options.edit_uids.end())) {
      errors.push_back("protected object " + parsed.spans[it.uid - 1].uuid);
      return false;
    }
    if (!drop.insert(it.uid).second) return false;
    affected.push_back(it.net);
    return true;
  };
  for (const auto& uuid : plan.lifts) {
    const auto bridge = find_bridge(original, item_index(uuid), plan.max_bridge_mm);
    if (bridge.tracks.empty()) {
      errors.push_back("not a liftable unbranched bottom bridge at " + uuid);
      continue;
    }
    for (const auto i : bridge.vias) stage(i);
    for (const auto i : bridge.tracks) {
      if (!stage(i)) continue;
      Item track = original.items[i];
      lift_nets.insert(track.net);
      track.replaces = track.uid;
      track.uid = 0;
      track.legacy = false;
      track.layer_mask = kBitF;
      replacements.push_back(track);
    }
  }
  std::set<std::uint32_t> reroute_nets;
  if (plan.auto_reroute) {
    if (options.only_nets.empty() || options.edit_uids.empty())
      throw std::invalid_argument("auto-reroute requires explicit --nets and --edit-copper");
    for (const auto uid : options.edit_uids) {
      if (!uid || uid > parsed.spans.size()) throw std::invalid_argument("auto-reroute: invalid copper UID");
      const auto i = original.pad_ids.size() + uid - 1;
      if (stage(i)) reroute_nets.insert(original.items[i].net);
    }
    for (std::uint32_t n = 1; n < original.net_names.size(); ++n) {
      if (std::ranges::find(options.only_nets, original.net_names[n]) == options.only_nets.end() ||
          open_connections(original, rules, n) == 0) continue;
      reroute_nets.insert(n);
      affected.push_back(n);
    }
  }
  for (const auto& uuid : plan.reroutes) {
    const auto i = item_index(uuid);
    if (stage(i)) reroute_nets.insert(original.items[i].net);
  }

  for (const auto& name : plan.connects) {
    const auto it = std::ranges::find(original.net_names, name);
    if (it == original.net_names.end()) throw std::invalid_argument("repair group: unknown net " + name);
    const auto n = static_cast<std::uint32_t>(it - original.net_names.begin());
    if (!authorized_net(n)) {
      errors.push_back("net outside the repair scope " + name);
      continue;
    }
    reroute_nets.insert(n);
    affected.push_back(n);
  }
  for (const auto& pass : plan.underpasses) {
    const auto i = item_index(pass.uuid);
    const Item& from = original.items[i];
    const double span_mm = length(from.a, from.b) / NM_PER_MM;
    if (from.kind != Kind::Segment || from.layer_mask != kBitF || pass.to_mm >= span_mm) {
      errors.push_back("underpass needs an interior span of a top-layer segment " + pass.uuid);
      continue;
    }
    if (!stage(i)) {
      if (drop.contains(from.uid)) errors.push_back("overlapping repair edits " + pass.uuid);
      continue;
    }
    const auto at = [&](double mm) {
      const double t = mm / span_mm;
      return Pt{std::llround(from.a.x + (from.b.x - from.a.x) * t),
                std::llround(from.a.y + (from.b.y - from.a.y) * t)};
    };
    const Pt a = at(pass.from_mm), b = at(pass.to_mm);
    Item part = from;
    part.uid = 0;
    part.replaces = from.uid;
    part.legacy = false;
    const auto add = [&](Pt start, Pt end, int layer) {
      part.kind = Kind::Segment;
      part.a = start;
      part.b = end;
      part.layer_mask = static_cast<std::uint8_t>(1u << layer);
      underpasses.push_back(part);
    };
    add(from.a, a, 0);
    add(a, b, original.layers - 1);
    add(b, from.b, 0);
    for (const Pt p : {a,b}) {
      Item via;
      via.kind = Kind::Via;
      via.net = from.net;
      via.a = via.b = p;
      via.radius = rules.via_diameter / 2;
      via.drill = rules.via_drill;
      via.clearance = from.clearance;
      via.layer_mask = static_cast<std::uint8_t>((1u << original.layers) - 1);
      via.replaces = from.uid;
      underpasses.push_back(via);
    }
  }

  std::size_t fitted_pieces = 0;
  for (const auto& reuse : plan.reuse) {
    try {
      std::vector<Item> objects;
      std::set<std::string> seen;
      for (const auto& uid : reuse.objects) {
        if (!seen.insert(uid).second) throw std::invalid_argument("reuse: duplicate pattern UUID " + uid);
        objects.push_back(original.items[item_index(uid)]);
      }
      const auto& from = pad(original, reuse.from_a);
      const auto& to = pad(original, reuse.to_a);
      if (!authorized_net(to.net)) throw std::invalid_argument("reuse: target net outside repair scope");
      auto mapped = reuse_mapped_copper(objects, from, pad(original, reuse.from_b),
                                      to, pad(original, reuse.to_b), reuse.transform, reuse.prefix > 0);
      for (auto& it : mapped)
        for (const auto& [net, clearance] : options.net_clearance)
          if (net == it.net) it.clearance = clearance;
      affected.push_back(to.net);
      if (reuse.prefix > 0) {
        Board trial = original;
        std::erase_if(trial.items, [&](const Item& it) { return drop.contains(it.uid); });
        trial.items.insert(trial.items.end(), copies.begin(), copies.end());
        std::vector<Item> prefix;
        nm remaining = reuse.prefix;
        while (remaining > 0) {
          bool added = false;
          for (auto it = mapped.begin(); it != mapped.end(); ++it) {
            Item item = *it;
            const auto anchored = [&](Pt p) {
              return (geom::shares_layer(item, to) && geom::point_distance(to, p) <= 0) ||
                  std::ranges::any_of(prefix, [&](const Item& other) {
                    return geom::shares_layer(item, other) && geom::point_distance(other, p) <= 0;
                  });
            };
            if (!anchored(item.a) && anchored(item.b)) std::swap(item.a, item.b);
            if (!anchored(item.a)) continue;
            nm used = rules.via_diameter;
            if (item.kind == Kind::Segment) {
              const nm dx = item.b.x - item.a.x, dy = item.b.y - item.a.y;
              const nm length_nm = std::llround(length(item.a, item.b));
              if (length_nm == 0) continue;
              used = std::min(length_nm, remaining);
              if (used < length_nm) {
                item.b = {item.a.x + std::llround(static_cast<double>(dx) * used / length_nm),
                          item.a.y + std::llround(static_cast<double>(dy) * used / length_nm)};
                if (item.a == item.b) continue;
              }
            }
            if (used > remaining) continue;
            trial.items.push_back(item);
            if (!valid_candidate_geometry(trial, rules, options)) {
              trial.items.pop_back();
              continue;
            }
            remaining -= used;
            prefix.push_back(item);
            mapped.erase(it);
            added = true;
            break;
          }
          if (!added) break;
        }
        if (std::ranges::none_of(prefix, [](const Item& item) { return item.kind == Kind::Segment; }))
          throw std::invalid_argument("reuse-fit: no legal template trace at the anchor");
        fitted_pieces += prefix.size();
        copies.insert(copies.end(), prefix.begin(), prefix.end());
        reroute_nets.insert(to.net);
        continue;
      }
      copies.insert(copies.end(), mapped.begin(), mapped.end());
    } catch (const std::invalid_argument& e) {
      errors.emplace_back(e.what());
    }
  }

  std::vector<std::vector<std::array<Item, 2>>> escapes;
  for (const auto& spec : plan.escapes) {
    const auto& p = pad(original, spec.pad);
    if (!authorized_net(p.net) || !options.allow_via || !p.on_layer(0) || !p.smd)
      throw std::invalid_argument("escape-via requires an authorised top-side SMD pad and vias");
    affected.push_back(p.net);
    reroute_nets.insert(p.net);
    auto& choices = escapes.emplace_back();
    for (nm distance = spec.first; distance <= spec.last; distance += spec.step) {
      const Pt at{p.a.x + spec.direction.x * distance, p.a.y + spec.direction.y * distance};
      Item trace;
      trace.net = p.net;
      trace.layer_mask = 1;
      trace.a = p.a;
      trace.b = at;
      trace.radius = rules.track_width / 2;
      trace.clearance = p.clearance;
      Item via;
      via.kind = Kind::Via;
      via.net = p.net;
      via.layer_mask = static_cast<std::uint8_t>((1u << original.layers) - 1u);
      via.a = via.b = at;
      via.radius = rules.via_diameter / 2;
      via.drill = rules.via_drill;
      via.clearance = p.clearance;
      choices.push_back({trace, via});
    }
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(options.time_budget_s);
  const auto trial = [&](bool detour, const Plan::Corridor* corridor,
                        std::span<const Item> anchors) {
    Board candidate = original;
    std::erase_if(candidate.items, [&](const Item& it) { return drop.contains(it.uid); });
    if (!detour) candidate.items.insert(candidate.items.end(), replacements.begin(), replacements.end());
    candidate.items.insert(candidate.items.end(), underpasses.begin(), underpasses.end());
    candidate.items.insert(candidate.items.end(), copies.begin(), copies.end());
    candidate.items.insert(candidate.items.end(), anchors.begin(), anchors.end());
    auto rebuild = reroute_nets;
    if (detour) rebuild.insert(lift_nets.begin(), lift_nets.end());
    if (!rebuild.empty() && (anchors.empty() || valid_candidate_geometry(candidate, rules, options))) {
      RouteOptions repair = options;
      repair.only_nets.clear();
      repair.rip_nets.clear();
      repair.allow_rip = repair.stitch = repair.prune = false;
      repair.fanout = plan.auto_reroute && options.fanout;
      repair.window_repair = false;
      repair.plan_rounds = repair.pack_candidates = repair.lns_rounds = 0;
      repair.cycles = 1;
      if (!anchors.empty())
        repair.time_budget_s = std::max(.001, std::chrono::duration<double>(
            deadline - std::chrono::steady_clock::now()).count());
      if (corridor) {
        auto bounds = corridor->area;
        bounds.x0 -= original.origin_x;
        bounds.x1 -= original.origin_x;
        bounds.y0 -= original.origin_y;
        bounds.y1 -= original.origin_y;
        // Keep original per-net regions. A trial only substitutes the global region.
        if (!options.regions.empty())
          throw std::invalid_argument("corridor directives take the place of the global routing region");
        repair.regions = {bounds};
      }
      for (const auto net : rebuild)
        if (original.net_names[net] != "GND") repair.only_nets.push_back(original.net_names[net]);
      if (!repair.only_nets.empty()) {
        repair.phase = "signals";
        route(candidate, rules, repair);
      }
      if (std::ranges::any_of(rebuild, [&](auto n) { return original.net_names[n] == "GND"; })) {
        repair.phase = "gnd";
        repair.only_nets = {"GND"};
        route(candidate, rules, repair);
      }
    }
    return candidate;
  };
  const auto outlet_results = [&](const Board& board) {
    std::vector<OutletResult> scores;
    for (const auto& guard : plan.outlets) {
      auto exits = guard.exits;
      for (auto& p : exits) { p.x -= original.origin_x; p.y -= original.origin_y; }
      const Rect win{guard.area.x0 - original.origin_x, guard.area.y0 - original.origin_y,
                     guard.area.x1 - original.origin_x, guard.area.y1 - original.origin_y};
      scores.push_back(evaluate_outlets(board, rules, options, pad(board, guard.source), win, exits));
    }
    return scores;
  };
  const auto outlet_before = outlet_results(original);
  OutletImpact chosen_outlets;
  const auto spreads_pass = [&](const Board& board) {
    const auto measured = lengths(plan, board);
    for (const auto& reuse : plan.reuse)
      if (!std::isfinite(measure(board, pad(board, reuse.to_a), pad(board, reuse.to_b),
                                 plan.thickness_mm * NM_PER_MM).mm)) return false;
    if (std::ranges::any_of(measured, [](const auto& entry) { return !std::isfinite(entry.second.mm); }))
      return false;
    return std::ranges::all_of(plan.spreads, [&](const auto& limits) {
      double low = std::numeric_limits<double>::infinity(), high = 0;
      for (const auto& name : limits.paths) {
        const auto it = measured.find(name);
        if (it == measured.end()) throw std::invalid_argument("repair group: unknown path " + name);
        low = std::min(low, it->second.mm);
        high = std::max(high, it->second.mm);
      }
      return high - low <= limits.max_mm + 1e-9;
    });
  };

  Board candidate = original;
  auto outlet_after = outlet_before;
  bool improved_connections = false;
  bool used_detour = false;
  std::vector<Item> chosen_escapes;
  struct TrialResult {
    std::string name;
    bool detour, geometry, connectivity, improved, paths, outlets;
    int opens;
    OutletImpact impact;
  };
  std::vector<TrialResult> trials;
  if (errors.empty() && (!drop.empty() || !reroute_nets.empty() || !copies.empty())) {
    std::sort(affected.begin(), affected.end());
    affected.erase(std::unique(affected.begin(), affected.end()), affected.end());
    int best_opens = std::numeric_limits<int>::max();
    bool first_attempt = true;
    const auto attempt = [&](bool detour, const Plan::Corridor* corridor, std::span<const Item> anchors) {
      Board board = trial(detour, corridor, anchors);
      const bool geometry = valid_candidate_geometry(board, rules, options);
      bool improved = false;
      const bool connected = preserves_connections(original, board, rules, options, affected, &improved);
      int opens = 0;
      for (const auto net : affected) opens += open_connections(board, rules, net);
      auto scores = outlet_results(board);
      OutletImpact impact;
      if (options.protect_last_outlet && geometry && connected)
        impact = nearby_outlet_impact(original, board, rules, options, affected);
      for (std::size_t i = 0; i < scores.size(); ++i) {
        const auto local = outlet_impact(outlet_before[i], scores[i]);
        impact.blocked |= local.blocked;
        impact.lost += local.lost;
        impact.extra_cost += local.extra_cost;
      }
      const bool outlets_ok = !impact.blocked;
      const bool paths_ok = spreads_pass(board);
      trials.push_back({corridor ? corridor->name : "default", detour, geometry, connected,
                        improved, paths_ok, outlets_ok, opens, impact});
      const bool better = geometry && connected && paths_ok && outlets_ok &&
          std::tie(opens, impact) < std::tie(best_opens, chosen_outlets);
      if (better) best_opens = opens;
      if (better || first_attempt) {
        candidate = std::move(board);
        outlet_after = std::move(scores);
        chosen_outlets = impact;
        improved_connections = improved;
        used_detour = detour;
        chosen_escapes.assign(anchors.begin(), anchors.end());
      }
      first_attempt = false;
    };
    const auto run_mode = [&](bool detour) {
      const auto in_corridors = [&](std::span<const Item> anchors) {
        if (plan.corridors.empty()) attempt(detour, nullptr, anchors);
        else for (const auto& corridor : plan.corridors) {
          attempt(detour, &corridor, anchors);
          if (!anchors.empty() && best_opens == 0) break;
        }
      };
      if (escapes.empty()) {
        in_corridors({});
        return;
      }
      std::vector<std::size_t> choice(escapes.size());
      std::vector<Item> anchors;
      do {
        anchors.clear();
        for (std::size_t i = 0; i < choice.size(); ++i)
          anchors.insert(anchors.end(), escapes[i][choice[i]].begin(), escapes[i][choice[i]].end());
        in_corridors(anchors);
        if (best_opens == 0 || std::chrono::steady_clock::now() >= deadline) break;
        std::size_t i = 0;
        while (++choice[i] >= escapes[i].size()) {
          choice[i] = 0;
          if (++i == choice.size()) return;
        }
      } while (true);
    };
    run_mode(false);
    if (best_opens == std::numeric_limits<int>::max() && plan.detour && !lift_nets.empty()) run_mode(true);
    if (best_opens == std::numeric_limits<int>::max()) {
      // Report the first staged proposal and its failed gates for diagnosis.
      if (!trials.front().geometry) errors.push_back("candidate fails geometry checks");
      if (!trials.front().connectivity) errors.push_back("candidate loses pad or pour reachability");
      if (!trials.front().outlets) errors.push_back("candidate closes the last same-layer outlet");
      if (!trials.front().paths && !plan.reuse.empty())
        errors.push_back("reused copper did not connect the mapped pins or meet path limits");
    }
  }

  const auto after = lengths(plan, candidate);
  const auto before_metrics = metrics(original);
  const auto after_metrics = metrics(candidate);
  std::ostringstream json;
  json << std::setprecision(12) << "{\n  \"schema\": \"openpda-repair-group/1\",\n  \"via_length_mm\": "
       << plan.thickness_mm << ",\n  \"used_detour\": " << (used_detour ? "true" : "false")
       << ",\n  \"fitted_template_pieces\": " << fitted_pieces
       << ",\n  \"improved_connectivity\": " << (improved_connections ? "true" : "false")
       << ",\n  \"paths\": {";
  bool first = true;
  const auto nullable = [](std::ostream& f, double number) {
    if (std::isfinite(number)) f << number;
    else f << "null";
  };
  for (const auto& [name, a] : after) {
    if (!std::isfinite(a.mm)) errors.push_back("disconnected path " + name);
    json << (first ? "" : ",") << "\n    " << json_string(name) << ": {\"before_mm\": ";
    nullable(json, before.at(name).mm);
    json << ", \"after_mm\": ";
    nullable(json, a.mm);
    json << ", \"before_copper\": [";
    bool first_uid = true;
    for (const auto uid : before.at(name).uids) {
      json << (first_uid ? "" : ",") << json_string(parsed.spans[uid - 1].uuid);
      first_uid = false;
    }
    json << "]}";
    first = false;
  }
  json << "\n  },\n  \"spread\": {";
  first = true;
  for (const auto& spread : plan.spreads) {
    const auto span = [&](const auto& measured) {
      double lo = std::numeric_limits<double>::infinity(), hi = 0;
      for (const auto& name : spread.paths) {
        const auto p = measured.find(name);
        if (p == measured.end()) throw std::invalid_argument("repair group: unknown path " + name);
        if (!std::isfinite(p->second.mm)) return p->second.mm;
        lo = std::min(lo, p->second.mm);
        hi = std::max(hi, p->second.mm);
      }
      return hi - lo;
    };
    const auto value = span(after);
    if (value > spread.max_mm + 1e-9) errors.push_back("spread exceeds limit: " + spread.name);
    json << (first ? "" : ",") << "\n    " << json_string(spread.name) << ": {\"before_mm\": ";
    nullable(json, span(before));
    json << ", \"after_mm\": ";
    nullable(json, value);
    json << ", \"max_mm\": " << spread.max_mm << '}';
    first = false;
  }
  json << "\n  },\n  \"occupancy\": {";
  const auto total = [](const auto& stats) {
    int vias = 0;
    double length = 0;
    for (const auto& m : stats) {
      vias += m.vias;
      length += m.bottom_mm;
    }
    return std::pair{vias, length};
  };
  const auto [old_vias, old_bottom] = total(before_metrics);
  const auto [new_vias, new_bottom] = total(after_metrics);
  if (require_improvement && !improved_connections &&
      !(new_vias < old_vias || new_bottom + 1e-6 < old_bottom))
    errors.push_back("candidate improves neither connectivity, via count nor bottom length");
  constexpr std::array labels{"signal", "supply", "ground"};
  for (std::size_t i = 0; i < labels.size(); ++i) {
    const auto& b = before_metrics[i];
    const auto& a = after_metrics[i];
    json << (i ? "," : "") << "\n    " << json_string(labels[i]) << ": {\"before_vias\": " << b.vias
         << ", \"after_vias\": " << a.vias << ", \"before_bottom_mm\": " << b.bottom_mm
         << ", \"after_bottom_mm\": " << a.bottom_mm << ", \"before_longest_bottom_component_mm\": "
         << b.longest_bottom_mm << ", \"after_longest_bottom_component_mm\": " << a.longest_bottom_mm
         << ", \"before_longest_bottom_path_mm\": " << b.longest_bottom_path_mm
         << ", \"after_longest_bottom_path_mm\": " << a.longest_bottom_path_mm << '}';
  }
  const auto before_purposes = purpose_counts(original), after_purposes = purpose_counts(candidate);
  constexpr std::array purposes{"decoupling-return", "interface-discharge", "plane-stitching", "unclassified"};
  json << "\n  },\n  \"ground_via_purposes\": {";
  for (std::size_t i = 0; i < purposes.size(); ++i)
    json << (i ? "," : "") << json_string(purposes[i]) << ":{\"before\":" << before_purposes[i]
         << ",\"after\":" << after_purposes[i] << '}';
  json << "},\n  \"deleted\": [";
  first = true;
  for (const auto uid : drop) {
    const Item& it = original.items[original.pad_ids.size() + uid - 1];
    json << (first ? "" : ",") << "\n    {\"uuid\": " << json_string(parsed.spans[uid - 1].uuid)
         << ", \"net\": " << json_string(original.net_names[it.net]) << '}';
    first = false;
  }
  json << "\n  ],\n  \"copper_edits\": " << copper_edits(parsed, original.items, candidate.items)
       << ",\n  \"short_bridges\": [";
  if (plan.scan) {
    first = true;
    for (std::size_t i = original.pad_ids.size(); i < original.items.size(); ++i) {
      const auto& it = original.items[i];
      if (it.kind != Kind::Via || it.net == 0 || original.net_names[it.net] == "GND") continue;
      const auto b = find_bridge(original, i, plan.max_bridge_mm);
      if (b.tracks.empty() || b.vias[1] < i) continue;
      json << (first ? "" : ",") << "\n    {\"via\": " << json_string(parsed.spans[it.uid - 1].uuid)
           << ", \"net\": " << json_string(original.net_names[it.net])
           << ", \"length_mm\": " << b.length_mm << '}';
      first = false;
    }
  }
  json << "\n  ],\n  \"accepted\": " << (errors.empty() ? "true" : "false") << ",\n  \"errors\": [";
  for (std::size_t i = 0; i < errors.size(); ++i) json << (i ? "," : "") << json_string(errors[i]);
  json << ']';
  json << ",\n  \"corridor_trials\": [";
  for (std::size_t i = 0; i < trials.size(); ++i) {
    const auto& t = trials[i];
    json << (i ? "," : "") << "{\"name\":" << json_string(t.name)
         << ",\"detour\":" << (t.detour ? "true" : "false")
         << ",\"geometry\":" << (t.geometry ? "true" : "false")
         << ",\"preserves_connections\":" << (t.connectivity ? "true" : "false")
         << ",\"improved_connections\":" << (t.improved ? "true" : "false")
         << ",\"path_limits\":" << (t.paths ? "true" : "false")
         << ",\"outlet_limits\":" << (t.outlets ? "true" : "false")
         << ",\"lost_outlets\":" << t.impact.lost
         << ",\"outlet_detour_cost\":" << t.impact.extra_cost
         << ",\"opens\":" << t.opens << '}';
  }
  json << "],\n  \"outlet_checks\": {";
  for (std::size_t i = 0; i < plan.outlets.size(); ++i) {
    json << (i ? "," : "") << json_string(plan.outlets[i].name)
         << ":{\"outside_window\":\"unexamined\",\"before_ms\":" << outlet_before[i].ms
         << ",\"after_ms\":" << outlet_after[i].ms << ",\"before_cost\":[";
    const auto write_costs = [&](const auto& costs) {
      for (std::size_t j = 0; j < costs.size(); ++j) {
        if (j) json << ',';
        if (costs[j] == kDistInf) json << "null";
        else json << costs[j];
      }
    };
    write_costs(outlet_before[i].costs);
    json << "],\"after_cost\":[";
    write_costs(outlet_after[i].costs);
    json << "]}";
  }
  json << '}';
  if (!plan.escapes.empty()) {
    json << ",\n  \"escape_vias\": [";
    bool first_via = true;
    for (const auto& item : chosen_escapes) {
      if (item.kind != Kind::Via) continue;
      json << (first_via ? "" : ",") << "{\"net\":" << json_string(original.net_names[item.net])
           << ",\"at_nm\":[" << item.a.x + original.origin_x << ',' << item.a.y + original.origin_y << "]}";
      first_via = false;
    }
    json << ']';
  }
  if (!plan.reference_net.empty()) reference_projection(json, plan, original, rules, options, before);
  if (!plan.returns.empty()) return_corridors(json, plan, original, rules, options, before, report);
  json << "\n}\n";

  std::error_code ec;
  if (std::filesystem::equivalent(original.source_path, report, ec) ||
      std::filesystem::equivalent(config, report, ec))
    throw std::invalid_argument("repair group: report aliases an input");
  if (const auto parent = std::filesystem::path(report).parent_path(); !parent.empty())
    std::filesystem::create_directories(parent);
  std::ofstream file(report);
  if (!(file << json.str())) throw std::runtime_error("cannot write " + report);
  file.close();
  if (!file) throw std::runtime_error("cannot finish " + report);
  if (errors.empty()) parsed.board.items.swap(candidate.items);
  return errors.empty();
}

}  // namespace openpda
