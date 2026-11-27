// Rasterised clearance planes over the square grid declared in raster.hpp.
//
// This is the C++ port of the rasteriser in `src/openpda/pcb/maze_router.py`:
// `_core`, `_spans`, `_fill`, `_mark`, `_rasterise_all`, `_hole_reach` and the
// `_track_grow` / `_via_grow` properties.  The Python code keeps four track
// planes (fixed/soft on F and B) and two via planes so the search can tell "my
// own copper" from "someone else's".  Here one packed cell word carries the same
// information: its `occ` lane is the net id, its `fixed` lane says "may not be
// ripped", and `via_ok` (0/1) is still a separate plane.  A cell of the routing
// net is `occ == net`, a cell of another soft net is `occ != net` with
// `fixed == 0`, and a pad or the board edge is `fixed == 1`.
//
// A3: the three per-cell lanes (occ, fixed, hist) share one 32-bit word, so a
// field relaxation reads one random word instead of two or three random planes.
// The layout is documented in raster.hpp; `field_gpu.cpp` unpacks it for the
// kernel, and `test_raster.cpp` compares it against a three-plane shadow.
//
// The interface is integer nanometres; the scan conversion runs in double.  That
// is deliberate and matches the original: a cell is 50 um, the raster is only a
// filter, and legality is decided at commit time by exact geometry.  `kMargin`
// (RASTER_MARGIN) covers the chord sag between adjacent cell centres.
//
// Before calling:
//   * `occ` holds one byte per cell, so net ids must stay below `kOccConflict`
//     (255).  The Python router refused boards with more than 254 nets for the
//     same reason.  An item that arrives with a bigger id is treated as copper
//     without a net, which blocks every net instead of letting an illegal route
//     through.
//   * `build` is a full rebuild: it resets the occupancy and fixed lanes to the
//     pristine state produced by `make_grid` (edge border included) and then
//     marks every item, so `block()` keepouts have to be applied afterwards.
//     The history lane is *not* reset -- negotiated congestion survives a pass,
//     as before.
//   * The cell pitch comes from `Grid::cell`, not from `Rules::grid`.  The router
//     builds the grid with `rules.grid`, so the two agree; taking it from the
//     grid keeps a hand-made grid self-consistent.
//   * `mark` and `build` throw `std::invalid_argument` when the grid's planes do
//     not match `W`, `H` and `N`, rather than writing out of bounds.
//   * `block` marks one cell of one layer unreachable and fixed; `via_ok` is
//     layer-independent (a via occupies both layers), so a keepout that must also
//     exclude vias has to say so separately.

#include "openpda/raster.hpp"
#include "openpda/geom.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace openpda {
namespace {

// -------------------------------------------------------------------- constants

/// `RASTER_MARGIN` of the Python router, in nm.
constexpr double kMargin = 5'000.0;
/// Slack, in cells, that keeps a grid point exactly on the outline inside it.
constexpr double kEps = 1e-9;
constexpr double kInf = std::numeric_limits<double>::infinity();

constexpr std::uint8_t kFixedCell = 1;
constexpr std::uint8_t kViaOk = 1;
constexpr std::uint8_t kViaBlocked = 0;

// ---------------------------------------------------------------------- growths

/// `_hole_reach`: centre distance at which a pad's plated hole no longer keeps a
/// new via hole away.
[[nodiscard]] double hole_reach(const Rules& r, const Item& item) {
  return static_cast<double>(item.drill) / 2.0 + static_cast<double>(r.via_drill) / 2.0 +
         static_cast<double>(r.hole_to_hole) + kMargin;
}

/// Largest inflation any of the three planes applies to this item.  Used to size
/// the band buffer so that no span is ever clipped by accident.
[[nodiscard]] double max_grow(const Item& item, const Rules& r) {
  // An item may own a clearance wider than the board default (a pad override,
  // --net-clearance).  The band splitter has to see that reach, otherwise the
  // part of the ring outside the default is missing from every band.
  const double clear = static_cast<double>(item.clearance > 0
                                               ? std::max(item.clearance, r.clearance)
                                               : r.clearance);
  const double grow =
      clear + std::max(static_cast<double>(r.track_width),
                       static_cast<double>(r.via_diameter)) / 2.0 + kMargin;
  double out = grow;
  if (item.kind == Kind::Pad) {
    out = std::max(out, static_cast<double>(r.via_diameter) / 2.0 +
                            static_cast<double>(r.via_to_own_pad));
  }
  if (item.drill > 0) out = std::max(out, hole_reach(r, item));
  if (item.npth && r.copper_to_hole > 0) {
    const double drill_extent = static_cast<double>(std::max(item.drill, item.drill_y)) / 2.0 +
        std::hypot(static_cast<double>(item.drill_offset.x), static_cast<double>(item.drill_offset.y));
    out = std::max(out, drill_extent + static_cast<double>(r.copper_to_hole) +
                           static_cast<double>(std::max(r.track_width, r.via_diameter)) / 2.0 + kMargin);
  }
  return out;
}

/// The net id to write, or `kOccFree` for "copper that belongs to no net".
[[nodiscard]] std::uint8_t occ_net(const Item& item) {
  if (item.net == 0) return kOccFree;
  if (item.net >= kOccConflict) return kOccFree;  // see the file comment
  return static_cast<std::uint8_t>(item.net);
}

/// Fold two cell values.  Identical to marking the two claims one after the
/// other: free is the identity and two different nets collapse to a conflict.
[[nodiscard]] std::uint8_t fold_occ(std::uint8_t a, std::uint8_t b) {
  if (a == kOccFree) return b;
  if (b == kOccFree) return a;
  return a == b ? a : kOccConflict;
}

// ---------------------------------------------------------------- shape model

/// The convex core whose Minkowski sum with a disc of radius `rho` is the item
/// grown by `grow`; ports `_core`.  At most four vertices.
struct Core {
  double x[4] = {0.0, 0.0, 0.0, 0.0};
  double y[4] = {0.0, 0.0, 0.0, 0.0};
  int n = 1;
  double rho = 0.0;
};

[[nodiscard]] Core core_of(const Item& item, double grow) {
  Core c;
  if (item.kind == Kind::Pad) {
    const double ex = static_cast<double>(item.hx);
    const double ey = static_cast<double>(item.hy);
    const double r = static_cast<double>(item.radius);
    double hx = 0.0;
    double hy = 0.0;
    if (r + grow < 0.0) {
      // Inset past the corner radius: what is left is a plain, smaller box.
      hx = std::max(ex + grow, 0.0);
      hy = std::max(ey + grow, 0.0);
      c.rho = 0.0;
    } else {
      hx = std::max(ex - r, 0.0);
      hy = std::max(ey - r, 0.0);
      c.rho = r + grow;
    }
    // Counter-clockwise corners, rotated about the pad centre.
    const double u[4] = {-hx, hx, hx, -hx};
    const double v[4] = {-hy, -hy, hy, hy};
    const double cx = static_cast<double>(item.a.x);
    const double cy = static_cast<double>(item.a.y);
    for (int i = 0; i < 4; ++i) {
      c.x[i] = cx + u[i] * item.ca - v[i] * item.sa;
      c.y[i] = cy + u[i] * item.sa + v[i] * item.ca;
    }
    c.n = 4;
    return c;
  }
  c.x[0] = static_cast<double>(item.a.x);
  c.y[0] = static_cast<double>(item.a.y);
  c.n = 1;
  if (item.kind == Kind::Segment) {
    c.x[1] = static_cast<double>(item.b.x);
    c.y[1] = static_cast<double>(item.b.y);
    c.n = 2;
  }
  c.rho = std::max(static_cast<double>(item.radius) + grow, 0.0);
  return c;
}

[[nodiscard]] Core disc_of(Pt centre, double rho) {
  Core c;
  c.x[0] = static_cast<double>(centre.x);
  c.y[0] = static_cast<double>(centre.y);
  c.n = 1;
  c.rho = std::max(rho, 0.0);
  return c;
}

// ------------------------------------------------------------ cell arithmetic

/// `ceil(v)` clamped to `[lo, hi]`, and `hi + 1` (an empty range) when the value
/// lies past the end.  Never forms an out-of-range int, even for an item that
/// sits kilometres off the board, and rejects NaN.
[[nodiscard]] int span_start(double v, int lo, int hi) {
  if (!(v <= static_cast<double>(hi))) return hi + 1;
  if (v <= static_cast<double>(lo)) return lo;
  return static_cast<int>(std::ceil(v));
}

/// `floor(v)` clamped to `[lo, hi]`, and `lo - 1` (an empty range) below the
/// start.
[[nodiscard]] int span_end(double v, int lo, int hi) {
  if (!(v >= static_cast<double>(lo))) return lo - 1;
  if (v > static_cast<double>(hi)) return hi;
  return static_cast<int>(std::floor(v));
}

// ------------------------------------------------------------- the write window

/// A writable window onto the packed cell plane and the via plane.  The grid
/// itself is the full-board window (`stride == W`, `plane == N`); a worker owns a
/// private buffer for the band of rows it is marking.  Sharing one window type
/// keeps the scan conversion, the ownership fold and the via rules in exactly
/// one place.
struct Window {
  const Grid* grid = nullptr;
  std::uint32_t* cell = nullptr;  ///< `layers` planes of packed cells
  std::uint8_t* via = nullptr;    ///< 1 plane
  int stride = 0;                 ///< bytes between consecutive rows
  int plane = 0;                  ///< bytes between consecutive layers
  int layers = 2;                 ///< copper layers the planes hold
  int x0 = 0, y0 = 0;             ///< inclusive clip origin, in cells
  int x1 = -1, y1 = -1;           ///< inclusive clip end

