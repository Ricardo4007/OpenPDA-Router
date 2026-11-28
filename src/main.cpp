// Command line front end.  The flags intentionally mirror
// tools/finish_routing.py so that design_agent/pcb_pipeline.py can swap the
// executable without changing its arguments.
#include <cmath>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <thread>
#include <string>
#include <vector>

#include "openpda/field.hpp"
#include "openpda/geom.hpp"
#include "openpda/kicad.hpp"
#include "openpda/router.hpp"
#include "openpda/stage5.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace openpda::kicad {
std::size_t zone_report(const std::string& raw);
std::vector<openpda::ZoneIsland> parse_zones(const std::string& raw, double cell,
                                             const std::vector<std::string>& net_names,
                                             int layers, nm origin_x = 0,
                                             nm origin_y = 0);
}

namespace {

using namespace openpda;

struct Args {
  std::string board;
  std::string output;
  std::string phase = "signals";
  std::string report;
  double grid_mm = 0.05;
  double clearance_mm = 0.21;
  double budget = 1800.0;
  int passes = 30;
  int stagnant = 3;
  int threads = 0;
  int batch = 0;
  int cycles = 1;
  std::string pair_order = "smallest";
  bool no_rip = false;
  bool rip_signals = false;
  bool quiet = false;
  bool verbose = false;
  bool no_gpu = false;
  bool gpu = false;
  std::size_t gpu_min_area = 5'000'000;
  bool permissive_via = false;
  bool net_local_commit = false;
  bool gnd_rip = false;  // kept for compatibility; rip is now the default
  int repair_depth = 1;
  // 600 (60 grid steps) measured better than the old 60 on both baselines:
  // 17-open 17->7 vs 17->8, and it is what lets the reference board reach 0
  // unconnected (cheap rips left dangling stubs that DRC counted).
  std::uint32_t rip_pen = 600;
  bool rip_pen_set = false;
  bool gnd_no_rip = false;
  bool via_anywhere = false;
  bool no_stitch = false;
  std::optional<bool> focused_field;
  bool stitch_source_proof = false;
  bool no_prune = false;
  bool self_check = false;
  bool field_extracted = false;  // experimental; measured worse, see GOAL.md A1
  double via_diameter_mm = 0.6;
  double via_drill_mm = 0.3;
  double hole_to_hole_mm = 0.25;
  std::string copper_to_hole;
  std::vector<std::string> protect_copper, edit_copper, rip_nets, layer_costs;
  std::string field_window, field_max_cost, field_max_cells;
  std::string topology_probe, topology_max_cells;
  FieldOutput field;
  std::string repair_group, group_report, mixed_window;
  bool group_comparison = false, fewest_turns = false, auto_refine = false;
  bool prune_only = false;
  bool no_via = false;
  double hist_decay = 1.0;
  bool reorder_nets = false;
  int partition = 0;
  bool window_repair = false;
  int best_of = 1;
  std::uint32_t via_cost = openpda::kCostVia;
  double edge_clearance_mm = 0.50;
  std::string width_schedule = "single";
  /// --net-layers rules, e.g. "GND=In1.Cu,In2.Cu;+5V=In1.Cu".
  std::vector<std::string> net_layers;  // single | pass
  double track_width_mm = 0.2;
  double width_power_mm = 0.5;
  double width_signal_mm = 0.2;
  int repair_budget = 24;
  std::vector<std::string> nets;
  bool nets_set = false;
  std::vector<std::string> net_order;  // route these first, in this order
  std::vector<std::string> regions;     // --region
  std::vector<std::string> net_regions; // --net-region
  std::vector<std::string> direction;   // --direction
  std::vector<std::string> net_direction; // --net-direction
  std::vector<std::string> net_clearance;  // "NAME=MM;NAME=MM"
  std::vector<std::string> neckdown;       // "NAME=W/C/LEN;..."
  bool fanout = false;
  bool fanout_via = false;
  /// 0 = use the board track width, which keeps the stubs inside the netclass
  /// and therefore DRC-clean without a custom rule.
  double fanout_width_mm = 0.0;
  double fanout_len_mm = 0.40;
  double fanout_clearance_mm = 0.0;
  int lns = 0;
  int pack = 0;
  int pack_nets = 32;
  int pack_rounds = 2;
  bool plan = false;
  int plan_rounds = 1;
  int plan_candidates = 4;
  int plan_nets = 32;
  int plan_cegar = 6;
  double plan_time = 30.0;
  double plan_lambda = 0.6;
  bool plan_legal_only = false;
  bool plan_no_corridor = false;
  bool plan_corridor_only = false;
  bool plan_topology = false;
  bool plan_connected = false;
  bool protect_last_outlet = false;
  bool plan_strict_via = false;
  std::string plan_probe;
  std::string dru_out;
};

[[noreturn]] void usage() {
  std::puts(
      "openpda-route --board IN.kicad_pcb --output OUT.kicad_pcb --phase signals|gnd\n"
      "             [--report FILE.json] [--time-budget S] [--passes N]\n"
      "             [--stagnant N] [--threads N] [--nets A,B] [--no-rip]\n"
      "             [--stitch-source-proof] [--focused-field | --no-focused-field]\n"
      "             [--quiet] [--verbose]   (full reference: CLI.md)\n"
      "  grid:      --grid MM --clearance MM\n"
      "  rules:     --track-width MM --via-diameter MM --via-drill MM\n"
      "             --hole-to-hole MM --edge-clearance MM\n"
      "             --copper-to-hole MM --protect-copper UUIDS --edit-copper UUIDS\n"
      "  probe:     --field-probe PREFIX --nets NET --field-target REF.PAD [--field-source REF.PAD]\n"
      "             [--field-window X0,Y0,X1,Y1] [--field-raw] [--field-vias]\n"
      "             --topology-probe JSON [--topology-max-cells N]\n"
      "  group:     --repair-group PLAN --group-report JSON [--output CANDIDATE.kicad_pcb]\n"
      "  refine:    --mixed-window X0,Y0,X1,Y1 or --auto-refine --nets NET [--fewest-turns]\n"
      "  per net:   --net-clearance \"NAME=MM;NAME=MM\"   (\"*\" = every net)\n"
      "             --neckdown \"NAME=W/C/LEN;...\"        near that net's pads\n"
      "             --net-layers \"NAME=F.Cu,In1.Cu;...\"\n"
      "  fanout:    --fanout [--fanout-via] [--fanout-width MM] [--fanout-length MM]\n"
      "  effort:    --rip-pen N --via-cost N --repair-depth N --repair-budget N\n"
      "             --hist-decay F --reorder-nets --partition N --best-of N\n"
      "  replan:    --lns N --pack N --plan --plan-topology (experimental, score-gated)\n"
      "  gpu:       --gpu [--gpu-min-area CELLS] [--no-gpu]\n"
      "  drc:       --dru-out FILE.kicad_dru\n");
  std::exit(2);
}

std::string need(int argc, char** argv, int& i) {
  if (i + 1 >= argc) usage();
  return argv[++i];
}

std::string trim_spaces(std::string v) {
  std::size_t b = 0;
  while (b < v.size() && (v[b] == ' ' || v[b] == '\t')) ++b;
  std::size_t e = v.size();
  while (e > b && (v[e - 1] == ' ' || v[e - 1] == '\t')) --e;
  return v.substr(b, e - b);
}

std::vector<std::string> split_char(const std::string& v, char sep) {
  std::vector<std::string> out;
  std::size_t p = 0;
  while (p <= v.size()) {
    const auto q = v.find(sep, p);
    out.push_back(trim_spaces(v.substr(p, q == std::string::npos ? std::string::npos : q - p)));
    if (q == std::string::npos) break;
    p = q + 1;
  }
  return out;
}

/// Split a per-net region list on single `|` separators.  `||` is the boolean
/// OR operator inside an EXPR, not a separator, so `A=EXPR:x>1 || y>2` stays one
/// shape.
std::vector<std::string> split_region_list(const std::string& v) {
  std::vector<std::string> out;
  std::string current;
  for (std::size_t i = 0; i < v.size(); ++i) {
    const bool separator = v[i] == '|' && (i == 0 || v[i - 1] != '|') &&
                           (i + 1 >= v.size() || v[i + 1] != '|');
    if (separator) {
      out.push_back(trim_spaces(current));
      current.clear();
    } else {
      current.push_back(v[i]);
    }
  }
  out.push_back(trim_spaces(current));
  return out;
}

/// Split "A,B,C" into its non-empty parts.
std::vector<std::string> split_commas(const std::string& v) {
  std::vector<std::string> out;
  std::size_t p = 0;
  while (p <= v.size()) {
    const auto q = v.find(',', p);
    const auto part = v.substr(p, q == std::string::npos ? std::string::npos : q - p);
    if (!part.empty()) out.push_back(part);
    if (q == std::string::npos) break;
    p = q + 1;
  }
  return out;
}

bool aliases(const std::string& a, const std::string& b) {
  std::error_code ec;
  return std::filesystem::equivalent(a, b, ec) ||
         std::filesystem::weakly_canonical(a) == std::filesystem::weakly_canonical(b);
}

void write_board(const std::string& path, const kicad::ParsedBoard& parsed) {
  const std::string text = kicad::rewrite(parsed, parsed.board.items);
  const std::string temp = path + ".tmp";
  std::ofstream out(temp, std::ios::binary);
  if (!out) throw std::runtime_error("cannot write " + temp);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  out.close();
  if (!out) throw std::runtime_error("short write to " + temp);
  if (!MoveFileExW(std::filesystem::path(temp).c_str(), std::filesystem::path(path).c_str(),
                   MOVEFILE_REPLACE_EXISTING))
    throw std::runtime_error("cannot replace board " + path + ": " + std::to_string(GetLastError()));
}

void write_json(const std::string& path, const RouteStats& s, const Args& a,
                int deleted, int added_tracks, int added_vias, int violations,
                int edge_violations, int hole_violations, int inherited,
                const std::string& backend, std::span<const std::string> npth_details,
                const std::string& edits) {
  // Write a sibling file and rename it, so a failure cannot leave a truncated
  // report next to a finished board.
  const std::string temp = path + ".tmp";
  std::ofstream f(temp);
  if (!f) throw std::runtime_error("cannot write report: " + temp);
  auto esc = [](const std::string& v) {
    std::string o;
    char buf[8];
    for (const char c : v) {
      switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
          if (static_cast<unsigned char>(c) < 0x20) {
            std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned char>(c));
            o += buf;
          } else {
            o += c;
          }
      }
    }
    return o;
  };
  f << "{\n";
  f << "  \"board\": \"" << esc(a.board) << "\",\n";
  f << "  \"output\": \"" << esc(a.output) << "\",\n";
  f << "  \"router\": \"openpda-1\",\n";
  f << "  \"backend\": \"" << esc(backend) << "\",\n";
  f << "  \"phase\": \"" << a.phase << "\",\n";
  f << "  \"rules\": {\"grid_mm\": " << a.grid_mm << ", \"clearance_mm\": " << a.clearance_mm
    << "},\n";
  f << "  \"passes\": " << s.passes << ",\n";
  f << "  \"routes\": " << s.routes << ",\n";
  f << "  \"ripped_items\": " << s.ripped << ",\n";
  f << "  \"rollbacks\": " << s.rollbacks << ",\n";
  f << "  \"fields\": " << s.fields << ",\n";
  f << "  \"field_relaxations\": " << s.field_relaxations << ",\n";
  f << "  \"search_exhausted\": " << s.search_exhausted << ",\n";
  f << "  \"search_rejected\": " << s.search_capped << ",\n";
  f << "  \"seconds\": " << s.seconds << ",\n";
  // Total field compute-seconds, summed over worker threads: every
  // compute_field call this run paid for, whether or not its result was
  // consumed.  This is backend time (CPU search or GPU dispatch), not wall;
  // on a parallel batch it can exceed wall `seconds`; it is not comparable
  // with the old "consumed precomputed fields only" number.
  f << "  \"field_seconds\": " << s.field_seconds << ",\n";
  f << "  \"precompute_seconds\": " << s.precompute_seconds << ",\n";
  f << "  \"precomputed_fields\": " << s.precomputed_fields << ",\n";
  f << "  \"wasted_fields\": " << s.wasted_fields << ",\n";
  f << "  \"wasted_field_seconds\": " << s.wasted_field_seconds << ",\n";
  // B2 certified sealed-window termination: `sealed_fields` counts exhausted
  // level-0 fields whose reachable set does not touch an artificial window
  // edge, `widened_fields_skipped` the escalation levels not computed because
  // of them.  Both are work counters; neither changes a board.
  f << "  \"sealed_fields\": " << s.sealed_fields << ",\n";
  f << "  \"widened_fields_skipped\": " << s.widened_fields_skipped << ",\n";
  f << "  \"plan\": {\"candidates\": " << s.plan_candidates << ", \"selected\": "
    << s.plan_selected << ", \"ripped\": " << s.plan_ripped
    << ", \"conflicts\": " << s.plan_conflicts << ", \"cegar\": " << s.plan_cegar
    << ", \"objective\": " << s.plan_objective << ", \"seconds\": " << s.plan_seconds
    << "},\n";
  if (a.plan_topology)
    f << "  \"topology\": {\"examined_pairs\": " << s.topology_examined
      << ", \"coarse_corridors\": " << s.topology_corridors
      << ", \"refined_candidates\": " << s.topology_candidates
      << ", \"pairs_with_realised_corridors\": " << s.topology_connections
      << ", \"realised_classes\": " << s.topology_classes
      << ", \"pairs_with_three_candidates\": " << s.topology_three_candidates
      << ", \"proven_optimal_solves\": " << s.topology_exact_solves
      << ", \"cross_net_candidate_pairs\": " << s.topology_cross_pairs
      << ", \"branch_alternates\": " << s.topology_branch_alternates
      << ", \"branch_alternates_unresolved\": " << s.topology_branch_unresolved
      << ", \"accepted_outlet_loss\": " << s.topology_outlet_loss
      << ", \"accepted_outlet_detour_cost\": " << s.topology_outlet_detour << "},\n";
  // Top-level wall-clock stages.  Each field is the total time spent in that
  // stage across the whole call tree: a nested `--cycles` sub-run's stages are
  // summed into these same fields.  `cycles` is the wall of the direct nested
  // route() calls and is a subset of that partition, so it must not be added to
  // it.  `precompute` is nested inside `passes`.  `unaccounted` is the residual
  // (fanout, final rescoring, deadline checks, cycle bookkeeping).
  const double stage_sum = s.build_seconds + s.pass_seconds + s.stitch_seconds +
                           s.plan_seconds + s.pack_seconds + s.window_repair_seconds +
                           s.lns_seconds + s.prune_seconds;
  const double unaccounted = s.seconds > stage_sum ? s.seconds - stage_sum : 0.0;
  f << "  \"stages\": {\"build\": " << s.build_seconds
    << ", \"passes\": " << s.pass_seconds
    << ", \"precompute\": " << s.precompute_seconds
    << ", \"stitch\": " << s.stitch_seconds
    << ", \"plan\": " << s.plan_seconds
    << ", \"pack\": " << s.pack_seconds
    << ", \"window_repair\": " << s.window_repair_seconds
    << ", \"lns\": " << s.lns_seconds
    << ", \"prune\": " << s.prune_seconds
    << ", \"cycles\": " << s.cycles_seconds
    << ", \"unaccounted\": " << unaccounted << "},\n";
  f << "  \"open_before_total\": " << s.open_before << ",\n";
  f << "  \"open_after_total\": " << s.open_after << ",\n";

  auto dump = [&](const char* key, const std::vector<std::pair<std::string, int>>& v) {
    f << "  \"" << key << "\": {";
    bool first = true;
    for (const auto& [name, count] : v) {
      if (count <= 0) continue;
      if (!first) f << ", ";
      first = false;
      f << "\"" << esc(name) << "\": " << count;
    }
    f << "},\n";
  };
  dump("open_before", s.open_before_by_net);
  dump("open_after", s.open_after_by_net);

  f << "  \"unroutable_nets\": [";
  for (std::size_t i = 0; i < s.unroutable.size(); ++i) {
    if (i) f << ", ";
    f << "\"" << esc(s.unroutable[i]) << "\"";
  }
  f << "],\n";
  f << "  \"changes\": {\"deleted\": " << deleted << ", \"tracks_added\": " << added_tracks
    << ", \"vias_added\": " << added_vias << "},\n";
  if (!edits.empty()) f << "  \"copper_edits\": " << edits << ",\n";
  f << "  \"violations\": " << violations << ",\n";
  f << "  \"edge_violations\": " << edge_violations << ",\n";
  f << "  \"hole_violations\": " << hole_violations << ",\n";
  if (!a.copper_to_hole.empty()) {
    f << "  \"copper_to_hole_mm\": " << std::stod(a.copper_to_hole)
      << ",\n  \"copper_to_hole_violations\": " << npth_details.size()
      << ",\n  \"copper_to_hole_details\": [";
    for (std::size_t i = 0; i < npth_details.size(); ++i)
      f << (i ? "," : "") << npth_details[i];
    f << "],\n";
  }
  f << "  \"inherited_below_target\": " << inherited << ",\n";
  f << "  \"note\": \"router-internal connectivity; KiCad DRC is the authoritative check\"\n";
  f << "}\n";
  f.close();
  if (!f) throw std::runtime_error("short write to report: " + temp);
  std::error_code ec;
  std::filesystem::remove(path, ec);
  std::filesystem::rename(temp, path, ec);
  if (ec) throw std::runtime_error("cannot replace report " + path + ": " + ec.message());
}

}  // namespace


