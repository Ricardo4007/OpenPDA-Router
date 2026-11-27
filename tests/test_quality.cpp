#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "openpda/stage5.hpp"

namespace {

using namespace openpda;
int failures = 0;

void check(bool valid, const char* name) {
  std::printf("%s %s\n", valid ? "PASS" : "FAIL", name);
  failures += !valid;
}

Board fixture() {
  Board b;
  b.width = b.height = 10 * NM_PER_MM;
  b.layers = 2;
  b.net_names = {"", "A", "B", "GND"};
  return b;
}

Item pad(std::uint32_t net, nm x, nm y, std::uint8_t layer = kBitF, nm half = 150'000) {
  Item p;
  p.kind = Kind::Pad;
  p.net = net;
  p.a = p.b = {x,y};
  p.hx = p.hy = p.radius = half;
  p.layer_mask = layer;
  p.smd = true;
  p.legacy = true;
  return p;
}

Item track(std::uint32_t net, Pt a, Pt b) {
  Item line;
  line.kind = Kind::Segment;
  line.net = net;
  line.a = a;
  line.b = b;
  line.radius = 90'000;
  return line;
}

void test_last_outlet() {
  Board board = fixture();
  board.items = {pad(1,5'000'000,2'000'000), pad(1,5'000'000,8'000'000),
                 pad(2,5'000'000,5'000'000), pad(2,2'000'000,5'000'000)};
  board.pad_ids = {{"A.1",""},{"A.2",""},{"B.1",""},{"B.2",""}};
  Rules rules;
  rules.track_width = 180'000;
  RouteOptions opts;
  opts.allow_rip = opts.stitch = opts.prune = opts.use_gpu = false;
  opts.threads = 1;
  opts.only_nets = {"B"};
  opts.net_regions[2] = {parse_region("RECT:1.7,4.7,5.3,5.3")};
  const Rect window{1'700'000,4'700'000,8'500'000,5'300'000};
  const std::array exits{Pt{2'000'000,5'000'000},Pt{8'000'000,5'000'000}};
  const auto before = evaluate_outlets(board, rules, opts, board.items[2], window, exits);
  const auto variant = [&](nm x) {
    Board candidate = board;
    const Pt from = board.items[0].a, to = board.items[1].a;
    candidate.items.push_back(track(1,from,{x,3'000'000}));
    candidate.items.push_back(track(1,{x,3'000'000},{x,7'000'000}));
    candidate.items.push_back(track(1,{x,7'000'000},to));
    return candidate;
  };
  Board left = variant(4'000'000), right = variant(6'000'000);
  const auto blocked = evaluate_outlets(left, rules, opts, left.items[2], window, exits);
  const auto kept = evaluate_outlets(right, rules, opts, right.items[2], window, exits);
  check(before.costs[0] != kDistInf && before.costs[1] == kDistInf &&
        blocked.costs[0] == kDistInf && blocked.costs[1] == kDistInf &&
        kept.costs[0] == before.costs[0] && kept.costs[1] == kDistInf, "left A route closes B's last outlet, right retains it");
  const std::array<std::uint32_t, 1> touched{1};
  check(nearby_outlet_impact(board, left, rules, opts, touched).blocked &&
        !nearby_outlet_impact(board, right, rules, opts, touched).blocked,
        "automatically discovered boundary exits reject the blocking candidate");
  const OutletResult three{{2, 3, 4}}, two{{2, kDistInf, 4}}, detour{{2, 8, 4}};
  check(outlet_impact(three, three) < outlet_impact(three, detour) &&
        outlet_impact(three, detour) < outlet_impact(three, two),
        "routing alternatives retain outlets first and then avoid longer detours");
  check(valid_candidate_geometry(left, rules, opts) && valid_candidate_geometry(right, rules, opts),
        "both A alternatives clear exact geometry");
  const auto l = route(left, rules, opts), r = route(right, rules, opts);
  check(!r.open_after && (l.open_after || std::ranges::any_of(left.items, [](const Item& it) {
    return it.kind == Kind::Via && it.net == 2;
  })), "preserving the outlet lets B stay on F.Cu");
  const auto bottom = [](const Board& b) {
    double mm = 0;
    for (const auto& it : b.items)
      if (it.net == 2 && it.kind == Kind::Segment && it.on_layer(1))
        mm += std::hypot(static_cast<double>(it.a.x-it.b.x), static_cast<double>(it.a.y-it.b.y))/NM_PER_MM;
    return mm;
  };
  const auto vias = [](const Board& b) {
    return std::ranges::count_if(b.items, [](const Item& it) { return it.net == 2 && it.kind == Kind::Via; });
  };
  std::printf("outlet-control left opens=%d vias=%lld bottom_mm=%.3f, right opens=%d vias=%lld bottom_mm=%.3f, probes_ms=%.3f/%.3f\n",
              l.open_after, static_cast<long long>(vias(left)), bottom(left), r.open_after,
              static_cast<long long>(vias(right)), bottom(right), blocked.ms, kept.ms);
}

void test_return() {
  Board b = fixture();
  const auto start = pad(3,1'000'000,5'000'000);
  const auto end = pad(3,9'000'000,5'000'000);
  b.items = {start,end};
  const std::array path{std::pair{start.a,end.a}};
  Rules r;
  const auto make = [&](bool slit) {
    RouteOptions o;
    ZoneIsland z;
    z.net = 3;
    for (int y = 0; y <= 200; ++y) {
      int run = -1;
      for (int x = 0; x <= 201; ++x) {
        const bool hole = slit ? std::abs(x-100) <= 5 && std::abs(y-100) <= 40
                               : (x-100)*(x-100)+(y-100)*(y-100) <= 25;
        if (!hole && x <= 200) {
          if (run == -1) run = x;
        } else if (run >= 0) {
          z.spans.push_back({y,run,x-1});
          run = -1;
        }
      }
    }
    o.zones.push_back(std::move(z));
    return measure_return_corridor(b,r,o,start,end,path,kBitF,3'000'000);
  };
  const auto round = make(false), slit = make(true);
  check(round.half_width == 300'000 && slit.half_width == 2'050'000 &&
        !slit.bottlenecks.empty(), "same projected obstruction width, greater transverse-slot detour");
  std::printf("return-control round=%.3f mm slit=%.3f mm\n",
              double(round.half_width)/NM_PER_MM, double(slit.half_width)/NM_PER_MM);

  Item bottom = end;
  bottom.layer_mask = kBitB;
  b.items = {start,bottom};
  RouteOptions o;
  ZoneIsland top, back;
  top.net = back.net = 3;
  back.layer = 1;
  for (int y = 0; y <= 200; ++y) {
    top.spans.push_back({y,0,100});
    back.spans.push_back({y,100,200});
  }
  o.zones = {top,back};
  check(measure_return_corridor(b,r,o,start,bottom,path,kBitF|kBitB,1'000'000).half_width == -1,
        "joined plane projections alone do not permit cross-layer return");
  Item via = pad(3,5'000'000,5'000'000,kBitF|kBitB);
  via.kind = Kind::Via;
  via.drill = 300'000;
  b.items.push_back(via);
  check(measure_return_corridor(b,r,o,start,bottom,path,kBitF|kBitB,1'000'000).half_width == 0,
        "proved ground barrel connects the two reference layers");
}

void test_mixed_turns() {
  Board b = fixture();
  b.items = {pad(1,4'000'000,2'000'000,kBitF,10'000),pad(1,8'000'000,5'000'000,kBitF,10'000)};
  Rules rules;
  RouteOptions opts;
  opts.allow_rip = opts.allow_via = false;
  const Rect window{3'000'000,1'000'000,6'000'000,4'000'000};
  const auto standard = route_mixed_window(b,rules,opts,1,window);
  const auto fewer = route_mixed_window(b,rules,opts,1,window,true);
  check(standard.result == "found" && fewer.result == "found" && !fewer.seams.empty() &&
        standard.tracks_cost == 2080 && fewer.tracks_cost == standard.tracks_cost &&
        !fewer.vias_cost, "coarse and fine graphs share the same physical cost");
  check(fewer.turn_search_complete && fewer.turns <= standard.turns && fewer.turns <= 1,
        "same-cost tie search finds the long straight-run arrangement");
  std::printf("tie-control base bends=%d short=%d, fewer bends=%d short=%d\n",
              standard.turns,standard.short_segments,fewer.turns,fewer.short_segments);
}

void test_reuse() {
  Board b = fixture();
  const auto a = pad(1,2'000'000,2'000'000), z = pad(1,4'000'000,3'000'000);
  const auto a2 = pad(2,8'000'000,2'000'000), z2 = pad(2,6'000'000,3'000'000);
  b.items = {a,z,a2,z2};
  const Pt jog{3'000'000,2'000'000};
  const std::array pattern{track(1,a.a,jog),track(1,jog,z.a)};
  const auto mirrored = reuse_mapped_copper(pattern,a,z,a2,z2,"MX");
  b.items.insert(b.items.end(),mirrored.begin(),mirrored.end());
  check(mirrored.front().b == Pt{7'000'000,2'000'000} && mirrored.back().b == z2.a &&
        mirrored.back().net == 2 && !open_connections(b, Rules{}, 2) &&
        valid_candidate_geometry(b, Rules{}, RouteOptions{}),
        "mirrored pattern connects mapped pads with exact geometry");
  auto obstacle = pad(3,7'000'000,2'000'000);
  b.items.push_back(obstacle);
  check(!valid_candidate_geometry(b,Rules{},RouteOptions{}), "repeat-channel candidate is checked against local obstacles");
  bool refused = false;
  try { (void)reuse_mapped_copper(pattern,a,z,a2,z2,"R0"); }
  catch (const std::invalid_argument&) { refused = true; }
  check(refused, "reuse refuses a transform inconsistent with both pin pairs");
}

void test_bottom_path_report() {
  kicad::ParsedBoard parsed;
  parsed.board = fixture();
  const Pt tee{3'000'000, 4'000'000};
  parsed.board.items = {track(1, {1'000'000,4'000'000}, tee),
                        track(1, tee, {6'000'000,4'000'000}),
                        track(1, tee, {3'000'000,6'000'000})};
  for (auto& item : parsed.board.items) item.layer_mask = kBitB;
  const auto dir = std::filesystem::temp_directory_path() /
      ("openpda-bottom-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directory(dir);
  const auto plan = dir / "measurement.plan", report = dir / "measurement.json";
  std::ofstream(plan) << "# read-only\n";
  const bool ok = repair_group(parsed, Rules{}, RouteOptions{}, plan.string(), report.string(), false);
  std::ifstream file(report);
  const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  file.close();
  check(ok && text.contains("\"before_longest_bottom_component_mm\": 7,") &&
        text.contains("\"before_longest_bottom_path_mm\": 5,"),
        "tee length is measured on a continuous path rather than adding all its arms");
  std::filesystem::remove(report);
  std::filesystem::remove(plan);
  std::filesystem::remove(dir);
}

}  // namespace

int main() {
  test_last_outlet();
  test_return();
  test_mixed_turns();
  test_reuse();
  test_bottom_path_report();
  return failures ? 1 : 0;
}