  [[nodiscard]] std::uint32_t* at(int layer, int iy, int ix) const {
    return cell + static_cast<std::ptrdiff_t>(layer) * plane +
           static_cast<std::ptrdiff_t>(iy - y0) * stride + (ix - x0);
  }
  [[nodiscard]] std::uint8_t* via_at(int iy, int ix) const {
    return via + static_cast<std::ptrdiff_t>(iy - y0) * stride + (ix - x0);
  }
};

// ------------------------------------------------------------------- scanline

/// Port of `_spans`: calls `emit(iy, first_col, last_col)` for every grid row
/// inside `hull(core) + disc(core.rho)`, columns inclusive.
///
/// The grown shape is convex, so its intersection with a horizontal line is a
/// single interval and the endpoints are the minimum / maximum over every x the
/// vertex discs and the thickened edges reach on that row.
template <class Fn>
void scan(const Core& core, double g, int cx0, int cy0, int cx1, int cy1, Fn&& emit) {
  struct Quad {
    double x[4] = {0.0, 0.0, 0.0, 0.0};
    double y[4] = {0.0, 0.0, 0.0, 0.0};
    int n = 0;
  };

  Quad quads[5];
  int nq = 0;
  if (core.n >= 2) {
    const int edges = core.n > 2 ? core.n : 1;
    for (int i = 0; i < edges; ++i) {
      const int j = (i + 1) % core.n;
      const double ax = core.x[i];
      const double ay = core.y[i];
      const double bx = core.x[j];
      const double by = core.y[j];
      const double len = std::hypot(bx - ax, by - ay);
      if (!(len > 1e-9) || !(core.rho > 0.0)) continue;
      const double nx = -(by - ay) / len * core.rho;
      const double ny = (bx - ax) / len * core.rho;
      Quad& q = quads[nq++];
      q.x[0] = ax + nx;
      q.y[0] = ay + ny;
      q.x[1] = bx + nx;
      q.y[1] = by + ny;
      q.x[2] = bx - nx;
      q.y[2] = by - ny;
      q.x[3] = ax - nx;
      q.y[3] = ay - ny;
      q.n = 4;
    }
    if (core.n > 2) {
      Quad& q = quads[nq++];
      for (int i = 0; i < core.n; ++i) {
        q.x[i] = core.x[i];
        q.y[i] = core.y[i];
      }
      q.n = core.n;
    }
  }

  double ymin = core.y[0];
  double ymax = core.y[0];
  for (int i = 1; i < core.n; ++i) {
    ymin = std::min(ymin, core.y[i]);
    ymax = std::max(ymax, core.y[i]);
  }
  const int iy0 = span_start((ymin - core.rho) / g - kEps, cy0, cy1);
  const int iy1 = span_end((ymax + core.rho) / g + kEps, cy0, cy1);

  for (int iy = iy0; iy <= iy1; ++iy) {
    const double y = static_cast<double>(iy) * g;
    double lo = kInf;
    double hi = -kInf;
    for (int i = 0; i < core.n; ++i) {
      const double d = y - core.y[i];
      if (-core.rho <= d && d <= core.rho) {
        const double s = std::sqrt(core.rho * core.rho - d * d);
        lo = std::min(lo, core.x[i] - s);
        hi = std::max(hi, core.x[i] + s);
      }
    }
    for (int k = 0; k < nq; ++k) {
      const Quad& q = quads[k];
      for (int i = 0; i < q.n; ++i) {
        const int j = (i + 1) % q.n;
        const double ax = q.x[i];
        const double ay = q.y[i];
        const double bx = q.x[j];
        const double by = q.y[j];
        if ((ay <= y && y <= by) || (by <= y && y <= ay)) {
          if (ay == by) {
            lo = std::min(lo, std::min(ax, bx));
            hi = std::max(hi, std::max(ax, bx));
          } else {
            const double px = ax + (y - ay) * (bx - ax) / (by - ay);
            lo = std::min(lo, px);
            hi = std::max(hi, px);
          }
        }
      }
    }
    if (!(lo <= hi)) continue;
    const int ix0 = span_start(lo / g - kEps, cx0, cx1);
    const int ix1 = span_end(hi / g + kEps, cx0, cx1);
    if (ix0 <= ix1) emit(iy, ix0, ix1);
  }
}

// -------------------------------------------------------------------- painting

/// `_fill` with the ownership table: free or same-net cells take the net, any
/// other claim becomes a conflict.  Copper without a net blocks every net.  Only
/// the occupancy lane changes; `fixed` and `hist` survive.
void paint_occ(const Window& w, int layer, int iy, int ix0, int ix1, std::uint8_t net) {
  std::uint32_t* p = w.at(layer, iy, ix0);
  const int n = ix1 - ix0 + 1;
  if (net == kOccFree) {
    for (int i = 0; i < n; ++i) p[i] = with_cell_occ(p[i], kOccConflict);
    return;
  }
  for (int i = 0; i < n; ++i) {
    const std::uint8_t o = cell_word_occ(p[i]);
    p[i] = with_cell_occ(p[i], (o == kOccFree || o == net) ? net : kOccConflict);
  }
}

void paint_fixed(const Window& w, int layer, int iy, int ix0, int ix1) {
  std::uint32_t* p = w.at(layer, iy, ix0);
  for (int i = 0; i <= ix1 - ix0; ++i) p[i] = with_cell_fixed(p[i], kFixedCell);
}

void paint_via_blocked(const Window& w, int iy, int ix0, int ix1) {
  std::memset(w.via_at(iy, ix0), kViaBlocked, static_cast<std::size_t>(ix1 - ix0 + 1));
}

/// Port of `_mark`.
void mark_item(Window& w, const Item& item, const Rules& rules, double g) {
  const std::uint8_t net = occ_net(item);
  const bool is_fixed = item.fixed() || (w.grid &&
      (w.grid->protected_nets[net] || (!w.grid->editable_uids.empty() && item.uid &&
       !std::ranges::binary_search(w.grid->editable_uids, item.uid))));

  // Track planes: clearance + half track width.  An explicit clearance on the
  // item (pad override, --net-clearance, neckdown) replaces the board default;
  // being able to go *below* it is what lets a fine-pitch escape corridor exist
  // in the raster.  Legality is still decided pairwise at commit time.
  const double half = static_cast<double>(rules.track_width) / 2.0 + kMargin;
  const double clear = item.clearance > 0 ? static_cast<double>(item.clearance)
                                          : static_cast<double>(rules.clearance);
  const double grow = clear + half;
  scan(core_of(item, grow), g, w.x0, w.y0, w.x1, w.y1,
       [&](int iy, int ix0, int ix1) {
         // Every copper layer the item is on, not just F and B: on a four-layer
         // board the inner planes are just as real.
         for (int layer = 0; layer < w.layers; ++layer) {
           if (!item.on_layer(layer)) continue;
           paint_occ(w, layer, iy, ix0, ix1, net);
           if (is_fixed) paint_fixed(w, layer, iy, ix0, ix1);
         }
       });

  // Via plane: conservative, net-agnostic.  Foreign copper keeps a via centre
  // `via_grow` away; the net's *own* copper is exempted inside the field, which
  // is where a via is legal and most useful (bridging a stub).  Doing the
  // exemption there rather than here keeps this plane a single bit.
  const double vhalf = static_cast<double>(rules.via_diameter) / 2.0 + kMargin;
  const double vgrow = clear + vhalf;
  scan(core_of(item, vgrow), g, w.x0, w.y0, w.x1, w.y1,
       [&](int iy, int ix0, int ix1) { paint_via_blocked(w, iy, ix0, ix1); });

  if (item.kind == Kind::Pad) {
    // No via in or against a pad of any net, and keep new holes away from pad
    // holes.
    const double ring = static_cast<double>(rules.via_diameter) / 2.0 +
                        static_cast<double>(rules.via_to_own_pad);
    scan(core_of(item, ring), g, w.x0, w.y0, w.x1, w.y1,
         [&](int iy, int ix0, int ix1) { paint_via_blocked(w, iy, ix0, ix1); });
  }
  if (item.drill > 0) {
    // Hole-to-hole applies to every drilled item, pads and vias alike.
    scan(disc_of(item.a, hole_reach(rules, item)), g, w.x0, w.y0, w.x1, w.y1,
         [&](int iy, int ix0, int ix1) { paint_via_blocked(w, iy, ix0, ix1); });
  }
  if (item.npth && rules.copper_to_hole > 0) {
    const Item hole = geom::drill_shape(item);
    const auto clearance = static_cast<double>(rules.copper_to_hole);
    scan(core_of(hole, clearance + half), g, w.x0, w.y0, w.x1, w.y1,
         [&](int iy, int ix0, int ix1) {
           for (int layer = 0; layer < w.layers; ++layer) {
             if (!hole.on_layer(layer)) continue;
             paint_occ(w, layer, iy, ix0, ix1, net);
             paint_fixed(w, layer, iy, ix0, ix1);
           }
         });
    scan(core_of(hole, clearance + vhalf), g, w.x0, w.y0, w.x1, w.y1,
         [&](int iy, int ix0, int ix1) { paint_via_blocked(w, iy, ix0, ix1); });
  }
}

// ---------------------------------------------------------------------- border

/// Border width in cells for one reach, as in `_rasterise_all`:
/// `ceil((edge_clearance + reach + margin) / grid)`, at least one cell.
[[nodiscard]] int border_cells(double reach, double edge_clearance, double g) {
  const double cells = (edge_clearance + reach + kMargin) / g - kEps;
  if (!(cells > 1.0)) return 1;
  if (!(cells < 1.0e6)) return 1'000'000;
  return static_cast<int>(std::ceil(cells));
}

/// Squared distance from a point to a closed segment, exact for integer nm.
/// The division floors; for the comparisons below that is exact (a value just
/// below `reach^2` still floors below it, a value at or above does not).
[[nodiscard]] __int128 point_seg_dist2(Pt p, Pt a, Pt b) {
  const std::int64_t dx = b.x - a.x;
  const std::int64_t dy = b.y - a.y;
  const std::int64_t wx = p.x - a.x;
  const std::int64_t wy = p.y - a.y;
  const __int128 l2 = static_cast<__int128>(dx) * dx + static_cast<__int128>(dy) * dy;
  if (l2 == 0) return static_cast<__int128>(wx) * wx + static_cast<__int128>(wy) * wy;
  const __int128 dot = static_cast<__int128>(wx) * dx + static_cast<__int128>(wy) * dy;
  if (dot <= 0) return static_cast<__int128>(wx) * wx + static_cast<__int128>(wy) * wy;
  if (dot >= l2) {
    const std::int64_t vx = p.x - b.x;
    const std::int64_t vy = p.y - b.y;
    return static_cast<__int128>(vx) * vx + static_cast<__int128>(vy) * vy;
  }
  const __int128 cross = static_cast<__int128>(wx) * dy - static_cast<__int128>(wy) * dx;
  return cross * cross / l2;
}

/// Border for a concave/polygonal outline.  Everything starts blocked, the
/// interior is filled by an even-odd scanline, and then every cell within the
/// copper's required distance of an outline edge is blocked again.  The outside
/// is therefore never routable even when the bounding box is much larger than
/// the board.
void mark_polygon_border(Grid& grid, const Rules& rules) {
  const double g = static_cast<double>(grid.cell);
  const int w = grid.W;
  const int h = grid.H;
  const int n = grid.N;
  if (!(g > 0.0) || w <= 0 || h <= 0) return;

  // The whole plane starts blocked and fixed; the negotiated history survives
  // (`build` calls this on every pass and history is not part of the rebuild).
  for (std::uint32_t& c : grid.cells)
    c = pack_cell(kOccConflict, kFixedCell, cell_word_hist(c));
  std::memset(grid.via_ok.data(), kViaBlocked, grid.via_ok.size());

  // Even-odd fill of every row.  The intersections are computed in double; the
  // exact edge strip below decides the cells that matter, this only saves the
  // interior from the "block everything" default.
  std::vector<double> xs;
  for (int iy = 0; iy < h; ++iy) {
    const double y = static_cast<double>(iy) * g;
    xs.clear();
    for (const auto& loop : grid.outline) {
      if (loop.size() < 3) continue;
      for (std::size_t i = 0; i < loop.size(); ++i) {
        const Pt a = loop[i];
        const Pt b = loop[(i + 1) % loop.size()];
        if ((a.y <= y && b.y > y) || (b.y <= y && a.y > y))
          xs.push_back(static_cast<double>(a.x) +
                       (y - static_cast<double>(a.y)) * static_cast<double>(b.x - a.x) /
                           static_cast<double>(b.y - a.y));
      }
    }
    std::sort(xs.begin(), xs.end());
    for (std::size_t k = 0; k + 1 < xs.size(); k += 2) {
      const int ix0 = span_start(xs[k] / g - kEps, 0, w - 1);
      const int ix1 = span_end(xs[k + 1] / g + kEps, 0, w - 1);
      if (ix0 > ix1) continue;
      for (int layer = 0; layer < grid.L; ++layer) {
        const int base = layer * n + iy * w;
        for (int ix = ix0; ix <= ix1; ++ix) {
          std::uint32_t& c = grid.cells[static_cast<std::size_t>(base) + static_cast<std::size_t>(ix)];
          c = with_cell_fixed(with_cell_occ(c, kOccFree), 0);
        }
      }
      std::memset(grid.via_ok.data() + iy * w + ix0, kViaOk,
                  static_cast<std::size_t>(ix1 - ix0 + 1));
    }
  }

  // Exact edge strip.  `reach` includes the half track / via and the same
  // raster margin the rectangular border uses.
  const nm reach_t = rules.edge_clearance + rules.track_width / 2 + 5'000;
  const nm reach_v = rules.edge_clearance + rules.via_diameter / 2 + 5'000;
  const __int128 t2 = static_cast<__int128>(reach_t) * reach_t;
  const __int128 v2 = static_cast<__int128>(reach_v) * reach_v;
  for (const auto& loop : grid.outline) {
    if (loop.size() < 3) continue;
    for (std::size_t i = 0; i < loop.size(); ++i) {
      const Pt a = loop[i];
      const Pt b = loop[(i + 1) % loop.size()];
      const nm x0 = std::min(a.x, b.x) - reach_t;
      const nm x1 = std::max(a.x, b.x) + reach_t;
      const nm y0 = std::min(a.y, b.y) - reach_t;
      const nm y1 = std::max(a.y, b.y) + reach_t;
      const int ix0 = span_start(static_cast<double>(x0) / g, 0, w - 1);
      const int ix1 = span_end(static_cast<double>(x1) / g, 0, w - 1);
      const int iy0 = span_start(static_cast<double>(y0) / g, 0, h - 1);
      const int iy1 = span_end(static_cast<double>(y1) / g, 0, h - 1);
      for (int iy = iy0; iy <= iy1; ++iy) {
        const Pt p{0, static_cast<nm>(iy) * grid.cell};
        for (int ix = ix0; ix <= ix1; ++ix) {
          const Pt q{static_cast<nm>(ix) * grid.cell, p.y};
          const __int128 d2 = point_seg_dist2(q, a, b);
          if (d2 >= t2 && d2 >= v2) continue;
          if (d2 < t2) {
            for (int layer = 0; layer < grid.L; ++layer) {
              const int idx = layer * n + iy * w + ix;
              std::uint32_t& c = grid.cells[static_cast<std::size_t>(idx)];
              c = with_cell_fixed(with_cell_occ(c, kOccConflict), kFixedCell);
            }
          }
          if (d2 < v2) grid.via_ok[static_cast<std::size_t>(iy) * w + ix] = kViaBlocked;
        }
      }
    }
  }
}

/// Mark the strip that violates edge clearance: `fixed` and a conflict for the
/// track planes (the width a track needs), and no-via for the via plane (the
/// width a via needs).  Called by both `make_grid` and the `build` reset.
void mark_border(Grid& grid, const Rules& rules) {
  if (!grid.outline.empty()) {
    mark_polygon_border(grid, rules);
    return;
  }
  const double g = static_cast<double>(grid.cell);
  const int w = grid.W;
  const int h = grid.H;
  const int n = grid.N;
  if (!(g > 0.0) || w <= 0 || h <= 0) return;

  const double edge = static_cast<double>(rules.edge_clearance);
  const int limit = std::max(w, h);
  const int bt = std::min(border_cells(static_cast<double>(rules.track_width) / 2.0, edge, g), limit);
  const int bv = std::min(border_cells(static_cast<double>(rules.via_diameter) / 2.0, edge, g), limit);

  std::uint32_t* cells = grid.cells.data();
  std::uint8_t* via = grid.via_ok.data();
  // Only the occupancy and fixed lanes change; blend them into the existing
  // word so the negotiated history survives a rebuild.
  auto fill_cells = [cells](int base, int from, int count, std::uint8_t occ, std::uint8_t fix) {
    std::uint32_t* p = cells + base + from;
    for (int i = 0; i < count; ++i) {
      const std::uint32_t c = p[i];
      p[i] = pack_cell(occ, fix, cell_word_hist(c));
    }
  };

  for (int iy = 0; iy < h; ++iy) {
    const bool full_row = iy < bt || iy >= h - bt;
    for (int layer = 0; layer < grid.L; ++layer) {
      const int base = layer * n + iy * w;
      if (full_row) {
        fill_cells(base, 0, w, kOccConflict, kFixedCell);
      } else {
        const int left = std::min(bt, w);
        const int right = std::max(w - bt, 0);
        fill_cells(base, 0, left, kOccConflict, kFixedCell);
        fill_cells(base, right, w - right, kOccConflict, kFixedCell);
      }
    }
    const int vbase = iy * w;
    if (iy < bv || iy >= h - bv) {
      std::memset(via + vbase, kViaBlocked, static_cast<std::size_t>(w));
    } else {
      const int left = std::min(bv, w);
      const int right = std::max(w - bv, 0);
      std::memset(via + vbase, kViaBlocked, static_cast<std::size_t>(left));
      std::memset(via + vbase + right, kViaBlocked, static_cast<std::size_t>(w - right));
    }
  }
}

// --------------------------------------------------------------------- helpers

void validate(const Grid& grid, const char* caller) {
  const auto need = static_cast<std::size_t>(grid.L) * static_cast<std::size_t>(grid.N);
  const bool ok = grid.W > 0 && grid.H > 0 && grid.L >= 2 && grid.L <= kMaxLayers &&
                  static_cast<long long>(grid.W) * grid.H == grid.N &&
                  grid.cells.size() == need &&
                  grid.via_ok.size() == static_cast<std::size_t>(grid.N) &&
                  grid.via_ok_fixed.size() == static_cast<std::size_t>(grid.N) &&
                  grid.pad_near.size() == static_cast<std::size_t>(grid.N);
  if (!ok) throw std::invalid_argument(std::string(caller) + ": grid planes are inconsistent");
}

/// `_rasterise_all`'s starting point: every cell free, nothing fixed, a via may
/// sit everywhere, then the edge border.
void make_pristine(Grid& grid, const Rules& rules) {
  for (std::uint32_t& c : grid.cells) c &= kCellHistMask;
  std::memset(grid.via_ok.data(), kViaOk, grid.via_ok.size());
  std::memset(grid.via_ok_fixed.data(), kViaOk, grid.via_ok_fixed.size());
  std::memset(grid.pad_near.data(), 0, grid.pad_near.size());
  mark_border(grid, rules);
}


template <class Fn>
void run_parallel(int workers, Fn& fn) {
  std::vector<std::thread> pool;
  pool.reserve(static_cast<std::size_t>(workers - 1));
  for (int k = 1; k < workers; ++k) {
    pool.emplace_back([&fn, k]() { fn(k); });
  }
  fn(0);
  for (std::thread& t : pool) t.join();
}

/// Inclusive cell rectangle, empty when `x0 > x1`.
struct CellRect {
  int x0 = 0;
  int y0 = 0;
  int x1 = -1;
  int y1 = -1;

