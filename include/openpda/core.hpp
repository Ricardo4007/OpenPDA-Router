// Core types for the native autorouter.  Everything here is header-only on
// purpose: the modules that implement behaviour (geometry, raster, search,
// router) must not need to agree on anything except this file.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace openpda {

using nm = std::int64_t;
inline constexpr nm NM_PER_MM = 1'000'000;

struct Pt {
  nm x = 0;
  nm y = 0;
  friend bool operator==(const Pt&, const Pt&) = default;
};

struct Rect {
  nm x0 = 0, y0 = 0, x1 = 0, y1 = 0;
  [[nodiscard]] bool valid() const { return x1 >= x0 && y1 >= y0; }
  [[nodiscard]] nm width() const { return x1 - x0; }
  [[nodiscard]] nm height() const { return y1 - y0; }
  void grow(nm d) { x0 -= d; y0 -= d; x1 += d; y1 += d; }
  [[nodiscard]] bool overlaps(const Rect& o) const {
    return !(o.x0 > x1 || o.x1 < x0 || o.y0 > y1 || o.y1 < y0);
  }
};

enum class Kind : std::uint8_t { Segment = 0, Via = 1, Pad = 2 };

inline constexpr int kLayerF = 0;
inline constexpr int kLayerB = 1;
/// Hard cap on routed copper layers.  `layer_mask` is a uint8_t bitmask, so 8
/// is the most layers it can address.
inline constexpr int kMaxLayers = 8;
inline constexpr std::uint8_t kBitF = 1u << 0;
/// Bit of the bottom layer.  Kept next to `kBitF` because the tests (and any
/// caller that builds a two-layer item by hand) need both.
inline constexpr std::uint8_t kBitB = 1u << 1;

/// Copper that can be ripped up is "soft"; pads and the board edge are "fixed".
struct Item {
  Kind kind = Kind::Segment;
  std::uint32_t net = 0;              ///< 0 = no net
  std::uint8_t layer_mask = kBitF;    ///< bit set per copper layer
  Pt a{};                             ///< segment start, or centre of via/pad
  Pt b{};                             ///< segment end (== a for via/pad)
  nm radius = 0;                      ///< half width / via radius / pad corner radius
  nm hx = 0, hy = 0;                  ///< pad half extents before the corner radius
  double ca = 1.0, sa = 0.0;          ///< pad rotation (cos/sin)
  nm drill = 0;                       ///< plated hole diameter, 0 = none
  /// Explicit clearance owed by this item: the pad-level override from the
  /// board file (`(clearance 1.55)`), a `--net-clearance` value, or a neckdown
  /// rule.  0 means "use the board default".  The requirement of a pair is the
  /// larger of the two explicit values (KiCad: the larger netclass clearance),
  /// which is why ignoring a pad override under-clears mounting holes.
  nm clearance = 0;
  bool smd = false;
  bool legacy = false;                ///< existed before the router ran
  bool locked = false;                 ///< KiCad lock or explicit object protection
  bool npth = false;                   ///< non-plated mechanical drill
  std::uint32_t uid = 0;              ///< 0 = created by the router; else source index + 1
  std::uint32_t replaces = 0;         ///< source uid for a cut or relayered piece
  nm drill_y = 0;                      ///< second local dimension of an oval drill
  Pt drill_offset{};                  ///< drill centre offset in board coordinates

  [[nodiscard]] bool on_layer(int layer) const {
    if (layer < 0 || layer >= kMaxLayers) return false;
    return (layer_mask & (1u << layer)) != 0;
  }
  [[nodiscard]] bool fixed() const { return kind == Kind::Pad || locked; }
};

struct Rules {
  nm grid = 50'000;              ///< 0.05 mm
  nm track_width = 200'000;
  nm clearance = 210'000;
  nm via_diameter = 600'000;
  nm via_drill = 300'000;
  nm edge_clearance = 500'000;
  nm hole_to_hole = 250'000;
  nm via_to_own_pad = 100'000;
  /// Diagnostic: let a via sit anywhere.  Used to tell "the corridor is
  /// closed by pads" from "the corridor is closed because no via fits".
  bool via_anywhere = false;
  /// Largest explicit clearance on the board (per-net or per-pad).  Exact
  /// conflict queries must look this far or they miss a wide-clearance
  /// neighbour.  0 means "no item asks for more than `clearance`".
  nm clearance_reach = 0;
  nm copper_to_hole = 0;        ///< explicit copper-to-NPTH clearance; 0 disables the rule
};

/// One resistor between a cell and its neighbour, in "tenths of a cell".
inline constexpr std::uint32_t kCostStraight = 10;
inline constexpr std::uint32_t kCostDiagonal = 14;
inline constexpr std::uint32_t kCostVia = 150;

/// A parsed board. `raw` is the original file text, kept so the writer can do a
/// surgical edit instead of re-serialising 38k lines of KiCad.
struct Board {
  struct PadIdentity {
    std::string endpoint;  ///< footprint reference + '.' + pad number
    std::string uuid;
  };
  std::vector<Item> items;
  std::vector<PadIdentity> pad_ids;  ///< parsed pads form the prefix of items
  std::vector<std::string> net_names;  ///< index 0 is "" (no net)
  /// Number of copper layers the file declares (F.Cu ... B.Cu).
  int layers = 2;
  nm width = 0;
  nm height = 0;
  /// Added back to every coordinate when a router-created item is written, so a
  /// board that does not start at (0,0) round-trips unchanged.
  nm origin_x = 0;
  nm origin_y = 0;
  /// Closed board outlines in internal coordinates (origin already removed).
  /// The first loop is normally the outer edge; further loops are cutouts.
  /// Containment is even-odd, so a cutout is a hole.  Empty = the historical
  /// rectangle (0,0)-(width,height).
  std::vector<std::vector<Pt>> outlines;
  std::string source_path;
};

/// One filled island of a copper pour, pre-rasterised by the caller.
///
/// `spans` are inclusive `(row, col0, col1)` grid rows at `Rules::grid`, the same
/// shape the router's own grid uses, so an island can be treated exactly like a
/// cluster of copper cells.  Lives in core.hpp because both the KiCad reader and
/// the router need it.
struct ZoneIsland {
  std::uint32_t net = 0;                 ///< resolved net id, 0 = none
  int layer = 0;                         ///< kLayerF / kLayerB
  std::vector<std::array<int, 3>> spans; ///< (row, col0, col1), inclusive
  /// A `copperpour not_allowed` rule area.  Its spans are a hole in every
  /// pour, so the router must not treat the cell as a same-net island.
  bool keepout = false;
};

[[nodiscard]] inline std::uint32_t net_index(std::vector<std::string>& names,
                                             const std::string& name) {
  if (name.empty()) return 0;
  for (std::uint32_t i = 1; i < names.size(); ++i)
    if (names[i] == name) return i;
  names.push_back(name);
  return static_cast<std::uint32_t>(names.size() - 1);
}

}  // namespace openpda
