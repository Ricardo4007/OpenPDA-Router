// Exact cost-to-go field.
//
// Instead of running A* per connection, we compute the exact shortest-path
// distance from the whole target cluster to every cell of the board.  On a grid
// this is a multi-source Dijkstra; on the GPU it is delta-stepping.  The board
// is small enough (2 x 1.17 M cells at 0.05 mm) that the whole field costs less
// than the A* frontier it replaces, and a field makes the search exact rather
// than heuristic.
//
// Cost model, in "tenths of a cell":
//   * entering a cell of another net: + rip_pen (+ hist[cell])
//   * a layer change:                + via_cost
//   * a cell flagged fixed:          impassable
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "openpda/raster.hpp"

namespace openpda {

inline constexpr std::uint32_t kDistInf = 0xFFFFFFFFu;

enum class FieldCell : std::uint8_t { Unseen, Settled, OverflowQueued, Overflow };

struct FieldLimit {
  std::span<FieldCell> state;
  std::uint64_t max_settled = 0;  ///< zero = no cell cap
  std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
};

inline constexpr std::array<std::uint16_t, kMaxLayers> kUnitLayerCosts{1, 1, 1, 1, 1, 1, 1, 1};

struct FieldSpec {
  const Grid* grid = nullptr;
  std::uint8_t net = 0;            ///< the net being routed; its own copper is free
  std::uint32_t rip_pen = 0;       ///< penalty for entering another net's copper
  std::uint32_t via_cost = kCostVia;
  bool allow_via = true;
  /// When false, another net's copper is *impassable* rather than
  /// expensive.  A huge rip_pen does not work: the penalty saturates
  /// `dist` at kDistInf and every path reads as unreachable.
  bool allow_rip = true;
  /// Bit k set = layer k may carry this net's copper.  Default: every layer.
  /// Set from `--net-layers` (see RouteOptions::net_layers); nothing binds a
  /// net to a layer unless the caller asks for it.
  std::uint8_t allowed_layers = 0xFF;
  /// Relax the conservative via mask: a via is then allowed wherever the cell is
  /// free or holds *rippable* foreign copper, instead of being forbidden near any
  /// copper.  Only the repair pass sets this; the main search keeps the
  /// conservative mask, which is what stops it inventing vias the commit check
  /// will reject.
  bool permissive_via = false;
  /// Optional per-fine-cell mask (L*N bytes, 1 = usable), e.g. a corridor from
  /// the coarse planner.  A zero cell is unreachable; the GPU backend declines
  /// such a field so the CPU path applies it.  `nullptr` = whole board.
  const std::uint8_t* allow = nullptr;
  /// Optional N-byte mask of permitted via sites, used by coarse topology.
  const std::uint8_t* via_allow = nullptr;
  /// Restrict the computation to this rectangle (clamped to the board).  The
  /// default is deliberately degenerate-invalid: a zero-sized rectangle is a
  /// legitimate 1-cell window, so it cannot be used as the "whole board" mark.
  Rect window{1, 1, 0, 0};
  /// Per-layer 45-degree move mask; bit d set = direction d is offered.  A via
  /// is a layer change (dx=dy=0) and is always offered.  Default: all eight.
  std::array<std::uint8_t, kMaxLayers> layer_dirs = [] {
    std::array<std::uint8_t, kMaxLayers> a{};
    a.fill(0xFF);
    return a;
  }();
  /// Optional cells of the source cluster.  When non-empty, the CPU backend
  /// stops as soon as the heap cannot contain a cell closer than the best
  /// source cell it has already reached.  The partial field is exact for every
  /// cell at or below that distance; the caller still scans its own source list
  /// for the minimum, so the chosen cell and the trace-back are unchanged.
  /// Empty means "compute the full field" (the GPU backend always does).
  std::span<const std::int32_t> sources;
  std::array<std::uint16_t, kMaxLayers> layer_costs = kUnitLayerCosts;
  FieldLimit* diagnostics = nullptr;
};

struct FieldStats {
  std::uint64_t relaxations = 0;
  double ms = 0.0;
  bool gpu = false;
  bool early_stopped = false;   ///< CPU stopped at the best source cell
  std::uint32_t stop_distance = kDistInf;  ///< that cell's distance
  const char* backend = "cpu";
  /// B2 sealed-window certificate, computed by both backends from the returned
  /// `dist` (so they cannot disagree).  `exhausted` means the search ran to
  /// completion over the whole window without reaching a source cell, every
  /// source cell lies inside the window, and no passable target outside it
  /// could be seeded by a wider window.  A wider window could then only grow
  /// the component through an artificial edge (see the next flag).
  bool exhausted = false;
  /// The reachable set has a cell on an *artificial* window edge (an edge
  /// strictly inside the board), so widening the window can still add cells.
  /// Only meaningful when `exhausted` is true.
  bool touches_artificial_edge = false;
  /// `exhausted && !touches_artificial_edge`: the reachable set is the whole
  /// connected component under this grid, so widening cannot change it nor the
  /// (still unreachable) source verdict and the escalation ladder may stop
  /// after this level.  Never set for a field that reached a source (no early
  /// stop is allowed to hide part of the component).
  bool sealed = false;
  bool capped = false;            ///< diagnostic stopped on a cell or time budget
};

/// True only if a bounded source-side walk exhausts a component disjoint
/// from every target. A false result requires the ordinary field search.
[[nodiscard]] bool source_component_excludes_targets(
    const FieldSpec& spec, std::span<const std::int32_t> targets);

struct UnreachableWindow {
  std::uint64_t settled;
  bool terminals_inside;  ///< All sources and all passable targets are inside the window.
  bool touches_edge;      ///< The reached set touches an artificial edge when terminals_inside.
};

/// Certify a failed CPU source pick without producing a numeric distance
/// plane. Focused mode may certify a full-board failure with zero weighted
/// cells settled. A missing certificate requires the ordinary weighted search.
[[nodiscard]] std::optional<UnreachableWindow> count_unreachable_window(
    const FieldSpec& spec, std::span<const std::int32_t> targets, bool focused = false);

/// For a final repair that consumes only the failure verdict and field-work
/// count. Returns the exact number of finite target-reachable cells when
/// sources are disjoint and every counted cell has a finite-cost witness.
[[nodiscard]] std::optional<std::uint64_t> count_unreachable_repair_field(
    const FieldSpec& spec, std::span<const std::int32_t> targets);

/// Fills `dist` (L*N entries) with the exact cost from the nearest target, and
/// kDistInf where the target is unreachable.  Target cells must be free for the
/// net, otherwise the field would describe an illegal route.
void compute_field(const FieldSpec& spec, std::span<const std::int32_t> targets,
                   std::uint32_t* dist, bool use_gpu, FieldStats* stats);

/// Compute a field for immediate cheapest-source selection and traceback on an
/// immutable CPU grid. All optimal routes are represented. Labels away from
/// those routes may differ from compute_field. An inconclusive focused search
/// executes the ordinary field, including its exhaustion and seal checks.
void compute_trace_field_cpu(const FieldSpec& spec, std::span<const std::int32_t> targets,
                             std::uint32_t* dist, FieldStats& stats);

/// Smallest window (in grid cells, both layers) worth a GPU trip.  Below
/// this the ~4.5 ms launch+sync dominates: measured 4.8 ms for 199
/// relaxations on the GPU against 0.6 ms on the CPU, while a 5.2 M-cell
/// window took 27 ms on the GPU against ~88 ms on the CPU.
void set_gpu_min_area(std::size_t cells);
[[nodiscard]] std::size_t gpu_min_area();

/// True when a CUDA device and NVRTC were found and a kernel compiled.
[[nodiscard]] bool gpu_available();

/// Free the compiled kernel and the device buffers, if any.
void gpu_shutdown();

/// Optional: number of device buffers per layer, for the report.
[[nodiscard]] const char* gpu_description();

}  // namespace openpda