  [[nodiscard]] bool empty() const { return x0 > x1 || y0 > y1; }
};

/// Cells the item can reach when grown by `grow`, clipped to the board.  This is
/// the same rounding the scan uses, so it is a superset of every span the item
/// will produce - which is what makes band clipping free of side effects.
[[nodiscard]] CellRect cell_bounds(const Item& item, double grow, double g, int width, int height) {
  const Core core = core_of(item, grow);
  double xmin = core.x[0];
  double xmax = core.x[0];
  double ymin = core.y[0];
  double ymax = core.y[0];
  for (int i = 1; i < core.n; ++i) {
    xmin = std::min(xmin, core.x[i]);
    xmax = std::max(xmax, core.x[i]);
    ymin = std::min(ymin, core.y[i]);
    ymax = std::max(ymax, core.y[i]);
  }
  CellRect r;
  r.x0 = span_start((xmin - core.rho) / g - kEps, 0, width - 1);
  r.x1 = span_end((xmax + core.rho) / g + kEps, 0, width - 1);
  r.y0 = span_start((ymin - core.rho) / g - kEps, 0, height - 1);
  r.y1 = span_end((ymax + core.rho) / g + kEps, 0, height - 1);
  return r;
}

/// A worker's private planes for the band of destination rows it owns.  Four
/// bytes per cell of one band instead of a copy of the whole board, and the bands
/// of different workers are disjoint, so nothing is ever folded twice.
struct BandBuffer {
  int width = 0;
  int capacity = 0;  ///< rows the vectors can hold
  int y0 = 0;        ///< first destination row currently held
  int rows = 0;      ///< rows currently held, <= capacity
  int layers = 2;    ///< copper layers (must match the grid being folded into)
  std::vector<std::uint32_t> cell;  ///< packed occ/fixed lanes (hist stays 0)
  std::vector<std::uint8_t> via;

