// Runtime routing regions and 45-degree direction masks.
//
// A region restricts where the router may place copper; a direction mask
// restricts which of the eight grid moves a track may take.  Both are pure
// configuration: nothing is bound to a layer or a net unless the caller says so.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "openpda/core.hpp"
#include "openpda/raster.hpp"

namespace openpda {

enum class RegionShape : std::uint8_t { Rect, Poly, Circle, Expr };

/// One inclusive routing region.  Coordinates are nanometres, except that an
/// `Expr` is evaluated with `x`/`y` in millimetres (the unit a user types).
struct RouteRegion {
  RegionShape shape = RegionShape::Rect;
  nm x0 = 0, y0 = 0, x1 = 0, y1 = 0;  ///< Rect (normalised so x0<=x1)
  std::vector<Pt> poly;               ///< Poly, closed implicitly
  nm cx = 0, cy = 0, r = 0;           ///< Circle
  std::string expr;                   ///< Expr source
  /// The board is translated to (0,0) internally; an Expr is written in the
  /// file's coordinates, so these offsets are added before evaluation.
  nm expr_dx = 0, expr_dy = 0;
};

/// Parse `RECT:x0,y0,x1,y1`, `POLY:x,y;x,y;...`, `CIRCLE:cx,cy,r` or
/// `EXPR:<x/y expression>`.  Coordinates are millimetres.  Throws
/// std::runtime_error with the offending text.
[[nodiscard]] RouteRegion parse_region(const std::string& spec);

/// Point-in-region test.  For a polygon, even-odd; for a rect/circle the
/// boundary counts as inside; for an expression, a non-zero value is inside.
[[nodiscard]] bool region_contains(const RouteRegion& region, Pt p);

/// L*N byte mask, 1 = the cell centre is inside at least one region.  Empty
/// when `regions` is empty, so callers can treat "no mask" as "whole board".
[[nodiscard]] std::vector<std::uint8_t> build_region_mask(
    const Grid& grid, const std::vector<RouteRegion>& regions);

/// Parse `0,45,90` (degrees) into a direction bitmask.  Directions are
/// clockwise from +x with y down: 0=E, 45=SE, 90=S, 135=SW, 180=W, 225=NW,
/// 270=N, 315=NE.  Throws on anything that is not a multiple of 45.
[[nodiscard]] std::uint8_t parse_directions(const std::string& spec);

/// Index 0..7 for a one-cell move, or -1 for no movement.
[[nodiscard]] int direction_of(int dx, int dy);

/// True when the move's direction is allowed by `mask`.  A zero move (a layer
/// change) is always allowed; vias are not directions.
[[nodiscard]] inline bool direction_allowed(std::uint8_t mask, int dx, int dy) {
  if (dx == 0 && dy == 0) return true;
  const int d = direction_of(dx, dy);
  return d >= 0 && (mask & (1u << d)) != 0;
}

inline constexpr std::uint8_t kAllDirections = 0xFF;

}  // namespace openpda
