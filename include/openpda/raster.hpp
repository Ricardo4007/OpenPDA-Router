// The raster.  Two copper layers on a square grid; one packed 32-bit word per
// layer-cell holding the net id, the "cannot be ripped" flag and the negotiated
// congestion history.
#pragma once

#include <cstdint>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "openpda/core.hpp"

namespace openpda {

inline constexpr std::uint8_t kOccFree = 0;
inline constexpr std::uint8_t kOccConflict = 255;  ///< two nets claim the cell

// --------------------------------------------------------------- cell layout
//
// A3: the field search used to read three separate random planes per cell
// (`occ` u8, `fixed` u8, `hist` u16).  Every relaxation needs at least two of
// them and a via needs all three for every layer, so the three streams were
// three cache-line/TLB misses per step.  They now share one 32-bit word:
//
//   bits  0..7   occ    net id, kOccFree, or kOccConflict
//   bits  8..15  fixed  1 = pad / board edge, may not be ripped
//   bits 16..31  hist   negotiated congestion history, capped at 60000
//
// The lanes are independent: a setter never disturbs the other two.  The layout
// is part of the raster contract -- `field_gpu.cpp` unpacks it into the kernel's
// separate planes once per upload, and `test_raster.cpp` keeps a three-plane
// shadow of the pre-A3 representation and compares every lane against it.
inline constexpr unsigned kCellOccShift = 0;
inline constexpr unsigned kCellFixedShift = 8;
inline constexpr unsigned kCellHistShift = 16;
inline constexpr std::uint32_t kCellOccMask = 0x0000'00FFu;
inline constexpr std::uint32_t kCellFixedMask = 0x0000'FF00u;
inline constexpr std::uint32_t kCellHistMask = 0xFFFF'0000u;

[[nodiscard]] constexpr std::uint8_t cell_word_occ(std::uint32_t word) {
  return static_cast<std::uint8_t>((word & kCellOccMask) >> kCellOccShift);
}
[[nodiscard]] constexpr std::uint8_t cell_word_fixed(std::uint32_t word) {
  return static_cast<std::uint8_t>((word & kCellFixedMask) >> kCellFixedShift);
}
[[nodiscard]] constexpr std::uint16_t cell_word_hist(std::uint32_t word) {
  return static_cast<std::uint16_t>(word >> kCellHistShift);
}
[[nodiscard]] constexpr std::uint32_t pack_cell(std::uint8_t occ, std::uint8_t fixed,
                                               std::uint16_t hist) {
  return (static_cast<std::uint32_t>(occ) << kCellOccShift) |
         (static_cast<std::uint32_t>(fixed) << kCellFixedShift) |
         (static_cast<std::uint32_t>(hist) << kCellHistShift);
}
[[nodiscard]] constexpr std::uint32_t with_cell_occ(std::uint32_t word, std::uint8_t occ) {
  return (word & ~kCellOccMask) | (static_cast<std::uint32_t>(occ) << kCellOccShift);
}
[[nodiscard]] constexpr std::uint32_t with_cell_fixed(std::uint32_t word, std::uint8_t fixed) {
  return (word & ~kCellFixedMask) | (static_cast<std::uint32_t>(fixed) << kCellFixedShift);
}
[[nodiscard]] constexpr std::uint32_t with_cell_hist(std::uint32_t word, std::uint16_t hist) {
  return (word & ~kCellHistMask) | (static_cast<std::uint32_t>(hist) << kCellHistShift);
}

/// Proxy for one lane of a packed cell, so `grid.occ[i] = v` / `grid.hist[i]`
/// keep working for the tests and the planner.  It reads and writes only its own
/// lane (a read-modify-write of the packed word), so it can never alias another
/// lane.  The field and the rasteriser do not use it: they read the whole word
/// once through the `Grid::cell_*` accessors so the compiler sees one load.
template <unsigned Shift, unsigned Bits>
class CellLaneRef {
 public:
  using value_type = std::conditional_t<Bits == 8, std::uint8_t, std::uint16_t>;

  explicit constexpr CellLaneRef(std::uint32_t* word) : word_(word) {}

  [[nodiscard]] operator value_type() const {
    return static_cast<value_type>((*word_ >> Shift) & lane_mask());
  }

