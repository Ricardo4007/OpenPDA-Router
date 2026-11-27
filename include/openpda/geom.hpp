// Exact geometry.  Used for the commit-time legality check (rare, so it may use
// floating point) and for connectivity (`touches`).  Never used in the inner
// search loop, which works on the raster.
#pragma once

#include <span>
#include <vector>

#include "openpda/core.hpp"

namespace openpda::geom {

/// Signed distance from a point to the copper outline of `item`, in nm.
/// Negative inside the copper.  For a segment this is the distance to the
/// capsule surface; for a via a disc; for a pad a rounded rectangle.
[[nodiscard]] double point_distance(const Item& item, Pt p);

/// Copper-to-copper distance of two items that share a layer.  Negative when
/// they overlap.  Both items are treated as closed sets.
[[nodiscard]] double clearance(const Item& a, const Item& b);

[[nodiscard]] inline bool shares_layer(const Item& a, const Item& b) {
  return (a.layer_mask & b.layer_mask) != 0;
}

/// KiCad's connectivity rule: two items of a net are joined when an anchor of
/// one (track end, via centre, pad centre) lies inside the copper of the other.
[[nodiscard]] bool touches(const Item& a, const Item& b);

/// Axis-aligned bounding box including the copper radius.
[[nodiscard]] Rect bbox(const Item& item);

/// Exact minimum distance from a point to the straight segment (x1,y1)-(x2,y2).
[[nodiscard]] double point_segment(Pt p, Pt a, Pt b);

/// Exact clearance predicate: true when the copper-to-copper distance of `a`
/// and `b` is at least `need` nanometres.  Everything here is integer
/// arithmetic (a pad's rotation is quantised to 1/2^24), so the answer cannot
/// change when the compiler re-inlines or re-orders the surrounding code.  This
/// is the decision form of `clearance()`; use it for every accept/reject gate
/// and keep `clearance()` for reporting.
[[nodiscard]] bool clear_enough(const Item& a, const Item& b, nm need);

/// Drill as a disc or an oblong capsule in the same coordinates as the copper.
[[nodiscard]] Item drill_shape(const Item& item);
[[nodiscard]] bool copper_hole_clear(const Item& copper, const Item& hole, nm need);
[[nodiscard]] bool drills_clear(const Item& a, const Item& b, nm need);

/// Exact point-to-polyline distance predicate.  True when the closest distance
/// from `p` to any segment of any loop is at least `need`.
[[nodiscard]] bool point_clear_of(std::span<const std::vector<Pt>> loops, Pt p, nm need);

/// Exact capsule-to-outline predicate: the copper of `item` (grown by its
/// radius) stays at least `need` inside a closed board outline.  `loops` are
/// closed polygons; an empty list falls back to the rectangle
/// (0,0)-(width,height), which keeps the two-layer reference boards exact.
[[nodiscard]] bool outline_clear(const Item& item, std::span<const std::vector<Pt>> loops,
                                 nm width, nm height, nm need);

/// Even-odd point-in-outline test.  Points exactly on an edge are "inside" by
/// the usual ray rule; callers that need clearance also call `outline_clear`.
[[nodiscard]] bool inside_outline(std::span<const std::vector<Pt>> loops, Pt p);

/// Every pair of different-net items closer than `limit`; fills `out` with
/// indices into `items`.  Callers use it for the final legality gate.
void violations(std::span<const Item> items, nm limit,
                std::vector<std::pair<std::uint32_t, std::uint32_t>>& out);

/// Distance from the item's copper to the nearest board edge (negative if the
/// copper crosses the edge).
[[nodiscard]] nm edge_gap(const Item& item, nm width, nm height);

}  // namespace openpda::geom