  void allocate(int band_width, int max_rows, int copper_layers) {
    width = band_width;
    capacity = max_rows;
    layers = copper_layers;
    const auto cells =
        static_cast<std::size_t>(band_width) * static_cast<std::size_t>(max_rows);
    const auto plane = static_cast<std::size_t>(layers) * cells;
    cell.assign(plane, pack_cell(kOccFree, 0, 0));
    via.assign(cells, kViaOk);
  }

  /// Start a band: everything free, nothing fixed, a via may sit everywhere.
  void begin(int band_y0, int band_rows) {
    y0 = band_y0;
    rows = band_rows;
    const std::size_t cells = static_cast<std::size_t>(width) * static_cast<std::size_t>(rows);
    std::fill(cell.begin(), cell.begin() + static_cast<std::ptrdiff_t>(layers * cells),
              pack_cell(kOccFree, 0, 0));
    std::memset(via.data(), kViaOk, cells);
  }

  [[nodiscard]] Window window() {
    Window w;
    w.cell = cell.data();
    w.via = via.data();
    w.stride = width;
    w.plane = width * rows;
    w.layers = layers;
    w.x0 = 0;
    w.x1 = width - 1;
    w.y0 = y0;
    w.y1 = y0 + rows - 1;
    return w;
  }
};

/// Fold one band's private planes into the grid rows it owns.  Only the two
/// lanes the band paints are folded; the grid's history is kept as it is.
void fold_band(Grid& grid, const BandBuffer& band) {
  const int w = grid.W;
  const int n = grid.N;
  const int src_plane = band.width * band.rows;
  for (int row = 0; row < band.rows; ++row) {
    const int iy = band.y0 + row;
    const int src = row * band.width;
    for (int layer = 0; layer < grid.L; ++layer) {
      const int dst = layer * n + iy * w;
      std::uint32_t* d = grid.cells.data() + dst;
      const std::uint32_t* s = band.cell.data() + layer * src_plane + src;
      for (int x = 0; x < w; ++x) {
        const std::uint32_t c = d[x];
        const std::uint8_t occ = fold_occ(cell_word_occ(c), cell_word_occ(s[x]));
        const std::uint8_t fix =
            static_cast<std::uint8_t>(cell_word_fixed(c) | cell_word_fixed(s[x]));
        d[x] = pack_cell(occ, fix, cell_word_hist(c));
      }
    }
    std::uint8_t* d_via = grid.via_ok.data() + iy * w;
    const std::uint8_t* s_via = band.via.data() + src;
    for (int x = 0; x < w; ++x) d_via[x] = static_cast<std::uint8_t>(d_via[x] & s_via[x]);
  }
}

/// Paint the two "a via fits next to a pad/hole" planes for one item.
/// `build` does this for every item after the banded pass; `mark` needs it for
/// the item it just committed, or the field proposes vias the commit rejects.
void paint_via_guards_planes(std::uint8_t* via_plane, std::uint8_t* near_plane, int width,
                             int height, const Item& item, const Rules& rules, double g) {
  auto block = [&](double cx, double cy, double rho) {
    const int x0 = std::max(0, static_cast<int>((cx - rho) / g));
    const int x1 = std::min(width - 1, static_cast<int>((cx + rho) / g));
    const int y0 = std::max(0, static_cast<int>((cy - rho) / g));
    const int y1 = std::min(height - 1, static_cast<int>((cy + rho) / g));
    for (int y = y0; y <= y1; ++y)
      for (int x = x0; x <= x1; ++x) {
        const double dx = static_cast<double>(x) * g - cx;
        const double dy = static_cast<double>(y) * g - cy;
        if (dx * dx + dy * dy > rho * rho) continue;
        via_plane[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + x] = 0;
      }
  };
  auto paint_pad = [&](const Item& pad, double rho) {
    const double cx = static_cast<double>(pad.a.x);
    const double cy = static_cast<double>(pad.a.y);
    const std::uint8_t id =
        pad.net == 0 || pad.net >= 255 ? 255 : static_cast<std::uint8_t>(pad.net);
    const int x0 = std::max(0, static_cast<int>((cx - rho) / g));
    const int x1 = std::min(width - 1, static_cast<int>((cx + rho) / g));
    const int y0 = std::max(0, static_cast<int>((cy - rho) / g));
    const int y1 = std::min(height - 1, static_cast<int>((cy + rho) / g));
    for (int y = y0; y <= y1; ++y)
      for (int x = x0; x <= x1; ++x) {
        const double dx = static_cast<double>(x) * g - cx;
        const double dy = static_cast<double>(y) * g - cy;
        if (dx * dx + dy * dy > rho * rho) continue;
        std::uint8_t& v = near_plane[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + x];
        if (v == 0) v = id;
        else if (v != id) v = 255;
      }
  };
  auto paint_any = [&](double cx, double cy, double rho) {
    const int x0 = std::max(0, static_cast<int>((cx - rho) / g));
    const int x1 = std::min(width - 1, static_cast<int>((cx + rho) / g));
    const int y0 = std::max(0, static_cast<int>((cy - rho) / g));
    const int y1 = std::min(height - 1, static_cast<int>((cy + rho) / g));
    for (int y = y0; y <= y1; ++y)
      for (int x = x0; x <= x1; ++x) {
        const double dx = static_cast<double>(x) * g - cx;
        const double dy = static_cast<double>(y) * g - cy;
        if (dx * dx + dy * dy > rho * rho) continue;
        near_plane[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + x] = 255;
      }
  };
  if (item.kind == Kind::Pad) {
    const double hx = static_cast<double>(item.hx) + item.radius;
    const double hy = static_cast<double>(item.hy) + item.radius;
    const double pad_ring =
        static_cast<double>(rules.via_diameter) / 2.0 +
        static_cast<double>(item.clearance > 0
                                ? std::max(item.clearance, rules.clearance)
                                : rules.clearance);
    const double rho = std::hypot(hx, hy) + pad_ring;
    block(static_cast<double>(item.a.x), static_cast<double>(item.a.y), rho);
    paint_pad(item, rho);
  }
  if (item.drill > 0) {
    const double rho = static_cast<double>(item.drill) / 2.0 +
                       static_cast<double>(rules.hole_to_hole) +
                       static_cast<double>(rules.via_drill) / 2.0;
    block(static_cast<double>(item.a.x), static_cast<double>(item.a.y), rho);
    paint_any(static_cast<double>(item.a.x), static_cast<double>(item.a.y), rho);
  }
  if (item.npth && rules.copper_to_hole > 0) {
    const Item hole = geom::drill_shape(item);
    const double grow = static_cast<double>(rules.copper_to_hole) +
                        static_cast<double>(rules.via_diameter) / 2.0 + kMargin;
    scan(core_of(hole, grow), g, 0, 0, width - 1, height - 1,
         [&](int y, int x0, int x1) {
           std::fill_n(via_plane + static_cast<std::size_t>(y) * width + x0, x1 - x0 + 1, 0);
           std::fill_n(near_plane + static_cast<std::size_t>(y) * width + x0, x1 - x0 + 1, 255);
         });
  }
}

void paint_via_guards(Grid& grid, const Item& item, const Rules& rules, double g) {
  paint_via_guards_planes(grid.via_ok_fixed.data(), grid.pad_near.data(), grid.W, grid.H,
                          item, rules, g);
}

/// Mark one item into the whole board.
void mark_full(Grid& grid, const Item& item, const Rules& rules, double g) {
  Window w;
  w.grid = &grid;
  w.cell = grid.cells.data();
  w.via = grid.via_ok.data();
  w.stride = grid.W;
  w.plane = grid.N;
  w.layers = grid.L;
  w.x0 = 0;
  w.y0 = 0;
  w.x1 = grid.W - 1;
  w.y1 = grid.H - 1;
  mark_item(w, item, rules, g);
}

}  // namespace

