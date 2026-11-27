// The routing driver: passes, net order, rip-up, incumbent, pruning.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "openpda/core.hpp"
#include "openpda/field.hpp"
#include "openpda/region.hpp"

namespace openpda {

struct RouteOptions {
  std::string phase = "signals";     ///< "signals" | "gnd"
  std::vector<std::string> only_nets;///< empty = every net of the phase
  std::vector<std::uint32_t> rip_nets;///< explicit additional nets allowed to yield
  std::vector<std::uint32_t> edit_uids;///< when non-empty, restrict edits to these original objects
  bool prune_only = false;          ///< explicit cleanup of all nets, or the selected scope
  /// Purpose-based routing order: these nets are routed first, in this order;
  /// the rest keep the difficulty order.  Unlike `only_nets` it does not split
  /// the run into phases, so one grid and one congestion history are shared.
  std::vector<std::string> net_order;
  int max_passes = 30;
  /// Stop after this many consecutive passes without improvement.
  int stagnant_limit = 3;
  /// Keep a commit that closed a connection on *this* net even when the
  /// rip it needed raised the total open count.  The pass-level incumbent
  /// still restores the best board, so this only changes which intermediate
  /// states a pass is allowed to explore.
  bool net_local_commit = false;
  /// How deep a repair may recurse: a victim may cut another net, and
  /// that one must be revived too (Python's `connect(net, depth)`).
  /// 0 = only free bridges (the old behaviour), 2 = Python's default.
  int repair_depth = 1;
  /// Total number of repairs one commit may perform, so a pathological
  /// cut cannot explode into an unbounded search.
  int repair_budget = 24;
  /// Try a free (no-rip) bridge for every net that is still open once
  /// the pass loop has stalled.  Closes short leftovers the guard could
  /// not accept as a commit.
  bool stitch = true;
  bool focused_field = false;  ///< Certify smaller CPU windows for immediate traceback.
  bool stitch_source_proof = false;
  /// Remove dangling stubs and idle vias after the passes.  Connectivity
  /// neutral by construction, but a bug here silently costs connections, so it
  /// can be switched off to tell the two apart.
  bool prune = true;
  /// Run the extracted field routine alongside the inline one and report any
  /// disagreement.  Purely diagnostic: the inline result is still the one used.
  bool self_check = false;
  /// Diagnostic: drive the ladder through `compute_net_field` instead of the
  /// inline copy.  This is the configuration that crashed intermittently at
  /// -O2 before the crash was understood; kept so ASan can reproduce it.
  bool field_extracted = false;
  double time_budget_s = 1800.0;
  std::uint32_t rip_pen = 60;        ///< base rip penalty, in cost units
  std::uint32_t via_cost = kCostVia;
  std::array<std::uint16_t, kMaxLayers> layer_costs = kUnitLayerCosts;
  /// Multiply the congestion history by this at the start of every pass after
  /// the first.  1.0 keeps the old monotone behaviour; 0.85 lets a cell that
  /// was contested early become usable again (PathFinder/TritonRoute decay).
  double hist_decay = 1.0;
  /// Re-sort the nets at the start of every pass by their remaining open count
  /// (descending), instead of keeping the static difficulty order.
  bool reorder_nets = false;
  /// Split the board into N x N tiles and route nets that live entirely inside
  /// one tile first, grouped by tile, before the cross-tile nets.  A proxy for
  /// "route each functional block locally first"; 0 disables it.
  int partition = 0;
  /// After the pass loop, for each still-open net: repair inside its own
  /// bounding box + 2 mm, ripping the blockers and reviving the victims
  /// recursively.  Kept only when the board score improves (NTHU-style window
  /// rip-up, gated so it can never make the board worse).
  bool window_repair = false;
  /// Per-net clearance (net id, nm).  A net absent from this list uses
  /// `Rules::clearance`.  The requirement of a pair is the larger of the two
  /// explicit values, so a net can only be *stricter* than the board default;
  /// set the board default to the tightest class and raise it per net.
  std::vector<std::pair<std::uint32_t, nm>> net_clearance;
  /// Per-net neckdown: within `length` of one of the net's own pads the trace
  /// uses `width` / `clearance` instead of the net values.  Length 0 disables
  /// it.  This is the escape rule a fine-pitch part needs; nothing is applied
  /// unless the caller asks for it by net.
  struct Neckdown {
    std::uint32_t net = 0;
    nm width = 0;
    nm clearance = 0;
    nm length = 0;
  };
  std::vector<Neckdown> neckdown;
  /// Pre-route one short escape stub from every SMD pad of the selected nets
  /// whose pad has no copper yet.  Gives a dense pad field an exit point away
  /// from the pad before the main pass competes for the area.
  bool fanout = false;
  nm fanout_width = 150'000;      ///< stub width (neckdown class)
  nm fanout_clearance = 0;        ///< clearance owed by the stub (0 = default)
  nm fanout_length = 400'000;     ///< stub length from the pad centre
  /// Put a via at the end of each escape stub when it fits, so an SMD pad
  /// is reachable from every layer before the main pass starts.
  bool fanout_via = false;
  int lns_rounds = 0;             ///< net-level ruin & recreate rounds (0 = off)
  /// Candidate-path packing: for every net that still has opens, generate up to
  /// this many alternative paths, pick a mutually compatible subset and commit
  /// it atomically (ripping the blockers once, then repairing the victims).
  /// 0 = off; 2..6 is the useful range.
  int pack_candidates = 0;
  /// Caps for the packing stage: nets examined per round, and rounds.
  int pack_nets = 32;
  int pack_rounds = 2;
  /// Global planning stage (PLAN_GLOBAL.md).  Coarse corridor/layer
  /// assignment, K candidate paths per failing connection, exact selection, and
  /// a CEGAR repair loop.  0 rounds = off.
  int plan_rounds = 0;
  int plan_candidates = 4;     ///< variants generated per failing connection
  int plan_nets = 32;          ///< failing connections examined per round
  int plan_cegar = 6;          ///< re-solve attempts after a failed commit
  double plan_time_s = 30.0;   ///< wall-clock budget for the whole stage
  double plan_lambda = 0.6;    ///< price of one ripped existing item
  bool plan_legal_only = false;///< only non-destructive candidates
  bool plan_no_corridor = false;///< diagnostic: full-board candidates only
  bool plan_corridor_only = false;///< diagnostic: portal corridors only
  bool plan_topology = false;   ///< search distinct obstacle and layer corridors
  bool plan_connected = false;  ///< require a path through tile-local components
  bool protect_last_outlet = false;  ///< preserve top-side escapes from adjacent unresolved pads
  /// Candidate generation may place a via on foreign *soft* copper, because a
  /// candidate is exact-scanned before it is ever committed: the scan either
  /// rips that copper or drops the candidate.  This is not used by the pass
  /// loop, whose vias must stay conservative.
  bool plan_strict_via = false;
  /// When non-empty, the stage does not commit anything and writes a JSON
  /// classification of every failing connection (legal / ripped / blocked).
  std::string plan_probe_out;
  /// Internal: a nested `route()` call must not start its own planner.
  bool no_plan = false;
  /// Internal: true while a nested `route()` call is doing LNS repair, so the
  /// nested call cannot start its own LNS recursion.
  bool no_lns = false;
  /// Nets to place at the front of the routing order (LNS ruin set).
  std::vector<std::uint32_t> first_nets;
  int threads = 0;                   ///< 0 = hardware_concurrency
  /// Nets per parallel field batch.  The batch is the unit of "simultaneous
  /// move": its members see one grid, then commit one by one.  Different
  /// batches explore different schedules, so this is a quality knob as well as
  /// a scheduling one.  0 = `threads`.
  int batch = 0;
  /// Outer passes -> prune -> passes cycles.  1 = the old single pass loop.
  /// The manual chain measured 57 -> 44 -> 32 -> 27 on the four-layer board;
  /// this automates it.  Every cycle is kept only if it reduces the open count.
  int cycles = 1;
  /// Which cluster the pass loop connects first: 0 = smallest (historical),
  /// 1 = the cluster with the nearest other cluster (cheapest connection first).
  int pair_order = 0;
  bool use_gpu = true;
  bool allow_rip = true;
  bool allow_via = true;
  /// Relax the via mask in the main search (see FieldSpec::permissive_via).
  bool permissive_via = false;
  /// Optional per-net layer restriction: (net id, mask of allowed layers).
  /// Built from `--net-layers`; a net absent from this list may use every
  /// layer.  Nothing is hard-coded: the mapping is pure configuration.
  std::vector<std::pair<std::uint32_t, std::uint8_t>> net_layers;
  /// Global routing regions (union).  Empty = the whole board.  A net with an
  /// entry in `net_regions` uses those instead of the global set.
  std::vector<RouteRegion> regions;
  std::unordered_map<std::uint32_t, std::vector<RouteRegion>> net_regions;
  /// Per-layer move-direction masks (bit d = 45-degree direction d).  A move
  /// along a disallowed direction is not offered to the field or the traceback;
  /// vias/layer changes are always allowed.  Default: all eight directions.
  std::array<std::uint8_t, kMaxLayers> layer_dirs = [] {
    std::array<std::uint8_t, kMaxLayers> a{};
    a.fill(kAllDirections);
    return a;
  }();
  /// Per-net override of `layer_dirs`; only the layers present are replaced.
  std::unordered_map<std::uint32_t, std::array<std::uint8_t, kMaxLayers>> net_layer_dirs;
  /// Copper pour islands of this net, used as connection targets.
  std::vector<ZoneIsland> zones;
  bool verbose = false;
  std::function<void(const std::string&)> log;
};

struct RouteStats {
  int open_before = 0;
  int open_after = 0;
  std::uint64_t routes = 0;
  std::uint64_t ripped = 0;
  std::uint64_t rollbacks = 0;
  std::uint64_t fields = 0;
  std::uint64_t field_relaxations = 0;
  std::uint64_t search_capped = 0;
  std::uint64_t search_exhausted = 0;
  std::uint64_t pruned = 0;
  std::uint64_t self_check_mismatch = 0;
  /// Global planner counters.  `plan_seconds` is the plan *stage* wall time
  /// (steady_clock), nested cycle sub-runs included, so it doubles as the
  /// `plan` stage timer in the report.
  std::uint64_t plan_candidates = 0;
  std::uint64_t plan_selected = 0;
  std::uint64_t plan_ripped = 0;
  std::uint64_t plan_cegar = 0;
  std::uint64_t plan_conflicts = 0;
  double plan_seconds = 0.0;
  double plan_objective = 0.0;  ///< last selection's value (connections - rips - vias)
  std::uint64_t topology_corridors = 0;
  std::uint64_t topology_candidates = 0;
  std::uint64_t topology_connections = 0;
  std::uint64_t topology_examined = 0;
  std::uint64_t topology_classes = 0;
  std::uint64_t topology_three_candidates = 0;
  std::uint64_t topology_exact_solves = 0;
  std::uint64_t topology_cross_pairs = 0;
  std::uint64_t topology_branch_alternates = 0;
  std::uint64_t topology_branch_unresolved = 0;
  std::uint64_t topology_outlet_loss = 0;
  std::uint64_t topology_outlet_detour = 0;
  int passes = 0;
  /// Total wall time of this `route()` call, nested cycle sub-runs included.
  double seconds = 0.0;
  /// Total field compute-seconds: every `compute_field` call this run paid for,
  /// consumed or discarded, summed over worker threads.  This is the time
  /// inside the field backend (CPU search or GPU dispatch), not wall time, so
  /// on a parallel batch it can exceed `seconds`.  It includes the fields
  /// precomputed for the batch and then never consumed (their share is also
  /// reported by `wasted_field_seconds`, a subset of this number) and the
  /// nested cycle sub-runs.  Old numbers measured only consumed precomputed
  /// fields, so they are not comparable.
  double field_seconds = 0.0;
  /// Escalation levels computed by the parallel precompute phase, whether or
  /// not the serial consumer used them.  `fields` stays "levels consumed".
  std::uint64_t precomputed_fields = 0;
  /// Escalation levels computed by precompute whose field the serial loop never
  /// consumed (net ripped/skipped, source already proven, deadline, duplicate
  /// key, or left in the pass map when the pass ended).
  std::uint64_t wasted_fields = 0;
  /// Their `FieldStats::ms`, summed over worker threads.  Subset of
  /// `field_seconds`.
  double wasted_field_seconds = 0.0;
  /// B2: exhausted level-0 fields whose backend certified the component as
  /// sealed (no reachable cell on an artificial window edge), so the ladder
  /// stopped after level 0.  Counted where the field was computed (precompute
  /// batch or inline), whether or not a precomputed field was later consumed.
  std::uint64_t sealed_fields = 0;
  /// Escalation levels not computed because of that certificate: level 1
  /// always, level 2 when the level-1 window would not already have covered
  /// the board (the old `covered` rule).  This is removed work, i.e. a field
  /// count, not a count of routes or nets.
  std::uint64_t widened_fields_skipped = 0;
  // Wall-clock stage timers (steady_clock).  Each is the total time spent in
  // that stage across the whole call tree: a nested `--cycles` sub-run's stages
  // are summed into these same fields.  The non-cyclic stages therefore
  // partition `seconds` (build + pass + stitch + plan + pack + window_repair +
  // lns + prune, plus the report's `unaccounted` residual).  `cycles_seconds`
  // is the wall of the direct nested `route()` calls made by this call; it is a
  // subset of that partition, not an additional term, and it is not summed from
  // the child (the parent's own timer already covers the whole nested call).
  // `precompute_seconds` is nested inside `pass_seconds`.
  double build_seconds = 0.0;          ///< initial grid/index/clusters
  double pass_seconds = 0.0;           ///< the pass loop (contains precompute)
  double precompute_seconds = 0.0;     ///< wall inside the parallel batch calls
  double stitch_seconds = 0.0;
  double pack_seconds = 0.0;
  double window_repair_seconds = 0.0;
  double lns_seconds = 0.0;
  double prune_seconds = 0.0;
  double cycles_seconds = 0.0;
  bool used_gpu = false;
  std::string backend;
  std::vector<std::pair<std::string, int>> open_before_by_net;
  std::vector<std::pair<std::string, int>> open_after_by_net;
  std::vector<std::string> unroutable;
};

/// Mutates `board.items`: ripped legacy items disappear, new tracks and vias
/// are appended with `legacy == false`.  Throws std::runtime_error on a
/// configuration the router cannot honour.
RouteStats route(Board& board, const Rules& rules, const RouteOptions& options);

enum class ProbeCell : std::uint8_t { Unreachable, Distance, Pending, Overflow, Fixed, Masked, Soft };

struct ProbeBlocker {
  std::uint32_t item = 0;
  Pt at{};
  int layer = 0;
  bool via = false;
  bool protected_copper = false;
  std::vector<std::uint32_t> branch;
  std::vector<std::string> boundary_pads;
  std::vector<std::string> affected_pads;
  std::uint64_t lost_pad_pairs = 0;
  double branch_mm = 0;
  double branch_price = 0;
  bool branch_protected = false;
};

struct FieldProbe {
  Rect window{1, 1, 0, 0};     ///< internal board coordinates
  int x0 = 0, y0 = 0, width = 0, height = 0;
  std::vector<ProbeCell> state; ///< window-local, layer-major
  std::vector<std::uint32_t> costs;
  std::vector<std::uint8_t> marks; ///< bit 0 seed, bit 1 source, bit 2 via, bit 3 source frontier
  std::vector<std::string> clusters;
  std::string target, source;
  std::vector<ProbeBlocker> blockers;
  std::uint64_t frontier_cells = 0;
  std::uint32_t source_cost = kDistInf;
  std::uint8_t layers = 0;
  std::array<std::uint8_t, kMaxLayers> directions{};
  FieldStats stats;
  bool source_capped = false;
  bool source_in_window = false;
  bool source_overflow = false;
};

[[nodiscard]] FieldProbe probe_field(const Board& board, const Rules& rules,
                                     const RouteOptions& options, std::uint32_t net,
                                     const std::string& target, const std::string& source,
                                     Rect window, std::uint64_t max_cells);

/// Read-only residual diagnosis in the configured routing raster.
[[nodiscard]] std::string probe_topology(const Board& board, const Rules& rules,
                                        const RouteOptions& options, std::uint64_t max_cells);

/// Check that the candidate preserves the original pad and pour reachability.
[[nodiscard]] bool preserves_connections(const Board& original, const Board& candidate,
                                         const Rules& rules, const RouteOptions& options,
                                         std::span<const std::uint32_t> nets, bool* improved = nullptr);

/// C4: the incumbent's comparand.  `open` is the first key, which is why the
/// pass loop may record only the open count of a better snapshot mid-pass and
/// defer the rest of the score to the pass boundary.
struct Score {
  int open = 0;
  int violations = 0;
  int vias = 0;
  nm length = 0;
  friend bool operator<(const Score& a, const Score& b) {
    if (a.open != b.open) return a.open < b.open;
    if (a.violations != b.violations) return a.violations < b.violations;
    if (a.vias != b.vias) return a.vias < b.vias;
    return a.length < b.length;
  }
};

/// Everything in `Score` except `open`, computed from an item list alone:
/// router-created clearance violations (inherited copper is not ours to score),
/// via count and track length.  `open` needs the board's cluster cache, so the
/// caller fills it in.  `route()` uses this to re-derive the score of a recorded
/// incumbent snapshot instead of paying a `geom::violations` sweep on every
/// improving commit; exposing it lets a test pin that a snapshot is enough.
[[nodiscard]] Score score_items(std::span<const Item> items, nm clearance);

/// Connectivity check used by the report and the tests.
int open_connections(const Board& board, const Rules& rules, std::uint32_t net,
                     std::vector<std::vector<std::uint32_t>>* clusters = nullptr);

namespace detail {

/// Internal validation hook for the router's spatial index (`ItemIndex`).
/// Compares the append-only implementation against a literal copy of the old
/// sparse-map algorithm over random query boxes, and repeats the comparison
/// after an append-only update and after a sparse fallback.  Returns true when
/// every candidate list matches in content and order.  Used by
/// `tests/test_router.cpp`; not part of the routing API.
[[nodiscard]] bool item_index_self_check();

/// Internal validation hook for `ItemIndex`'s per-item `cells_of_item` cache.
/// Compares every item (tracks on both layers, pads, vias, a rotated pad and a
/// large pad) against a direct scan, then repeats after an append-only update
/// and after a full rebuild that moves an item.  Returns true when every cell
/// list is byte-for-byte identical in content and order.
[[nodiscard]] bool cells_cache_self_check();

}  // namespace detail

}  // namespace openpda
