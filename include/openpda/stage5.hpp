#pragma once

#include <compare>

#include "openpda/kicad.hpp"
#include "openpda/router.hpp"

namespace openpda {

struct FieldOutput {
  std::string prefix;
  std::string target, source;
  Rect window{1, 1, 0, 0};  ///< absolute KiCad coordinates
  std::uint64_t max_cells = 0;
  std::uint32_t max_cost = 0;
  bool raw = false;
  bool vias = false;
};

void write_field_probe(const kicad::ParsedBoard& parsed, const Rules& rules,
                       const RouteOptions& options, std::uint32_t net, const FieldOutput& output);

[[nodiscard]] std::string json_string(std::string_view value);
[[nodiscard]] std::string copper_layer(int layer, int layer_count);
[[nodiscard]] std::string copper_edits(const kicad::ParsedBoard& parsed,
                                       std::span<const Item> original, std::span<const Item> candidate);

struct MixedRoute {
  std::vector<Item> copper;
  Rect window;
  std::vector<std::pair<Pt, int>> seams;
  std::uint64_t coarse_settled = 0, fine_settled = 0;
  std::uint64_t coarse_cells = 0, fine_cells = 0;
  std::uint64_t tracks_cost = 0, vias_cost = 0;
  bool capped = false, turn_search_complete = false;
  int turns = 0, short_segments = 0;
  std::string result;
};

[[nodiscard]] MixedRoute route_mixed_window(const Board& board, const Rules& rules,
                                             const RouteOptions& options, std::uint32_t net,
                                             Rect window, bool fewest_turns = false);
[[nodiscard]] MixedRoute route_auto_refine(const Board& board, const Rules& rules,
                                             const RouteOptions& options, std::uint32_t net,
                                             bool fewest_turns = false);
[[nodiscard]] bool valid_candidate_geometry(const Board& board, const Rules& rules,
                                            const RouteOptions& options);

[[nodiscard]] std::vector<Item> reuse_mapped_copper(
    std::span<const Item> items, const Item& from_a, const Item& from_b,
    const Item& to_a, const Item& to_b, std::string_view orientation, bool anchor_only = false);

struct OutletResult {
  std::vector<std::uint32_t> costs;
  std::uint64_t settled = 0;
  double ms = 0;
};

struct OutletImpact {
  bool blocked = false;
  std::uint64_t lost = 0;
  std::uint64_t extra_cost = 0;
  friend auto operator<=>(const OutletImpact&, const OutletImpact&) = default;
};

[[nodiscard]] OutletResult evaluate_outlets(const Board& board, const Rules& rules,
                                            const RouteOptions& options, const Item& source,
                                            Rect window, std::span<const Pt> outlets);
[[nodiscard]] OutletImpact outlet_impact(const OutletResult& before, const OutletResult& after,
                                          bool perimeter = false);
[[nodiscard]] OutletImpact nearby_outlet_impact(const Board& original, const Board& candidate,
                                                 const Rules& rules, const RouteOptions& options,
                                                 std::span<const std::uint32_t> touched_nets);

struct ReturnCorridor {
  Pt origin;
  int width = 0, height = 0;
  nm pitch = 0, half_width = -1;
  std::uint64_t settled = 0;
  std::vector<std::uint8_t> pixels; ///< 0 void, 1 copper, 2 projection, 3 route, 4 bottleneck
  std::vector<std::pair<Pt, Pt>> bottlenecks;
};

[[nodiscard]] ReturnCorridor measure_return_corridor(
    const Board& board, const Rules& rules, const RouteOptions& options,
    const Item& from, const Item& to, std::span<const std::pair<Pt, Pt>> projection,
    std::uint8_t layers, nm max_width);
void write_return_overlay(const Board& board, const ReturnCorridor& corridor,
                          const std::string& prefix, std::uint8_t layers);

/// Build and validate a group on a copy; mutate parsed.board only on success.
[[nodiscard]] bool repair_group(kicad::ParsedBoard& parsed, const Rules& rules,
                                const RouteOptions& options, const std::string& config,
                                const std::string& report, bool require_improvement);

}  // namespace openpda