// ------------------------------------------------------------------ public API

void paint_via_guards_all(Grid& grid, std::span<const Item> items, const Rules& rules) {
  validate(grid, "paint_via_guards_all");
  const double g = static_cast<double>(grid.cell);
  if (!(g > 0.0) || grid.N == 0) return;
  std::fill(grid.via_ok_fixed.begin(), grid.via_ok_fixed.end(), kViaOk);
  std::fill(grid.pad_near.begin(), grid.pad_near.end(), 0);
  for (const Item& item : items) paint_via_guards(grid, item, rules, g);
}

Grid make_grid(nm width, nm height, nm cell, const Rules& rules, int layers,
               const std::vector<std::vector<Pt>>* outline) {
  if (cell <= 0) throw std::invalid_argument("make_grid: cell size must be positive");
  if (width <= 0 || height <= 0) throw std::invalid_argument("make_grid: board extent must be positive");

  const double g = static_cast<double>(cell);
  Grid grid;
  grid.cell = cell;
  grid.L = std::clamp(layers, 2, kMaxLayers);
  // Same rule as `Router.__init__`: round(board / grid) + 1 points per axis.
  const double nx = static_cast<double>(width) / g + 1.0;
  const double ny = static_cast<double>(height) / g + 1.0;
  if (nx > static_cast<double>(std::numeric_limits<int>::max()) ||
      ny > static_cast<double>(std::numeric_limits<int>::max()))
    throw std::invalid_argument("make_grid: board is too large for this grid cell");
  grid.W = static_cast<int>(std::lround(static_cast<double>(width) / g)) + 1;
  grid.H = static_cast<int>(std::lround(static_cast<double>(height) / g)) + 1;
  const std::int64_t n64 = static_cast<std::int64_t>(grid.W) * grid.H;
  if (n64 > std::numeric_limits<int>::max())
    throw std::invalid_argument("make_grid: grid has too many cells; use a coarser --grid");
  grid.N = static_cast<int>(n64);
  // Every caller indexes the field with `int` (`Grid::idx`, the heap and the
  // distance plane), so `L*N` must also fit.  Checking `N` alone lets a thick
  // stack overflow `plane = L*N` on a board that still passes the W*H test.
  const std::int64_t plane64 = static_cast<std::int64_t>(grid.L) * grid.N;
  if (plane64 > std::numeric_limits<int>::max())
    throw std::invalid_argument(
        "make_grid: too many layer-cells; use a coarser --grid or fewer layers");
  if (outline != nullptr && !outline->empty()) grid.outline = *outline;

  const auto cells = static_cast<std::size_t>(grid.N);
  const auto plane = static_cast<std::size_t>(grid.L) * cells;
  grid.cells.assign(plane, pack_cell(kOccFree, 0, 0));
  grid.via_ok.assign(cells, kViaOk);
  grid.via_ok_fixed.assign(cells, kViaOk);
  grid.pad_near.assign(cells, 0);
  mark_border(grid, rules);
  return grid;
}

