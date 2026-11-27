// Coarse global planning: corridor and layer assignment.
//
// The fine raster is 0.05 mm; a global decision (which part of the board may a
// failing connection use, and on which layer does it change layers) does not
// need that resolution and is much easier to reason about at 1 mm.  This module
// builds a coarse grid whose cells know how much free copper area they hold,
// routes a connection through it with negotiated congestion, and turns the
// result into a fine-cell mask ("corridor") that the existing field router then
// searches inside.
//
// The corridor is a *hint*, never a hard constraint: a candidate that cannot be
// realised inside it is also generated against the whole board, so the planner
// can only add options, never remove them.
#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "openpda/raster.hpp"

namespace openpda {

struct CoarseGrid {
  nm cell = 1'000'000;   ///< coarse pitch, nm
  int W = 0, H = 0, L = 1;
  int fine_cell = 50'000;
  /// Fine cells that could hold copper (free, or soft copper that may be
  /// ripped) per coarse cell and layer.
  std::vector<std::uint16_t> free_cells;
  /// free_cells / cells_per_track, saturating at 255.
  std::vector<std::uint8_t> capacity;
  /// Negotiated-congestion history, one per coarse cell and layer.
  std::vector<std::uint16_t> hist;
  /// How many planned paths already use the cell.
  std::vector<std::uint16_t> usage;
  /// Fine cells one track plus its clearance occupies, so `capacity` is in
  /// tracks rather than in cells.
  std::uint32_t cells_per_track = 1;

  [[nodiscard]] int size() const { return L * W * H; }
  [[nodiscard]] int idx(int layer, int x, int y) const { return layer * W * H + y * W + x; }
  void decode(int i, int& layer, int& x, int& y) const {
    layer = i / (W * H);
    const int rem = i % (W * H);
    y = rem / W;
    x = rem % W;
  }
};

/// Build the coarse grid from the current fine raster.  A cell's capacity
/// counts free cells plus cells holding soft (rippable) copper: the corridor
/// planner is allowed to plan through copper the detailed router may rip.
[[nodiscard]] CoarseGrid make_coarse(const Grid& grid, nm pitch, const Rules& rules);

/// Coarse cell index of a fine cell, on the fine cell's own layer.
[[nodiscard]] int coarse_of(const CoarseGrid& cg, const Grid& grid, int fine);

/// Convert a list of fine cells to the set of coarse cells they touch.
void coarse_of_cells(const CoarseGrid& cg, const Grid& grid,
                     std::span<const std::int32_t> fine, std::vector<int>& out);

struct CoarsePath {
  std::vector<int> cells;   ///< coarse indices, source first
  std::uint32_t cost = 0;
  std::vector<int> components;
};

/// Directed transitions observed in the fine raster. Only mutually reachable
/// fine cells are contracted. Separate components may occupy the same tile.
struct PortalGrid {
  CoarseGrid coarse;
  std::vector<std::uint8_t> moves;
  std::vector<std::uint8_t> vias;
  std::vector<int> obstacle_anchors;  ///< bounded blocked tile components, by layer
  std::vector<int> component_at;
  std::vector<int> tile_of;
  std::vector<std::vector<int>> edges;
};

[[nodiscard]] PortalGrid make_portals(const Grid& grid, const Rules& rules,
                                     std::span<const std::uint8_t> passable,
                                     std::span<const std::uint8_t> via_sites,
                                     const std::array<std::uint8_t, kMaxLayers>& directions,
                                     bool connected = true);

[[nodiscard]] bool portal_route(const PortalGrid& portals, std::span<const int> sources,
                                std::span<const int> targets, std::uint32_t via_cost,
                                const std::array<std::uint16_t, kMaxLayers>& layer_costs,
                                CoarsePath& out);

/// Ordered ray crossings (inverse crossings cancel) and via tiles of a path.
[[nodiscard]] std::vector<int> topology_signature(const PortalGrid& portals,
                                                   std::span<const int> cells);

/// Cheapest coarse route between two sets.  Congestion is charged from `hist`
/// and `usage`, so routing the connections one after another spreads them out.
/// Returns false when no route exists on the allowed layers.
[[nodiscard]] bool coarse_route(const CoarseGrid& cg, std::span<const int> sources,
                                std::span<const int> targets, std::uint8_t allowed_layers,
                                std::uint32_t via_cost, CoarsePath& out,
                                const PortalGrid* portals = nullptr,
                                const std::array<std::uint16_t, kMaxLayers>* layer_costs = nullptr);

/// Raise `hist` along a routed path so the next connection avoids it.
void coarse_add_history(CoarseGrid& cg, std::span<const int> cells,
                        std::uint16_t amount = 1);

/// Fine-cell mask (L*N bytes, 1 = inside) covering `radius` coarse cells around
/// each coarse cell of `path`.  The path's first and last cells are always
/// covered completely, so the connection's own pads are reachable.
void corridor_mask(const CoarseGrid& cg, const Grid& grid, const CoarsePath& path,
                   int radius, std::vector<std::uint8_t>& mask);

/// Mark only the tiles in the selected corridor. Layer transitions are
/// separately constrained to the chosen via tiles in the fine field.
void portal_mask(const PortalGrid& portals, const Grid& grid, const CoarsePath& path,
                 std::vector<std::uint8_t>& mask, std::vector<std::uint8_t>& via_mask);

}  // namespace openpda