#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdlib>

namespace {
/// Minimal crash reporter: print the exception code, the faulting address and
/// its offset inside the main module, so an offset can be mapped to a function
/// with addr2line.  Only installed when OPENPDA_CRASHLOG is set, so normal runs
/// are untouched.
LONG WINAPI openpda_crash_filter(EXCEPTION_POINTERS* info) {
  const auto* rec = info->ExceptionRecord;
  const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
  const auto addr = reinterpret_cast<std::uintptr_t>(rec->ExceptionAddress);
  std::fprintf(stderr, "CRASH code=0x%08lx addr=0x%llx base=0x%llx offset=0x%llx\n",
               static_cast<unsigned long>(rec->ExceptionCode),
               static_cast<unsigned long long>(addr),
               static_cast<unsigned long long>(base),
               static_cast<unsigned long long>(addr - base));
  std::fflush(stderr);
  return EXCEPTION_EXECUTE_HANDLER;
}
}  // namespace

#define OPENPDA_INSTALL_CRASH_FILTER()                                        \
  do {                                                                        \
    if (std::getenv("OPENPDA_CRASHLOG") != nullptr)                           \
      SetUnhandledExceptionFilter(openpda_crash_filter);                      \
  } while (0)
#else
#define OPENPDA_INSTALL_CRASH_FILTER() ((void)0)
#endif