void mark(Grid& grid, const Item& item, const Rules& rules) {
  ++grid.version;
  validate(grid, "mark");
  const double g = static_cast<double>(grid.cell);
  if (!(g > 0.0) || grid.N == 0) return;
  mark_full(grid, item, rules, g);
  paint_via_guards(grid, item, rules, g);
}

void block(Grid& grid, int layer, int x, int y) {
  if (layer < 0 || layer >= grid.L) return;
  if (x < 0 || y < 0 || x >= grid.W || y >= grid.H) return;
  const int i = grid.idx(layer, x, y);
  if (static_cast<std::size_t>(i) >= grid.cells.size()) return;
  std::uint32_t& c = grid.cells[static_cast<std::size_t>(i)];
  c = pack_cell(kOccConflict, kFixedCell, cell_word_hist(c));
  ++grid.version;
}

/// Hash of the immutable pad geometry that contributes to the via guard planes.
/// Pads are never ripped and never created by the router, so a base plane
/// painted from them stays valid for the whole route; the hash is a safety net
/// for a caller that reuses a grid with a different pad set.
[[nodiscard]] std::uint64_t pad_guard_signature(std::span<const Item> items) {
  std::uint64_t h = 0x9E3779B97F4A7C15ull;
  std::uint64_t count = 0;
  auto mix = [&](std::uint64_t v) {
    h ^= v;
    h *= 0x100000001B3ull;
  };
  for (const Item& it : items) {
    if (it.kind != Kind::Pad) continue;
    ++count;
    mix(static_cast<std::uint64_t>(it.net));
    mix(static_cast<std::uint64_t>(it.layer_mask));
    mix(static_cast<std::uint64_t>(it.a.x));
    mix(static_cast<std::uint64_t>(it.a.y));
    mix(static_cast<std::uint64_t>(it.radius));
    mix(static_cast<std::uint64_t>(it.hx));
    mix(static_cast<std::uint64_t>(it.hy));
    mix(static_cast<std::uint64_t>(it.drill));
    mix(static_cast<std::uint64_t>(it.drill_y));
    mix(static_cast<std::uint64_t>(it.drill_offset.x));
    mix(static_cast<std::uint64_t>(it.drill_offset.y));
    mix(it.npth);
    mix(static_cast<std::uint64_t>(it.clearance));
    mix(std::bit_cast<std::uint64_t>(it.ca));
    mix(std::bit_cast<std::uint64_t>(it.sa));
  }
  mix(count);
  return h;
}