  CellLaneRef& operator=(value_type value) {
    *word_ = (*word_ & ~(lane_mask() << Shift)) | ((static_cast<std::uint32_t>(value) & lane_mask()) << Shift);
    return *this;
  }
  CellLaneRef& operator=(const CellLaneRef& other) {
    return *this = static_cast<value_type>(other);
  }

 private:
  [[nodiscard]] static constexpr std::uint32_t lane_mask() {
    return Bits >= 32 ? ~std::uint32_t{0} : ((std::uint32_t{1} << Bits) - 1u);
  }

  std::uint32_t* word_;
};

/// A whole-lane view over `Grid::cells`.  `size()` and `assign()` mirror the
/// `std::vector` interface the three old planes had; `assign` grows the shared
/// plane from empty and zeroes the other lanes, and otherwise rewrites only this
/// lane.  It holds a pointer to the owning vector, so it must be rebound when
/// the Grid object itself is copied or moved (the Grid special members do that).
template <unsigned Shift, unsigned Bits>
class CellLane {
 public:
  using value_type = typename CellLaneRef<Shift, Bits>::value_type;
  using reference = CellLaneRef<Shift, Bits>;

  [[nodiscard]] constexpr value_type operator[](std::size_t i) const {
    return static_cast<value_type>(((*cells_)[i] >> Shift) & mask());
  }
  [[nodiscard]] constexpr reference operator[](std::size_t i) {
    return reference(&(*cells_)[i]);
  }
  [[nodiscard]] constexpr std::size_t size() const { return cells_ ? cells_->size() : 0; }
  [[nodiscard]] constexpr bool empty() const { return size() == 0; }

  void assign(std::size_t count, value_type value) {
    if (cells_->size() != count) cells_->assign(count, 0u);
    const std::uint32_t bits =
        (static_cast<std::uint32_t>(value) & mask()) << Shift;
    for (std::uint32_t& word : *cells_)
      word = (word & ~(mask() << Shift)) | bits;
  }

  /// Bind to the plane that owns this lane.  Called by the Grid special members.
  constexpr void bind(std::vector<std::uint32_t>* cells) { cells_ = cells; }

 private:
  [[nodiscard]] static constexpr std::uint32_t mask() {
    return Bits >= 32 ? ~std::uint32_t{0} : ((std::uint32_t{1} << Bits) - 1u);
  }

  std::vector<std::uint32_t>* cells_ = nullptr;
};

/// Everything the raster stores except the lane views.  Split out so `Grid`'s
/// copy/move operations can be member-wise and automatic (the implicit
/// `GridData` special members do the work) and then only rebind the views.  A
/// member added here is copied/moved correctly without touching `Grid`; a member
/// added to `Grid` itself would not be.
struct GridData {
  int W = 0;
  int H = 0;
  int N = 0;          ///< W * H
  /// Copper layers actually routed (2..kMaxLayers).  Everything that used to
  /// assume two layers sizes itself from this now; 2 is the old behaviour.
  int L = 2;
  nm cell = 50'000;

  /// A3: L*N packed cells (occ | fixed << 8 | hist << 16).
  std::vector<std::uint32_t> cells;
  std::vector<std::uint8_t> via_ok;  ///< N: 1 = a via centre may sit here
  /// N: 1 = a via centre clears every *pad and hole* within its diameter,
  /// ignoring soft copper.  The field uses it for a via placed on the net's
  /// own track, which the net-agnostic `via_ok` forbids.
  std::vector<std::uint8_t> via_ok_fixed;
  /// N: which net's pad is close enough to matter for the own-copper via
  /// exemption.  0 = none, 1..254 = that net, 255 = several nets (or a hole,
  /// which is foreign to everyone).  A via on the net's own track may sit
  /// closer than `clearance` to its *own* pads but never to another net's.
  std::vector<std::uint8_t> pad_near;
  /// Closed board outline in grid coordinates (origin already removed).  Empty
  /// means the historical rectangle (0,0)-(W-1,H-1).  `build` re-marks the
  /// border from this, so a concave board keeps its notch blocked on every
  /// reset.
  std::vector<std::vector<Pt>> outline;
  /// Bumped by every `build`/`mark`, so a backend can keep its own copy of the
  /// occupancy planes and upload them only when they actually changed.
  std::uint64_t version = 0;
  /// C6: base copies of the two pad/hole guard planes, painted from the
  /// immutable pads only.  `build` copies them instead of repainting every pad
  /// and then paints only the router-created copper's guards.  `guard_base_sig`
  /// hashes the pad geometry so a changed pad set invalidates the base.
  bool guard_base_valid = false;
  std::uint64_t guard_base_sig = 0;
  std::vector<std::uint8_t> via_ok_fixed_base;
  std::vector<std::uint8_t> pad_near_base;
  std::array<bool, 255> protected_nets{};
  std::vector<std::uint32_t> editable_uids;  ///< sorted allow-list; empty means unrestricted
};

struct Grid : GridData {
  /// Compatibility views over `Grid::cells` (the three pre-A3 plane names).
  /// `occ[i]`, `fixed[i]` and `hist[i]` index the same packed word; the raster
  /// and the field use `cell_occ(i)` / `cell_fixed(i)` / `cell_hist(i)` and the
  /// setters instead.
  CellLane<kCellOccShift, 8> occ;
  CellLane<kCellFixedShift, 8> fixed;
  CellLane<kCellHistShift, 16> hist;