int main(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    const std::string k = argv[i];
    if (k == "--board") a.board = need(argc, argv, i);
    else if (k == "--output") a.output = need(argc, argv, i);
    else if (k == "--phase") a.phase = need(argc, argv, i);
    else if (k == "--report") a.report = need(argc, argv, i);
    else if (k == "--grid") a.grid_mm = std::atof(need(argc, argv, i).c_str());
    else if (k == "--clearance") a.clearance_mm = std::atof(need(argc, argv, i).c_str());
    else if (k == "--time-budget") a.budget = std::atof(need(argc, argv, i).c_str());
    else if (k == "--passes") a.passes = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--stagnant") a.stagnant = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--threads") a.threads = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--batch") a.batch = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--cycles") a.cycles = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--pair-order") a.pair_order = need(argc, argv, i);
    else if (k == "--nets") { a.nets = split_commas(need(argc, argv, i)); a.nets_set = true; }
    else if (k == "--net-order") a.net_order = split_commas(need(argc, argv, i));
    else if (k == "--region") a.regions.push_back(need(argc, argv, i));
    else if (k == "--net-region") a.net_regions.push_back(need(argc, argv, i));
    else if (k == "--direction") a.direction.push_back(need(argc, argv, i));
    else if (k == "--net-direction") a.net_direction.push_back(need(argc, argv, i));
    else if (k == "--no-rip") a.no_rip = true;
    else if (k == "--no-via") a.no_via = true;
    else if (k == "--rip-nets") a.rip_nets = split_commas(need(argc, argv, i));
    else if (k == "--protect-copper") a.protect_copper = split_commas(need(argc, argv, i));
    else if (k == "--edit-copper") a.edit_copper = split_commas(need(argc, argv, i));
    else if (k == "--layer-cost") a.layer_costs.push_back(need(argc, argv, i));
    else if (k == "--field-probe") a.field.prefix = need(argc, argv, i);
    else if (k == "--field-target") a.field.target = need(argc, argv, i);
    else if (k == "--field-source") a.field.source = need(argc, argv, i);
    else if (k == "--field-window") a.field_window = need(argc, argv, i);
    else if (k == "--field-max-cost") a.field_max_cost = need(argc, argv, i);
    else if (k == "--field-max-cells") a.field_max_cells = need(argc, argv, i);
    else if (k == "--field-raw") a.field.raw = true;
    else if (k == "--field-vias") a.field.vias = true;
    else if (k == "--fewest-turns") a.fewest_turns = true;
    else if (k == "--mixed-window") a.mixed_window = need(argc, argv, i);
    else if (k == "--auto-refine") a.auto_refine = true;
    else if (k == "--repair-group") a.repair_group = need(argc, argv, i);
    else if (k == "--group-comparison") a.group_comparison = true;
    else if (k == "--group-report") a.group_report = need(argc, argv, i);
    else if (k == "--rip-signals") a.rip_signals = true;
    else if (k == "--quiet") a.quiet = true;
    else if (k == "--verbose") a.verbose = true;
    else if (k == "--no-gpu") a.no_gpu = true;
    else if (k == "--gpu") a.gpu = true;
    else if (k == "--gpu-min-area")
      a.gpu_min_area = static_cast<std::size_t>(std::strtoull(need(argc, argv, i).c_str(), nullptr, 10));
    else if (k == "--permissive-via") a.permissive_via = true;
    else if (k == "--net-local-commit") a.net_local_commit = true;
    else if (k == "--net-layers") a.net_layers.push_back(need(argc, argv, i));
    else if (k == "--hist-decay") a.hist_decay = std::atof(need(argc, argv, i).c_str());
    else if (k == "--reorder-nets") a.reorder_nets = true;
    else if (k == "--partition") a.partition = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--window-repair") a.window_repair = true;
    else if (k == "--best-of") a.best_of = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--net-clearance") a.net_clearance.push_back(need(argc, argv, i));
    else if (k == "--neckdown") a.neckdown.push_back(need(argc, argv, i));
    else if (k == "--fanout") a.fanout = true;
    else if (k == "--fanout-via") a.fanout_via = true;
    else if (k == "--fanout-width")
      a.fanout_width_mm = std::atof(need(argc, argv, i).c_str());
    else if (k == "--fanout-length")
      a.fanout_len_mm = std::atof(need(argc, argv, i).c_str());
    else if (k == "--fanout-clearance")
      a.fanout_clearance_mm = std::atof(need(argc, argv, i).c_str());
    else if (k == "--lns") a.lns = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--pack") a.pack = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--pack-nets") a.pack_nets = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--pack-rounds") a.pack_rounds = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--plan") a.plan = true;
    else if (k == "--plan-topology") a.plan_topology = true;
    else if (k == "--plan-connected") a.plan_connected = a.plan_topology = true;
    else if (k == "--protect-last-outlet") a.protect_last_outlet = true;
    else if (k == "--topology-probe") a.topology_probe = need(argc, argv, i);
    else if (k == "--topology-max-cells") a.topology_max_cells = need(argc, argv, i);
    else if (k == "--plan-rounds") a.plan_rounds = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--plan-candidates")
      a.plan_candidates = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--plan-nets") a.plan_nets = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--plan-cegar") a.plan_cegar = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--plan-time") a.plan_time = std::atof(need(argc, argv, i).c_str());
    else if (k == "--plan-lambda") a.plan_lambda = std::atof(need(argc, argv, i).c_str());
    else if (k == "--plan-legal-only") a.plan_legal_only = true;
    else if (k == "--plan-no-corridor") a.plan_no_corridor = true;
    else if (k == "--plan-corridor-only") a.plan_corridor_only = true;
    else if (k == "--plan-strict-via") a.plan_strict_via = true;
    else if (k == "--plan-probe") a.plan_probe = need(argc, argv, i);
    else if (k == "--dru-out") a.dru_out = need(argc, argv, i);
    else if (k == "--gnd-rip") a.gnd_rip = true;
    else if (k == "--gnd-no-rip") a.gnd_no_rip = true;
    else if (k == "--via-anywhere") a.via_anywhere = true;
    else if (k == "--no-stitch") a.no_stitch = true;
    else if (k == "--focused-field") a.focused_field = true;
    else if (k == "--no-focused-field") a.focused_field = false;
    else if (k == "--stitch-source-proof") a.stitch_source_proof = true;
    else if (k == "--no-prune") a.no_prune = true;
    else if (k == "--prune-only") a.prune_only = true;
    else if (k == "--self-check") a.self_check = true;
    else if (k == "--field-extracted") a.field_extracted = true;
    else if (k == "--track-width") a.track_width_mm = std::atof(need(argc, argv, i).c_str());
    else if (k == "--width-schedule") a.width_schedule = need(argc, argv, i);
    else if (k == "--width-power")
      a.width_power_mm = std::atof(need(argc, argv, i).c_str());
    else if (k == "--width-signal")
      a.width_signal_mm = std::atof(need(argc, argv, i).c_str());
    else if (k == "--via-diameter")
      a.via_diameter_mm = std::atof(need(argc, argv, i).c_str());
    else if (k == "--via-drill")
      a.via_drill_mm = std::atof(need(argc, argv, i).c_str());
    else if (k == "--via-cost")
      a.via_cost = static_cast<std::uint32_t>(
          std::strtoul(need(argc, argv, i).c_str(), nullptr, 10));
    else if (k == "--hole-to-hole")
      a.hole_to_hole_mm = std::atof(need(argc, argv, i).c_str());
    else if (k == "--copper-to-hole") a.copper_to_hole = need(argc, argv, i);
    else if (k == "--edge-clearance")
      a.edge_clearance_mm = std::atof(need(argc, argv, i).c_str());
    else if (k == "--rip-pen") {
      a.rip_pen_set = true;
      a.rip_pen = static_cast<std::uint32_t>(
          std::strtoul(need(argc, argv, i).c_str(), nullptr, 10));
    }
    else if (k == "--repair-depth") a.repair_depth = std::atoi(need(argc, argv, i).c_str());
    else if (k == "--repair-budget") a.repair_budget = std::atoi(need(argc, argv, i).c_str());
    else if (k == "-h" || k == "--help") usage();
    else {
      std::fprintf(stderr, "unknown option: %s\n", k.c_str());
      usage();
    }
  }
  if (a.board.empty() || (a.output.empty() && a.field.prefix.empty() && a.repair_group.empty() &&
                          a.topology_probe.empty())) usage();
  if (!a.topology_max_cells.empty() && a.topology_probe.empty()) usage();
  if (!a.topology_probe.empty() && (!a.output.empty() || !a.report.empty() || !a.dru_out.empty() ||
      !a.field.prefix.empty() || !a.repair_group.empty() || !a.mixed_window.empty() ||
      !a.plan_probe.empty() || a.plan || a.plan_topology || a.prune_only || a.width_schedule != "single"))
    usage();
  if (a.plan_corridor_only && (!a.plan_topology || a.plan_no_corridor)) usage();
  if (a.plan_topology && (a.output.empty() || !a.plan_probe.empty() || a.auto_refine ||
      !a.repair_group.empty() || !a.mixed_window.empty() || a.prune_only)) usage();
  if (!a.field.prefix.empty() && (!a.output.empty() || !a.report.empty() || !a.dru_out.empty() ||
      !a.plan_probe.empty() || a.nets.size() != 1 || a.field.target.empty() || a.prune_only ||
      !a.repair_group.empty())) usage();
  if (a.fewest_turns && a.mixed_window.empty() && !a.auto_refine) usage();
  if (a.auto_refine && !a.mixed_window.empty()) usage();
  if (a.protect_last_outlet && !a.plan_topology && a.repair_group.empty()) usage();
  if ((!a.mixed_window.empty() || a.auto_refine) && (a.nets.size() != 1 || a.output.empty() || a.report.empty() ||
      !a.field.prefix.empty() || !a.repair_group.empty() || !a.plan_probe.empty() ||
      !a.dru_out.empty() || a.prune_only || a.width_schedule != "single")) usage();
  if (a.repair_group.empty() != a.group_report.empty() ||
      (a.group_comparison && (a.repair_group.empty() || a.output.empty()))) usage();
  if (!a.repair_group.empty() && (!a.report.empty() || !a.dru_out.empty() || a.prune_only ||
                                 !a.plan_probe.empty())) usage();
  if (a.prune_only && a.no_prune) usage();
  if (a.phase != "signals" && a.phase != "gnd") {
    std::fprintf(stderr, "error: --phase must be 'signals' or 'gnd', not '%s'\n",
                 a.phase.c_str());
    return 2;
  }
  const auto bad_number = [](double v) { return !std::isfinite(v); };
  if (bad_number(a.grid_mm) || a.grid_mm < 0.005 || a.grid_mm > 2.0) {
    std::fprintf(stderr, "error: --grid must be between 0.005 and 2.0 mm\n");
    return 2;
  }
  const auto non_positive = [&](double v) { return bad_number(v) || !(v > 0.0); };
  if (non_positive(a.clearance_mm) || non_positive(a.track_width_mm) ||
      non_positive(a.via_diameter_mm) || non_positive(a.via_drill_mm) ||
      non_positive(a.edge_clearance_mm) || bad_number(a.hole_to_hole_mm) ||
      a.hole_to_hole_mm < 0.0) {
    std::fprintf(stderr, "error: clearance, track width, via diameter/drill and edge "
                         "clearance must be positive; hole-to-hole must be >= 0\n");
    return 2;
  }
  if (a.via_drill_mm >= a.via_diameter_mm) {
    std::fprintf(stderr, "error: --via-drill must be smaller than --via-diameter\n");
    return 2;
  }
  if (a.width_schedule != "single" && a.width_schedule != "pass") {
    std::fprintf(stderr, "error: --width-schedule must be 'single' or 'pass'\n");
    return 2;
  }
  if (non_positive(a.width_power_mm) || non_positive(a.width_signal_mm) ||
      a.width_signal_mm > a.width_power_mm) {
    std::fprintf(stderr,
                 "error: --width-signal and --width-power must be positive and signal <= power\n");
    return 2;
  }
  if (a.passes < 0 || a.stagnant < 0 || a.threads < 0 || a.batch < 0 ||
      a.cycles < 1 || a.best_of < 1 || bad_number(a.budget) || a.budget <= 0.0 ||
      a.budget > 1e7) {
    std::fprintf(stderr, "error: passes/stagnant/threads/batch must be >= 0, cycles/best-of "
                         ">= 1, time budget in (0, 1e7]\n");
    return 2;
  }
  if (a.nets_set && a.nets.empty()) {
    std::fprintf(stderr, "error: --nets needs at least one non-empty net name\n");
    return 2;
  }
  if (a.repair_depth < 0 || a.repair_budget < 0) {
    std::fprintf(stderr, "error: --repair-depth and --repair-budget must be >= 0\n");
    return 2;
  }
  if (a.rip_pen > 10'000'000u || a.via_cost > 10'000'000u) {
    std::fprintf(stderr, "error: --rip-pen and --via-cost must be <= 10000000\n");
    return 2;
  }
  if (a.gpu_min_area > 1'000'000'000'000ull) {
    std::fprintf(stderr, "error: --gpu-min-area is out of range\n");
    return 2;
  }
  if (a.partition < 0 || a.partition > 64) {
    std::fprintf(stderr, "error: --partition must be between 0 and 64\n");
    return 2;
  }
  // Keep the packing owner table in range: it stores one int16 candidate index
  // and `pack_candidates` is capped at 6 per net, so 4096 nets is the safe cap.
  if (a.pack < 0 || a.pack > 6 || a.pack_nets < 1 || a.pack_nets > 4096 ||
      a.pack_rounds < 0 || a.pack_rounds > 64) {
    std::fprintf(stderr,
                 "error: --pack in 0..6, --pack-nets in 1..4096, --pack-rounds in 0..64\n");
    return 2;
  }
  if (a.lns < 0 || a.lns > 1000 || a.plan_rounds < 0 || a.plan_rounds > 1000 ||
      a.plan_candidates < 1 || a.plan_candidates > 64 || a.plan_nets < 1 ||
      a.plan_nets > 4096 || a.plan_cegar < 0 || a.plan_cegar > 1000) {
    std::fprintf(stderr, "error: --lns/--plan counts are out of range\n");
    return 2;
  }
  if (!std::isfinite(a.plan_time) || a.plan_time < 0.0 || a.plan_time > 1e7 ||
      !std::isfinite(a.plan_lambda) || a.plan_lambda < 0.0) {
    std::fprintf(stderr, "error: --plan-time/--plan-lambda are out of range\n");
    return 2;
  }

  OPENPDA_INSTALL_CRASH_FILTER();

  try {
    if (a.gpu)
      std::fprintf(stderr, "gpu: available=%d (%s)\n", static_cast<int>(gpu_available()),
                   gpu_description());
    std::vector<ZoneIsland> zone_islands;
    auto parsed = kicad::load(a.board);
    Board& board = parsed.board;

    const auto object_id = [&](const std::string& uuid) {
      std::uint32_t id = 0;
      for (const auto& span : parsed.spans) {
        if (span.uuid != uuid) continue;
        if (id) throw std::invalid_argument("ambiguous copper UUID " + uuid);
        id = span.uid;
      }
      if (!id) throw std::invalid_argument("unknown copper UUID " + uuid);
      return id;
    };
    for (const auto& uuid : a.protect_copper) {
      const auto id = object_id(uuid);
      board.items[board.pad_ids.size() + id - 1].locked = true;
    }
    const auto parse_mm = [](const std::string& value, const char* flag) {
      char* end = nullptr;
      const double mm = std::strtod(value.c_str(), &end);
      if (end == value.c_str() || *end || !std::isfinite(mm) || std::abs(mm) > 1e6)
        throw std::invalid_argument(std::string(flag) + ": invalid millimetre value " + value);
      return static_cast<nm>(std::llround(mm * NM_PER_MM));
    };
    const auto parse_unsigned = [](const std::string& value, std::uint64_t max, const char* flag) {
      std::uint64_t n = 0;
      const auto [p, ec] = std::from_chars(value.data(), value.data() + value.size(), n);
      if (ec != std::errc{} || p != value.data() + value.size() || n == 0 || n > max)
        throw std::invalid_argument(std::string(flag) + ": invalid positive integer " + value);
      return n;
    };

    // Copper pours are part of the board's connectivity in *every* phase, not
    // just `gnd`: KiCad's DRC counts a GND pad that touches the pour as
    // connected, so a router that ignores the pour over-reports open nets (it
    // read 17 where the Python reference read 14 on the same board).
    {
      const auto islands =
          openpda::kicad::parse_zones(parsed.raw, a.grid_mm, parsed.board.net_names,
                                      parsed.board.layers, parsed.board.origin_x,
                                      parsed.board.origin_y);
      std::size_t cells = 0;
      for (const auto& z2 : islands)
        for (const auto& sp : z2.spans) cells += static_cast<std::size_t>(sp[2] - sp[1] + 1);
      if (a.verbose || a.phase == "gnd")
        std::fprintf(stderr, "zone islands: %zu, covered cells: %zu\n", islands.size(), cells);
      zone_islands = islands;
    }

    const auto require_known_net = [&](const std::vector<std::string>& names,
                                       const char* flag) {
      for (const std::string& name : names) {
        bool found = false;
        for (std::size_t k = 1; k < board.net_names.size(); ++k)
          if (board.net_names[k] == name) {
            found = true;
            break;
          }
        if (!found)
          throw std::runtime_error(std::string(flag) + ": net '" + name +
                                   "' is not on this board");
      }
    };
    require_known_net(a.nets, "--nets");
    require_known_net(a.net_order, "--net-order");

    const auto layer_index_of = [&](const std::string& name) -> int {
      if (name == "F.Cu") return 0;
      if (name == "B.Cu") return parsed.board.layers - 1;
      if (name.size() > 5 && name.compare(0, 2, "In") == 0 &&
          name.compare(name.size() - 3, 3, ".Cu") == 0) {
        const int k = std::atoi(name.substr(2, name.size() - 5).c_str());
        if (k >= 1 && k <= parsed.board.layers - 2) return k;
      }
      throw std::runtime_error("--direction: '" + name + "' is not a copper layer of this board");
    };
    const auto net_id_of = [&](const std::string& name) -> std::uint32_t {
      for (std::uint32_t k = 1; k < board.net_names.size(); ++k)
        if (board.net_names[k] == name) return k;
      throw std::runtime_error("--net-region/--net-direction: net '" + name +
                               "' is not on this board");
    };
    const auto apply_direction_spec =
        [&](const std::string& spec, std::array<std::uint8_t, kMaxLayers>& target) {
          for (const std::string& part : split_char(spec, ';')) {
            if (part.empty()) continue;
            const auto colon = part.find(':');
            if (colon == std::string::npos) {
              target.fill(parse_directions(part));
              continue;
            }
            const std::uint8_t dirs = parse_directions(part.substr(colon + 1));
            for (const std::string& layer : split_char(part.substr(0, colon), ','))
              target[static_cast<std::size_t>(layer_index_of(layer))] = dirs;
          }
        };

    RouteOptions opt;
    const auto to_internal = [&](RouteRegion& r) {
      // Regions are written in the board file's coordinates.  Numeric shapes
      // are translated with the board; an EXPR keeps the offset so `x`/`y` are
      // still file coordinates.
      if (r.shape == RegionShape::Expr) {
        r.expr_dx = board.origin_x;
        r.expr_dy = board.origin_y;
        return;
      }
      r.x0 -= board.origin_x;
      r.x1 -= board.origin_x;
      r.cx -= board.origin_x;
      r.y0 -= board.origin_y;
      r.y1 -= board.origin_y;
      r.cy -= board.origin_y;
      for (Pt& p : r.poly) {
        p.x -= board.origin_x;
        p.y -= board.origin_y;
      }
    };
    for (const std::string& spec : a.regions) {
      RouteRegion r = parse_region(spec);
      to_internal(r);
      opt.regions.push_back(std::move(r));
    }
    for (const std::string& spec : a.net_regions) {
      const auto eq = spec.find('=');
      if (eq == std::string::npos)
        throw std::runtime_error("--net-region: expected NET=SHAPE;SHAPE in '" + spec + "'");
      const std::uint32_t net = net_id_of(trim_spaces(spec.substr(0, eq)));
      std::vector<RouteRegion> list;
      for (const std::string& shape : split_region_list(spec.substr(eq + 1)))
        if (!shape.empty()) {
          RouteRegion r = parse_region(shape);
          to_internal(r);
          list.push_back(std::move(r));
        }
      if (!list.empty()) opt.net_regions[net] = std::move(list);
    }
    for (const std::string& spec : a.direction) apply_direction_spec(spec, opt.layer_dirs);
    for (const std::string& spec : a.net_direction) {
      const auto eq = spec.find('=');
      if (eq == std::string::npos)
        throw std::runtime_error("--net-direction: expected NET=DIRS in '" + spec + "'");
      const std::uint32_t net = net_id_of(trim_spaces(spec.substr(0, eq)));
      auto dirs = opt.layer_dirs;
      apply_direction_spec(trim_spaces(spec.substr(eq + 1)), dirs);
      opt.net_layer_dirs[net] = dirs;
    }

    Rules rules;
    rules.grid = static_cast<nm>(std::llround(a.grid_mm * NM_PER_MM));
    rules.clearance = static_cast<nm>(std::llround(a.clearance_mm * NM_PER_MM));
    rules.via_anywhere = a.via_anywhere;
    rules.via_diameter = static_cast<nm>(std::llround(a.via_diameter_mm * NM_PER_MM));
    rules.via_drill = static_cast<nm>(std::llround(a.via_drill_mm * NM_PER_MM));
    rules.hole_to_hole = static_cast<nm>(std::llround(a.hole_to_hole_mm * NM_PER_MM));
    if (!a.copper_to_hole.empty()) {
      rules.copper_to_hole = parse_mm(a.copper_to_hole, "--copper-to-hole");
      if (rules.copper_to_hole < 0) throw std::invalid_argument("--copper-to-hole must be nonnegative");
    }
    rules.edge_clearance = static_cast<nm>(std::llround(a.edge_clearance_mm * NM_PER_MM));
    rules.track_width = static_cast<nm>(std::llround(a.track_width_mm * NM_PER_MM));

    opt.zones = std::move(zone_islands);
    opt.phase = a.phase;
    // The GND phase must never rip another net: the Python contract is
    // "nothing of another net is ripped", and kicad-cli showed 11 signal
    // tracks left dangling when it was allowed to.
    // The GND phase may rip, but only at a price that makes the router prefer a
    // detour: at the signals default (60, = 6 grid steps) it closed 8 GND
    // connections and broke 5 signal nets, so KiCad's total went 30 -> 31.  At
    // 600 the same phase closes 9 GND connections with no new violation
    // (unconnected 30 -> 28, violations 32 -> 32, measured after refill).
    // Measured policy: signals are additive (s17 34->30, bare 57->51,
    // 17-open 9->7, Hades signals 6 with no rips) and GND still needs ripping
    // (STM32 GND 0 vs 3 without it).  `--rip-signals` opts back into the old
    // destructive signal pass; `--no-rip` disables ripping everywhere.
    const bool phase_rips =
        a.phase == "gnd" ? !a.gnd_no_rip : a.rip_signals;
    opt.allow_rip = !a.no_rip && phase_rips;
    opt.allow_via = !a.no_via;
    for (const auto& name : a.rip_nets) opt.rip_nets.push_back(net_id_of(name));
    for (const auto& uuid : a.edit_copper) opt.edit_uids.push_back(object_id(uuid));
    for (const auto& entry : a.layer_costs) {
      const auto eq = entry.find('=');
      if (eq == std::string::npos) throw std::invalid_argument("--layer-cost expects LAYER=INTEGER");
      const int layer = layer_index_of(entry.substr(0, eq));
      opt.layer_costs[layer] = static_cast<std::uint16_t>(
          parse_unsigned(entry.substr(eq + 1), 1000, "--layer-cost"));
    }
    if (a.phase == "gnd" && !a.rip_pen_set) opt.rip_pen = 600;
    opt.only_nets = a.nets;
    opt.net_order = a.net_order;

    // --net-layers: "NAME=F.Cu,In1.Cu;NAME2=B.Cu".  Names are resolved against
    // this board; an unknown net or layer is a hard error so a typo cannot
    // silently leave a net unrestricted.
    for (const std::string& spec : a.net_layers) {
      std::size_t at = 0;
      while (at < spec.size()) {
        const std::size_t semi = spec.find(';', at);
        const std::string rule = spec.substr(at, semi == std::string::npos ? std::string::npos
                                                                          : semi - at);
        at = semi == std::string::npos ? spec.size() : semi + 1;
        const std::size_t eq = rule.find('=');
        if (eq == std::string::npos) throw std::runtime_error("--net-layers: missing '=' in " + rule);
        std::string name = rule.substr(0, eq);
        while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.pop_back();
        std::size_t b = 0;
        while (b < name.size() && (name[b] == ' ' || name[b] == '\t')) ++b;
        name = name.substr(b);

        std::uint32_t net_id = 0;
        for (std::uint32_t n = 1; n < parsed.board.net_names.size(); ++n)
          if (parsed.board.net_names[n] == name) { net_id = n; break; }
        if (net_id == 0) throw std::runtime_error("--net-layers: no net named '" + name + "'");

        unsigned mask = 0;
        std::string layers = rule.substr(eq + 1);
        std::size_t p = 0;
        while (p <= layers.size()) {
          const std::size_t comma = layers.find(',', p);
          std::string one = layers.substr(p, comma == std::string::npos ? std::string::npos
                                                                       : comma - p);
          p = comma == std::string::npos ? layers.size() + 1 : comma + 1;
          while (!one.empty() && (one.back() == ' ' || one.back() == '\t')) one.pop_back();
          std::size_t q = 0;
          while (q < one.size() && (one[q] == ' ' || one[q] == '\t')) ++q;
          one = one.substr(q);
          if (one.empty()) continue;
          int idx = -1;
          if (one == "*") {
            mask = (1u << parsed.board.layers) - 1u;
            continue;
          }
          if (one == "F.Cu") idx = 0;
          else if (one == "B.Cu") idx = parsed.board.layers - 1;
          else if (one.size() > 5 && one.compare(0, 2, "In") == 0 &&
                   one.compare(one.size() - 3, 3, ".Cu") == 0) {
            const int k = std::atoi(one.substr(2, one.size() - 5).c_str());
            if (k < 1 || k > parsed.board.layers - 2)
              throw std::runtime_error("--net-layers: '" + one +
                                       "' is not an inner layer of this " +
                                       std::to_string(parsed.board.layers) +
                                       "-layer board");
            idx = k;
          }
          else {
            char* end = nullptr;
            const long v = std::strtol(one.c_str(), &end, 10);
            if (end != nullptr && *end == '\0' && v >= 0 && v < parsed.board.layers)
              idx = static_cast<int>(v);
          }
          if (idx < 0 || idx >= parsed.board.layers)
            throw std::runtime_error("--net-layers: '" + one + "' is not a copper layer of this board");
          mask |= 1u << idx;
        }
        if (mask == 0) throw std::runtime_error("--net-layers: empty layer list for '" + name + "'");
        opt.net_layers.emplace_back(net_id, static_cast<std::uint8_t>(mask));
        if (a.verbose)
          std::fprintf(stderr, "net-layers: %s mask 0x%x\n", name.c_str(), mask);
      }
    }

    // --net-clearance "NAME=MM;NAME=MM" and --neckdown "NAME=W/C/LEN".  Names
    // are resolved against this board ("*" = every net); an unknown name is a
    // hard error so a typo cannot silently leave a net on the wrong rule.
    auto trim = [](std::string v) {
      std::size_t b = 0;
      while (b < v.size() && (v[b] == ' ' || v[b] == '\t')) ++b;
      std::size_t e = v.size();
      while (e > b && (v[e - 1] == ' ' || v[e - 1] == '\t')) --e;
      return v.substr(b, e - b);
    };
    auto resolve_net = [&](std::string name) -> std::uint32_t {
      name = trim(std::move(name));
      if (name == "*") return 0;
      for (std::uint32_t n = 1; n < parsed.board.net_names.size(); ++n)
        if (parsed.board.net_names[n] == name) return n;
      throw std::runtime_error("--net-clearance/--neckdown: no net named '" + name + "'");
    };
    auto each_rule = [](const std::string& spec, auto&& fn) {
      std::size_t at = 0;
      while (at < spec.size()) {
        const std::size_t semi = spec.find(';', at);
        fn(spec.substr(at, semi == std::string::npos ? std::string::npos : semi - at));
        at = semi == std::string::npos ? spec.size() : semi + 1;
      }
    };
    auto as_nm = [](double mm) { return static_cast<nm>(std::llround(mm * NM_PER_MM)); };

    for (const std::string& spec : a.net_clearance) {
      each_rule(spec, [&](const std::string& rule) {
        const std::size_t eq = rule.find('=');
        if (eq == std::string::npos)
          throw std::runtime_error("--net-clearance: missing '=' in '" + rule + "'");
        const std::uint32_t net = resolve_net(rule.substr(0, eq));
        const nm c = as_nm(std::atof(trim(rule.substr(eq + 1)).c_str()));
        if (c <= 0) throw std::runtime_error("--net-clearance: clearance must be positive");
        if (net == 0) {
          for (std::uint32_t n = 1; n < parsed.board.net_names.size(); ++n)
            opt.net_clearance.emplace_back(n, c);
        } else {
          opt.net_clearance.emplace_back(net, c);
        }
      });
    }
    for (const std::string& spec : a.neckdown) {
      each_rule(spec, [&](const std::string& rule) {
        const std::size_t eq = rule.find('=');
        if (eq == std::string::npos)
          throw std::runtime_error("--neckdown: missing '=' in '" + rule + "'");
        const std::uint32_t net = resolve_net(rule.substr(0, eq));
        std::string rest = trim(rule.substr(eq + 1));
        double v[3] = {0.0, 0.0, 0.0};
        for (int k = 0; k < 3; ++k) {
          const std::size_t slash = rest.find('/');
          const std::string one = trim(rest.substr(0, slash));
          v[k] = std::atof(one.c_str());
          rest = slash == std::string::npos ? std::string() : rest.substr(slash + 1);
        }
        if (v[0] <= 0 || v[1] <= 0 || v[2] <= 0)
          throw std::runtime_error("--neckdown: need WIDTH/CLEARANCE/LENGTH, all positive");
        opt.neckdown.push_back(RouteOptions::Neckdown{net, as_nm(v[0]), as_nm(v[1]),
                                                      as_nm(v[2])});
      });
    }
    // Existing copper has to carry the net value too, otherwise the raster and
    // the commit check would judge the net's own old tracks by the default.  A
    // pad's local override (mounting hole) wins when it asks for more.
    for (const auto& [net, c] : opt.net_clearance)
      for (auto& it : board.items)
        if (it.net == net && it.clearance < c) it.clearance = c;

    opt.fanout = a.fanout;
    opt.fanout_via = a.fanout_via && opt.allow_via;
    opt.fanout_width = a.fanout_width_mm > 0 ? as_nm(a.fanout_width_mm) : rules.track_width;
    opt.fanout_clearance = as_nm(a.fanout_clearance_mm);
    opt.fanout_length = as_nm(a.fanout_len_mm);
    opt.lns_rounds = std::max(0, a.lns);
    opt.pack_candidates = std::max(0, a.pack);
    opt.pack_nets = std::max(1, a.pack_nets);
    opt.pack_rounds = std::max(0, a.pack_rounds);
    opt.plan_rounds = a.plan || a.plan_topology ? std::max(1, a.plan_rounds) : 0;
    opt.plan_candidates = std::max(1, a.plan_candidates);
    opt.plan_nets = std::max(1, a.plan_nets);
    opt.plan_cegar = std::max(0, a.plan_cegar);
    opt.plan_time_s = std::max(0.0, a.plan_time);
    opt.plan_lambda = std::max(0.0, a.plan_lambda);
    opt.plan_legal_only = a.plan_legal_only;
    opt.plan_no_corridor = a.plan_no_corridor;
    opt.plan_corridor_only = a.plan_corridor_only;
    opt.plan_topology = a.plan_topology;
    opt.plan_connected = a.plan_connected;
    opt.protect_last_outlet = a.protect_last_outlet;
    opt.plan_strict_via = a.plan_strict_via;
    opt.plan_probe_out = a.plan_probe;

    // Widest explicit clearance on the board, for exact conflict queries.
    rules.clearance_reach = rules.clearance;
    for (const auto& [net, c] : opt.net_clearance)
      rules.clearance_reach = std::max(rules.clearance_reach, c);
    for (const auto& it : board.items)
      if (it.clearance > 0) rules.clearance_reach = std::max(rules.clearance_reach, it.clearance);
    if (a.verbose)
      std::fprintf(stderr, "clearance reach: %.3f mm\n",
                   static_cast<double>(rules.clearance_reach) / NM_PER_MM);

    opt.max_passes = a.passes;
    opt.stagnant_limit = a.stagnant;
    opt.time_budget_s = a.budget;
    opt.threads = a.threads;
    opt.batch = std::max(0, a.batch);
    opt.cycles = std::max(1, a.cycles);
    opt.pair_order = a.pair_order == "nearest" ? 1 : 0;
    opt.permissive_via = a.permissive_via;
    opt.hist_decay = a.hist_decay;
    opt.reorder_nets = a.reorder_nets;
    opt.partition = a.partition;
    opt.window_repair = a.window_repair;
    opt.via_cost = a.via_cost;
    opt.net_local_commit = a.net_local_commit;
    opt.repair_depth = a.repair_depth;
    opt.rip_pen = (a.phase == "gnd" && !a.rip_pen_set) ? 600u : a.rip_pen;
    opt.repair_budget = a.repair_budget;
    opt.stitch = !a.no_stitch;
    if (a.focused_field.has_value()) opt.focused_field = *a.focused_field;
    opt.stitch_source_proof = a.stitch_source_proof;
    opt.prune = !a.no_prune;
    opt.self_check = a.self_check;
    opt.field_extracted = a.field_extracted;
    set_gpu_min_area(a.gpu_min_area);
    opt.use_gpu = a.gpu && !a.no_gpu;  // CUDA backend is opt-in until it is wired end to end
    opt.verbose = a.verbose;
    opt.log = [&](const std::string& m) {
      if (!a.quiet) std::fprintf(stderr, "%s\n", m.c_str());
    };

    if (!a.topology_probe.empty()) {
      if (aliases(a.board, a.topology_probe))
        throw std::invalid_argument("topology probe report aliases the input board");
      const auto max_cells = a.topology_max_cells.empty() ? 0 :
          parse_unsigned(a.topology_max_cells, 1'000'000'000, "--topology-max-cells");
      const auto diagnosis = probe_topology(board, rules, opt, max_cells);
      std::ofstream report(a.topology_probe);
      report << diagnosis;
      report.close();
      if (!report) throw std::runtime_error("cannot write topology probe " + a.topology_probe);
      return 0;
    }

    if (!a.field.prefix.empty()) {
      if (!a.field_window.empty()) {
        const auto xy = split_commas(a.field_window);
        if (xy.size() != 4) throw std::invalid_argument("--field-window expects X0,Y0,X1,Y1");
        a.field.window = Rect{parse_mm(xy[0], "--field-window"), parse_mm(xy[1], "--field-window"),
                              parse_mm(xy[2], "--field-window"), parse_mm(xy[3], "--field-window")};
        if (!a.field.window.valid()) throw std::invalid_argument("--field-window is reversed");
      }
      if (!a.field_max_cost.empty()) a.field.max_cost = static_cast<std::uint32_t>(
          parse_unsigned(a.field_max_cost, kDistInf - 1, "--field-max-cost"));
      if (!a.field_max_cells.empty()) a.field.max_cells =
          parse_unsigned(a.field_max_cells, 100'000'000, "--field-max-cells");
      if (a.width_schedule != "single")
        throw std::invalid_argument("field probe requires one track width");
      write_field_probe(parsed, rules, opt, net_id_of(a.nets.front()), a.field);
      return 0;
    }

    if (!a.mixed_window.empty() || a.auto_refine) {
      for (const auto& path : {a.output, a.output + ".tmp", a.report})
        if (aliases(a.board, path))
          throw std::invalid_argument("mixed window output aliases the input");
      if (aliases(a.report, a.output) || aliases(a.report, a.output + ".tmp"))
        throw std::invalid_argument("mixed window report aliases the board output");
      const auto start = std::chrono::steady_clock::now();
      const auto net = net_id_of(a.nets.front());
      MixedRoute result;
      if (a.auto_refine) {
        result = route_auto_refine(board, rules, opt, net, a.fewest_turns);
      } else {
        const auto xy = split_commas(a.mixed_window);
        if (xy.size() != 4) throw std::invalid_argument("--mixed-window expects X0,Y0,X1,Y1");
        const Rect window{parse_mm(xy[0], "--mixed-window") - board.origin_x,
                          parse_mm(xy[1], "--mixed-window") - board.origin_y,
                          parse_mm(xy[2], "--mixed-window") - board.origin_x,
                          parse_mm(xy[3], "--mixed-window") - board.origin_y};
        result = route_mixed_window(board, rules, opt, net, window, a.fewest_turns);
      }
      const auto local = result.window;
      const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
      const bool found = result.result == "found";
      std::ofstream report(a.report);
      report << "{\n  \"schema\": \"openpda-mixed-route/1\", \"status\": " << json_string(result.result)
             << ",\n  \"automatic_window\": " << (a.auto_refine ? "true" : "false")
             << ",\n  \"coarse_grid_nm\": " << rules.grid << ", \"fine_grid_nm\": " << rules.grid / 2
             << ",\n  \"coarse_cells\": " << result.coarse_cells << ", \"fine_cells\": " << result.fine_cells
             << ",\n  \"coarse_settled\": " << result.coarse_settled << ", \"fine_settled\": " << result.fine_settled
             << ",\n  \"seconds\": " << seconds << ", \"track_cost\": " << result.tracks_cost
             << ", \"via_cost\": " << result.vias_cost
             << ",\n  \"turns\": " << result.turns << ", \"short_segments\": " << result.short_segments
             << ", \"turn_search_complete\": " << (result.turn_search_complete ? "true" : "false")
             << ",\n  \"window_nm\": [" << local.x0 + board.origin_x << ',' << local.y0 + board.origin_y
             << ',' << local.x1 + board.origin_x << ',' << local.y1 + board.origin_y << ']'
             << ",\n  \"seams\": [";
      for (std::size_t i = 0; i < result.seams.size(); ++i) {
        const auto [at, layer] = result.seams[i];
        report << (i ? "," : "") << "[" << at.x + board.origin_x << ',' << at.y + board.origin_y
               << ',' << json_string(copper_layer(layer, board.layers)) << "]";
      }
      report << "]\n}\n";
      report.close();
      if (!report) throw std::runtime_error("cannot write mixed window report " + a.report);
      if (!found) return 3;
      board.items.insert(board.items.end(), result.copper.begin(), result.copper.end());
      write_board(a.output, parsed);
      return 0;
    }

    if (!a.repair_group.empty()) {
      if (aliases(a.group_report, a.board) || aliases(a.group_report, a.repair_group))
        throw std::invalid_argument("repair group report aliases an input");
      if (!a.output.empty()) {
        for (const auto& path : {a.output, a.output + ".tmp"})
          if (aliases(path, a.board) || aliases(path, a.repair_group) || aliases(path, a.group_report))
            throw std::invalid_argument("repair group board output aliases an input or report");
      }
      if (!repair_group(parsed, rules, opt, a.repair_group, a.group_report,
                        !a.output.empty() && !a.group_comparison)) return 3;
      if (!a.output.empty()) write_board(a.output, parsed);
      return 0;
    }

    if (a.prune_only) {
      opt.prune_only = true;
      opt.max_passes = 0;
      opt.stitch = false;
      opt.fanout = false;
      opt.plan_rounds = opt.pack_candidates = opt.lns_rounds = 0;
      opt.window_repair = false;
      opt.cycles = 1;
      a.best_of = 1;
      a.width_schedule = "single";
    }

    const bool audit_scope = a.nets_set || a.prune_only || !a.protect_copper.empty() ||
                             !a.edit_copper.empty() || !a.rip_nets.empty();
    const std::vector<Item> originals = audit_scope && !a.report.empty() ? board.items
                                                                        : std::vector<Item>{};

    RouteStats stats;

    {
      // ---- variable trace width (A12) -------------------------------------
      // A net keeps the width its own copper already uses (that is the designed
      // class); a bare board falls back to a name heuristic so power and ground
      // get a wide trace and signals do not.  The classes are then routed one
      // width at a time, widest first, because the grid's clearances are built
      // from a single width: mixing widths inside one pass would have to assume
      // the widest everywhere and would give the narrow nets less room than the
      // single-width run.  `--width-schedule single` routes everything at
      // `rules.track_width` (the old behaviour) and is what the measurement
      // compares against.
      const nm w_min = static_cast<nm>(std::llround(a.width_signal_mm * NM_PER_MM));
      const nm w_max = static_cast<nm>(std::llround(a.width_power_mm * NM_PER_MM));

      auto is_power_name = [](const std::string& n) {
        static const char* keys[] = {"GND", "+5V", "5V", "VIN", "VCC", "3V3",
                                     "+3V3", "VBUS", "VUSB", "PWR", "VBAT"};
        for (const char* k : keys)
          if (n.find(k) != std::string::npos) return true;
        return false;
      };

      std::map<nm, std::vector<std::string>> classes;
      for (std::uint32_t n = 1; n < board.net_names.size(); ++n) {
        if (opt.phase == "gnd" ? board.net_names[n] != "GND" : board.net_names[n] == "GND")
          continue;
        if (!a.nets.empty() &&
            std::find(a.nets.begin(), a.nets.end(), board.net_names[n]) == a.nets.end())
          continue;
        std::vector<nm> seen;
        for (const auto& it : board.items)
          if (it.net == n && it.kind == Kind::Segment) seen.push_back(it.radius * 2);
        nm w = 0;
        if (!seen.empty()) {
          std::sort(seen.begin(), seen.end());
          w = seen[seen.size() / 2];  // the net's own median width
        } else {
          w = is_power_name(board.net_names[n]) ? w_max : w_min;
        }
        w = std::clamp<nm>(w, w_min, w_max);
        // Two classes only: the grid is rebuilt per class, so a third width
        // costs another whole pass loop for a handful of nets.  Anything at or
        // above the midpoint is a power trace.
        w = (w * 2 >= w_min + w_max) ? w_max : w_min;
        classes[w].push_back(board.net_names[n]);
      }

      if (a.width_schedule == "pass" && classes.size() > 1) {
        for (auto it = classes.rbegin(); it != classes.rend(); ++it) {
          rules.track_width = it->first;
          opt.only_nets = it->second;
          if (opt.verbose)
            std::fprintf(stderr, "width pass: %.3f mm on %zu net(s)\n",
                         static_cast<double>(it->first) / NM_PER_MM, it->second.size());
          const RouteStats part = route(board, rules, opt);
          stats.open_before += part.open_before;
          stats.open_after += part.open_after;
          stats.routes += part.routes;
          stats.ripped += part.ripped;
          stats.rollbacks += part.rollbacks;
          stats.fields += part.fields;
          stats.field_relaxations += part.field_relaxations;
          stats.pruned += part.pruned;
          stats.passes = std::max(stats.passes, part.passes);
          stats.seconds += part.seconds;
          // Every part is a separate route() call, so both the field CPU and
          // the stage timers are sums over them.
          stats.field_seconds += part.field_seconds;
          stats.precompute_seconds += part.precompute_seconds;
          stats.precomputed_fields += part.precomputed_fields;
          stats.wasted_fields += part.wasted_fields;
          stats.wasted_field_seconds += part.wasted_field_seconds;
          stats.sealed_fields += part.sealed_fields;
          stats.widened_fields_skipped += part.widened_fields_skipped;
          stats.build_seconds += part.build_seconds;
          stats.pass_seconds += part.pass_seconds;
          stats.stitch_seconds += part.stitch_seconds;
          stats.plan_seconds += part.plan_seconds;
          if (a.plan_topology) {
            stats.plan_candidates += part.plan_candidates;
            stats.plan_selected += part.plan_selected;
            stats.plan_ripped += part.plan_ripped;
            stats.plan_cegar += part.plan_cegar;
            stats.plan_conflicts += part.plan_conflicts;
            stats.plan_objective += part.plan_objective;
            stats.topology_corridors += part.topology_corridors;
            stats.topology_candidates += part.topology_candidates;
            stats.topology_connections += part.topology_connections;
            stats.topology_examined += part.topology_examined;
            stats.topology_classes += part.topology_classes;
            stats.topology_three_candidates += part.topology_three_candidates;
            stats.topology_exact_solves += part.topology_exact_solves;
            stats.topology_cross_pairs += part.topology_cross_pairs;
            stats.topology_branch_alternates += part.topology_branch_alternates;
            stats.topology_branch_unresolved += part.topology_branch_unresolved;
            stats.topology_outlet_loss += part.topology_outlet_loss;
            stats.topology_outlet_detour += part.topology_outlet_detour;
          }
          stats.pack_seconds += part.pack_seconds;
          stats.window_repair_seconds += part.window_repair_seconds;
          stats.lns_seconds += part.lns_seconds;
          stats.prune_seconds += part.prune_seconds;
          stats.cycles_seconds += part.cycles_seconds;
          stats.unroutable.insert(stats.unroutable.end(), part.unroutable.begin(),
                                  part.unroutable.end());
          if (stats.backend.empty()) stats.backend = part.backend;
        }
        opt.only_nets = a.nets;
      } else if (a.best_of > 1) {
        // Portfolio over search trajectories.  Every variant starts from the
        // same board and produces a complete legal board; the winner is picked
        // on (open, violations), so this can never be worse than variant 0.
        struct Variant {
          std::uint32_t rip;
          std::uint32_t via;
          double decay;
          bool reorder;
          int partition;
          int batch;
        };
        // `batch` changes the parallel schedule, which moves the result by up
        // to 3 connections on the four-layer board (t=7 -> 31 vs t=28 -> 34).
        static const Variant vars[] = {
            {600, 150, 1.00, false, 0, 0}, {300, 80, 0.85, true, 0, 7},
            {1200, 300, 0.85, false, 2, 14}, {60, 150, 1.00, true, 3, 4},
            {1000, 220, 0.90, false, 3, 0}, {400, 100, 0.80, true, 2, 7},
            {800, 150, 0.90, true, 0, 14}, {600, 60, 1.00, false, 4, 0},
        };
        const int nvar = std::clamp(a.best_of, 2, static_cast<int>(sizeof(vars) / sizeof(vars[0])));
        const double var_budget = std::max(5.0, opt.time_budget_s / static_cast<double>(nvar));
        Board best_board;
        RouteStats best_stats;
        long best_viol = 0;
        bool have = false;
        for (int i = 0; i < nvar; ++i) {
          Board tmp = board;
          RouteOptions v = opt;
          const Variant& x = vars[i];
          v.rip_pen = x.rip;
          v.via_cost = x.via;
          v.hist_decay = x.decay;
          v.reorder_nets = x.reorder;
          v.partition = x.partition;
          v.batch = a.batch > 0 ? a.batch : x.batch;
          v.time_budget_s = var_budget;
          RouteStats s1 = route(tmp, rules, v);
          std::vector<std::pair<std::uint32_t, std::uint32_t>> bad;
          geom::violations(tmp.items, rules.clearance, bad);
          const long viol = static_cast<long>(bad.size());
          if (a.verbose)
            std::fprintf(stderr, "best-of: variant %d open %d violations %ld\n", i,
                         s1.open_after, static_cast<long>(viol));
          if (!have || s1.open_after < best_stats.open_after ||
              (s1.open_after == best_stats.open_after && viol < best_viol)) {
            have = true;
            best_board = std::move(tmp);
            best_stats = s1;
            best_viol = viol;
          }
        }
        board = std::move(best_board);
        stats = best_stats;
        if (a.verbose)
          std::fprintf(stderr, "best-of: winner open %d violations %ld\n", stats.open_after,
                       best_viol);
      } else {
        stats = route(board, rules, opt);
      }
    }

    // Independent legality gate: the router never writes a board it cannot
    // defend with exact geometry.  Only pairs involving copper created by this
    // run count; inherited copper below the target is reported separately.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> all_pairs;
    geom::violations(board.items, rules.clearance, all_pairs);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> bad;
    int inherited = 0;
    for (const auto& pair : all_pairs) {
      if (board.items[pair.first].legacy && board.items[pair.second].legacy)
        ++inherited;
      else
        bad.push_back(pair);
    }
    int edge_bad = 0;
    for (const auto& it : board.items) {
      if (it.fixed() || it.legacy) continue;
      if (!geom::outline_clear(it, board.outlines, board.width, board.height,
                               rules.edge_clearance))
        ++edge_bad;
    }
    // Hole-to-hole is not part of `geom::violations` (it is a drill rule, not a
    // copper-clearance rule), so the final gate checks it independently.  The
    // router's commit paths check it, but plan/pack/relayer batches are built
    // from several pieces at once and deserve the independent check.
    int hole_bad = 0;
    for (std::size_t i = 0; i < board.items.size(); ++i) {
      const Item& hole_a = board.items[i];
      if (hole_a.drill <= 0) continue;
      for (std::size_t j = i + 1; j < board.items.size(); ++j) {
        const Item& hole_b = board.items[j];
        if (hole_b.drill <= 0) continue;
        // Inherited geometry is not the router's to fix: the input board may
        // already contain a mounting hole pair inside the requested rule.
        if (hole_a.legacy && hole_b.legacy) continue;
        if (!geom::drills_clear(hole_a, hole_b, rules.hole_to_hole)) {
          ++hole_bad;
          if (hole_bad <= 8)
            std::fprintf(stderr,
                         "  hole-to-hole: net %s drill %.3f at (%.3f, %.3f) vs net %s "
                         "drill %.3f at (%.3f, %.3f)\n",
                         board.net_names[hole_a.net].c_str(),
                         static_cast<double>(hole_a.drill) / NM_PER_MM,
                         static_cast<double>(hole_a.a.x) / NM_PER_MM,
                         static_cast<double>(hole_a.a.y) / NM_PER_MM,
                         board.net_names[hole_b.net].c_str(),
                         static_cast<double>(hole_b.drill) / NM_PER_MM,
                         static_cast<double>(hole_b.a.x) / NM_PER_MM,
                         static_cast<double>(hole_b.a.y) / NM_PER_MM);
        }
      }
    }

    std::vector<std::string> npth_details;
    if (rules.copper_to_hole > 0) {
      for (std::size_t h = 0; h < board.pad_ids.size(); ++h) {
        const Item& hole = board.items[h];
        if (!hole.npth) continue;
        for (const Item& it : board.items) {
          if (it.kind == Kind::Pad || it.uid || geom::copper_hole_clear(it, hole, rules.copper_to_hole))
            continue;
          std::ostringstream detail;
          detail << "{\"hole_uuid\":" << json_string(board.pad_ids[h].uuid)
                 << ",\"hole_endpoint\":" << json_string(board.pad_ids[h].endpoint)
                 << ",\"net\":" << json_string(board.net_names[it.net])
                 << ",\"layer_mask\":" << unsigned(it.layer_mask)
                 << ",\"clearance_nm\":" << std::llround(geom::clearance(it, geom::drill_shape(hole)))
                 << ",\"start_nm\":[" << it.a.x + board.origin_x << ',' << it.a.y + board.origin_y
                 << "],\"end_nm\":[" << it.b.x + board.origin_x << ',' << it.b.y + board.origin_y << "]}";
          npth_details.push_back(detail.str());
        }
      }
    }

    int added_tracks = 0, added_vias = 0, deleted = 0;
    for (const auto& it : board.items) {
      if (it.legacy) continue;
      if (it.kind == Kind::Via) ++added_vias;
      else ++added_tracks;
    }
    {
      std::vector<std::uint32_t> kept;
      for (const auto& it : board.items)
        if (it.uid) kept.push_back(it.uid);
      std::sort(kept.begin(), kept.end());
      const auto distinct = static_cast<int>(std::unique(kept.begin(), kept.end()) - kept.begin());
      deleted = static_cast<int>(parsed.spans.size()) - distinct;
    }

    const std::string edits = originals.empty() ? std::string{} : copper_edits(parsed, originals, board.items);
    if (!bad.empty() || edge_bad > 0 || hole_bad > 0 || !npth_details.empty()) {
      if (a.report.size())
        write_json(a.report, stats, a, deleted, added_tracks, added_vias,
                   static_cast<int>(bad.size()), edge_bad, hole_bad, inherited, stats.backend, npth_details, edits);
      std::fprintf(stderr, "refusing to write: %zu clearance, %d edge, %d hole and %zu copper-to-hole violation(s)\n",
                   bad.size(), edge_bad, hole_bad, npth_details.size());
      for (std::size_t i = 0; i < bad.size() && i < 8; ++i) {
        const auto& x = board.items[bad[i].first];
        const auto& y = board.items[bad[i].second];
        std::fprintf(stderr, "  %s vs %s at (%.3f, %.3f)\n",
                     board.net_names[x.net].c_str(), board.net_names[y.net].c_str(),
                     static_cast<double>(x.a.x) / NM_PER_MM,
                     static_cast<double>(x.a.y) / NM_PER_MM);
      }
      return 3;
    }

    // A relaxed neckdown / net clearance is only legal in KiCad when a custom
    // rule says so; emit exactly the rules we routed to.  One rule per net,
    // both constraints, so DRC and the router agree on the same numbers.
    if (!a.dru_out.empty()) {
      std::ofstream dru(a.dru_out);
      if (!dru) throw std::runtime_error("cannot write " + a.dru_out);
      dru << "(version 1)\n";
      for (std::uint32_t n = 1; n < board.net_names.size(); ++n) {
        nm width = 0, clear = 0;
        for (const auto& nd : opt.neckdown)
          if (nd.net == n || nd.net == 0) {
            width = width == 0 ? nd.width : std::min(width, nd.width);
            clear = std::max(clear, nd.clearance);
          }
        for (const auto& [cn, c] : opt.net_clearance)
          if (cn == n) clear = std::max(clear, c);
        if (width == 0 && clear == 0) continue;
        std::string name = board.net_names[n];
        for (std::size_t at = 0; (at = name.find('\'', at)) != std::string::npos; at += 2)
          name.insert(at, "\\");
        dru << "(rule \"openpda " << name << "\"\n";
        if (width > 0)
          dru << "  (constraint track_width (min "
              << static_cast<double>(width) / NM_PER_MM << "))\n";
        if (clear > 0)
          dru << "  (constraint clearance (min " << static_cast<double>(clear) / NM_PER_MM
              << "))\n";
        dru << "  (condition \"A.NetName == '" << name << "'\"))\n";
      }
      if (a.verbose) std::fprintf(stderr, "wrote custom rules: %s\n", a.dru_out.c_str());
    }

    write_board(a.output, parsed);
    if (a.report.size())
      write_json(a.report, stats, a, deleted, added_tracks, added_vias,
                 static_cast<int>(bad.size()), edge_bad, hole_bad, inherited, stats.backend, npth_details, edits);

    std::printf(
        "{\"phase\": \"%s\", \"open_before_total\": %d, \"open_after_total\": %d, "
        "\"routes\": %llu, \"ripped_items\": %llu, \"seconds\": %.2f, "
        "\"passes\": %d, \"backend\": \"%s\"}\n",
        a.phase.c_str(), stats.open_before, stats.open_after,
        static_cast<unsigned long long>(stats.routes),
        static_cast<unsigned long long>(stats.ripped), stats.seconds, stats.passes,
        stats.backend.c_str());
    return 0;
  } catch (const std::invalid_argument& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "fatal: %s\n", e.what());
    return 1;
  }
}