/// C6: the guard planes are `pads` (copied from a base painted once) folded
/// with every non-pad item (router-created copper and pre-existing vias, whose
/// holes can be ripped and must therefore not live in the base).
void paint_guards_cached(Grid& grid, std::span<const Item> items, const Rules& rules,
                         double g) {
  const std::uint64_t sig = pad_guard_signature(items) ^ static_cast<std::uint64_t>(rules.copper_to_hole);
  const std::size_t cells = grid.via_ok_fixed.size();
  if (!grid.guard_base_valid || grid.guard_base_sig != sig ||
      grid.via_ok_fixed_base.size() != cells || grid.pad_near_base.size() != cells) {
    grid.via_ok_fixed_base.assign(cells, kViaOk);
    grid.pad_near_base.assign(cells, 0);
    for (const Item& item : items) {
      if (item.kind != Kind::Pad) continue;
      paint_via_guards_planes(grid.via_ok_fixed_base.data(), grid.pad_near_base.data(),
                              grid.W, grid.H, item, rules, g);
    }
    grid.guard_base_valid = true;
    grid.guard_base_sig = sig;
  }
  std::memcpy(grid.via_ok_fixed.data(), grid.via_ok_fixed_base.data(), cells);
  std::memcpy(grid.pad_near.data(), grid.pad_near_base.data(), cells);
  for (const Item& item : items) {
    if (item.kind == Kind::Pad) continue;
    paint_via_guards(grid, item, rules, g);
  }
}