  Grid() { rebind_lanes(); }
  Grid(const Grid& other) : GridData(other) { rebind_lanes(); }
  Grid(Grid&& other) noexcept : GridData(std::move(other)) { rebind_lanes(); }
  Grid& operator=(const Grid& other) {
    GridData::operator=(other);
    rebind_lanes();
    return *this;
  }
  Grid& operator=(Grid&& other) noexcept {
    GridData::operator=(std::move(other));
    rebind_lanes();
    return *this;
  }

  void rebind_lanes() {
    occ.bind(&cells);
    fixed.bind(&cells);
    hist.bind(&cells);
  }

  [[nodiscard]] int idx(int layer, int x, int y) const { return layer * N + y * W + x; }
  [[nodiscard]] int cell_x(int idx) const { return idx % W; }
  [[nodiscard]] int cell_y(int idx) const { return (idx % N) / W; }
  [[nodiscard]] int cell_layer(int idx) const { return idx / N; }

  /// Packed-cell accessors.  `i` is one of the `L*N` cell indices `idx()`
  /// returns.  These read the whole word once, which is the point of A3.
  [[nodiscard]] std::uint8_t cell_occ(std::size_t i) const { return cell_word_occ(cells[i]); }
  [[nodiscard]] std::uint8_t cell_fixed(std::size_t i) const { return cell_word_fixed(cells[i]); }
  [[nodiscard]] std::uint16_t cell_hist(std::size_t i) const { return cell_word_hist(cells[i]); }
  void set_cell_occ(std::size_t i, std::uint8_t v) { cells[i] = with_cell_occ(cells[i], v); }
  void set_cell_fixed(std::size_t i, std::uint8_t v) { cells[i] = with_cell_fixed(cells[i], v); }
  void set_cell_hist(std::size_t i, std::uint16_t v) { cells[i] = with_cell_hist(cells[i], v); }
};

/// Allocate the grids and mark the border strip that violates edge clearance.
/// `layers` is the number of routed copper layers (2..kMaxLayers).  The plane
/// buffer is sized `layers * N`, so a caller that forgets it gets the old
/// two-layer behaviour rather than a silent mismatch.  `outline` is an optional
/// closed polygon set in internal coordinates; nullptr keeps the rectangle.
[[nodiscard]] Grid make_grid(nm width, nm height, nm cell, const Rules& rules, int layers = 2,
                             const std::vector<std::vector<Pt>>* outline = nullptr);

/// Rasterise every item (pads are fixed, everything else soft).  Parallel.
void build(Grid& grid, std::span<const Item> items, const Rules& rules);

/// Add one item's coverage.  Monotone: never clears a cell.  Used after a
/// commit inside a pass, when a full rebuild is not worth it.
void mark(Grid& grid, const Item& item, const Rules& rules);

/// Test/diagnostic reference for the via guard planes: reset `via_ok_fixed` to
/// 1 and `pad_near` to 0, then paint every item's guards.  `build` must produce
/// byte-identical planes (C6 compares them).
void paint_via_guards_all(Grid& grid, std::span<const Item> items, const Rules& rules);

/// Mark a cell as unusable for every net (used for board-edge and keepouts).
void block(Grid& grid, int layer, int x, int y);

}  // namespace openpda