void build(Grid& grid, std::span<const Item> items, const Rules& rules) {
  ++grid.version;
  validate(grid, "build");
  make_pristine(grid, rules);

  const double g = static_cast<double>(grid.cell);
  const int count = static_cast<int>(items.size());
  if (!(g > 0.0) || count == 0 || grid.N == 0) {
    // The pristine planes already are the empty board's guards; a stale pad
    // base must not be reused by a later build.
    grid.guard_base_valid = false;
    return;
  }

  unsigned hardware = std::thread::hardware_concurrency();
  if (hardware == 0) hardware = 1;
  // The work is split by destination rows, not by item: every worker owns a
  // band of rows and its own planes for that band, so two workers never touch
  // the same cell and no barrier is needed between marking and folding.  Bands
  // are taken from a counter, so a dense patch of copper does not land on one
  // worker.  kMinBandRows keeps the per-band overhead (clearing the buffer)
  // below the work it saves.
  constexpr int kMinBandRows = 8;
  const int bands = std::min(std::min(grid.H, static_cast<int>(hardware) * 4),
                             std::max(1, grid.H / kMinBandRows));
  const int workers = static_cast<int>(
      std::min<std::size_t>({static_cast<std::size_t>(hardware), static_cast<std::size_t>(count),
                             static_cast<std::size_t>(bands)}));
  if (workers <= 1) {
    for (const Item& item : items) mark_full(grid, item, rules, g);
    paint_guards_cached(grid, items, rules, g);
    if (rules.via_anywhere) {
      std::fill(grid.via_ok.begin(), grid.via_ok.end(), 1);
      std::fill(grid.via_ok_fixed.begin(), grid.via_ok_fixed.end(), 1);
    }
    return;
  }

  const int tallest = (grid.H + bands - 1) / bands;
  auto band_first = [&](int b) {
    return static_cast<int>(static_cast<long long>(grid.H) * b / bands);
  };
  auto band_rows = [&](int b) { return band_first(b + 1) - band_first(b); };

  // Which rows each item can reach, once: a worker can then skip the items that
  // cannot touch its band without paying for the scan conversion.
  std::vector<CellRect> bounds(static_cast<std::size_t>(count));
  for (int i = 0; i < count; ++i) {
    const Item& item = items[static_cast<std::size_t>(i)];
    bounds[static_cast<std::size_t>(i)] =
        cell_bounds(item, max_grow(item, rules), g, grid.W, grid.H);
  }

  std::atomic<int> next_band{0};
  auto mark_bands = [&](int) {
    BandBuffer band;
    band.allocate(grid.W, tallest, grid.L);
    for (;;) {
      const int b = next_band.fetch_add(1, std::memory_order_relaxed);
      if (b >= bands) break;
      const int rows = band_rows(b);
      if (rows <= 0) continue;
      const int y0 = band_first(b);
      const int y1 = y0 + rows - 1;
      band.begin(y0, rows);
      Window w = band.window();
      w.grid = &grid;
      for (int i = 0; i < count; ++i) {
        const CellRect& box = bounds[static_cast<std::size_t>(i)];
        if (box.empty() || box.y1 < y0 || box.y0 > y1) continue;
        mark_item(w, items[static_cast<std::size_t>(i)], rules, g);
      }
      fold_band(grid, band);
    }
  };
  run_parallel(workers, mark_bands);

  // `via_ok_fixed`: same question as `via_ok` but only pads and holes block, so
  // the field may put a via on the net's own track without hitting a foreign pad.
  // C6: the pad part is copied from the cached base; only non-pad drilled items
  // are painted per build.
  paint_guards_cached(grid, items, rules, g);

  if (rules.via_anywhere) {
    std::fill(grid.via_ok.begin(), grid.via_ok.end(), 1);
    std::fill(grid.via_ok_fixed.begin(), grid.via_ok_fixed.end(), 1);
  }
}

}  // namespace openpda
