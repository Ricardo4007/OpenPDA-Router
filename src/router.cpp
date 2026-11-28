// The routing driver.
//
// Shape of the algorithm, and why it is not the Python one:
//
//   * no recursion and no "retry this connection 8 times".  A connection is
//     attempted once per pass; if it rips copper, the ripped nets wait for the
//     next pass (FreeRouting 2.0.1 does exactly this, and the reason it matters
//     is in research/router-efficiency.md §3.2: the old loop re-solved the same
//     connection against an unchanged board eight times).
//   * every pass ends by scoring the board; the best-scoring board is kept as
//     the incumbent and restored on stagnation (KiCad keeps a node stack,
//     FreeRouting keeps 30 scored snapshots).
//   * a do-not-rip relation breaks A<->B cycles structurally instead of hoping
//     the prices separate.
//   * the search result is tri-state.  `exhausted` means the reachable space was
//     explored and the target is provably unreachable; it is remembered and
//     never retried in this run.
#include "openpda/region.hpp"
#include "openpda/router.hpp"

#include <algorithm>
#include <bit>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <queue>
#include <set>
#include <sstream>
#include <thread>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "openpda/field.hpp"
#include "openpda/geom.hpp"
#include "openpda/planner.hpp"
#include "openpda/raster.hpp"
#include "openpda/select.hpp"
#include "openpda/stage5.hpp"

namespace openpda {
namespace {

using Clock = std::chrono::steady_clock;

[[nodiscard]] double seconds_since(Clock::time_point t0) {
  return std::chrono::duration<double>(Clock::now() - t0).count();
}

void cells_of_item(const Grid& g, const Item& item, std::vector<std::int32_t>& out,
                   bool clear_first);

struct UnionFind {
  std::vector<int> parent;
  void reset(std::size_t n) {
    parent.resize(n);
    std::iota(parent.begin(), parent.end(), 0);
  }
  int find(int a) {
    while (parent[a] != a) {
      parent[a] = parent[parent[a]];
      a = parent[a];
    }
    return a;
  }
  void join(int a, int b) {
    a = find(a);
    b = find(b);
    if (a != b) parent[a] = b;
  }
};

using Cluster = std::vector<std::uint32_t>;

// ---------------------------------------------------------------------------
// A uniform spatial hash over item bounding boxes.  Rebuilt whenever the item
// list changes, which is cheap (a few thousand items).
//
// C2 tried a dense bucket rectangle instead of this map.  It is faster at the
// index itself (4.6-12x on `build`) but slower overall on both benchmark
// boards: the bucket rectangle's footprint and per-build clear cost more than
// the saved hash work (+1.3% on Hades GND).  The append-only fast path below is
// kept: it is what lets the C3 cell cache survive a commit, and removing it
// costs +6.1% on Hades GND.
// ---------------------------------------------------------------------------
class ItemIndex {
 public:
  void build(std::span<const Item> items, nm bucket) {
    items_ = items.data();
    count_ = items.size();
    bucket_ = bucket;
    sparse_.clear();
    components_.parent.clear();
    net_members_.clear();
    // Item geometry/count changed: no cached cell list can be trusted.
    cells_.clear();
    cells_valid_.clear();
    cells_sig_ = 0;
    for (std::uint32_t i = 0; i < count_; ++i) {
      const Rect b = geom::bbox(items[i]);
      for (int y = key(b.y0); y <= key(b.y1); ++y)
        for (int x = key(b.x0); x <= key(b.x1); ++x) sparse_[pack(x, y)].push_back(i);
    }
  }

  /// Append-only fast path: the first `count_` items are unchanged and `items`
  /// only adds new ones.  Returns false when that cannot be proven from the
  /// index state alone (a shorter list), in which case the caller must `build`.
  /// The new indices are larger than every existing one, so each bucket keeps
  /// its ascending item order.
  bool append(std::span<const Item> items) {
    if (items.data() == nullptr || items.size() < count_ || bucket_ <= 0) return false;
    if (items.size() == count_) {
      // A same-size span is only the same list when it is literally the same
      // storage.  `std::vector::reserve` can move it without changing contents,
      // and a swap with another list of equal size would otherwise leave the
      // cached cells and the buckets describing the old items; a full rebuild
      // is cheap insurance for both.
      return items.data() == items_;
    }
    items_ = items.data();
    for (std::size_t i = count_; i < items.size(); ++i) {
      const auto idx = static_cast<std::uint32_t>(i);
      const Rect b = geom::bbox(items[i]);
      for (int y = key(b.y0); y <= key(b.y1); ++y)
        for (int x = key(b.x0); x <= key(b.x1); ++x) sparse_[pack(x, y)].push_back(idx);
    }
    count_ = items.size();
    // Appended items have no cached list yet; entries for the unchanged prefix
    // stay valid.  `cells()` grows the arrays lazily.
    if (cells_sig_ != 0) {
      cells_.resize(count_);
      cells_valid_.resize(count_, 0);
    }
    return true;
  }

  void update(std::span<const Item> items) {
    if (!append(items)) build(items, bucket_);
  }

  /// Cached `cells_of_item` result for item `i` of the indexed list.  The cache
  /// is invalidated by every full `build` and extended (keeping the prefix) by
  /// `append`.  It is only used from the serial route loop: `query` already
  /// documents the same single-thread assumption, and the precompute workers
  /// deliberately use the direct scan.
  [[nodiscard]] const std::vector<std::int32_t>& cells(const Grid& g, std::uint32_t i) const {
    if (i >= count_) return cells_empty_;
    const std::uint64_t sig = grid_signature(g);
    if (cells_sig_ != sig || cells_valid_.size() != count_) {
      cells_.clear();
      cells_.resize(count_);
      cells_valid_.assign(count_, 0);
      cells_sig_ = sig;
    }
    if (cells_valid_[i] == 0) {
      cells_of_item(g, items_[i], cells_[i], true);
      cells_valid_[i] = 1;
    }
    return cells_[i];
  }

  void append_cells(const Grid& g, std::uint32_t i, std::vector<std::int32_t>& out) const {
    const std::vector<std::int32_t>& c = cells(g, i);
    out.insert(out.end(), c.begin(), c.end());
  }

  void query(const Rect& box, nm margin, std::vector<std::uint32_t>& out) const {
    out.clear();
    const Rect g{box.x0 - margin, box.y0 - margin, box.x1 + margin, box.y1 + margin};
    // A generation stamp replaces the old `std::find(out, i)` dedup.  The item
    // list has thousands of entries and a query can touch hundreds of buckets;
    // the quadratic scan was a real hot spot in the exact-scan loops.
    if (stamp_.size() < count_) stamp_.assign(count_, 0);
    if (++gen_ == 0) {
      std::fill(stamp_.begin(), stamp_.end(), 0);
      gen_ = 1;
    }
    for (int y = key(g.y0); y <= key(g.y1); ++y) {
      for (int x = key(g.x0); x <= key(g.x1); ++x) {
        const auto it = sparse_.find(pack(x, y));
        if (it == sparse_.end()) continue;
        for (const auto i : it->second) {
          if (stamp_[i] == gen_) continue;
          stamp_[i] = gen_;
          out.push_back(i);
        }
      }
    }
  }

  [[nodiscard]] std::span<const Item> items() const { return {items_, count_}; }

  [[nodiscard]] std::vector<Cluster> partition(std::uint32_t net) const;

 private:
  [[nodiscard]] static std::uint64_t grid_signature(const Grid& g) {
    std::uint64_t h = static_cast<std::uint64_t>(g.W);
    h = h * 0x9E3779B97F4A7C15ull ^ static_cast<std::uint64_t>(g.H);
    h = h * 0x9E3779B97F4A7C15ull ^ static_cast<std::uint64_t>(g.L);
    h = h * 0x9E3779B97F4A7C15ull ^ static_cast<std::uint64_t>(g.cell);
    return h | 1u;  // 0 means "cache not initialised"
  }

  [[nodiscard]] int key(nm v) const {
    const double k = std::floor(static_cast<double>(v) / static_cast<double>(bucket_));
    // Clamp instead of converting an out-of-range double to int (UB).  Real
    // coordinates are metres at most; a hand-built item kilometres away only
    // has to stay on one side of every real bucket.
    if (!(k >= static_cast<double>(std::numeric_limits<int>::min()) &&
          k <= static_cast<double>(std::numeric_limits<int>::max())))
      return k < 0 ? std::numeric_limits<int>::min() : std::numeric_limits<int>::max();
    return static_cast<int>(k);
  }
  static std::uint64_t pack(int x, int y) {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) |
           static_cast<std::uint32_t>(y);
  }

  const Item* items_ = nullptr;
  std::size_t count_ = 0;
  nm bucket_ = 2 * NM_PER_MM;
  std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> sparse_;
  /// `query` is called from the serial route loop only.  A mutable stamp keeps
  /// it const and allocation-free; if that ever changes, give each caller its
  /// own index or protect this with a lock.
  mutable std::vector<std::uint32_t> stamp_;
  mutable std::uint32_t gen_ = 0;
  /// Per-item cache of `cells_of_item`.  `cells_valid_` is 0 for an item that
  /// has not been asked for under the current item list and grid geometry.
  mutable std::vector<std::vector<std::int32_t>> cells_;
  mutable std::vector<std::uint8_t> cells_valid_;
  mutable std::uint64_t cells_sig_ = 0;

  // Query-only workers never use this mutable serial partition cache.
  struct NetMembers {
    std::vector<std::uint32_t> items;
    std::size_t connected = 0;
    std::vector<Cluster> groups;
  };
  mutable UnionFind components_;
  mutable std::unordered_map<std::uint32_t, NetMembers> net_members_;

  mutable std::vector<std::int32_t> cells_empty_;
};

/// Literal copy of the pre-C2 sparse-map index.  It exists only as the
/// independent reference for `detail::item_index_self_check()`: the append path
/// must return exactly this candidate list in exactly this order.
class ReferenceItemIndex {
 public:
  void build(std::span<const Item> items, nm bucket) {
    items_ = items.data();
    count_ = items.size();
    bucket_ = bucket;
    cells_.clear();
    for (std::uint32_t i = 0; i < count_; ++i) {
      const Rect b = geom::bbox(items[i]);
      for (int y = key(b.y0); y <= key(b.y1); ++y)
        for (int x = key(b.x0); x <= key(b.x1); ++x) cells_[pack(x, y)].push_back(i);
    }
  }

  void query(const Rect& box, nm margin, std::vector<std::uint32_t>& out) const {
    out.clear();
    const Rect g{box.x0 - margin, box.y0 - margin, box.x1 + margin, box.y1 + margin};
    if (stamp_.size() < count_) stamp_.assign(count_, 0);
    if (++gen_ == 0) {
      std::fill(stamp_.begin(), stamp_.end(), 0);
      gen_ = 1;
    }
    for (int y = key(g.y0); y <= key(g.y1); ++y) {
      for (int x = key(g.x0); x <= key(g.x1); ++x) {
        const auto it = cells_.find(pack(x, y));
        if (it == cells_.end()) continue;
        for (const auto i : it->second) {
          if (stamp_[i] == gen_) continue;
          stamp_[i] = gen_;
          out.push_back(i);
        }
      }
    }
  }

 private:
  [[nodiscard]] int key(nm v) const {
    return static_cast<int>(std::floor(static_cast<double>(v) / static_cast<double>(bucket_)));
  }
  static std::uint64_t pack(int x, int y) {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) |
           static_cast<std::uint32_t>(y);
  }

  const Item* items_ = nullptr;
  std::size_t count_ = 0;
  nm bucket_ = 2 * NM_PER_MM;
  std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> cells_;
  mutable std::vector<std::uint32_t> stamp_;
  mutable std::uint32_t gen_ = 0;
};

/// Clearance two items owe each other.  An item's explicit value (a pad
/// override, a `--net-clearance` value, a neckdown piece) replaces the board
/// default; the pair needs the larger of the two.  This is KiCad's rule: the
/// larger of the two netclasses, not the sum and not the smaller.
[[nodiscard]] nm needed_clearance(const Item& a, const Item& b, nm base) {
  const nm ca = a.clearance > 0 ? a.clearance : base;
  const nm cb = b.clearance > 0 ? b.clearance : base;
  return std::max(ca, cb);
}

/// Exact plated-hole separation.  KiCad's rule is a centre distance of
/// `(drill_a + drill_b) / 2 + hole_to_hole`; the old fanout had a private copy
/// and the main commit skipped same-net pairs entirely, so two vias 0.05 mm
/// apart could be committed.
[[nodiscard]] bool holes_clear(const Item& a, const Item& b, const Rules& rules) {
  return geom::copper_hole_clear(a, b, rules.copper_to_hole) &&
         geom::copper_hole_clear(b, a, rules.copper_to_hole) &&
         geom::drills_clear(a, b, rules.hole_to_hole);
}

/// True when `p` is inside the net's routing region (or the net has none).
[[nodiscard]] bool point_in_regions(const RouteOptions& options, std::uint32_t net, Pt p) {
  const auto it = options.net_regions.find(net);
  const auto& regs = it == options.net_regions.end() ? options.regions : it->second;
  if (regs.empty()) return true;
  for (const RouteRegion& r : regs)
    if (region_contains(r, p)) return true;
  return false;
}

/// Search radius for an exact conflict query: the widest clearance anywhere on
/// the board, not just the default.  A `--net-clearance 0.4` net next to a
/// 0.15 mm default is invisible to a query that only reaches 0.15 mm.
[[nodiscard]] nm query_reach(const Rules& r) {
  return std::max({r.clearance, r.clearance_reach, r.copper_to_hole});
}

/// Layers a net may use.  Absent from `options.net_layers` means "all of them";
/// nothing is bound by name in code.
[[nodiscard]] std::uint8_t allowed_layers_for(std::uint32_t net, const RouteOptions& options) {
  for (const auto& [n, mask] : options.net_layers)
    if (n == net) return mask;
  return 0xFFu;
}


/// Index of the first copper layer named by a mask (segments have exactly one).
[[nodiscard]] int first_layer(std::uint8_t mask) {
  for (int b = 0; b < kMaxLayers; ++b)
    if ((mask & (1u << b)) != 0) return b;
  return 0;
}

/// Mask of every copper layer on a board with `count` layers.
[[nodiscard]] std::uint8_t layers_mask(int count) {
  return static_cast<std::uint8_t>((1u << std::clamp(count, 2, kMaxLayers)) - 1u);
}



/// Whether a layer change is legal at this cell, using exactly the rule the cost
/// field uses.  Keeping the two in step matters: the field happily routes a via
/// over the net's own copper (`own_here`), so a trace-back that only accepted
/// `via_ok` treated those paths as dead ends and returned one-cell routes.
[[nodiscard]] bool via_legal_here(const Grid& g, std::uint8_t net, int rem, bool permissive) {
  bool own_here = false;
  bool any_fixed = false;
  for (int l = 0; l < g.L; ++l) {
    // A3: one packed load per layer carries both occ and fixed.
    const std::uint32_t cell = g.cells[static_cast<std::size_t>(l) * g.N + rem];
    own_here = own_here || cell_word_occ(cell) == net;
    any_fixed = any_fixed || cell_word_fixed(cell) != 0;
  }
  const std::uint8_t near_pad = g.pad_near[rem];
  const bool own_pad_only = near_pad != 0 && near_pad != 255 && near_pad == net;
  // `via_ok_fixed` is the pad/hole test for a via centre; `own_pad_only` adds
  // the net's own pads.  A permissive via may ignore soft copper, but it must
  // never ignore a pad: `via_ok` (the net-agnostic plane) already covers that,
  // and using `!any_fixed` alone only ruled out a pad exactly on the cell --
  // a pad 0.4 mm to the side still clipped the via, so every such candidate
  // was rejected by the exact scan and the connection stayed open.
  const bool pad_ok = g.via_ok_fixed[rem] || own_pad_only;
  own_here = own_here && !any_fixed && pad_ok;
  const bool soft_foreign = permissive && !any_fixed && pad_ok;
  return g.via_ok[rem] || own_here || soft_foreign;
}

/// Same-net copper as a partition of item indices.  Two items are joined when
/// they share a layer, their bounding boxes overlap, and `geom::touches` says an
/// anchor of one lies in the copper of the other; that is the copper-only view
/// every caller of this function (and the prune gate) is defined against.
///
/// The join predicate is unchanged.  Only the candidate source changed: this
/// used to be an all-pairs scan, quadratic in the net's item count, and it runs
/// on every cluster refresh (per net, per commit and per open-count query).  On
/// a net with a large plane cluster that dominated the refresh; the index makes
/// it proportional to the copper that actually overlaps each item.
///
/// `ItemIndex` already stores, for every item, its bbox in every bucket that
/// bbox covers.  Querying with a member's own box therefore returns a superset
/// of the items whose bbox overlaps it:
///
///   Let P and Q have boxes [p0,p1] and [q0,q1] that overlap in x.  `key()` is
///   a monotone map from a coordinate to a bucket index (floor of a division by
///   a positive constant, so it never decreases).  q0 <= p1 implies
///   key(q0) <= key(p1), and q1 >= p0 implies key(q1) >= key(p0); the integer
///   intervals [key(q0), key(q1)] and [key(p0), key(p1)] therefore intersect.
///   Q was inserted into every bucket in its interval and the query visits every
///   bucket in P's interval, so the two share at least one bucket and Q is in
///   the returned list.  Same for y.
///
/// A pair that can join must have overlapping boxes: `touches` needs an anchor
/// point inside the other item's copper, and both anchors lie inside their own
/// boxes (the boxes contain the copper).  So no joining pair is lost; the query
/// may return pairs that do not touch, and they are rejected by the very same
/// `shares_layer` / `overlaps` / `touches` tests as before.
///
/// The result is order-independent.  The components are the transitive closure
/// of the same edge set, and the emit loop walks `members` in ascending index
/// order, so the groups, their order and every member are identical to the
/// pairwise version.  Downstream code indexes these vectors, so that matters.
std::vector<Cluster> ItemIndex::partition(std::uint32_t net) const {
  const auto all = items();
  // build() clears both caches on replacement, deletion or rollback.
  // append() requires the existing items and their geometry to be unchanged.
  const auto indexed = components_.parent.size();
  if (indexed < all.size()) {
    components_.parent.resize(all.size());
    std::iota(components_.parent.begin() + static_cast<std::ptrdiff_t>(indexed),
              components_.parent.end(), static_cast<int>(indexed));
    for (std::size_t i = indexed; i < all.size(); ++i)
      net_members_[all[i].net].items.push_back(static_cast<std::uint32_t>(i));
  }
  const auto match = net_members_.find(net);
  if (match == net_members_.end()) return {};
  auto& state = match->second;
  if (state.connected == state.items.size()) return state.groups;
  std::vector<std::uint32_t> near;
  for (std::size_t k = state.connected; k < state.items.size(); ++k) {
    const auto i = state.items[k];
    const auto& item = all[i];
    const Rect box = geom::bbox(item);
    query(box, 0, near);
    for (const auto j : near) {
      if (j >= i) continue;
      const auto& previous = all[j];
      if (previous.net != net || !geom::shares_layer(previous, item)) continue;
      if (!box.overlaps(geom::bbox(previous))) continue;
      if (geom::touches(previous, item))
        components_.join(static_cast<int>(j), static_cast<int>(i));
    }
  }
  // Canonicalize exactly as the full scan: the first member in each
  // component fixes its output position independently of union root IDs.
  state.connected = state.items.size();
  state.groups.clear();
  std::unordered_map<int, std::size_t> slot;
  for (const auto i : state.items) {
    const auto root = components_.find(static_cast<int>(i));
    const auto [it, inserted] = slot.try_emplace(root, state.groups.size());
    if (inserted) state.groups.emplace_back();
    state.groups[it->second].push_back(i);
  }
  return state.groups;
}

std::vector<Cluster> clusters_of(const ItemIndex& index, std::uint32_t net) {
  return index.partition(net);
}

/// Order in which the pass loop visits a net's clusters.  `nearest` starts
/// with the cluster whose bounding box is closest to another one: that is the
/// cheapest connection to close and it does not depend on how the clusters
/// happen to be split.  `smallest` is the historical size order.
[[nodiscard]] std::vector<std::size_t> cluster_order(std::span<const Item> items,
                                                     const std::vector<Cluster>& groups,
                                                     bool nearest) {
  std::vector<std::size_t> order(groups.size());
  std::iota(order.begin(), order.end(), std::size_t{0});
  if (!nearest) {
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
      return groups[a].size() < groups[b].size();
    });
    return order;
  }
  std::vector<Rect> box(groups.size());
  for (std::size_t g = 0; g < groups.size(); ++g) {
    bool first = true;
    for (const auto i : groups[g]) {
      const Rect b = geom::bbox(items[i]);
      if (first) {
        box[g] = b;
        first = false;
      } else {
        box[g].x0 = std::min(box[g].x0, b.x0);
        box[g].y0 = std::min(box[g].y0, b.y0);
        box[g].x1 = std::max(box[g].x1, b.x1);
        box[g].y1 = std::max(box[g].y1, b.y1);
      }
    }
    if (first) box[g] = Rect{0, 0, 0, 0};
  }
  std::vector<double> near(groups.size(), 1e30);
  for (std::size_t i = 0; i < groups.size(); ++i) {
    for (std::size_t j = i + 1; j < groups.size(); ++j) {
      const double dx = static_cast<double>(
          std::max<nm>({box[i].x0 - box[j].x1, box[j].x0 - box[i].x1, 0}));
      const double dy = static_cast<double>(
          std::max<nm>({box[i].y0 - box[j].y1, box[j].y0 - box[i].y1, 0}));
      const double d = std::hypot(dx, dy);
      near[i] = std::min(near[i], d);
      near[j] = std::min(near[j], d);
    }
  }
  std::stable_sort(order.begin(), order.end(),
                   [&](std::size_t a, std::size_t b) { return near[a] < near[b]; });
  return order;
}

static void scan_item_cells(const Grid& g, const Item& item, std::vector<std::int32_t>& out) {
  const Rect b = geom::bbox(item);
  const int x0 = static_cast<int>(std::clamp<std::int64_t>(b.x0 / g.cell, 0, g.W - 1));
  const int x1 = static_cast<int>(std::clamp<std::int64_t>(b.x1 / g.cell, 0, g.W - 1));
  const int y0 = static_cast<int>(std::clamp<std::int64_t>(b.y0 / g.cell, 0, g.H - 1));
  const int y1 = static_cast<int>(std::clamp<std::int64_t>(b.y1 / g.cell, 0, g.H - 1));
  for (int layer = 0; layer < g.L; ++layer) {
    if (!item.on_layer(layer)) continue;
    for (int y = y0; y <= y1; ++y)
      for (int x = x0; x <= x1; ++x)
        if (geom::point_distance(item, Pt{x * g.cell, y * g.cell}) <= 0.0) {
          const int idx = g.idx(layer, x, y);
          // Guard: every emitted index must address the 2*N field.  In a correct
          // build this never fires; it exists because a -O2 access violation on
          // the 17-open board pointed somewhere in this pipeline.
          if (idx < 0 || static_cast<std::size_t>(idx) >=
                             static_cast<std::size_t>(g.L) * static_cast<std::size_t>(g.N)) {
            std::fprintf(stderr, "cells_of_item: index %d out of range (N=%d)\n", idx, g.N);
            std::abort();
          }
          out.push_back(idx);
        }
  }
}

// Pads and vias recur in independently rebuilt connectivity indexes. Cache
// only runs actually emitted by the geometry predicate, in its scan order.
// Their offsets in the XY plane are independent of the requested layer mask.
void cells_of_item(const Grid& g, const Item& item, std::vector<std::int32_t>& out,
                   bool clear_first) {
  if (clear_first) out.clear();
  if (item.kind == Kind::Segment) {
    scan_item_cells(g, item, out);
    return;
  }
  const unsigned layers = item.layer_mask & ((1u << g.L) - 1);
  if (!layers) return;

  struct Run { int first, length; };
  struct Footprint {
    Item item;
    int width = 0, height = 0;
    nm pitch = 0;
    std::size_t count = 0;
    std::vector<Run> runs;
  };
  static thread_local std::array<Footprint, 512> cache;
  // Position selects a slot. Independently compare all inputs to the
  // bounding box and signed distance before reusing its cell offsets.
  auto hash = static_cast<std::uint64_t>(item.a.x) * 0x9e3779b185ebca87ULL +
              static_cast<std::uint64_t>(item.a.y) * 0xc2b2ae3d27d4eb4fULL;
  hash ^= hash >> 31;
  auto& footprint = cache[(hash * 0x9e3779b185ebca87ULL) >> 55];
  const auto& old = footprint.item;
  if (footprint.pitch == g.cell && footprint.width == g.W && footprint.height == g.H &&
      old.kind == item.kind && old.a == item.a && old.b == item.b &&
      old.hx == item.hx && old.hy == item.hy && old.radius == item.radius &&
      old.ca == item.ca && old.sa == item.sa && old.npth == item.npth &&
      old.drill == item.drill && old.drill_y == item.drill_y && old.drill_offset == item.drill_offset) {
    const auto begin = out.size();
    out.resize(begin + footprint.count * std::popcount(layers));
    auto dest = out.begin() + static_cast<std::ptrdiff_t>(begin);
    for (int layer = 0; layer < g.L; ++layer) {
      if (!item.on_layer(layer)) continue;
      for (const auto run : footprint.runs) {
        std::iota(dest, dest + run.length, layer * g.N + run.first);
        dest += run.length;
      }
    }
    return;
  }

  const auto begin = out.size();
  scan_item_cells(g, item, out);
  const auto count = (out.size() - begin) / std::popcount(layers);
  if (count > 32'768) return;
  const int layer_offset = std::countr_zero(layers) * g.N;
  footprint.pitch = 0;
  footprint.runs.clear();
  try {
    for (std::size_t i = begin; i < begin + count; ++i) {
      const int xy = out[i] - layer_offset;
      if (!footprint.runs.empty() && footprint.runs.back().first + footprint.runs.back().length == xy) {
        ++footprint.runs.back().length;
      } else {
        if (footprint.runs.size() == 256) return;
        footprint.runs.push_back({xy, 1});
      }
    }
  } catch (const std::bad_alloc&) {
    return;  // The ordinary scan already produced the output.
  }
  footprint.item = item;
  footprint.width = g.W;
  footprint.height = g.H;
  footprint.count = count;
  footprint.pitch = g.cell;
}

/// `cells_of_item`, served from the item index cache when the span is the exact
/// list the index was built over.  Cell order is the cached scan order, so the
/// caller's concatenation and downstream dedup are unchanged.
void cached_cells(const Grid& g, const ItemIndex& index, std::span<const Item> items,
                  std::uint32_t i, std::vector<std::int32_t>& out, bool clear_first) {
  if (clear_first) out.clear();
  if (i < index.items().size() && items.data() == index.items().data()) {
    index.append_cells(g, i, out);
    return;
  }
  cells_of_item(g, items[i], out, false);
}

/// Cell-exact keep-in test for a piece of copper.  `limit` is the L*N region
/// mask; every grid cell whose centre lies in the item's copper must be inside.
bool item_inside_mask(const Grid& g, const Item& item, const std::uint8_t* limit) {
  if (limit == nullptr) return true;
  std::vector<std::int32_t> cells;
  cells_of_item(g, item, cells, true);
  const std::size_t plane = static_cast<std::size_t>(g.L) * static_cast<std::size_t>(g.N);
  for (const std::int32_t c : cells)
    if (c >= 0 && static_cast<std::size_t>(c) < plane && limit[c] == 0) return false;
  return true;
}

/// Append the same-net pour cells inside `around` grown by a small margin.
/// A pour is a real connectivity target: a via dropped on it joins the plane,
/// and KiCad will refill around the new copper.  Limiting the reach keeps the
/// field window small even when the pour covers the whole board.
void collect_item_points(const Item& it, std::vector<Pt>& out) {
  out.clear();
  if (it.kind == Kind::Segment) {
    for (int k = 0; k <= 4; ++k) {
      const nm t = static_cast<nm>(k) * 25;
      out.push_back(Pt{it.a.x + (it.b.x - it.a.x) * t / 100,
                       it.a.y + (it.b.y - it.a.y) * t / 100});
    }
    return;
  }
  out.push_back(it.a);
  const nm hx = std::max<nm>(it.hx, 1);
  const nm hy = std::max<nm>(it.hy, 1);
  for (const nm u : {-hx, nm{0}, hx})
    for (const nm v : {-hy, nm{0}, hy}) {
      const nm bx = it.a.x + static_cast<nm>(std::llround(
                                    static_cast<double>(u) * it.ca -
                                    static_cast<double>(v) * it.sa));
      const nm by = it.a.y + static_cast<nm>(std::llround(
                                    static_cast<double>(u) * it.sa +
                                    static_cast<double>(v) * it.ca));
      out.push_back(Pt{bx, by});
    }
}

/// The same-net pour islands already joined to `cluster`.  A target cell on
/// one of them is not a target: the source is on that plane already, and the
/// field would happily emit a one-cell stub to it forever without reducing the
/// open count (that was the +3V3 loop on Hades: 66 routes, zero connections).
void cluster_islands(const Grid& g, const std::vector<std::uint16_t>& zone_grid,
                     std::span<const ZoneIsland> zones, std::uint32_t net,
                     std::span<const Item> items, const Cluster& cluster,
                     std::unordered_set<std::uint16_t>& out) {
  out.clear();
  if (zone_grid.empty()) return;
  std::vector<Pt> pts;
  for (const auto i : cluster) {
    if (i >= items.size()) continue;
    const Item& it = items[i];
    collect_item_points(it, pts);
    for (const Pt p : pts) {
      const int x = static_cast<int>(p.x / g.cell);
      const int y = static_cast<int>(p.y / g.cell);
      if (x < 0 || y < 0 || x >= g.W || y >= g.H) continue;
      for (int layer = 0; layer < g.L; ++layer) {
        if (!it.on_layer(layer)) continue;
        const std::uint16_t isl =
            zone_grid[static_cast<std::size_t>(layer) * g.N +
                      static_cast<std::size_t>(y) * g.W + static_cast<std::size_t>(x)];
        if (isl == 0 || isl > zones.size()) continue;
        if (zones[isl - 1].keepout) continue;
        if (zones[isl - 1].net == net) out.insert(isl);
      }
    }
  }
}

std::size_t append_zone_targets(const Grid& g, const std::vector<std::uint16_t>& zone_grid,
                                std::span<const ZoneIsland> zones, std::uint32_t net,
                                const Rect& around, std::vector<std::int32_t>& out,
                                const std::unordered_set<std::uint16_t>& skip) {
  if (zone_grid.empty() || zones.empty()) return 0;
  if (around.x1 < around.x0 || around.y1 < around.y0) return 0;
  const std::size_t before = out.size();
  constexpr nm kReach = 4 * NM_PER_MM;
  const int x0 = static_cast<int>(std::clamp<std::int64_t>(
      (around.x0 - kReach) / g.cell, 0, g.W - 1));
  const int x1 = static_cast<int>(std::clamp<std::int64_t>(
      (around.x1 + kReach) / g.cell, 0, g.W - 1));
  const int y0 = static_cast<int>(std::clamp<std::int64_t>(
      (around.y0 - kReach) / g.cell, 0, g.H - 1));
  const int y1 = static_cast<int>(std::clamp<std::int64_t>(
      (around.y1 + kReach) / g.cell, 0, g.H - 1));
  constexpr std::size_t kCap = 30'000;
  const double cells = static_cast<double>(x1 - x0 + 1) * static_cast<double>(y1 - y0 + 1) *
                       static_cast<double>(g.L);
  int stride = 2;
  if (cells > static_cast<double>(kCap))
    stride = std::max(2, static_cast<int>(std::ceil(std::sqrt(cells / kCap))));
  for (int layer = 0; layer < g.L; ++layer)
    for (int y = y0; y <= y1; y += stride)
      for (int x = x0; x <= x1; x += stride) {
        const int c = g.idx(layer, x, y);
        const std::uint16_t isl = zone_grid[static_cast<std::size_t>(c)];
        if (isl == 0 || isl > zones.size()) continue;
        if (zones[isl - 1].keepout) continue;
        if (zones[isl - 1].net != net) continue;
        if (skip.contains(isl)) continue;
        out.push_back(c);
        if (out.size() - before >= kCap) return out.size() - before;
      }
  return out.size() - before;
}

// ---------------------------------------------------------------------------
// Zone-aware reachability for the prune gate.
//
// `clusters_of` models only pad/track/via copper.  A pad connected to a plane
// through a via is therefore one pad-cluster plus a pour that the cluster code
// cannot see, and removing that via does not change `open_of`.  A prune gate
// built on the pad count alone cannot tell that the pad just lost its plane.
// The helpers below add the pour islands as connectivity nodes and describe
// what every pad can reach, so a removal is accepted only when no pad loses a
// pad or a plane path.
// ---------------------------------------------------------------------------

/// Physical pad identity.  Item indices move when prune removes something, so
/// the gate must compare pads by geometry, never by index.
struct PadKey {
  nm x = 0, y = 0, hx = 0, hy = 0, drill = 0;
  std::uint8_t layers = 0;
  friend bool operator==(const PadKey&, const PadKey&) = default;
  friend bool operator<(const PadKey& a, const PadKey& b) {
    return std::tie(a.x, a.y, a.hx, a.hy, a.drill, a.layers) <
           std::tie(b.x, b.y, b.hx, b.hy, b.drill, b.layers);
  }
};

struct ReachGroup {
  std::vector<std::uint32_t> members;  ///< indices into the item span
  std::vector<std::uint32_t> pads;     ///< members that are pads
  std::vector<std::uint16_t> islands;  ///< same-net pour ids (1-based)
};

/// Two views of the same net: the conservative copper-only partition (what
/// `open_of` uses) and the copper+pour partition (what proves a plane path).
/// A removal must preserve both.  Preserving only the pour view would accept a
/// removal whose pad-to-pad connection exists only through the stored fill,
/// which KiCad may cut at refill time.
struct ReachModel {
  std::vector<ReachGroup> copper;
  std::vector<ReachGroup> zones;
};

/// What every pad of a net can reach.  One entry per connected group that
/// contains a pad; two signatures compare equal iff no pad lost a pad or a
/// pour island.  Groups without a pad are not part of the contract: removing
/// them cannot change what a pad reaches.
struct ReachSignature {
  struct Group {
    std::vector<PadKey> pads;
    std::vector<std::uint16_t> islands;
    friend bool operator==(const Group&, const Group&) = default;
  };
  std::vector<Group> groups;
  friend bool operator==(const ReachSignature&, const ReachSignature&) = default;
};

[[nodiscard]] ReachSignature signature_of_groups(std::span<const ReachGroup> groups,
                                                 std::span<const Item> items) {
  ReachSignature out;
  for (const ReachGroup& rg : groups) {
    if (rg.pads.empty()) continue;
    ReachSignature::Group g;
    g.pads.reserve(rg.pads.size());
    for (const std::uint32_t m : rg.pads) {
      const Item& it = items[m];
      g.pads.push_back(PadKey{it.a.x, it.a.y, it.hx, it.hy, it.drill, it.layer_mask});
    }
    std::sort(g.pads.begin(), g.pads.end());
    g.islands = rg.islands;
    std::sort(g.islands.begin(), g.islands.end());
    out.groups.push_back(std::move(g));
  }
  std::sort(out.groups.begin(), out.groups.end(), [](const auto& a, const auto& b) {
    if (a.pads != b.pads) return a.pads < b.pads;
    return a.islands < b.islands;
  });
  return out;
}

/// Do two rasterised island span lists overlap, or share an edge within one
/// cell?  Greedy row pairing is wrong when a row has several intervals, so the
/// smaller list is indexed by row and the larger one probes rows +/- 1.
[[nodiscard]] bool spans_touch(std::span<const std::array<int, 3>> a,
                               std::span<const std::array<int, 3>> b) {
  if (a.size() > b.size()) std::swap(a, b);
  std::unordered_map<int, std::vector<std::pair<int, int>>> rows;
  rows.reserve(b.size());
  for (const auto& sp : b) rows[sp[0]].emplace_back(sp[1], sp[2]);
  for (const auto& sp : a) {
    for (int r = sp[0] - 1; r <= sp[0] + 1; ++r) {
      const auto it = rows.find(r);
      if (it == rows.end()) continue;
      for (const auto& [c0, c1] : it->second)
        if (sp[1] <= c1 + 1 && c0 <= sp[2] + 1) return true;
    }
  }
  return false;
}

/// Pairs (1-based island ids) of same-net, same-layer pour islands that touch.
/// KiCad may write one plane as several `filled_polygon`s; treating those as
/// unrelated nodes would let the gate overlook that an item is the only link
/// between two halves of the same plane.  Over-merging is conservative: it
/// keeps copper, it never removes a real connection from the model.
[[nodiscard]] std::vector<std::pair<std::uint16_t, std::uint16_t>> island_links(
    std::span<const ZoneIsland> zones) {
  std::vector<std::pair<std::uint16_t, std::uint16_t>> out;
  // `zone_grid` stores 16-bit ids; beyond that the caller cannot address them
  // and the router already refuses the board elsewhere.
  if (zones.size() >= 65535) return out;
  std::vector<Rect> box(zones.size(), Rect{0, 0, -1, -1});
  for (std::size_t k = 0; k < zones.size(); ++k) {
    bool first = true;
    for (const auto& sp : zones[k].spans) {
      const Rect r{sp[1], sp[0], sp[2], sp[0]};
      if (first) {
        box[k] = r;
        first = false;
      } else {
        box[k].x0 = std::min(box[k].x0, r.x0);
        box[k].y0 = std::min(box[k].y0, r.y0);
        box[k].x1 = std::max(box[k].x1, r.x1);
        box[k].y1 = std::max(box[k].y1, r.y1);
      }
    }
  }
  for (std::size_t i = 0; i < zones.size(); ++i) {
    if (zones[i].keepout || zones[i].net == 0) continue;
    for (std::size_t j = i + 1; j < zones.size(); ++j) {
      if (zones[j].keepout || zones[j].net != zones[i].net ||
          zones[j].layer != zones[i].layer)
        continue;
      Rect a = box[i], b = box[j];
      a.grow(1);
      b.grow(1);
      if (!a.overlaps(b)) continue;
      if (spans_touch(zones[i].spans, zones[j].spans))
        out.emplace_back(static_cast<std::uint16_t>(i + 1),
                         static_cast<std::uint16_t>(j + 1));
    }
  }
  return out;
}


enum class ReachContact { none, copper, crossing };

ReachContact reach_contact(const Item& a, const Item& b, const Rect& a_box, const Rect& b_box) {
  if (!geom::shares_layer(a, b) || !a_box.overlaps(b_box)) return ReachContact::none;
  if (geom::touches(a, b)) return ReachContact::copper;
  if (a.kind == Kind::Segment && b.kind == Kind::Segment && geom::clearance(a, b) <= 0.0)
    return ReachContact::crossing;
  return ReachContact::none;
}

void touched_islands(const Grid& grid, std::span<const std::uint16_t> zone_grid,
                     std::span<const ZoneIsland> zones, const Item& item,
                     std::vector<std::int32_t>& cells, std::vector<std::uint16_t>& islands) {
  islands.clear();
  if (zone_grid.empty() || zones.empty()) return;
  cells_of_item(grid, item, cells, true);
  for (auto cell : cells) {
    if (cell < 0 || static_cast<std::size_t>(cell) >= zone_grid.size()) continue;
    const auto id = zone_grid[cell];
    if (id && id <= zones.size() && !zones[id-1].keepout && zones[id-1].net == item.net)
      islands.push_back(id);
  }
  std::sort(islands.begin(), islands.end());
  islands.erase(std::unique(islands.begin(), islands.end()), islands.end());
}


/// Conservative (copper-only) and zone-aware connected groups of one net.  An
/// item joins a pour island when any grid cell inside its copper lies on that
/// island, so a track crossing a plane in its middle counts even when neither
/// endpoint is on the pour.
[[nodiscard]] ReachModel reach_model(
    const Grid& g, std::span<const std::uint16_t> zone_grid,
    std::span<const ZoneIsland> zones,
    std::span<const std::pair<std::uint16_t, std::uint16_t>> links,
    std::span<const Item> items, std::uint32_t net) {
  std::vector<std::uint32_t> idx;
  idx.reserve(items.size());
  for (std::uint32_t i = 0; i < items.size(); ++i)
    if (items[i].net == net) idx.push_back(i);
  if (idx.empty()) return {};

  const std::size_t n = idx.size();
  std::unordered_map<std::uint16_t, std::uint32_t> island_slot;
  std::vector<std::uint16_t> island_ids;
  std::vector<std::vector<std::uint16_t>> item_islands(n);
  if (!zone_grid.empty() && !zones.empty()) {
    std::vector<std::int32_t> cells;
    for (std::size_t k = 0; k < n; ++k) {
      auto& mine = item_islands[k];
      touched_islands(g, zone_grid, zones, items[idx[k]], cells, mine);
      for (const std::uint16_t id : mine) {
        if (island_slot.contains(id)) continue;
        island_slot.emplace(id, static_cast<std::uint32_t>(island_ids.size()));
        island_ids.push_back(id);
      }
    }
  }

  UnionFind uf;
  uf.reset(n + island_ids.size());
  std::vector<int> node_of(items.size(), -1);
  for (std::size_t i = 0; i < n; ++i) node_of[idx[i]] = static_cast<int>(i);
  // A spatial index keeps this near-linear.  The pairwise loop was O(m^2) per
  // signature and the prune asks for one signature per candidate, which is the
  // difference between a few milliseconds and seconds on a 4-layer ground net.
  ItemIndex index;
  index.build(items, 2 * NM_PER_MM);
  std::vector<std::uint32_t> near;
  std::vector<std::pair<int, int>> crossings;
  for (std::size_t i = 0; i < n; ++i) {
    const Item& a = items[idx[i]];
    const Rect ba = geom::bbox(a);
    index.query(ba, 0, near);
    for (const std::uint32_t oi : near) {
      const int j = oi < node_of.size() ? node_of[oi] : -1;
      if (j <= static_cast<int>(i)) continue;
      const Item& b = items[oi];
      const auto contact = reach_contact(a, b, ba, geom::bbox(b));
      if (contact == ReachContact::copper) uf.join(static_cast<int>(i), j);
      else if (contact == ReachContact::crossing) crossings.emplace_back(static_cast<int>(i), j);
    }
  }

  auto collect = [&](bool with_islands) {
    std::unordered_map<int, std::uint32_t> slot;
    std::vector<ReachGroup> out;
    for (std::size_t i = 0; i < n; ++i) {
      const int root = uf.find(static_cast<int>(i));
      auto [it, inserted] = slot.emplace(root, static_cast<std::uint32_t>(out.size()));
      if (inserted) out.emplace_back();
      ReachGroup& rg = out[static_cast<std::size_t>(it->second)];
      rg.members.push_back(idx[i]);
      if (items[idx[i]].kind == Kind::Pad) rg.pads.push_back(idx[i]);
    }
    if (with_islands) {
      for (const std::uint16_t id : island_ids) {
        const int root = uf.find(static_cast<int>(n + island_slot[id]));
        const auto it = slot.find(root);
        if (it == slot.end()) continue;
        out[static_cast<std::size_t>(it->second)].islands.push_back(id);
      }
    }
    return out;
  };

  ReachModel model;
  // The copper-only partition must be collected before any pour or
  // crossing-only edge is added; that is exactly the view `open_of` reports.
  model.copper = collect(false);
  for (const auto& [i, j] : crossings) uf.join(i, j);
  for (std::size_t k = 0; k < n; ++k)
    for (const std::uint16_t id : item_islands[k])
      uf.join(static_cast<int>(k), static_cast<int>(n + island_slot[id]));
  for (const auto& [a, b] : links) {
    const auto ia = island_slot.find(a);
    const auto ib = island_slot.find(b);
    if (ia == island_slot.end() || ib == island_slot.end()) continue;
    uf.join(static_cast<int>(n + ia->second), static_cast<int>(n + ib->second));
  }
  model.zones = collect(true);
  return model;
}


// Sparse, stable-slot graph for one net in one prune round. Deleted slots are
// skipped by the projections. A replacement changes only its incident edges.
class PruneReachGraph {
 public:
  struct Edge {
    std::uint32_t other;
    ReachContact contact;
  };
  struct Incidence {
    std::vector<Edge> edges;
    std::vector<std::uint16_t> islands;
  };

  bool build(const Grid& grid, std::span<const std::uint16_t> zone_grid,
             std::span<const ZoneIsland> zones, std::span<const Item> items) {
    constexpr std::size_t max_slots = 65'536;
    if (items.size() > max_slots || zones.size() >= 65'535) return false;
    // Includes both directions, island attachments and all replacements ever
    // materialized this round (even rolled-back proposals). Thus vector slack
    // retained at different nodes cannot grow without bound after edits.
    remaining_ = std::min<std::size_t>(131'072, 64 * items.size());
    nodes_.resize(items.size());
    all_.resize(items.size());
    std::iota(all_.begin(), all_.end(), std::uint32_t{0});
    ItemIndex index;
    index.build(items, 2 * NM_PER_MM);
    std::vector<std::uint32_t> near;
    std::vector<std::int32_t> cells;
    std::vector<std::uint16_t> islands;
    for (auto i : all_) {
      touched_islands(grid, zone_grid, zones, items[i], cells, islands);
      if (!charge(islands.size())) return false;
      nodes_[i].islands = islands;  // retain only unique IDs, not the raster scratch
      const Rect box = geom::bbox(items[i]);
      index.query(box, 0, near);
      for (const auto j : near) {
        if (j <= i) continue;
        const auto contact = reach_contact(items[i], items[j], box, geom::bbox(items[j]));
        if (contact != ReachContact::none) {
          if (!charge(2)) return false;
          nodes_[i].edges.push_back({j, contact});
          nodes_[j].edges.push_back({i, contact});
        }
      }
    }
    return true;
  }

  bool prepare_trim(const Grid& grid, std::span<const std::uint16_t> zone_grid,
                    std::span<const ZoneIsland> zones, std::span<const Item> items,
                    std::span<const char> alive, std::uint32_t slot, const Item& piece,
                    Incidence& next) {
    std::vector<std::int32_t> cells;
    std::vector<std::uint16_t> islands;
    touched_islands(grid, zone_grid, zones, piece, cells, islands);
    if (!charge(islands.size())) return false;
    next.islands = std::move(islands);
    // Limit retained vector capacity even if a large raster intersected one island.
    if (next.islands.capacity() > 2 * next.islands.size())
      std::vector<std::uint16_t>(next.islands).swap(next.islands);
    const Rect box = geom::bbox(piece);
    for (auto i : all_) {
      if (i == slot || !alive[i]) continue;
      const auto other_box = geom::bbox(items[i]);
      const auto contact = i < slot ? reach_contact(items[i], piece, other_box, box)
                                    : reach_contact(piece, items[i], box, other_box);
      if (contact == ReachContact::none) continue;
      if (!charge(2)) return false;
      next.edges.push_back({i, contact});
    }
    return true;
  }

  void exchange(std::uint32_t slot, Incidence& update) {
    auto& previous = nodes_[slot];
    for (const auto& edge : previous.edges) {
      auto& back = nodes_[edge.other].edges;
      std::erase_if(back, [&](const Edge& e) { return e.other == slot; });
    }
    previous.edges.swap(update.edges);
    previous.islands.swap(update.islands);
    for (const auto& edge : previous.edges)
      nodes_[edge.other].edges.push_back({slot, edge.contact});
  }

  bool local_trim(std::uint32_t slot, const Incidence& next, std::span<const int> zone_of) const {
    const auto& before = nodes_[slot].islands;
    return std::ranges::all_of(next.edges, [&](const Edge& edge) {
      return zone_of[edge.other] == zone_of[slot];
    }) && std::includes(before.begin(), before.end(), next.islands.begin(), next.islands.end());
  }

  ReachModel project(std::span<const Item> items, std::span<const char> alive,
                     std::span<const std::uint32_t> scope, std::size_t zone_count,
                     std::span<const std::pair<std::uint16_t, std::uint16_t>> links) const {
    UnionFind uf;
    const auto island_node = [&](std::uint16_t id) { return static_cast<int>(items.size() + id - 1); };
    uf.reset(items.size() + zone_count);
    std::vector<char> present(zone_count + 1);
    std::vector<std::uint16_t> active;
    const auto collect = [&](std::vector<ReachGroup>& groups, bool with_islands) {
      std::vector<int> group_of(uf.parent.size(), -1);
      for (const auto i : scope) {
        if (!alive[i]) continue;
        int& group = group_of[uf.find(i)];
        if (group < 0) {
          group = static_cast<int>(groups.size());
          groups.emplace_back();
        }
        groups[group].members.push_back(i);
        if (items[i].kind == Kind::Pad) groups[group].pads.push_back(i);
      }
      if (with_islands) {
        for (const auto id : active) {
          const auto group = group_of[uf.find(island_node(id))];
          if (group >= 0) groups[group].islands.push_back(id);
        }
      }
    };
    for (const auto i : scope) {
      if (!alive[i]) continue;
      for (const auto& edge : nodes_[i].edges)
        if (edge.contact == ReachContact::copper && edge.other < i && alive[edge.other])
          uf.join(i, edge.other);
    }
    ReachModel result;
    collect(result.copper, false);
    for (const auto i : scope) {
      if (!alive[i]) continue;
      for (const auto& edge : nodes_[i].edges)
        if (edge.contact == ReachContact::crossing && edge.other < i && alive[edge.other])
          uf.join(i, edge.other);
      for (const auto id : nodes_[i].islands) {
        uf.join(i, island_node(id));
        if (!present[id]) {
          present[id] = 1;
          active.push_back(id);
        }
      }
    }
    for (const auto& [a,b] : links)
      if (present[a] && present[b]) uf.join(island_node(a), island_node(b));
    collect(result.zones, true);
    return result;
  }

  std::span<const std::uint32_t> slots() const { return all_; }

 private:
  bool charge(std::size_t count) {
    if (count > remaining_) return false;
    remaining_ -= count;
    return true;
  }

  std::size_t remaining_ = 0;
  std::vector<Incidence> nodes_;
  std::vector<std::uint32_t> all_;
};


Item make_seg(std::uint32_t net, int layer, Pt a, Pt b, nm width, nm clearance = 0) {
  Item it;
  it.kind = Kind::Segment;
  it.net = net;
  it.layer_mask = static_cast<std::uint8_t>(1u << layer);
  it.a = a;
  it.b = b;
  it.radius = width / 2;
  it.clearance = clearance;
  it.legacy = false;
  return it;
}

Item make_via(std::uint32_t net, Pt at, nm diameter, nm drill, int layers = 2) {
  Item it;
  it.kind = Kind::Via;
  it.net = net;
  it.layer_mask = layers_mask(layers);
  it.a = at;
  it.b = at;
  it.radius = diameter / 2;
  it.drill = drill;
  it.legacy = false;
  return it;
}

/// Width and clearance one net's new copper uses, plus the neckdown window that
/// applies near its own pads.  Built once per `route()` call; the pads are
/// copies because `board.items` reallocates when copper is committed.
struct TraceStyle {
  nm width = 200'000;
  nm clearance = 0;      ///< explicit clearance; 0 = board default
  nm neck_width = 0;     ///< 0 = no neckdown
  nm neck_clearance = 0;
  nm neck_length = 0;
  struct Pad {
    Item item;
    Rect box;            ///< bbox grown by neck_length
  };
  std::vector<Pad> pads;
};

/// True when `p` is inside the neckdown zone of one of the candidate pads.
[[nodiscard]] bool in_neckdown(const TraceStyle& st, Pt p,
                               const std::vector<const TraceStyle::Pad*>& cand) {
  if (st.neck_width <= 0) return false;
  for (const TraceStyle::Pad* pad : cand) {
    if (p.x < pad->box.x0 || p.x > pad->box.x1 || p.y < pad->box.y0 || p.y > pad->box.y1)
      continue;
    if (geom::point_distance(pad->item, p) <= static_cast<double>(st.neck_length)) return true;
  }
  return false;
}

void path_to_copper(const Grid& g, std::uint32_t net, const Rules& rules,
                    const std::vector<std::int32_t>& path, const TraceStyle& style,
                    std::vector<Item>& out) {
  if (path.size() < 2) return;
  const int W = g.W, N = g.N;
  // A path cell must address the L*N field; a bad one used to reach `make_seg`
  // with a nonsense layer (mask 0) and blew up while writing the board.
  const std::int64_t limit = static_cast<std::int64_t>(g.L) * N;
  for (const std::int32_t c : path) {
    if (c < 0 || static_cast<std::int64_t>(c) >= limit) {
      std::fprintf(stderr, "path_to_copper: bad cell %d (limit %lld, %zu cells)\n",
                   c, static_cast<long long>(limit), path.size());
      return;
    }
  }
  auto pt_of = [&](std::int32_t c) {
    const int rem = c % N;
    return Pt{static_cast<nm>(rem % W) * g.cell, static_cast<nm>(rem / W) * g.cell};
  };

  // One straight run, split where the neckdown state changes.  The split is
  // what makes an escape legal: the first `neck_length` of copper leaving a pad
  // may use the narrow class, the rest of the trace uses the net class.
  auto emit_run = [&](int layer, std::size_t lo, std::size_t hi) {
    if (hi <= lo) return;
    std::vector<const TraceStyle::Pad*> cand;
    if (style.neck_width > 0) {
      const Pt a = pt_of(path[lo]);
      const Pt b = pt_of(path[hi]);
      Rect run{std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y)};
      run.grow(style.neck_length);
      for (const auto& pad : style.pads)
        if (pad.box.overlaps(run)) cand.push_back(&pad);
    }
    std::size_t s = lo;
    bool neck = in_neckdown(style, pt_of(path[s]), cand);
    auto emit = [&](std::size_t from, std::size_t to, bool narrow) {
      const Pt a = pt_of(path[from]);
      const Pt b = pt_of(path[to]);
      if (a == b) return;
      out.push_back(make_seg(net, layer, a, b, narrow ? style.neck_width : style.width,
                             narrow ? style.neck_clearance : style.clearance));
    };
    for (std::size_t t = lo + 1; t <= hi; ++t) {
      const bool now = in_neckdown(style, pt_of(path[t]), cand);
      if (now == neck) continue;
      emit(s, t, neck);
      s = t;
      neck = now;
    }
    emit(s, hi, neck);
  };

  std::size_t i = 0;
  while (i + 1 < path.size()) {
    const int layer = path[i] / N;
    std::size_t j = i + 1;
    while (j + 1 < path.size() && path[j + 1] / N == layer) ++j;

    std::size_t start = i;
    while (start < j) {
      std::size_t k = start + 1;
      while (k < j) {
        const Pt p0 = pt_of(path[k - 1]);
        const Pt p1 = pt_of(path[k]);
        const Pt p2 = pt_of(path[k + 1]);
        if ((p1.x - p0.x) != (p2.x - p1.x) || (p1.y - p0.y) != (p2.y - p1.y)) break;
        ++k;
      }
      emit_run(layer, start, k);
      start = k;
    }

    if (j + 1 < path.size() && path[j + 1] / N != layer) {
      Item via = make_via(net, pt_of(path[j]), rules.via_diameter, rules.via_drill, g.L);
      via.clearance = style.clearance;
      out.push_back(via);
      i = j + 1;
    } else {
      i = j;
    }
  }
}

/// A distance plane that is allocated but deliberately *not* initialised (A7).
///
/// `compute_field` writes every one of the `L*N` entries before any caller reads
/// one: the CPU search fills the plane at entry, and the GPU backend writes the
/// whole device plane and copies it all back.  Pre-filling the buffer at the
/// call site therefore wrote the same memory twice per field; with one field per
/// net and a 4-layer board that is ~16 MB of redundant writes per field.
///
/// `std::vector(n, kDistInf)` cannot express "uninitialised", which is why this
/// is a tiny owning buffer: `new std::uint32_t[n]` default-initialises a trivial
/// type, i.e. leaves it indeterminate.  The only contract is the one above: do
/// not read an entry before `compute_field` has returned for this plane.
struct DistPlane {
  DistPlane() = default;
  explicit DistPlane(std::size_t n) { reset(n); }

  void reset(std::size_t n) {
    p_.reset(n != 0 ? new std::uint32_t[n] : nullptr);
    n_ = n;
  }
  [[nodiscard]] std::uint32_t* data() { return p_.get(); }
  [[nodiscard]] const std::uint32_t* data() const { return p_.get(); }
  [[nodiscard]] std::size_t size() const { return n_; }
  std::uint32_t& operator[](std::size_t i) { return p_[i]; }
  const std::uint32_t& operator[](std::size_t i) const { return p_[i]; }
  void swap(DistPlane& other) noexcept {
    p_.swap(other.p_);
    std::swap(n_, other.n_);
  }

 private:
  std::unique_ptr<std::uint32_t[]> p_;
  std::size_t n_ = 0;
};

/// One alternative path for a connection, in grid cells and as copper.
struct CandidatePath {
  std::vector<std::int32_t> cells;
  std::vector<Item> copper;
  std::uint32_t cost = kDistInf;
  /// Foreign copper cells the path would have to rip (copper-footprint
  /// neighbourhood), a proxy for how much damage committing it does.
  int clashes = 0;
  std::uint32_t vias = 0;
};

/// Core of candidate generation: one cost field from `tgt`, one trace back to
/// the cheapest `src` cell.  `allow` restricts the field to a corridor mask
/// (nullptr = whole board); `allow_rip` decides whether foreign copper is a
/// price or a wall.  Every candidate the planner and the packer hand to a
/// commit goes through this function.
[[nodiscard]] bool field_candidate(const Grid& grid, const Rules& rules,
                                   const RouteOptions& options, std::uint32_t net,
                                   std::span<const std::int32_t> tgt,
                                   std::span<const std::int32_t> src, std::uint32_t rip_pen,
                                   bool allow_rip, std::uint32_t via_cost,
                                   std::uint8_t allowed, const std::uint8_t* allow,
                                   const std::array<std::uint8_t, kMaxLayers>& dirs,
                                   bool permissive_via, const TraceStyle& style,
                                   CandidatePath& out, const std::uint8_t* via_mask = nullptr,
                                   Clock::time_point deadline = Clock::time_point::max()) {
  const int N = grid.N, W = grid.W;
  if (tgt.empty() || src.empty()) return false;

  FieldSpec spec;
  spec.grid = &grid;
  spec.net = static_cast<std::uint8_t>(net);
  spec.rip_pen = rip_pen;
  spec.via_cost = via_cost;
  spec.allow_via = options.allow_via;
  spec.allow_rip = allow_rip;
  spec.allowed_layers = allowed;
  spec.permissive_via = permissive_via;
  spec.allow = allow;
  spec.via_allow = via_mask;
  spec.layer_dirs = dirs;
  spec.layer_costs = options.layer_costs;
  spec.sources = src;
  // A7: uninitialised; `compute_field` fills it.
  DistPlane ldist(static_cast<std::size_t>(grid.L) * N);
  // CPU field: the GPU backend caches the occupancy planes by `grid.version`,
  // and a corridor mask is not part of that cache.
  std::vector<FieldCell> state;
  FieldLimit limit;
  FieldStats stats;
  if (deadline != Clock::time_point::max()) {
    state.resize(grid.cells.size());
    limit = {state, 0, deadline};
    spec.diagnostics = &limit;
  }
  compute_field(spec, tgt, ldist.data(), false, spec.diagnostics ? &stats : nullptr);
  if (stats.capped) return false;

  std::int32_t start = -1;
  std::uint32_t best = kDistInf;
  for (const auto c : src)
    if (ldist[c] < best) {
      best = ldist[c];
      start = c;
    }
  if (start < 0 || best == kDistInf) return false;

  std::vector<std::int32_t> path{start};
  std::int32_t cur = start;
  int guard = 0;
  while (ldist[cur] != 0 && guard++ < 8 * N) {
    const int layer = cur / N, rem = cur % N, x = rem % W, y = rem / W;
    std::int32_t next = -1;
    std::uint32_t nd = kDistInf;
    // A3: one packed load for the trace-back's entry price.
    const std::uint32_t here = grid.cells[static_cast<std::size_t>(cur)];
    const std::uint8_t here_occ = cell_word_occ(here);
    const std::uint32_t entry_here =
        (here_occ != 0 && here_occ != net) ? rip_pen + cell_word_hist(here) : 0;
    auto nb = [&](int cx, int cy, int cl, std::uint32_t w) {
      if (cx < 0 || cy < 0 || cx >= grid.W || cy >= grid.H) return;
      if (cl == layer && !direction_allowed(dirs[static_cast<std::size_t>(layer)],
                                            cx - x, cy - y))
        return;
      if (cl != layer && (!options.allow_via ||
          (via_mask && !via_mask[rem]) ||
          !via_legal_here(grid, static_cast<std::uint8_t>(net), rem, permissive_via)))
        return;
      if (((allowed >> cl) & 1u) == 0) return;
      const int idx = grid.idx(cl, cx, cy);
      if (ldist[idx] == kDistInf) return;
      if (allow != nullptr && allow[idx] == 0) return;
      const std::uint64_t c = (cl == layer ? w * spec.layer_costs[layer] : w) +
                              static_cast<std::uint64_t>(entry_here);
      if (ldist[idx] + c != ldist[cur]) return;
      if (ldist[idx] < nd) {
        nd = ldist[idx];
        next = idx;
      }
    };
    nb(x - 1, y, layer, kCostStraight);
    nb(x + 1, y, layer, kCostStraight);
    nb(x, y - 1, layer, kCostStraight);
    nb(x, y + 1, layer, kCostStraight);
    if (next < 0) {
      nb(x - 1, y - 1, layer, kCostDiagonal);
      nb(x + 1, y - 1, layer, kCostDiagonal);
      nb(x - 1, y + 1, layer, kCostDiagonal);
      nb(x + 1, y + 1, layer, kCostDiagonal);
    }
    if (next < 0) {
      for (int ol = 0; ol < grid.L && next < 0; ++ol) {
        if (ol == layer) continue;
        nb(x, y, ol, via_cost);
      }
    }
    if (next < 0) break;
    path.push_back(next);
    cur = next;
  }
  if (ldist[path.back()] != 0) return false;

  out.cells = std::move(path);
  out.copper.clear();
  out.vias = 0;
  for (std::size_t i = 1; i < out.cells.size(); ++i)
    if (out.cells[i] / N != out.cells[i - 1] / N) ++out.vias;

  // Damage estimate: foreign copper inside the footprint the track sweeps.
  out.clashes = 0;
  const double clear =
      static_cast<double>(style.clearance > 0 ? style.clearance : rules.clearance);
  const int rad = std::max(1, static_cast<int>(std::ceil(
                                  (static_cast<double>(style.width) / 2.0 + clear) /
                                  static_cast<double>(grid.cell))));
  for (const auto c : out.cells) {
    const int layer = c / N, rem = c % N;
    const int x = rem % W, y = rem / W;
    for (int dy = -rad; dy <= rad; ++dy) {
      const int yy = y + dy;
      if (yy < 0 || yy >= grid.H) continue;
      for (int dx = -rad; dx <= rad; ++dx) {
        if (dx * dx + dy * dy > rad * rad) continue;
        const int xx = x + dx;
        if (xx < 0 || xx >= grid.W) continue;
        const std::uint8_t o =
            grid.cell_occ(static_cast<std::size_t>(grid.idx(layer, xx, yy)));
        if (o != 0 && o != net && o != kOccConflict) ++out.clashes;
      }
    }
  }
  path_to_copper(grid, net, rules, out.cells, style, out.copper);
  out.cost = best;
  return !out.copper.empty();
}

/// Route one cluster of `net` to its largest cluster and return the path.
/// Every cluster except the largest is tried as a source (smallest first),
/// because the pair the pass loop has been failing on is not always the pair
/// that is reachable.
[[nodiscard]] bool make_candidate(const Grid& grid, const Rules& rules,
                                  const RouteOptions& options, const ItemIndex& index,
                                  std::span<const Item> items, std::uint32_t net,
                                  std::uint32_t rip_pen, std::uint32_t via_cost,
                                  std::uint8_t allowed, const std::uint8_t* allow,
                                  const std::array<std::uint8_t, kMaxLayers>& dirs,
                                  const TraceStyle& style, CandidatePath& out) {
  const auto groups = clusters_of(index, net);
  if (groups.size() < 2) return false;

  std::size_t big = 0;
  for (std::size_t i = 1; i < groups.size(); ++i)
    if (groups[i].size() > groups[big].size()) big = i;
  std::vector<std::size_t> sources;
  for (std::size_t i = 0; i < groups.size(); ++i)
    if (i != big) sources.push_back(i);
  std::stable_sort(sources.begin(), sources.end(),
                   [&](std::size_t a, std::size_t b) {
                     return groups[a].size() < groups[b].size();
                   });

  std::vector<std::int32_t> tgt;
  for (const auto i : groups[big]) cached_cells(grid, index, items, i, tgt, false);
  if (tgt.empty()) return false;

  std::vector<std::int32_t> src;
  for (const std::size_t s : sources) {
    src.clear();
    for (const auto i : groups[s]) cached_cells(grid, index, items, i, src, false);
    if (field_candidate(grid, rules, options, net, tgt, src, rip_pen, false, via_cost,
                        allowed, allow, dirs, options.permissive_via, style, out))
      return true;
  }
  return false;
}

struct Gap {
  std::uint32_t net = 0;
  int layer = 0;
  Pt a{};   ///< end of the piece before the gap
  Pt b{};   ///< start of the piece after the gap
  nm radius = 0;
  Pt dir{}; ///< unit step back along the stub leaving `a`
};

/// Find the nearest cell within `reach` where a via centre is legal.
[[nodiscard]] bool nearest_via_cell(const Grid& g, const Rules& r, const ItemIndex& idx,
                                    std::uint32_t net, Pt p, nm reach, Pt& out) {
  const int cx = static_cast<int>(p.x / g.cell);
  const int cy = static_cast<int>(p.y / g.cell);
  const int ring_max = static_cast<int>(reach / g.cell);
  for (int ring = 0; ring <= ring_max; ++ring) {
    for (int dy = -ring; dy <= ring; ++dy) {
      for (int dx = -ring; dx <= ring; ++dx) {
        if (ring && std::max(std::abs(dx), std::abs(dy)) != ring) continue;
        const int x = cx + dx, y = cy + dy;
        if (x < 0 || y < 0 || x >= g.W || y >= g.H) continue;
        if (!g.via_ok[static_cast<std::size_t>(y) * g.W + x]) continue;
        const Pt cand{static_cast<nm>(x) * g.cell, static_cast<nm>(y) * g.cell};
        // `via_ok` only knows about pads, holes and the board edge; it says
        // nothing about foreign tracks, so a candidate is only usable when the
        // exact geometry agrees.
        Item probe;
        probe.kind = Kind::Via;
        probe.net = net;
        probe.layer_mask = layers_mask(g.L);
        probe.a = cand;
        probe.b = cand;
        probe.radius = r.via_diameter / 2;
        probe.drill = r.via_drill;
        std::vector<std::uint32_t> near;
        idx.query(geom::bbox(probe), query_reach(r) + 50'000, near);
        bool clear = true;
        for (const auto oi : near) {
          const Item& o = idx.items()[oi];
          if (!holes_clear(probe, o, r)) {
            clear = false;
            break;
          }
          if (o.net == net || !geom::shares_layer(probe, o)) continue;
          if (!geom::clear_enough(probe, o, r.clearance)) {
            clear = false;
            break;
          }
        }
        if (!clear) continue;
        out = cand;
        return true;
      }
    }
  }
  return false;
}

/// Deterministic "tunnel under" for one cut gap.  Both stubs are on `layer`, so
/// a via is placed next to each end and they are joined on the other layer.
/// This is the case the general field search cannot solve: the direct line is
/// occupied by the new track, so the only legal crossing is under it.
bool emit_bridge(const Grid& g, const Rules& r, nm clearance, const Gap& gap,
                 std::uint8_t allowed_layers, const ItemIndex& idx, std::vector<Item>& out) {
  Pt q1{}, q2{};
  const bool dbg = std::getenv("OPENPDA_BRIDGE_DEBUG") != nullptr;

  auto via_fits = [&](Pt p) {
    if (p.x < 0 || p.y < 0 || p.x >= g.W * g.cell || p.y >= g.H * g.cell) return false;
    const int cx = static_cast<int>(p.x / g.cell);
    const int cy = static_cast<int>(p.y / g.cell);
    if (!g.via_ok[static_cast<std::size_t>(cy) * g.W + cx]) return false;
    Item probe;
    probe.kind = Kind::Via;
    probe.net = gap.net;
    probe.layer_mask = layers_mask(g.L);
    probe.a = p;
    probe.b = p;
    probe.radius = r.via_diameter / 2;
    probe.drill = r.via_drill;
    probe.clearance = clearance;
    std::vector<std::uint32_t> near;
    idx.query(geom::bbox(probe), query_reach(r) + 50'000, near);
    for (const auto oi : near) {
      const Item& o = idx.items()[oi];
      if (!holes_clear(probe, o, r)) return false;
      if (o.net == gap.net || !geom::shares_layer(probe, o)) continue;
      if (!geom::clear_enough(probe, o, needed_clearance(probe, o, r.clearance)))
        return false;
    }
    return true;
  };

  // Walk back along each stub, which is the net's own copper, before falling
  // back to a ring search in free space.
  bool got1 = false, got2 = false;
  if (gap.dir.x || gap.dir.y) {
    for (int t = 1; t <= 60 && !(got1 && got2); ++t) {
      if (!got1) {
        const Pt c{gap.a.x - gap.dir.x * t, gap.a.y - gap.dir.y * t};
        if (via_fits(c)) {
          q1 = c;
          got1 = true;
        }
      }
      if (!got2) {
        const Pt c{gap.b.x + gap.dir.x * t, gap.b.y + gap.dir.y * t};
        if (via_fits(c)) {
          q2 = c;
          got2 = true;
        }
      }
    }
  }
  if (!got1 && !nearest_via_cell(g, r, idx, gap.net, gap.a, 3 * NM_PER_MM, q1)) {
    if (dbg) std::fprintf(stderr, "    bridge: no via cell near A\n");
    return false;
  }
  if (!got2 && !nearest_via_cell(g, r, idx, gap.net, gap.b, 3 * NM_PER_MM, q2)) {
    if (dbg) std::fprintf(stderr, "    bridge: no via cell near B\n");
    return false;
  }
  if (q1.x == q2.x && q1.y == q2.y) {
    if (dbg) std::fprintf(stderr, "    bridge: same via cell\n");
    return false;
  }

  std::vector<Item> bundle;
  auto add_seg = [&](int layer, Pt a, Pt b) {
    if (a == b) return;
    Item it;
    it.kind = Kind::Segment;
    it.net = gap.net;
    it.layer_mask = static_cast<std::uint8_t>(1u << layer);
    it.a = a;
    it.b = b;
    it.radius = r.track_width / 2;
    it.clearance = clearance;
    it.legacy = false;
    bundle.push_back(it);
  };
  auto add_via = [&](Pt a) {
    Item it;
    it.kind = Kind::Via;
    it.net = gap.net;
    it.layer_mask = layers_mask(g.L);
    it.a = a;
    it.b = a;
    it.radius = r.via_diameter / 2;
    it.drill = r.via_drill;
    it.clearance = clearance;
    it.legacy = false;
    bundle.push_back(it);
  };

  // The bridge hops to another copper layer; on an N-layer board that is the
  // next layer, not "1 - layer" (which is -1 once inner layers exist and
  // then `1u << -1` truncates to a zero mask).  `--net-layers` still applies:
  // a net restricted to one layer cannot tunnel at all.
  int to = -1;
  for (int k = 1; k < g.L; ++k) {
    const int cand = (gap.layer + k) % g.L;
    if (((allowed_layers >> cand) & 1u) == 0) continue;
    to = cand;
    break;
  }
  if (to < 0) return false;
  add_seg(gap.layer, gap.a, q1);
  add_via(q1);
  add_seg(to, q1, q2);
  add_via(q2);
  add_seg(gap.layer, q2, gap.b);
  if (bundle.size() < 5) return false;

  std::vector<std::uint32_t> near;
  for (const auto& it : bundle) {
    idx.query(geom::bbox(it), query_reach(r) + 50'000, near);
    for (const auto oi : near) {
      const Item& o = idx.items()[oi];
      if (!holes_clear(it, o, r)) {
        if (dbg) std::fprintf(stderr, "    bridge: hole-to-hole with net %u\n", o.net);
        return false;
      }
      if (o.net == it.net || !geom::shares_layer(it, o)) continue;
      if (!geom::clear_enough(it, o, needed_clearance(it, o, r.clearance))) {
        if (dbg)
          std::fprintf(stderr, "    bridge: blocked by net %u d=%.0f\n", o.net,
                       geom::clearance(it, o));
        return false;
      }
    }
  }
  for (std::size_t a = 0; a < bundle.size(); ++a)
    for (std::size_t b = a + 1; b < bundle.size(); ++b)
      if (!holes_clear(bundle[a], bundle[b], r)) {
        if (dbg) std::fprintf(stderr, "    bridge: hole-to-hole inside the bundle\n");
        return false;
      }
  for (const auto& it : bundle) out.push_back(it);
  return true;
}

struct CutStats {
  int segments = 0;
  int empty = 0;       ///< cut_clear returned nothing at all
  int pieces = 0;      ///< pieces that survived the 0.15 mm floor
  int dropped = 0;     ///< runs thrown away because they were too short
  nm original = 0;     ///< total length before the cut
  nm kept = 0;         ///< total length that survived
};

/// Pieces of a soft track that stay clear of `copper`.
///
/// Deleting the whole segment turns a routed net into an open connection, so
/// every rip costs exactly one connection and the pass loop can never make
/// progress.  Cutting only the conflicting stretch leaves stubs on both sides,
/// which is what lets the victim bridge the gap in a later pass.  Same sampling
/// as the Python router: 0.02 mm steps with a 0.012 mm margin, because distance
/// is 1-Lipschitz.
std::vector<Item> cut_clear(const Item& other, const std::vector<Item>& copper, double limit,
                           CutStats* st = nullptr) {
  std::vector<Item> out;
  if (other.kind != Kind::Segment) return out;

  std::vector<const Item*> near;
  const Rect ob = geom::bbox(other);
  for (const auto& n : copper) {
    if (!(n.layer_mask & other.layer_mask)) continue;
    const Rect nb = geom::bbox(n);
    if (nb.x0 > ob.x1 + limit || nb.x1 < ob.x0 - limit || nb.y0 > ob.y1 + limit ||
        nb.y1 < ob.y0 - limit)
      continue;
    near.push_back(&n);
  }
  if (near.empty()) {
    out.push_back(other);
    return out;
  }

  const double length = std::hypot(static_cast<double>(other.b.x - other.a.x),
                                   static_cast<double>(other.b.y - other.a.y));
  const int n = std::max(static_cast<int>(length / 20'000.0) + 1, 1);
  const double dx = static_cast<double>(other.b.x - other.a.x) / n;
  const double dy = static_cast<double>(other.b.y - other.a.y) / n;
  const double need = limit + static_cast<double>(other.radius) + 12'000.0;

  std::vector<char> ok(static_cast<std::size_t>(n) + 1, 0);
  for (int k = 0; k <= n; ++k) {
    const Pt p{static_cast<nm>(static_cast<double>(other.a.x) + k * dx),
               static_cast<nm>(static_cast<double>(other.a.y) + k * dy)};
    bool clear = true;
    for (const auto* item : near) {
      if (geom::point_distance(*item, p) < need) {
        clear = false;
        break;
      }
    }
    ok[static_cast<std::size_t>(k)] = clear ? 1 : 0;
  }

  int k = 0;
  while (k <= n) {
    if (!ok[static_cast<std::size_t>(k)]) {
      ++k;
      continue;
    }
    int j = k;
    while (j < n && ok[static_cast<std::size_t>(j) + 1]) ++j;
    const double run = (j - k) * length / n;
    if (run >= 150'000.0) {
      Item piece = other;
      piece.a = Pt{static_cast<nm>(static_cast<double>(other.a.x) + k * dx),
                   static_cast<nm>(static_cast<double>(other.a.y) + k * dy)};
      piece.b = Pt{static_cast<nm>(static_cast<double>(other.a.x) + j * dx),
                   static_cast<nm>(static_cast<double>(other.a.y) + j * dy)};
      piece.legacy = other.legacy;
      piece.replaces = other.uid ? other.uid : other.replaces;
      piece.uid = 0;  // a piece is new copper
      out.push_back(piece);
      if (st) {
        ++st->pieces;
        st->kept += static_cast<nm>(run);
      }
    } else if (st) {
      ++st->dropped;
    }
    k = j + 1;
  }
  if (st) {
    ++st->segments;
    st->original += static_cast<nm>(length);
    if (out.empty()) ++st->empty;
  }
  return out;
}

/// `Score` and `score_items` moved to `router.hpp` (C4); see `score_items`.

/// Stable signature of a cluster, so "this source is unreachable" survives a
/// reindexing of the item vector.
std::uint64_t cluster_signature(std::span<const Item> items, const Cluster& c) {
  std::uint64_t h = 1469598103934665603ull;
  for (const auto i : c) {
    const Item& it = items[i];
    auto mix = [&](std::uint64_t v) {
      h ^= v;
      h *= 1099511628211ull;
    };
    mix(static_cast<std::uint64_t>(it.a.x));
    mix(static_cast<std::uint64_t>(it.a.y));
    mix(static_cast<std::uint64_t>(it.b.x));
    mix(static_cast<std::uint64_t>(it.b.y));
    mix(static_cast<std::uint64_t>(it.kind));
    // Two front/back copies of the same run, or the same segment at two widths,
    // are different sources: an "unreachable" verdict for one must not suppress
    // a retry of the other.
    mix(static_cast<std::uint64_t>(it.layer_mask));
    mix(static_cast<std::uint64_t>(it.radius));
    mix(static_cast<std::uint64_t>(it.clearance));
    mix(static_cast<std::uint64_t>(it.hx));
    mix(static_cast<std::uint64_t>(it.hy));
    mix(static_cast<std::uint64_t>(it.drill));
  }
  return h;
}

/// Full 64-bit key for the `proven` set.  Truncating the signature to 32 bits
/// let two different clusters share a key and suppress a retry that would have
/// closed a connection.
[[nodiscard]] std::uint64_t cluster_key(std::uint32_t net, std::uint64_t signature) {
  return signature ^ (static_cast<std::uint64_t>(net) * 0x9E3779B97F4A7C15ull);
}

}  // namespace

int open_connections(const Board& board, const Rules& rules, std::uint32_t net,
                     std::vector<std::vector<std::uint32_t>>* clusters) {
  (void)rules;
  ItemIndex index;
  index.build(board.items, 2 * NM_PER_MM);
  auto c = clusters_of(index, net);
  const int open = std::max(static_cast<int>(c.size()) - 1, 0);
  if (clusters) {
    clusters->clear();
    for (auto& group : c) clusters->push_back(std::move(group));
  }
  return open;
}

namespace detail {
namespace {

/// Same candidate list and same order, or it is a bug.
bool same_candidates(const ItemIndex& a, const ReferenceItemIndex& b, const Rect& box,
                     nm margin) {
  std::vector<std::uint32_t> qa;
  std::vector<std::uint32_t> qb;
  a.query(box, margin, qa);
  b.query(box, margin, qb);
  return qa == qb;
}

Item self_pad(std::uint32_t net, nm x, nm y, nm hx, nm hy) {
  Item it;
  it.kind = Kind::Pad;
  it.net = net;
  it.layer_mask = kBitF | kBitB;
  it.a = Pt{x, y};
  it.b = it.a;
  it.hx = hx;
  it.hy = hy;
  it.radius = 100'000;
  it.drill = hx > 1'400'000 ? 1'000'000 : 0;
  it.legacy = true;
  return it;
}

}  // namespace

bool item_index_self_check() {
  bool ok = true;
  int stage = 0;
  std::vector<Item> items;
  // Tracks on both layers, diagonal and axis-aligned, wide and narrow.
  auto seg = [&](std::uint32_t net, int layer, nm x0, nm y0, nm x1, nm y1, nm w) {
    Item it;
    it.kind = Kind::Segment;
    it.net = net;
    it.layer_mask = static_cast<std::uint8_t>(1u << layer);
    it.a = Pt{x0, y0};
    it.b = Pt{x1, y1};
    it.radius = w / 2;
    it.legacy = true;
    items.push_back(it);
  };
  auto via = [&](std::uint32_t net, nm x, nm y) {
    Item it;
    it.kind = Kind::Via;
    it.net = net;
    it.layer_mask = kBitF | kBitB;
    it.a = Pt{x, y};
    it.b = it.a;
    it.radius = 400'000;
    it.drill = 400'000;
    it.legacy = true;
    items.push_back(it);
  };
  items.push_back(self_pad(1, 2'000'000, 2'000'000, 600'000, 400'000));
  items.push_back(self_pad(2, 18'000'000, 3'000'000, 500'000, 900'000));
  items.push_back(self_pad(1, 26'000'000, 20'000'000, 2'000'000, 2'000'000));
  // Rotated pad: 45 degrees, 1.6 x 0.7 mm.
  {
    Item it = self_pad(2, 9'000'000, 15'000'000, 800'000, 350'000);
    it.ca = 0.7071067811865476;
    it.sa = 0.7071067811865476;
    items.push_back(it);
  }
  // Zero-radius and off-board items exercise the bbox/scan edges.
  {
    Item it = self_pad(1, 12'000'000, 12'000'000, 1, 1);
    it.radius = 0;
    it.drill = 0;
    items.push_back(it);
  }
  seg(1, 0, 1'000'000, 1'000'000, 24'000'000, 7'000'000, 200'000);
  seg(2, 1, 3'000'000, 19'000'000, 25'000'000, 5'000'000, 250'000);
  seg(1, 1, 5'000'000, 10'000'000, 5'000'000, 18'000'000, 500'000);
  seg(2, 0, -1'500'000, -1'500'000, 2'000'000, 2'000'000, 150'000);
  via(1, 7'000'000, 9'000'000);
  via(2, 22'000'000, 17'000'000);

  ItemIndex idx;
  ReferenceItemIndex ref;
  auto rebuild = [&] {
    idx.build(items, 2 * NM_PER_MM);
    ref.build(items, 2 * NM_PER_MM);
  };
  rebuild();
  stage = 1;
  ok = ok && idx.items().size() == items.size();

  std::uint64_t s = 0x9E3779B97F4A7C15ull;
  auto rnd = [&] {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
  };
  auto random_box = [&](bool wide) {
    const nm span = wide ? 34 * NM_PER_MM : 12 * NM_PER_MM;
    const nm x = static_cast<nm>(rnd() % 30'000'000) - 3'000'000;
    const nm y = static_cast<nm>(rnd() % 24'000'000) - 3'000'000;
    return Rect{x, y, x + static_cast<nm>(rnd() % span), y + static_cast<nm>(rnd() % span)};
  };
  stage = 2;
  for (int k = 0; k < 400; ++k) {
    const nm margin = (k % 9 == 0) ? 350'000 : 0;
    ok = ok && same_candidates(idx, ref, random_box(k % 3 == 0), margin);
  }

  // A same-size list at a different address is not provably the same list:
  // `append` must refuse it so `update` rebuilds instead of keeping cached
  // cells/buckets that describe the old items.
  {
    ItemIndex same;
    ReferenceItemIndex same_ref;
    same.build(items, 2 * NM_PER_MM);
    same_ref.build(items, 2 * NM_PER_MM);
    std::vector<Item> copy = items;
    ok = ok && !same.append(copy);
    same.update(copy);
    ok = ok && same_candidates(same, same_ref, random_box(true), 0);
  }

  // Append-only fast path: the candidate list must equal a full rebuild over
  // the grown item list, including the order inside each bucket.  This is the
  // half of C2 that survived: the dense bucket rectangle was slower overall.
  const std::size_t before = items.size();
  seg(2, 0, 2'500'000, 21'000'000, 21'000'000, 9'000'000, 300'000);
  via(1, 15'000'000, 6'000'000);
  items.push_back(self_pad(2, 28'000'000, 1'000'000, 300'000, 300'000));
  stage = 3;
  ok = ok && idx.append(items);
  ref.build(items, 2 * NM_PER_MM);
  ok = ok && idx.items().size() == items.size();
  stage = 4;
  if (items.size() != before) {
    for (int k = 0; k < 200; ++k)
      ok = ok && same_candidates(idx, ref, random_box(k % 2 == 0), (k % 11 == 0) ? 350'000 : 0);
  }

  // A list shorter than the indexed prefix must be refused, not mis-described.
  {
    std::vector<Item> shorter(items.begin(), items.begin() + static_cast<long>(before));
    stage = 5;
    ok = ok && !idx.append(shorter);
  }

  // Two items 2,000 km apart must still answer exactly; the sparse map has no
  // bucket-rectangle limit.
  std::vector<Item> far;
  far.push_back(self_pad(1, -1'000'000 * NM_PER_MM, 0, 400'000, 400'000));
  far.push_back(self_pad(2, 1'000'000 * NM_PER_MM, 0, 400'000, 400'000));
  stage = 6;
  idx.build(far, 2 * NM_PER_MM);
  ref.build(far, 2 * NM_PER_MM);
  stage = 7;
  for (int k = 0; k < 50; ++k) {
    const nm x = (k % 2 == 0) ? -1'000'000 * NM_PER_MM : 1'000'000 * NM_PER_MM;
    const Rect box{x - 2'000'000, -2'000'000, x + 2'000'000, 2'000'000};
    ok = ok && same_candidates(idx, ref, box, 0);
  }
  // An empty index answers every query with an empty list.
  {
    ItemIndex empty;
    ReferenceItemIndex empty_ref;
    empty.build({}, 2 * NM_PER_MM);
    empty_ref.build({}, 2 * NM_PER_MM);
    ok = ok && same_candidates(empty, empty_ref, Rect{0, 0, NM_PER_MM, NM_PER_MM}, 0);
  }
  if (!ok) {
    std::fprintf(stderr, "item_index_self_check: mismatch at stage %d\n", stage);
    return false;
  }

  // Query both nets before any append. The bridge must merge the cached
  // groups while preserving their canonical ascending member indices.
  auto expect_partition = [&](std::uint32_t net, const std::vector<Cluster>& expected,
                              const char* operation) {
    if (clusters_of(idx, net) == expected) return true;
    std::fprintf(stderr, "cluster partition after %s on net %u differs\n", operation, net);
    return false;
  };
  constexpr nm mm = NM_PER_MM;
  items.clear();
  seg(1, kLayerF, 0, 0, mm, 0, 200'000);            // 0
  seg(2, kLayerF, 0, 0, mm, 0, 200'000);            // 1: identical shape, other net
  seg(1, kLayerF, 3 * mm, 0, 4 * mm, 0, 200'000);  // 2
  idx.build(items, 2 * mm);
  if (!expect_partition(1, {{0}, {2}}, "build") ||
      !expect_partition(2, {{1}}, "build")) return false;
  seg(1, kLayerF, mm, 0, 3 * mm, 0, 200'000);       // 3: bridges 0 and 2
  idx.update(items);
  if (!expect_partition(2, {{1}}, "foreign append") ||
      !expect_partition(1, {{0, 2, 3}}, "bridge append")) return false;

  // In-place geometry edits require a full rebuild. A shorter or replaced
  // item span reaches the same invalidation through update().
  items[3].a.y = items[3].b.y = mm;
  idx.build(items, 2 * mm);
  if (!expect_partition(1, {{0}, {2}, {3}}, "moving bridge")) return false;
  std::vector<Item> reordered(items.rbegin(), items.rend());
  idx.update(reordered);
  if (!expect_partition(1, {{0}, {1}, {3}}, "same-size replacement") ||
      !expect_partition(2, {{2}}, "same-size replacement")) return false;
  reordered.erase(reordered.begin());
  idx.update(reordered);
  return expect_partition(1, {{0}, {2}}, "erase") &&
         expect_partition(2, {{1}}, "erase");
}

bool cells_cache_self_check() {
  Rules rules;
  Grid grid = make_grid(30 * NM_PER_MM, 24 * NM_PER_MM, rules.grid, rules, 2);
  std::vector<Item> items;
  auto seg = [&](std::uint32_t net, int layer, nm x0, nm y0, nm x1, nm y1, nm w) {
    Item it;
    it.kind = Kind::Segment;
    it.net = net;
    it.layer_mask = static_cast<std::uint8_t>(1u << layer);
    it.a = Pt{x0, y0};
    it.b = Pt{x1, y1};
    it.radius = w / 2;
    it.legacy = true;
    items.push_back(it);
  };
  auto pad = [&](std::uint32_t net, nm x, nm y, nm hx, nm hy, nm radius) {
    Item it;
    it.kind = Kind::Pad;
    it.net = net;
    it.layer_mask = kBitF | kBitB;
    it.a = Pt{x, y};
    it.b = it.a;
    it.hx = hx;
    it.hy = hy;
    it.radius = radius;
    it.legacy = true;
    items.push_back(it);
  };
  auto via = [&](std::uint32_t net, nm x, nm y) {
    Item it;
    it.kind = Kind::Via;
    it.net = net;
    it.layer_mask = kBitF | kBitB;
    it.a = Pt{x, y};
    it.b = it.a;
    it.radius = 400'000;
    it.drill = 400'000;
    it.legacy = true;
    items.push_back(it);
  };
  seg(1, 0, 1'000'000, 1'000'000, 25'000'000, 7'000'000, 200'000);
  seg(2, 1, 2'000'000, 20'000'000, 28'000'000, 4'000'000, 250'000);
  seg(1, 1, 6'000'000, 9'000'000, 6'000'000, 19'000'000, 500'000);
  seg(2, 0, 500'000, 15'000'000, 10'000'000, 15'000'000, 150'000);
  pad(1, 3'000'000, 3'000'000, 600'000, 400'000, 100'000);
  pad(2, 22'000'000, 18'000'000, 500'000, 900'000, 150'000);
  // Rotated pad.
  {
    const std::size_t at = items.size();
    pad(1, 12'000'000, 12'000'000, 800'000, 350'000, 100'000);
    items[at].ca = 0.6;
    items[at].sa = 0.8;
  }
  // A pad large enough to be a small pour; its bbox is a real scan area.
  pad(2, 20'000'000, 6'000'000, 2'000'000, 1'500'000, 200'000);
  via(1, 8'000'000, 8'000'000);
  via(2, 17'000'000, 14'000'000);
  // A thin segment with a zero radius still owns the cells on its line.
  {
    Item it;
    it.kind = Kind::Segment;
    it.net = 1;
    it.layer_mask = kBitF;
    it.a = Pt{4'000'000, 22'000'000};
    it.b = Pt{24'000'000, 22'000'000};
    it.radius = 0;
    it.legacy = true;
    items.push_back(it);
  }

  auto same_as_direct = [&](ItemIndex& idx, const std::vector<Item>& list) {
    std::vector<std::int32_t> direct;
    for (std::uint32_t i = 0; i < list.size(); ++i) {
      direct.clear();
      scan_item_cells(grid, list[i], direct);
      if (idx.cells(grid, i) != direct) return false;
      std::vector<std::int32_t> via_api;
      idx.append_cells(grid, i, via_api);
      if (via_api != direct) return false;
    }
    return true;
  };

  ItemIndex idx;
  idx.build(items, 2 * NM_PER_MM);
  if (!same_as_direct(idx, items)) return false;

  // Appending keeps the cached prefix; the new items must be scanned exactly.
  seg(2, 0, 1'500'000, 11'000'000, 20'000'000, 2'000'000, 300'000);
  via(1, 10'000'000, 5'000'000);
  if (!idx.append(items)) return false;
  if (!same_as_direct(idx, items)) return false;

  // A full rebuild after geometry changed must invalidate the old entries.
  items[0].b.x += 3'000'000;
  items[0].b.y += 1'000'000;
  idx.build(items, 2 * NM_PER_MM);
  if (!same_as_direct(idx, items)) return false;

  // Reuse a footprint at the same coordinate with a different layer mask,
  // then exercise a collision in its slot and a change of grid pitch.
  auto compare_footprint = [](const Grid& g, const Item& shape) {
    std::vector<std::int32_t> actual{-12}, expected{-12};
    cells_of_item(g, shape, actual, false);
    scan_item_cells(g, shape, expected);
    return actual == expected;
  };
  auto pad_shape = self_pad(1, 5 * NM_PER_MM, 7 * NM_PER_MM, 600'000, 450'000);
  auto finer = make_grid(12 * NM_PER_MM, 10 * NM_PER_MM, grid.cell / 2, rules, 4);
  if (!compare_footprint(finer, pad_shape)) return false;
  pad_shape.layer_mask = 0b1110;
  if (!compare_footprint(finer, pad_shape)) return false;
  pad_shape.ca = 0.8;
  pad_shape.sa = 0.6;
  pad_shape.hx += 700'000;
  return compare_footprint(finer, pad_shape) && compare_footprint(grid, pad_shape);
}

}  // namespace detail

/// Result of the window-escalation field search for one net: the cheapest source
/// cell, its distance, and the field itself.  The buffer travels with the result
/// so two calls can never share one (the previous version took a caller-owned
/// `uint32_t*` and the sharing is what the -O2 access violation came from).
struct FieldPick {
  std::int32_t cell = -1;
  std::uint32_t d = kDistInf;
  DistPlane dist;
};

/// Compute the cost field for one net, widening the window until the source is
/// reachable, and return the cheapest source cell plus the field.
///
/// Read-only with respect to the grid, and self-contained in memory, so a batch
/// of nets with disjoint windows can call it concurrently.
void compute_net_field(FieldPick& out, FieldSpec spec,
                                          std::span<const std::int32_t> targets,
                                          std::span<const std::int32_t> sources,
                                          const Rect& box, nm longest,
                                          nm board_area, nm board_width, bool use_gpu,
                                          bool verbose, RouteStats* stats) {
  const Grid& g = *spec.grid;
  // L*N, not 2*N: on an inner-layer board the field is thicker than two planes.
  // A7: allocate without a pre-fill; `compute_field` owns the single fill.
  out.dist.reset(static_cast<std::size_t>(g.L) * static_cast<std::size_t>(g.N));
  // Same de-duplication as the serial loop: a cell that is both a source and a
  // target seeds dist = 0 at the source and the trace-back returns a one-cell
  // path.  The extracted path is diagnostic, but it must agree with the
  // decision path.
  std::vector<std::int32_t> src(sources.begin(), sources.end());
  std::sort(src.begin(), src.end());
  src.erase(std::unique(src.begin(), src.end()), src.end());
  std::vector<std::int32_t> tgt(targets.begin(), targets.end());
  tgt.erase(std::remove_if(tgt.begin(), tgt.end(),
                           [&](std::int32_t c) {
                             return std::binary_search(src.begin(), src.end(), c);
                           }),
            tgt.end());
  if (tgt.empty()) return;
  spec.sources = std::span<const std::int32_t>(src);
  FieldStats fstats;
  // Loop-invariant part of the old level-2 guard: the level-1 window already
  // covers the board, so a full-board pass cannot find a shorter route.  It is
  // hoisted so the B2 counter can say exactly how many widening levels the
  // certificate removed (level 1 always, level 2 unless this holds).
  const nm level2_margin = longest * 2;
  const nm board_height = board_width > 0 ? board_area / board_width : 0;
  const bool level2_covered = box.x0 - level2_margin <= 0 && box.y0 - level2_margin <= 0 &&
                              box.x1 + level2_margin >= board_width &&
                              box.y1 + level2_margin >= board_height;
  for (int level = 0; level < 3 && out.cell < 0; ++level) {
    if (level == 0) {
      const nm margin = std::max<nm>(2 * NM_PER_MM, longest * 3 / 4);
      spec.window = Rect{box.x0 - margin, box.y0 - margin, box.x1 + margin, box.y1 + margin};
    } else if (level == 1) {
      const nm margin = longest * 2;
      spec.window = Rect{box.x0 - margin, box.y0 - margin, box.x1 + margin, box.y1 + margin};
    } else {
      spec.window = Rect{1, 1, 0, 0};
    }
    // Same rule as the inline and parallel ladders: the level-1 window already
    // covers the board, so a full-board pass cannot find a shorter route.  A
    // region/area heuristic here made the three paths disagree and could mark a
    // net unreachable in the parallel path only.
    if (level == 2 && level2_covered) break;

    compute_field(spec, tgt, out.dist.data(), use_gpu, &fstats);
    if (verbose)
      std::fprintf(stderr, "    [fn] field: level %d, %s, %llu relaxation(s), %.3f ms\n", level,
                   fstats.backend, static_cast<unsigned long long>(fstats.relaxations), fstats.ms);
    if (stats != nullptr) {
      ++stats->fields;
      stats->field_relaxations += fstats.relaxations;
      stats->field_seconds += fstats.ms / 1000.0;
      if (fstats.gpu && !stats->used_gpu) {
        stats->used_gpu = true;
        stats->backend = fstats.backend;
      }
    }
    for (const auto c : src)
      if (out.dist[c] < out.d) {
        out.d = out.dist[c];
        out.cell = c;
      }
    // B2: an exhausted level-0 field whose reachable set has no cell on an
    // artificial window edge is the entire connected component, so widening
    // cannot reach a source.  The verdict (no cell, distance kDistInf) is
    // already final; skip the level 1/2 fields.
    if (level == 0 && out.cell < 0 && fstats.sealed) {
      if (verbose) std::fprintf(stderr, "    [fn] field: level 0 sealed, widening skipped\n");
      if (stats != nullptr) {
        ++stats->sealed_fields;
        stats->widened_fields_skipped += level2_covered ? 1 : 2;
      }
      break;
    }
  }
}


/// One net's field request: everything `compute_field` needs, captured so the
/// same preparation can run for a batch of nets before any of them commits.
struct NetJob {
  std::uint32_t net = 0;
  std::uint64_t key = 0;  ///< (net, source-cluster signature), matches `proven_key`
  std::size_t src = 0;    ///< index of the source cluster in the net's `groups`
  Rect box{};
  nm longest = 0;
  std::vector<std::int32_t> targets;
  std::vector<std::int32_t> sources;
  FieldSpec spec;
};

/// Cheap half of `prepare_job`: select the source cluster exactly like the
/// serial loop's first attempt (`source_try == 0`) and build its provenance key,
/// without touching any cell list.  The batch worker uses the key to drop the
/// job when the consumer would discard the field anyway.
///
/// `cluster_order` is called here and nowhere else for a job: `prepare_job`
/// reuses `job.src`, so a skipped job never pays for it twice.
///
/// Returns false when the net has fewer than two clusters, the existing "nothing
/// to connect" condition.
[[nodiscard]] bool prepare_job_source(const Board& board, std::uint32_t net,
                                      const std::vector<Cluster>& groups,
                                      const RouteOptions& options, NetJob& job) {
  if (groups.size() < 2) return false;

  // Same order as the serial loop (`pair_order`), so the precomputed field is
  // the one the commit actually consumes.
  const std::vector<std::size_t> by_size =
      cluster_order(std::span<const Item>(board.items), groups, options.pair_order == 1);
  job.net = net;
  job.src = by_size[0];
  const std::uint64_t sig =
      cluster_signature(std::span<const Item>(board.items), groups[job.src]);
  job.key = cluster_key(net, sig);
  return true;
}

/// Expensive half of `prepare_job`: the target/source cell lists, the zone
/// targets and the field spec.  `job.net`, `job.src` and `job.key` must already
/// be set by `prepare_job_source`; this does not call `cluster_order` again.
///
/// Returns false when there is nothing to connect (already covered by the
/// caller's "nothing to connect" rules: no target item, or every target cell
/// already belongs to the source cluster).
[[nodiscard]] bool prepare_job(const Board& board, const Grid& grid,
                               const std::vector<Cluster>& groups, const RouteOptions& options,
                               std::uint32_t rip_pen, NetJob& job,
                               const std::vector<std::uint16_t>& zone_grid,
                               bool net_has_zone, const std::uint8_t* allow,
                               const std::array<std::uint8_t, kMaxLayers>& dirs) {
  // Preconditions from `prepare_job_source`: at least two clusters and a source
  // index inside them.
  if (groups.size() < 2 || job.src >= groups.size()) return false;
  const std::uint32_t net = job.net;
  const std::size_t src = job.src;

  job.targets.clear();
  job.sources.clear();
  bool box_set = false;
  Rect source_box{};
  bool source_box_set = false;
  for (std::size_t g = 0; g < groups.size(); ++g) {
    if (g == src) continue;
    for (const auto i : groups[g]) {
      cells_of_item(grid, board.items[i], job.targets, false);
      const Rect b = geom::bbox(board.items[i]);
      if (!box_set) {
        job.box = b;
        box_set = true;
      } else {
        job.box.x0 = std::min(job.box.x0, b.x0);
        job.box.y0 = std::min(job.box.y0, b.y0);
        job.box.x1 = std::max(job.box.x1, b.x1);
        job.box.y1 = std::max(job.box.y1, b.y1);
      }
    }
  }
  if (job.targets.empty()) return false;
  for (const auto i : groups[src]) {
    cells_of_item(grid, board.items[i], job.sources, false);
    const Rect b = geom::bbox(board.items[i]);
    job.box.x0 = std::min(job.box.x0, b.x0);
    job.box.y0 = std::min(job.box.y0, b.y0);
    job.box.x1 = std::max(job.box.x1, b.x1);
    job.box.y1 = std::max(job.box.y1, b.y1);
    if (!source_box_set) {
      source_box = b;
      source_box_set = true;
    } else {
      source_box.x0 = std::min(source_box.x0, b.x0);
      source_box.y0 = std::min(source_box.y0, b.y0);
      source_box.x1 = std::max(source_box.x1, b.x1);
      source_box.y1 = std::max(source_box.y1, b.y1);
    }
  }
  if (source_box_set && net_has_zone) {
    std::unordered_set<std::uint16_t> skip;
    cluster_islands(grid, zone_grid, options.zones, net,
                    std::span<const Item>(board.items), groups[src], skip);
    if (append_zone_targets(grid, zone_grid, options.zones, net, source_box, job.targets,
                            skip) > 0) {
      job.box.x0 = std::min(job.box.x0, source_box.x0 - 4 * NM_PER_MM);
      job.box.y0 = std::min(job.box.y0, source_box.y0 - 4 * NM_PER_MM);
      job.box.x1 = std::max(job.box.x1, source_box.x1 + 4 * NM_PER_MM);
      job.box.y1 = std::max(job.box.y1, source_box.y1 + 4 * NM_PER_MM);
    }
  }

  // Same de-duplication as the serial loop: a pad inside a pour shares cells
  // with the pour cluster, and seeding those would make the field zero at the
  // source.
  std::sort(job.sources.begin(), job.sources.end());
  job.sources.erase(std::unique(job.sources.begin(), job.sources.end()), job.sources.end());
  job.targets.erase(std::remove_if(job.targets.begin(), job.targets.end(),
                                   [&](std::int32_t c) {
                                     return std::binary_search(job.sources.begin(),
                                                               job.sources.end(), c);
                                   }),
                    job.targets.end());
  if (job.targets.empty()) return false;

  job.longest = std::max(job.box.width(), job.box.height());

  job.spec = FieldSpec{};
  job.spec.grid = &grid;
  job.spec.net = static_cast<std::uint8_t>(net);
  job.spec.rip_pen = rip_pen;
  job.spec.via_cost = options.via_cost;
  job.spec.allow_via = options.allow_via;
  job.spec.allow_rip = options.allow_rip;
  job.spec.permissive_via = options.permissive_via;
  job.spec.allowed_layers = allowed_layers_for(net, options);
  job.spec.allow = allow;
  job.spec.layer_dirs = dirs;
  job.spec.layer_costs = options.layer_costs;
  return true;
}

/// Field statistics produced by one job, so the serial loop can account for the
/// work without the workers touching shared counters.
struct JobField {
  DistPlane dist;
  std::int32_t cell = -1;
  std::uint32_t d = kDistInf;
  std::uint64_t fields = 0;
  std::uint64_t relaxations = 0;
  double ms = 0.0;
  /// B2 work-removed counters; the precompute batch adds them to the stats at
  /// production time (like `fields`/`ms`), so a job that is later discarded is
  /// still accounted for.
  std::uint64_t sealed_fields = 0;
  std::uint64_t widened_skipped = 0;
};

/// Pick the cheapest source in one window. On success the distance plane is
/// available for traceback. A certified failure needs only its count and seal.
static void pick_in_window(const FieldSpec& spec, std::span<const std::int32_t> targets,
                           std::span<const std::int32_t> ordered_sources, std::uint32_t* dist,
                           bool use_gpu, FieldStats& stats, std::int32_t& cell,
                           std::uint32_t& distance, bool focused, bool precomputed = false) {
  double proof_ms = 0;
  if (!use_gpu) {
    const auto start = Clock::now();
    std::optional<UnreachableWindow> proof;
    try {
      proof = count_unreachable_window(spec, targets, focused);
    } catch (const std::bad_alloc&) {
      // The caller already owns the distance plane for the ordinary search.
    }
    proof_ms = seconds_since(start) * 1000.0;
    if (proof) {
      stats.relaxations += proof->settled;
      stats.ms = proof_ms;
      stats.backend = "cpu";
      stats.gpu = stats.capped = stats.early_stopped = false;
      stats.stop_distance = kDistInf;
      stats.exhausted = proof->terminals_inside;
      stats.touches_artificial_edge = proof->touches_edge;
      stats.sealed = stats.exhausted && !stats.touches_artificial_edge;
      // No source can be selected. Only a successful pick consumes dist.
      return;
    }
  }
  if (focused && !precomputed && !use_gpu) compute_trace_field_cpu(spec, targets, dist, stats);
  else compute_field(spec, targets, dist, use_gpu, &stats);
  stats.ms += proof_ms;
  for (const auto c : ordered_sources) {
    if (dist[c] < distance) {
      distance = dist[c];
      cell = c;
    }
  }
}

/// Run the escalation ladder for one job in its private buffer.
void compute_job_field(const Board& board, const NetJob& job,
                       bool use_gpu, bool focused, JobField& out) {
  FieldSpec spec = job.spec;
  spec.sources = std::span<const std::int32_t>(job.sources);
  out.cell = -1;
  out.d = kDistInf;
  // Loop-invariant part of the level-2 guard; see `compute_net_field`.
  const nm level2_margin = job.longest * 2;
  const bool level2_covered = job.box.x0 - level2_margin <= 0 &&
                              job.box.y0 - level2_margin <= 0 &&
                              job.box.x1 + level2_margin >= board.width &&
                              job.box.y1 + level2_margin >= board.height;
  for (int level = 0; level < 3 && out.cell < 0; ++level) {
    if (level == 0) {
      const nm margin = std::max<nm>(2 * NM_PER_MM, job.longest * 3 / 4);
      spec.window = Rect{job.box.x0 - margin, job.box.y0 - margin, job.box.x1 + margin,
                         job.box.y1 + margin};
    } else if (level == 1) {
      const nm margin = job.longest * 2;
      spec.window = Rect{job.box.x0 - margin, job.box.y0 - margin, job.box.x1 + margin,
                         job.box.y1 + margin};
    } else {
      spec.window = Rect{1, 1, 0, 0};
    }
    if (level == 2 && level2_covered) break;

    FieldStats fs;
    pick_in_window(spec, job.targets, job.sources, out.dist.data(), use_gpu, fs,
                   out.cell, out.d, focused, true);
    ++out.fields;
    out.relaxations += fs.relaxations;
    out.ms += fs.ms;
    // B2: same certificate as the other two ladders.  The level-0 field proves
    // the source cluster unreachable in the whole component; levels 1/2 cannot
    // change that verdict.
    if (level == 0 && out.cell < 0 && fs.sealed) {
      ++out.sealed_fields;
      out.widened_skipped += level2_covered ? 1 : 2;
      break;
    }
  }
}

/// Union of the bounding boxes of every item on `net`.
[[nodiscard]] Rect net_bbox(const Board& board, std::uint32_t net) {
  bool any = false;
  Rect box{};
  for (const Item& it : board.items) {
    if (it.net != net) continue;
    const Rect b = geom::bbox(it);
    if (!any) {
      box = b;
      any = true;
    } else {
      box.x0 = std::min(box.x0, b.x0);
      box.y0 = std::min(box.y0, b.y0);
      box.x1 = std::max(box.x1, b.x1);
      box.y1 = std::max(box.y1, b.y1);
    }
  }
  return box;
}

/// `Score` and `score_items` live in `router.hpp` (C4).  The pass loop records
/// only the open count of a better snapshot mid-pass and re-derives the rest of
/// its score at the pass boundary, so a recorded snapshot must be enough to
/// recover its own score.  This is the same computation `score_board()` used to
/// do inline, minus the open count (which needs the cluster cache).
Score score_items(std::span<const Item> items, nm clearance) {
  thread_local std::vector<std::pair<std::uint32_t, std::uint32_t>> bad;
  Score s;
  // `violations` applies the pair rule itself: max(a.clearance, b.clearance)
  // with `clearance` only as the fallback for an item with no explicit value.
  // Passing the default here is not the same as scoring every pair at it.
  geom::violations(items, static_cast<double>(clearance), bad);
  // Inherited copper is not ours to score: only count a pair if at least one
  // side is copper this run created.
  int ours = 0;
  for (const auto& [i, j] : bad)
    if (!items[i].legacy || !items[j].legacy) ++ours;
  s.violations = ours;
  for (const auto& it : items) {
    if (it.kind == Kind::Via) {
      ++s.vias;
    } else if (it.kind == Kind::Segment) {
      s.length += static_cast<nm>(std::llround(std::hypot(
          static_cast<double>(it.b.x - it.a.x), static_cast<double>(it.b.y - it.a.y))));
    }
  }
  return s;
}

static std::vector<std::uint16_t> make_zone_grid(const Grid& grid, const RouteOptions& options) {
  std::vector<std::uint16_t> zone_grid;
  if (options.zones.size() >= 65535) throw std::runtime_error("too many zone islands");
  if (!options.zones.empty()) {
    zone_grid.assign(static_cast<std::size_t>(grid.L) * static_cast<std::size_t>(grid.N), 0);
    for (std::size_t k = 0; k < options.zones.size(); ++k) {
      const ZoneIsland& z = options.zones[k];
      if (z.layer < 0 || z.layer >= grid.L) continue;
      const auto id = static_cast<std::uint16_t>(k + 1);
      const std::size_t base = static_cast<std::size_t>(z.layer) * grid.N;
      for (const auto& sp : z.spans) {
        if (sp[0] < 0 || sp[0] >= grid.H) continue;
        const int a = std::max(sp[1], 0);
        const int b = std::min(sp[2], grid.W - 1);
        if (a > b) continue;
        const std::size_t row = base + static_cast<std::size_t>(sp[0]) * grid.W;
        std::fill_n(zone_grid.begin() + static_cast<std::ptrdiff_t>(row + a), b - a + 1, id);
      }
    }
  }
  return zone_grid;
}

bool preserves_connections(const Board& original, const Board& candidate, const Rules& rules,
                           const RouteOptions& options, std::span<const std::uint32_t> nets,
                           bool* improved) {
  const auto grid = make_grid(original.width, original.height, rules.grid, rules, original.layers);
  const auto zone_grid = make_zone_grid(grid, options);
  const auto links = island_links(options.zones);
  const auto preserves = [](const ReachSignature& before, const ReachSignature& after) {
    return std::ranges::all_of(before.groups, [&](const auto& one) {
      return std::ranges::any_of(after.groups, [&](const auto& other) {
        return std::ranges::includes(other.pads, one.pads, std::less<>{}) &&
               std::ranges::includes(other.islands, one.islands);
      });
    });
  };
  if (improved) *improved = false;
  for (const auto net : nets) {
    const auto before = reach_model(grid, zone_grid, options.zones, links, original.items, net);
    const auto after = reach_model(grid, zone_grid, options.zones, links, candidate.items, net);
    const auto old_copper = signature_of_groups(before.copper, original.items);
    const auto new_copper = signature_of_groups(after.copper, candidate.items);
    const auto old_zones = signature_of_groups(before.zones, original.items);
    const auto new_zones = signature_of_groups(after.zones, candidate.items);
    if (!preserves(old_copper, new_copper) || !preserves(old_zones, new_zones)) return false;
    if (improved) *improved |= new_copper != old_copper || new_zones != old_zones;
  }
  return true;
}

namespace {

struct CutImpact {
    std::vector<std::string> pads;
    std::uint64_t pairs = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> reconnect;
  };

CutImpact branch_impact(const Board& board, std::uint32_t net_id,
                        const std::vector<std::uint32_t>& cut) {
  const auto partition = [&](bool after) {
    std::vector<Item> items;
    std::vector<std::uint32_t> origins;
    for (std::uint32_t i = 0; i < board.items.size(); ++i) {
      if (board.items[i].net != net_id || (after && std::ranges::binary_search(cut, i))) continue;
      items.push_back(board.items[i]);
      origins.push_back(i);
    }
    ItemIndex partial;
    partial.build(items, 2 * NM_PER_MM);
    auto groups = clusters_of(partial, net_id);
    std::vector<std::vector<std::uint32_t>> pads;
    for (const auto& group : groups) {
      std::vector<std::uint32_t> names;
      for (const auto id : group)
        if (board.items[origins[id]].kind == Kind::Pad) names.push_back(origins[id]);
      if (!names.empty()) pads.push_back(std::move(names));
    }
    return pads;
  };
  std::map<std::uint32_t, std::size_t> after_group;
  const auto after = partition(true);
  for (std::size_t g = 0; g < after.size(); ++g)
    for (const auto p : after[g]) after_group.emplace(p, g);
  CutImpact impact;
  for (const auto& group : partition(false)) {
    std::set<std::size_t> seen;
    for (const auto p : group) {
      if (!seen.insert(after_group.at(p)).second || after_group.at(p) == after_group.at(group.front())) continue;
      impact.reconnect.emplace_back(group.front(), p);
    }
    bool split = false;
    for (std::size_t i = 0; i < group.size(); ++i) {
      for (std::size_t j = i + 1; j < group.size(); ++j) {
        if (after_group.at(group[i]) == after_group.at(group[j])) continue;
        split = true;
        ++impact.pairs;
      }
    }
    if (split)
      for (const auto p : group)
        if (p < board.pad_ids.size()) impact.pads.push_back(board.pad_ids[p].endpoint);
  }
  std::ranges::sort(impact.pads);
  impact.pads.erase(std::unique(impact.pads.begin(), impact.pads.end()), impact.pads.end());
  return impact;
}

std::vector<std::uint32_t> physical_branch(const Board& board, const ItemIndex& index,
                                          std::uint32_t item_id,
                                          std::vector<std::string>* boundary = nullptr) {
  const auto& item = board.items[item_id];
  std::vector<std::uint32_t> branch, nearby;
  branch.push_back(item_id);
  if (item.kind == Kind::Segment) {
    for (Pt at : {item.a, item.b}) {
      std::uint32_t previous = item_id;
      for (;;) {
        index.query({at.x, at.y, at.x, at.y}, 0, nearby);
        std::vector<std::uint32_t> next;
        bool terminal = false;
        for (const auto i : nearby) {
          const auto& it = board.items[i];
          if (it.net != item.net || i == previous || !geom::shares_layer(item, it) ||
              geom::point_distance(it, at) > 0) continue;
          if (it.kind != Kind::Segment || (at != it.a && at != it.b)) {
            terminal = true;
            if (boundary && i < board.pad_ids.size()) boundary->push_back(board.pad_ids[i].endpoint);
          } else {
            next.push_back(i);
          }
        }
        if (terminal || next.size() != 1 ||
            std::ranges::find(branch, next.front()) != branch.end()) break;
        previous = next.front();
        branch.push_back(previous);
        const auto& it = board.items[previous];
        at = at == it.a ? it.b : it.a;
      }
    }
  }
  return branch;
}

double branch_length_mm(const Board& board, std::span<const std::uint32_t> branch) {
  double length = 0;
  for (const auto i : branch) {
    const auto& it = board.items[i];
    if (it.kind == Kind::Segment)
      length += std::hypot(static_cast<double>(it.a.x - it.b.x),
                           static_cast<double>(it.a.y - it.b.y));
  }
  return length / NM_PER_MM;
}

double branch_price(double length_mm, std::uint64_t lost_pairs) {
  return 0.25 + length_mm / 10.0 + 0.25 * static_cast<double>(lost_pairs);
}

// Screen a replacement in the unchanged neighbourhood, excluding the
// cut copper's raster footprint. This is a priced witness, not permission
// to edit or a proof that the entire candidate batch can be repaired.
std::optional<double> branch_alternative(const Board& board, const Rules& rules,
                                         const RouteOptions& options, const TraceStyle& style,
                                         std::uint32_t net, const std::vector<std::uint32_t>& cut,
                                         const CutImpact& impact, Clock::time_point deadline) {
  if (impact.reconnect.size() != 1 || Clock::now() >= deadline) return std::nullopt;
  Board staged = board;
  const auto [from_pad, to_pad] = impact.reconnect.front();
  for (auto it = cut.rbegin(); it != cut.rend(); ++it)
    staged.items.erase(staged.items.begin() + *it);
  auto translate = [&](std::uint32_t index) {
    return index - (std::ranges::lower_bound(cut, index) - cut.begin());
  };
  const auto from_id = translate(from_pad), to_id = translate(to_pad);
  Grid trial = make_grid(board.width, board.height, rules.grid, rules, board.layers, &board.outlines);
  build(trial, staged.items, rules);
  ItemIndex lookup;
  lookup.build(staged.items, 2 * NM_PER_MM);
  std::vector<std::int32_t> from, to, blocked;
  for (const auto& group : clusters_of(lookup, net)) {
    if (std::ranges::contains(group, from_id))
      for (const auto i : group) cached_cells(trial, lookup, staged.items, i, from, false);
    if (std::ranges::contains(group, to_id))
      for (const auto i : group) cached_cells(trial, lookup, staged.items, i, to, false);
  }
  const auto net_region = options.net_regions.find(net);
  auto region = build_region_mask(trial, net_region == options.net_regions.end() ? options.regions : net_region->second);
  std::vector<std::uint8_t> allow = region;
  if (allow.empty()) allow.assign(trial.cells.size(), 1);
  for (const auto i : cut) cells_of_item(trial, board.items[i], blocked, false);
  for (const auto i : blocked) allow[i] = 0;
  // Existing same-net contacts still connect to the new copper.
  for (const auto& ends : {std::cref(from), std::cref(to)})
    for (const auto i : ends.get()) if (region.empty() || region[i]) allow[i] = 1;
  const auto dirs = options.net_layer_dirs.find(net);
  const auto& headings = dirs == options.net_layer_dirs.end() ? options.layer_dirs : dirs->second;
  CandidatePath candidate;
  const auto try_route = [&](const auto& source, const auto& target) {
    return field_candidate(trial, rules, options, net, target, source, 0, false,
                           std::max(1u, options.via_cost), allowed_layers_for(net, options),
                           allow.data(), headings, false, style, candidate, nullptr, deadline);
  };
  if (!try_route(from, to) && !try_route(to, from)) return std::nullopt;
  for (const auto& item : candidate.copper)
    if (!item_inside_mask(trial, item, allow.data())) return std::nullopt;
  const double length = branch_length_mm(board, cut);
  double replaced = 0;
  for (const auto& item : candidate.copper)
    if (item.kind == Kind::Segment)
      replaced += std::hypot(static_cast<double>(item.a.x - item.b.x),
                              static_cast<double>(item.a.y - item.b.y)) / NM_PER_MM;
  staged.items.insert(staged.items.end(), candidate.copper.begin(), candidate.copper.end());
  if (!valid_candidate_geometry(staged, rules, options) ||
      !preserves_connections(board, staged, rules, options, {&net, 1})) return std::nullopt;
  return std::max(0.0, replaced - length) / 10.0 + .15 * candidate.vias;
}

}  // namespace

FieldProbe probe_field(const Board& board, const Rules& rules, const RouteOptions& options,
                       std::uint32_t net, const std::string& target, const std::string& source,
                       Rect window, std::uint64_t max_cells) {
  if (net == 0 || net >= board.net_names.size() || board.net_names.size() > 255)
    throw std::runtime_error("field probe: invalid net");
  const auto gw = std::llround(static_cast<double>(board.width) / rules.grid) + 1;
  const auto gh = std::llround(static_cast<double>(board.height) / rules.grid) + 1;
  constexpr std::int64_t max_plane = 24'000'000;
  if (gw <= 0 || gh <= 0 || gw > max_plane / gh / board.layers)
    throw std::runtime_error("field probe: full board exceeds the 24 million layer-cell limit");
  Grid grid = make_grid(board.width, board.height, rules.grid, rules, board.layers, &board.outlines);
  auto editable = [&](const Item& it) {
    return !it.fixed() && it.net != 0 &&
        (it.net == net || std::ranges::find(options.rip_nets, it.net) != options.rip_nets.end()) &&
        (options.edit_uids.empty() || !it.uid ||
         std::ranges::find(options.edit_uids, it.uid) != options.edit_uids.end());
  };
  if (options.allow_rip) {
    grid.protected_nets.fill(true);
    grid.protected_nets[net] = false;
    for (const auto n : options.rip_nets)
      if (n < grid.protected_nets.size()) grid.protected_nets[n] = false;
    grid.editable_uids = options.edit_uids;
    std::ranges::sort(grid.editable_uids);
  }
  build(grid, board.items, rules);
  ItemIndex index;
  index.build(board.items, 2 * NM_PER_MM);
  const auto groups = clusters_of(index, net);

  FieldProbe out;
  out.window = window;
  const auto gx = [&](nm x) { return static_cast<int>(std::clamp<nm>(x / grid.cell, 0, grid.W - 1)); };
  const auto gy = [&](nm y) { return static_cast<int>(std::clamp<nm>(y / grid.cell, 0, grid.H - 1)); };
  out.x0 = window.valid() ? gx(window.x0) : 0;
  out.y0 = window.valid() ? gy(window.y0) : 0;
  out.width = (window.valid() ? gx(window.x1) : grid.W - 1) - out.x0 + 1;
  out.height = (window.valid() ? gy(window.y1) : grid.H - 1) - out.y0 + 1;
  const int area = out.width * out.height;
  if (out.width > 8192 || out.height > 8192 || area > 8'000'000)
    throw std::runtime_error("field probe: image exceeds 8192 pixels per axis or 8 million pixels");

  for (std::size_t g = 0; g < groups.size(); ++g) {
    std::string description = "cluster:" + std::to_string(g + 1);
    for (const auto i : groups[g])
      if (i < board.pad_ids.size()) description += " " + board.pad_ids[i].endpoint;
    out.clusters.push_back(std::move(description));
  }
  const auto resolve = [&](const std::string& selector) -> const Cluster& {
    std::vector<std::size_t> matches;
    for (std::size_t g = 0; g < groups.size(); ++g) {
      if (selector == "cluster:" + std::to_string(g + 1) ||
          std::ranges::any_of(groups[g], [&](std::uint32_t i) {
            return i < board.pad_ids.size() &&
                   (board.pad_ids[i].endpoint == selector || board.pad_ids[i].uuid == selector);
          })) matches.push_back(g);
    }
    if (matches.size() == 1) return groups[matches.front()];
    std::string message = "field probe: endpoint '" + selector + "' must identify one cluster";
    for (const auto& c : out.clusters) message += "\n  " + c;
    throw std::runtime_error(message);
  };
  out.target = target;
  out.source = source;
  std::vector<std::int32_t> targets, sources;
  for (const auto i : resolve(target)) cells_of_item(grid, board.items[i], targets, false);
  if (!source.empty()) {
    const auto& group = resolve(source);
    for (const auto i : group) {
      if (i < board.pad_ids.size() &&
          (board.pad_ids[i].endpoint == source || board.pad_ids[i].uuid == source))
        cells_of_item(grid, board.items[i], sources, false);
    }
    if (sources.empty())
      for (const auto i : group) cells_of_item(grid, board.items[i], sources, false);
  }
  std::sort(sources.begin(), sources.end());
  sources.erase(std::unique(sources.begin(), sources.end()), sources.end());

  const auto net_region = options.net_regions.find(net);
  const auto mask = build_region_mask(grid, net_region == options.net_regions.end()
                                               ? options.regions : net_region->second);
  const auto net_dirs = options.net_layer_dirs.find(net);
  FieldSpec spec;
  spec.grid = &grid;
  spec.net = static_cast<std::uint8_t>(net);
  spec.rip_pen = options.rip_pen;
  spec.via_cost = options.via_cost;
  spec.allow_via = options.allow_via;
  spec.allow_rip = options.allow_rip;
  spec.allowed_layers = allowed_layers_for(net, options);
  spec.permissive_via = options.permissive_via;
  spec.allow = mask.empty() ? nullptr : mask.data();
  spec.window = window;
  spec.layer_dirs = net_dirs == options.net_layer_dirs.end() ? options.layer_dirs : net_dirs->second;
  spec.layer_costs = options.layer_costs;
  out.layers = spec.allowed_layers & layers_mask(grid.L);
  out.directions = spec.layer_dirs;

  const std::size_t cells = grid.cells.size();
  std::vector<FieldCell> status(cells);
  DistPlane dist(cells);
  FieldLimit limit{status, max_cells, Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                                             std::chrono::duration<double>(options.time_budget_s))};
  spec.diagnostics = &limit;
  compute_field(spec, targets, dist.data(), false, &out.stats);
  for (const auto i : sources) {
    if (status[i] == FieldCell::Settled) out.source_cost = std::min(out.source_cost, dist[i]);
    out.source_overflow |= status[i] == FieldCell::Overflow;
  }

  out.state.resize(static_cast<std::size_t>(area) * grid.L);
  out.costs.resize(out.state.size(), kDistInf);
  out.marks.resize(out.state.size());
  const auto offset = [&](int l, int x, int y) {
    return static_cast<std::size_t>(l) * area + (y - out.y0) * out.width + (x - out.x0);
  };
  const auto in_window = [&](int x, int y) {
    return x >= out.x0 && x < out.x0 + out.width && y >= out.y0 && y < out.y0 + out.height;
  };
  const auto cell_kind = [&](int i, int l) {
    if (((spec.allowed_layers >> l) & 1) == 0 || (spec.allow && !spec.allow[i])) return ProbeCell::Masked;
    const auto word = grid.cells[i];
    const auto occ = cell_word_occ(word);
    if (occ == kOccConflict || (cell_word_fixed(word) && occ != net)) return ProbeCell::Fixed;
    if (!spec.allow_rip && occ && occ != net) return ProbeCell::Soft;
    return ProbeCell::Unreachable;
  };
  for (int y = out.y0; y < out.y0 + out.height; ++y) {
    for (int x = out.x0; x < out.x0 + out.width; ++x) {
      const int rem = y * grid.W + x;
      bool own = false, fixed = false, conflict = false;
      int free_layers = 0;
      for (int l = 0; l < grid.L; ++l) {
        const auto word = grid.cells[grid.idx(l, x, y)];
        own |= cell_word_occ(word) == net;
        fixed |= cell_word_fixed(word) != 0;
        conflict |= cell_word_occ(word) == kOccConflict;
        free_layers += cell_kind(grid.idx(l, x, y), l) == ProbeCell::Unreachable;
      }
      const bool via = spec.allow_via && !conflict && free_layers >= 2 &&
          (grid.via_ok[rem] || (!fixed && ((own && grid.via_ok_fixed[rem]) || spec.permissive_via)));
      for (int l = 0; l < grid.L; ++l) {
        const int i = grid.idx(l, x, y);
        const auto at = offset(l, x, y);
        auto state = cell_kind(i, l);
        if (status[i] == FieldCell::Settled) {
          state = ProbeCell::Distance;
          out.costs[at] = dist[i];
        } else if (status[i] == FieldCell::Overflow) {
          state = ProbeCell::Overflow;
        } else if (state == ProbeCell::Unreachable && out.stats.capped) {
          state = ProbeCell::Pending;
        }
        out.state[at] = state;
        if (via && cell_kind(i, l) == ProbeCell::Unreachable) out.marks[at] |= 4;
      }
    }
  }
  const auto mark_points = [&](const std::vector<std::int32_t>& points, std::uint8_t flag) {
    for (const auto i : points) {
      const int l = i / grid.N, rem = i % grid.N;
      const int x = rem % grid.W, y = rem / grid.W;
      if (!in_window(x, y)) continue;
      if (flag == 1 && (dist[i] != 0 || status[i] != FieldCell::Settled)) continue;
      out.marks[offset(l, x, y)] |= flag;
    }
  };
  mark_points(targets, 1);
  mark_points(sources, 2);
  out.source_in_window = std::ranges::any_of(out.marks, [](std::uint8_t mark) { return (mark & 2) != 0; });
  if (!out.source_in_window || out.source_cost != kDistInf || out.source_overflow) return out;

  // Traverse possible travel out of the source by reversing the directional
  // masks in the backward solver. Only settled cells can establish a frontier.
  std::fill(status.begin(), status.end(), FieldCell::Unseen);
  for (auto& dirs : spec.layer_dirs) dirs = static_cast<std::uint8_t>((dirs >> 4) | (dirs << 4));
  FieldStats source_stats;
  compute_field(spec, sources, dist.data(), false, &source_stats);
  out.source_capped = source_stats.capped;
  std::unordered_map<std::uint32_t, std::pair<nm, ProbeBlocker>> ranked;
  std::vector<std::uint32_t> nearby;
  const int first = sources.front() % grid.N;
  const Pt source_at{(first % grid.W) * grid.cell, (first / grid.W) * grid.cell};
  const nm reach = query_reach(rules) + std::max(rules.track_width, rules.via_diameter) / 2 + 5'000;
  const auto record = [&](int l, int x, int y, bool via) {
    const Pt p{x * grid.cell, y * grid.cell};
    const nm distance = std::abs(p.x - source_at.x) + std::abs(p.y - source_at.y);
    index.query(Rect{p.x, p.y, p.x, p.y}, reach, nearby);
    for (const auto i : nearby) {
      const Item& it = board.items[i];
      if (it.net == net || (!via && !it.on_layer(l)) ||
          (spec.allow_rip && editable(it) && !via)) continue;
      const nm gap = it.clearance > 0 ? it.clearance : rules.clearance;
      const nm half = (via ? rules.via_diameter : rules.track_width) / 2;
      if (geom::point_distance(it, p) > static_cast<double>(gap + half + 5'000) &&
          (!it.npth || geom::point_distance(geom::drill_shape(it), p) >
                          static_cast<double>(rules.copper_to_hole + half + 5'000))) continue;
      auto [entry, added] = ranked.try_emplace(i, distance,
                                             ProbeBlocker{i, p, l, via, !editable(it)});
      if (!added && distance < entry->second.first)
        entry->second = {distance, ProbeBlocker{i, p, l, via, !editable(it)}};
    }
  };
  for (int l = 0; l < grid.L; ++l) {
    for (int y = out.y0; y < out.y0 + out.height; ++y) {
      for (int x = out.x0; x < out.x0 + out.width; ++x) {
        if (status[grid.idx(l, x, y)] != FieldCell::Settled) continue;
        bool front = false;
        for (int dy = -1; dy <= 1; ++dy) {
          for (int dx = -1; dx <= 1; ++dx) {
            if ((!dx && !dy) || !in_window(x + dx, y + dy) ||
                !direction_allowed(out.directions[l], dx, dy)) continue;
            const auto state = cell_kind(grid.idx(l, x + dx, y + dy), l);
            if (state != ProbeCell::Fixed && state != ProbeCell::Soft) continue;
            front = true;
            record(l, x + dx, y + dy, false);
          }
        }
        const auto at = offset(l, x, y);
        if (options.allow_via && (out.layers & (out.layers - 1)) && !(out.marks[at] & 4)) {
          const std::size_t before = ranked.size();
          record(l, x, y, true);
          front |= before != ranked.size();
        }
        if (front) {
          out.marks[at] |= 8;
          ++out.frontier_cells;
        }
      }
    }
  }
  std::vector<std::pair<nm, ProbeBlocker>> blockers;
  for (const auto& [_, entry] : ranked) blockers.push_back(entry);
  std::sort(blockers.begin(), blockers.end(), [](const auto& a, const auto& b) {
    return std::tie(a.first, a.second.item) < std::tie(b.first, b.second.item);
  });
  std::map<std::vector<std::uint32_t>, CutImpact> impact_cache;
  for (auto& [_, blocker] : blockers) {
    const auto& item = board.items[blocker.item];
    blocker.branch = physical_branch(board, index, blocker.item, &blocker.boundary_pads);
    blocker.branch_mm = branch_length_mm(board, blocker.branch);
    for (const auto i : blocker.branch) blocker.branch_protected |= !editable(board.items[i]);
    if (item.net && item.kind != Kind::Pad && !board.pad_ids.empty()) {
      auto cut = blocker.branch;
      std::ranges::sort(cut);
      auto [hit, inserted] = impact_cache.try_emplace(cut);
      if (inserted) hit->second = branch_impact(board, item.net, cut);
      blocker.affected_pads = hit->second.pads;
      blocker.lost_pad_pairs = hit->second.pairs;
      blocker.branch_price = branch_price(blocker.branch_mm, blocker.lost_pad_pairs);
    }
    out.blockers.push_back(std::move(blocker));
  }
  return out;
}

std::string probe_topology(const Board& board, const Rules& rules,
                           const RouteOptions& options, std::uint64_t max_cells) {
  if (board.net_names.size() > 255) throw std::runtime_error("topology probe: too many nets");
  const auto gw = std::llround(static_cast<double>(board.width) / rules.grid) + 1;
  const auto gh = std::llround(static_cast<double>(board.height) / rules.grid) + 1;
  if (gw <= 0 || gh <= 0 || gw > 24'000'000 / gh / board.layers)
    throw std::runtime_error("topology probe: full board exceeds 24 million layer cells");
  const auto deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(
      std::chrono::duration<double>(options.time_budget_s));
  std::array<bool, 255> selected{};
  for (std::size_t n = 1; n < board.net_names.size(); ++n) {
    const auto& name = board.net_names[n];
    selected[n] = (name == "GND") == (options.phase == "gnd") &&
                  (options.only_nets.empty() || std::ranges::find(options.only_nets, name) != options.only_nets.end());
  }
  const auto removable = [&](const Item& it) {
    return options.allow_rip && it.net && !it.fixed() &&
           (options.edit_uids.empty() || !it.uid ||
            std::ranges::find(options.edit_uids, it.uid) != options.edit_uids.end()) &&
           ((options.only_nets.empty() && options.rip_nets.empty()) || selected[it.net] ||
            std::ranges::find(options.rip_nets, it.net) != options.rip_nets.end());
  };

  Grid current = make_grid(board.width, board.height, rules.grid, rules, board.layers, &board.outlines);
  build(current, board.items, rules);
  const auto zone_grid = make_zone_grid(current, options);
  const auto links = island_links(options.zones);
  enum class Reach { Yes, No, Budget, Unrepresented, Overflow, Unsupported };
  constexpr const char* reach_name[]{"reachable", "unreachable", "budget", "unrepresented",
                                     "overflow", "unsupported"};
  struct Pair {
    std::size_t a, b;
    Reach current, fixed;
    int cut = -1;
  };
  struct Net {
    std::uint32_t id;
    std::uint8_t layers;
    std::vector<ReachGroup> groups;
    std::vector<Pair> pairs;
    std::vector<Rect> copper_boxes;
    nm clearance = 0;
    std::size_t removed_items = 0;
    bool cut_eligible = false;
  };
  std::vector<Net> nets;
  std::uint64_t settled = 0;
  DistPlane dist(current.cells.size());
  std::vector<FieldCell> state(current.cells.size());
  for (std::uint32_t net = 1; net < board.net_names.size(); ++net) {
    if (!selected[net]) continue;
    auto groups = reach_model(current, zone_grid, options.zones, links, board.items, net).zones;
    std::erase_if(groups, [](const ReachGroup& g) { return g.pads.empty(); });
    if (groups.size() < 2) continue;
    Net entry{net, static_cast<std::uint8_t>(allowed_layers_for(net, options) & layers_mask(current.L)),
              std::move(groups)};
    entry.clearance = rules.clearance;
    for (const auto& [id, clearance] : options.net_clearance)
      if (id == net) entry.clearance = clearance;
    const bool unsupported = rules.via_anywhere ||
        std::ranges::any_of(options.neckdown, [&](const auto& nd) { return nd.net == 0 || nd.net == net; }) ||
        std::ranges::any_of(options.zones, [&](const auto& z) { return !z.keepout && z.net == net; });
    for (const auto& it : board.items)
      if (it.net == net) entry.copper_boxes.push_back(geom::bbox(it));

    const auto nr = options.net_regions.find(net);
    const auto mask = build_region_mask(current, nr == options.net_regions.end() ? options.regions : nr->second);
    const auto nd = options.net_layer_dirs.find(net);
    const auto& dirs = nd == options.net_layer_dirs.end() ? options.layer_dirs : nd->second;
    const bool asymmetric = std::ranges::any_of(dirs, [](std::uint8_t bits) {
      return (bits & 15) != (bits >> 4);
    });
    std::vector<std::vector<std::int32_t>> cells(entry.groups.size());
    for (std::size_t i = 0; i < cells.size(); ++i) {
      for (const auto item : entry.groups[i].members)
        cells_of_item(current, board.items[item], cells[i], false);
      std::ranges::sort(cells[i]);
      cells[i].erase(std::unique(cells[i].begin(), cells[i].end()), cells[i].end());
    }

    // Rebuild to remove only authorised foreign copper. Masking soft cells in
    // place would leave their overlaps and their via halos behind.
    std::vector<Item> retained;
    if (!unsupported && options.allow_rip && Clock::now() < deadline) {
      retained.reserve(board.items.size());
      for (const auto& item : board.items)
        if (item.net == net || !removable(item)) retained.push_back(item);
    }
    Grid fixed;
    const bool rebuilt = !retained.empty() && retained.size() < board.items.size();
    if (rebuilt) {
      entry.removed_items = board.items.size() - retained.size();
      fixed = make_grid(board.width, board.height, rules.grid, rules, board.layers, &board.outlines);
      build(fixed, retained, rules);
    }

    const auto search = [&](const Grid& grid) {
      std::vector matrix(cells.size(), std::vector<Reach>(cells.size(), Reach::Unsupported));
      if (unsupported) return matrix;
      const auto eligible = [&](int c) {
        const auto word = grid.cells[c];
        const auto occ = cell_word_occ(word);
        return (entry.layers & (1u << grid.cell_layer(c))) && (mask.empty() || mask[c]) &&
               (occ == net || (!occ && !cell_word_fixed(word)));
      };
      std::vector<std::vector<std::int32_t>> terminals = cells;
      for (auto& group : terminals)
        std::erase_if(group, [&](int c) { return !eligible(c); });
      for (std::size_t target = 0; target < terminals.size(); ++target) {
        const std::size_t first = asymmetric ? 0 : target + 1;
        if (first == terminals.size()) break;
        if (terminals[target].empty()) {
          std::fill(matrix[target].begin(), matrix[target].end(), Reach::Unrepresented);
          continue;
        }
        if ((max_cells && settled >= max_cells) || Clock::now() >= deadline) {
          std::fill(matrix[target].begin(), matrix[target].end(), Reach::Budget);
          continue;
        }
        FieldSpec spec;
        spec.grid = &grid;
        spec.net = static_cast<std::uint8_t>(net);
        spec.allow_rip = false;
        spec.allow_via = options.allow_via;
        spec.allowed_layers = entry.layers;
        spec.allow = mask.empty() ? nullptr : mask.data();
        spec.layer_dirs = dirs;
        // One field covers all other clusters. With two clusters a settled
        // source is sufficient and the same field can stop at its distance.
        if (terminals.size() == 2) spec.sources = terminals[1 - target];
        FieldLimit limit{state, max_cells ? max_cells - settled : 0, deadline};
        spec.diagnostics = &limit;
        std::ranges::fill(state, FieldCell::Unseen);
        FieldStats stats;
        compute_field(spec, terminals[target], dist.data(), false, &stats);
        settled += stats.relaxations;
        for (std::size_t from = first; from < terminals.size(); ++from) {
          if (from == target) continue;
          const auto& source = terminals[from];
          Reach result = Reach::No;
          if (source.empty()) result = Reach::Unrepresented;
          else if (std::ranges::any_of(source, [&](int c) { return state[c] == FieldCell::Settled; }))
            result = Reach::Yes;
          else if (stats.capped) result = Reach::Budget;
          else if (std::ranges::any_of(source, [&](int c) { return state[c] == FieldCell::Overflow; }))
            result = Reach::Overflow;
          matrix[target][from] = result;
        }
      }
      if (asymmetric)
        for (std::size_t a = 0; a < terminals.size(); ++a)
          for (std::size_t b = a + 1; b < terminals.size(); ++b) {
            const auto reverse = matrix[b][a];
            if (reverse == Reach::Yes || (matrix[a][b] == Reach::No && reverse != Reach::No))
              matrix[a][b] = reverse;
          }
      return matrix;
    };
    const auto on_board = search(current);
    const auto relaxed = rebuilt ? search(fixed) : on_board;
    for (std::size_t a = 0; a < cells.size(); ++a)
      for (std::size_t b = a + 1; b < cells.size(); ++b)
        entry.pairs.push_back({a, b, on_board[a][b],
                               on_board[a][b] == Reach::Yes ? Reach::Yes : relaxed[a][b]});
    entry.cut_eligible = !unsupported && entry.layers &&
        std::ranges::any_of(entry.pairs, [](const Pair& p) { return p.fixed == Reach::Yes; });
    nets.push_back(std::move(entry));
  }

  struct Cut {
    bool x_axis;
    int index;
    unsigned layers;
    int capacity;
    std::array<int, kMaxLayers> per_layer;
    std::vector<std::size_t> demand;
  };
  std::vector<Cut> cuts;
  const auto eligible_nets = std::ranges::count_if(nets, &Net::cut_eligible);
  bool cuts_complete = eligible_nets < 2;
  nm spacing = 0;
  if (eligible_nets >= 2 && Clock::now() < deadline) {
    std::array<bool, 255> ignore{};
    nm clearance = std::numeric_limits<nm>::max();
    for (const auto& net : nets) {
      if (!net.cut_eligible) continue;
      ignore[net.id] = true;
      clearance = std::min(clearance, net.clearance);
    }
    std::vector<Item> retained;
    for (const auto& item : board.items)
      if (!ignore[item.net] && !removable(item)) retained.push_back(item);
    Grid optimistic = make_grid(board.width, board.height, rules.grid, rules, board.layers, &board.outlines);
    Rules cut_rules = rules;
    cut_rules.clearance = std::min(rules.clearance, clearance);
    build(optimistic, retained, cut_rules);
    spacing = std::max<nm>(1, (2 * (rules.track_width / 2) + clearance + rules.grid - 1) / rules.grid);
    const unsigned all_layers = (1u << current.L) - 1;
    cuts_complete = true;
    for (bool x_axis : {true, false}) {
      const int axis = x_axis ? current.W : current.H;
      const int cross = x_axis ? current.H : current.W;
      for (int at = 1; at < axis - 1; ++at) {
        if (Clock::now() >= deadline) { cuts_complete = false; break; }
        const nm line = at * rules.grid;
        std::array<int, 256> demand{};
        std::vector<std::size_t> crossing;
        for (std::size_t i = 0; i < nets.size(); ++i) {
          const auto& net = nets[i];
          if (!net.cut_eligible) continue;
          bool lo = false, hi = false, touches = false;
          for (const auto& box : net.copper_boxes) {
            const nm start = x_axis ? box.x0 : box.y0, end = x_axis ? box.x1 : box.y1;
            if (start <= line && end >= line) { touches = true; break; }
            lo |= end < line;
            hi |= start > line;
          }
          // Require actual pads on both sides. Existing copper intersecting
          // the cut can provide a crossing by reuse, so omit that net.
          if (!lo || !hi || touches) continue;
          lo = hi = false;
          for (const auto& g : net.groups)
            for (const auto pad : g.pads) {
              const auto at_pad = board.items[pad].a;
              const nm v = x_axis ? at_pad.x : at_pad.y;
              lo |= v < line;
              hi |= v > line;
            }
          if (!lo || !hi) continue;
          ++demand[net.layers];
          crossing.push_back(i);
        }
        if (crossing.size() < 2) continue;
        std::array<int, kMaxLayers> cap{};
        for (int l = 0; l < current.L; ++l) {
          nm next = 0;
          for (int p = 0; p < cross; ++p) {
            if (p < next) continue;
            const auto word = optimistic.cells[optimistic.idx(l, x_axis ? at : p, x_axis ? p : at)];
            if (cell_word_occ(word) || cell_word_fixed(word)) continue;
            // For equal minimum separation on a line, taking the first
            // available point leaves the largest possible suffix.
            ++cap[l];
            next = p + spacing;
          }
        }
        for (unsigned bit = 1; bit <= all_layers; bit <<= 1)
          for (unsigned mask = 1; mask <= all_layers; ++mask)
            if (mask & bit) demand[mask] += demand[mask ^ bit];
        for (unsigned mask = 1; mask <= all_layers; ++mask) {
          if (demand[mask] < 2) continue;
          int capacity = 0;
          for (int l = 0; l < current.L; ++l)
            if (mask & (1u << l)) capacity += cap[l];
          Cut cut{x_axis, at, mask, capacity, cap};
          bool improves = false;
          for (const auto i : crossing) {
            auto& net = nets[i];
            if (net.layers & ~mask) continue;
            cut.demand.push_back(i);
            const auto side = [&](std::size_t group) {
              const Pt p = board.items[net.groups[group].pads.front()].a;
              return (x_axis ? p.x : p.y) < line;
            };
            for (auto& pair : net.pairs) {
              if (pair.fixed != Reach::Yes || side(pair.a) == side(pair.b)) continue;
              if (pair.cut >= 0 && demand[mask] - capacity <=
                  static_cast<int>(cuts[pair.cut].demand.size()) - cuts[pair.cut].capacity) continue;
              pair.cut = static_cast<int>(cuts.size());
              improves = true;
            }
          }
          if (improves) cuts.push_back(std::move(cut));
        }
      }
    }
  }

  std::ostringstream out;
  out << "{\n  \"schema\": \"openpda-topology-probe/1\", \"model\": \"configured track raster\","
      << "\n  \"grid_nm\": " << rules.grid << ", \"phase\": " << json_string(options.phase)
      << ", \"settled\": " << settled << ", \"cut_scan_complete\": " << (cuts_complete ? "true" : "false")
      << ", \"minimum_slot_spacing_cells\": " << spacing
      << ",\n  \"connections\": [";
  const auto group_json = [&](const ReachGroup& group) {
    out << '[';
    for (std::size_t i = 0; i < group.pads.size(); ++i) {
      const auto pad = group.pads[i];
      const auto name = pad < board.pad_ids.size() ? board.pad_ids[pad].endpoint : std::to_string(pad);
      out << (i ? "," : "") << json_string(name);
    }
    out << ']';
  };
  bool first = true;
  std::vector<bool> referenced(cuts.size());
  for (const auto& net : nets) {
    for (const auto& pair : net.pairs) {
      const bool cut_overfull = pair.cut >= 0 &&
          static_cast<int>(cuts[pair.cut].demand.size()) > cuts[pair.cut].capacity;
      const char* cls = "UNKNOWN";
      if (pair.fixed == Reach::No) cls = "WALLED";
      if (pair.fixed == Reach::Budget) cls = "BUDGET";
      if (pair.fixed == Reach::Unsupported) cls = "UNSUPPORTED";
      if (pair.fixed == Reach::Yes) cls = cut_overfull ? "CUT_OVERFULL" : "CONGESTION";
      out << (first ? "" : ",") << "\n    {\"net\": " << json_string(board.net_names[net.id])
          << ", \"from\": ";
      group_json(net.groups[pair.a]);
      out << ", \"to\": ";
      group_json(net.groups[pair.b]);
      out << ", \"current\": " << json_string(reach_name[static_cast<int>(pair.current)])
          << ", \"fixed_only\": " << json_string(reach_name[static_cast<int>(pair.fixed)])
          << ", \"removed_foreign_items\": " << net.removed_items
          << ", \"class\": " << json_string(cls) << ", \"cut\": ";
      if (pair.cut < 0) out << "null";
      else {
        out << pair.cut;
        referenced[pair.cut] = true;
      }
      out << '}';
      first = false;
    }
  }
  out << "\n  ],\n  \"cuts\": [";
  first = true;
  for (std::size_t i = 0; i < cuts.size(); ++i) {
    if (!referenced[i]) continue;
    const auto& cut = cuts[i];
    const nm origin = cut.x_axis ? board.origin_x : board.origin_y;
    out << (first ? "" : ",") << "\n    {\"id\": " << i << ", \"axis\": \"" << (cut.x_axis ? 'x' : 'y')
        << "\", \"coordinate_nm\": " << origin + cut.index * rules.grid
        << ", \"demand\": " << cut.demand.size() << ", \"capacity_upper_bound\": " << cut.capacity
        << ", \"spare_upper_bound\": " << cut.capacity - static_cast<int>(cut.demand.size())
        << ", \"layers\": {";
    first = false;
    bool first_layer = true;
    for (int l = 0; l < current.L; ++l) {
      if (!(cut.layers & (1u << l))) continue;
      out << (first_layer ? "" : ",") << json_string(copper_layer(l, current.L)) << ':' << cut.per_layer[l];
      first_layer = false;
    }
    out << "}, \"nets\": [";
    for (std::size_t j = 0; j < cut.demand.size(); ++j)
      out << (j ? "," : "") << json_string(board.net_names[nets[cut.demand[j]].id]);
    out << "]}";
  }
  out << "\n  ]\n}\n";
  return out.str();
}

// Filter the target list and construct the exact sorted source set in one pass.
// The original source order remains available for selecting the traceback cell.
static void prepare_source_cells(std::span<const std::int32_t> sources,
                                 std::vector<std::int32_t>& targets,
                                 std::vector<std::int32_t>& sorted_sources,
                                 std::vector<std::uint64_t>& membership,
                                 std::vector<std::size_t>& touched_words,
                                 std::size_t plane_size, bool need_field_sources) {
  sorted_sources.clear();
  const std::size_t word_count = (plane_size + 63) / 64;
  const bool large_targets = targets.size() >= 32'768 && sources.size() >= 64;
  if ((large_targets || sources.size() >= 2048) &&
      word_count <= 4 * std::max(targets.size(), sources.size())) {
    membership.resize(word_count);
    touched_words.clear();
    for (const auto cell : sources) {
      const auto word = static_cast<std::size_t>(cell) >> 6;
      if (!membership[word]) touched_words.push_back(word);
      membership[word] |= std::uint64_t{1} << (cell & 63);
    }
    std::erase_if(targets, [&](int cell) {
      return ((membership[cell >> 6] >> (cell & 63)) & 1u) != 0;
    });
    if (need_field_sources) {
      std::sort(touched_words.begin(), touched_words.end());
      sorted_sources.reserve(sources.size());
      for (const auto word : touched_words) {
        for (auto mask = membership[word]; mask; mask &= mask - 1)
          sorted_sources.push_back(static_cast<std::int32_t>(word * 64 + std::countr_zero(mask)));
      }
    }
    for (const auto word : touched_words) membership[word] = 0;
  } else {
    sorted_sources.assign(sources.begin(), sources.end());
    std::sort(sorted_sources.begin(), sorted_sources.end());
    sorted_sources.erase(std::unique(sorted_sources.begin(), sorted_sources.end()), sorted_sources.end());
    std::erase_if(targets, [&](int cell) { return std::binary_search(sorted_sources.begin(), sorted_sources.end(), cell); });
  }
}

RouteStats route(Board& board, const Rules& rules, const RouteOptions& options) {
  RouteStats stats;
  const auto t_start = Clock::now();
  const auto log = [&](const std::string& msg) {
    if (options.log) options.log(msg);
  };
  if (board.items.empty()) throw std::runtime_error("router: empty board");
  // The raster stores a net id in one byte and reserves 0xFF for "conflict".
  // Rejecting here is honest; truncating a high id would make that net's copper
  // look free and let the writer delete it.
  if (board.net_names.size() > 255)
    throw std::runtime_error("router: at most 254 nets (net ids must fit in 8 bits)");

  // --- net selection -------------------------------------------------------
  std::uint32_t gnd = 0;
  for (std::uint32_t n = 1; n < board.net_names.size(); ++n)
    if (board.net_names[n] == "GND") gnd = n;

  std::vector<std::uint32_t> selected;
  for (std::uint32_t n = 1; n < board.net_names.size(); ++n) {
    const bool is_gnd = n == gnd;
    if (!options.prune_only && (options.phase == "gnd" ? !is_gnd : is_gnd)) continue;
    if (!options.only_nets.empty()) {
      const auto& name = board.net_names[n];
      if (std::find(options.only_nets.begin(), options.only_nets.end(), name) ==
          options.only_nets.end())
        continue;
    }
    selected.push_back(n);
  }
  if (selected.empty()) {
    log("router: no net selected for this phase");
    stats.seconds = seconds_since(t_start);
    return stats;
  }
  if (selected.size() > 250) throw std::runtime_error("router: at most 254 nets");

  const auto can_edit = [&](const Item& item) {
    if (item.fixed() || item.net == 0) return false;
    if (!options.edit_uids.empty() && item.uid &&
        std::find(options.edit_uids.begin(), options.edit_uids.end(), item.uid) ==
            options.edit_uids.end()) return false;
    if (options.only_nets.empty() && options.rip_nets.empty()) return true;
    if (std::find(selected.begin(), selected.end(), item.net) != selected.end()) return true;
    return !options.prune_only &&
           std::find(options.rip_nets.begin(), options.rip_nets.end(), item.net) !=
               options.rip_nets.end();
  };

  // --- raster --------------------------------------------------------------
  // Stage timer: the raster, item index, region masks and the per-net styles.
  // The fanout below is deliberately its own (untimed) block, and the cluster
  // build after it is the second half of `build`.
  const auto t_build_raster = Clock::now();
  Grid grid = make_grid(board.width, board.height, rules.grid, rules, board.layers, &board.outlines);
  if (options.allow_rip) {
    if (!options.only_nets.empty() || !options.rip_nets.empty()) {
      grid.protected_nets.fill(true);
      for (const auto n : selected) grid.protected_nets[n] = false;
      for (const auto n : options.rip_nets)
        if (n < grid.protected_nets.size()) grid.protected_nets[n] = false;
    }
    grid.editable_uids = options.edit_uids;
    std::ranges::sort(grid.editable_uids);
  }
  build(grid, board.items, rules);

  ItemIndex index;
      index.update(board.items);

  // Runtime routing regions and 45-degree direction masks.  A net with its own
  // region list uses that instead of the global one; masks are built once per
  // net and live for the whole route() call.  This has to precede fanout, which
  // places its own stubs and vias.
  const std::vector<std::uint8_t> global_region_mask =
      build_region_mask(grid, options.regions);
  std::unordered_map<std::uint32_t, std::vector<std::uint8_t>> net_region_masks;
  auto allow_for = [&](std::uint32_t net) -> const std::uint8_t* {
    const auto it = options.net_regions.find(net);
    if (it == options.net_regions.end())
      return global_region_mask.empty() ? nullptr : global_region_mask.data();
    auto& mask = net_region_masks[net];
    if (mask.empty()) mask = build_region_mask(grid, it->second);
    return mask.empty() ? nullptr : mask.data();
  };
  auto dirs_for = [&](std::uint32_t net) -> std::array<std::uint8_t, kMaxLayers> {
    const auto it = options.net_layer_dirs.find(net);
    return it == options.net_layer_dirs.end() ? options.layer_dirs : it->second;
  };

  // Effective width/clearance per net, and the neckdown window of every net
  // that has a rule.  Pads never move, so this is built once and reused by
  // every path conversion.
  std::vector<TraceStyle> styles(board.net_names.size());
  for (std::uint32_t n = 1; n < board.net_names.size(); ++n) {
    TraceStyle st;
    st.width = rules.track_width;
    for (const auto& [cn, cv] : options.net_clearance)
      if (cn == n) st.clearance = cv;
    for (const auto& nd : options.neckdown) {
      if (nd.net != n && nd.net != 0) continue;
      st.neck_width = nd.width;
      st.neck_clearance = nd.clearance;
      st.neck_length = nd.length;
    }
    if (st.neck_width > 0 && st.neck_length > 0) {
      for (const auto& it : board.items) {
        if (it.kind != Kind::Pad || it.net != n) continue;
        TraceStyle::Pad pad;
        pad.item = it;
        pad.box = geom::bbox(it);
        pad.box.grow(st.neck_length);
        st.pads.push_back(std::move(pad));
      }
    }
    styles[n] = std::move(st);
  }

  // Vias the fanout placed, so the cleanup can tell them apart from routed ones.
  std::vector<std::pair<Pt, std::uint32_t>> fanout_vias;
  stats.build_seconds += seconds_since(t_build_raster);

  // --- fanout -------------------------------------------------------------
  // A dense SMD field is easier to route from an escape point just outside the
  // pad than from the pad itself: the pad is surrounded by copper by the time
  // the net is routed.  One short stub per bare SMD pad, opt-in.  Stubs are
  // ordinary soft copper of the net, so a pass may rip one if it is in the way.
  if (options.fanout) {
    const nm stub_w = std::max<nm>(1, std::min(options.fanout_width, rules.track_width));
    const nm stub_c = options.fanout_clearance;
    const nm stub_len = options.fanout_length;
    std::vector<Item> stubs;
    std::vector<std::uint32_t> near, lnear;
    int tried = 0;
    for (const auto n : selected) {
      const std::uint8_t net_allowed = allowed_layers_for(n, options);
      for (const auto& pad : board.items) {
        if (pad.kind != Kind::Pad || pad.net != n || !pad.smd) continue;
        // Fanout copper is routing copper: it may only use a layer the net is
        // allowed to route on.  A pad on F.Cu with `--net-layers GND=B.Cu`
        // cannot be fanned out; the main pass will use a via or leave it open.
        int stub_layer = -1;
        for (int l = 0; l < board.layers; ++l)
          if (pad.on_layer(l) && ((net_allowed >> l) & 1u) != 0) {
            stub_layer = l;
            break;
          }
        if (stub_layer < 0) continue;
        if (!point_in_regions(options, n, pad.a)) continue;
        near.clear();
        index.query(geom::bbox(pad), query_reach(rules) + 50'000, near);
        bool has = false;
        for (const auto oi : near) {
          const Item& o = board.items[oi];
          if (o.net == n && o.kind != Kind::Pad && geom::touches(pad, o)) {
            has = true;
            break;
          }
        }
        if (has) continue;
        ++tried;
        static constexpr int kDx[4] = {1, -1, 0, 0};
        static constexpr int kDy[4] = {0, 0, 1, -1};
        double best_slack = -1e30;
        Item best;
        for (int d = 0; d < 4; ++d) {
          const Pt end{pad.a.x + kDx[d] * stub_len, pad.a.y + kDy[d] * stub_len};
          if (end.x < 0 || end.y < 0 || end.x > board.width || end.y > board.height) continue;
          if (!point_in_regions(options, n, end) ||
              !point_in_regions(options, n,
                                Pt{(pad.a.x + end.x) / 2, (pad.a.y + end.y) / 2}))
            continue;
          // Still inside the pad: the stub would add nothing.
          if (geom::point_distance(pad, end) < 50'000.0) continue;
          const Item probe = make_seg(n, stub_layer, pad.a, end, stub_w, stub_c);
          if (!item_inside_mask(grid, probe, allow_for(n))) continue;
          if (!geom::outline_clear(probe, board.outlines, board.width, board.height,
                                   rules.edge_clearance))
            continue;
          double slack = 1e30;
          auto consider = [&](const Item& o) {
            if (!geom::copper_hole_clear(probe, o, rules.copper_to_hole)) return false;
            if (o.net == n || !geom::shares_layer(probe, o)) return true;
            slack = std::min(slack, geom::clearance(probe, o) -
                                        static_cast<double>(
                                            needed_clearance(probe, o, rules.clearance)));
            return geom::clear_enough(probe, o, needed_clearance(probe, o, rules.clearance));
          };
          bool ok = true;
          lnear.clear();
          index.query(geom::bbox(probe), query_reach(rules) + 50'000, lnear);
          for (const auto oi : lnear)
            if (!consider(board.items[oi])) {
              ok = false;
              break;
            }
          if (ok)
            for (const auto& o : stubs)
              if (!consider(o)) {
                ok = false;
                break;
              }
          if (ok && slack > best_slack) {
            best_slack = slack;
            best = probe;
          }
        }
        if (best_slack > -1e30) {
          if (!options.fanout_via) {
            stubs.push_back(best);
          } else {
            // An SMD pad only reaches F.Cu; a via at the escape point makes it a
            // target on every layer, which is what a real fanout does.  The via
            // must sit *outside* the pad (via-in-pad is rejected as a DFM
            // choice), so walk further out along the chosen direction until a
            // legal spot is found, and extend the stub to it.
            const int dirx = (best.b.x > best.a.x) - (best.b.x < best.a.x);
            const int diry = (best.b.y > best.a.y) - (best.b.y < best.a.y);

            const nm vmarg = std::max(query_reach(rules) + 50'000,
                                      rules.hole_to_hole + rules.via_drill + 2 * NM_PER_MM);
            std::vector<std::uint32_t> vnear;
            bool placed = false;
            for (const int step : {1, 2, 3, 4, 6}) {
              const Pt at{pad.a.x + dirx * stub_len * step, pad.a.y + diry * stub_len * step};
              if (!point_in_regions(options, n, at) ||
                  !point_in_regions(options, n,
                                    Pt{(pad.a.x + at.x) / 2, (pad.a.y + at.y) / 2}))
                continue;
              Item via = make_via(n, at, rules.via_diameter, rules.via_drill, board.layers);
              via.clearance = stub_c;
              if (!item_inside_mask(grid, via, allow_for(n))) continue;
              if (!geom::outline_clear(via, board.outlines, board.width, board.height,
                                       rules.edge_clearance))
                continue;
              // Copper clearance between the via and the (possibly longer) stub
              // path, plus hole-to-hole against everything already placed.
              const Item probe =
                  make_seg(n, stub_layer, pad.a, at, stub_w, stub_c);
              if (!item_inside_mask(grid, probe, allow_for(n))) continue;
              bool ok = true;
              vnear.clear();
              index.query(geom::bbox(probe), vmarg, vnear);
              for (const auto oi : vnear) {
                const Item& o = board.items[oi];
                if (!holes_clear(via, o, rules) || !holes_clear(probe, o, rules)) {
                  ok = false;
                  break;
                }
                if (o.net == n) {
                  // Keep the via off its own pads: this is the via-in-pad check.
                  if (o.kind == Kind::Pad &&
                      !geom::clear_enough(via, o, rules.via_to_own_pad)) {
                    ok = false;
                    break;
                  }
                  continue;
                }
                // A via spans every layer, so it must clear the item whatever
                // layer the stub is on; the stub only has to clear its own.
                if (!geom::clear_enough(via, o,
                                        needed_clearance(via, o, rules.clearance))) {
                  ok = false;
                  break;
                }
                if (!geom::shares_layer(probe, o)) continue;
                if (!geom::clear_enough(probe, o,
                                        needed_clearance(probe, o, rules.clearance))) {
                  ok = false;
                  break;
                }
              }
              for (const auto& o : stubs) {
                if (!holes_clear(via, o, rules)) {
                  ok = false;
                  break;
                }
                if (o.net == n) continue;
                // Stubs placed earlier in this same sweep are not in `index`
                // yet, so their copper has to be checked explicitly.
                if (geom::shares_layer(probe, o) &&
                    !geom::clear_enough(probe, o,
                                        needed_clearance(probe, o, rules.clearance))) {
                  ok = false;
                  break;
                }
                if (geom::shares_layer(via, o) &&
                    !geom::clear_enough(via, o,
                                        needed_clearance(via, o, rules.clearance))) {
                  ok = false;
                  break;
                }
              }
              if (!ok) continue;
              stubs.push_back(probe);
              stubs.push_back(via);
              fanout_vias.emplace_back(at, n);
              placed = true;
              break;
            }
            // No legal via spot within reach: keep the stub alone.  It still
            // gives the main pass an escape point, which is most of the gain.
            if (!placed) stubs.push_back(best);
          }
        }
      }
    }
    if (!stubs.empty()) {
      for (const auto& st : stubs) board.items.push_back(st);
      build(grid, board.items, rules);
      index.build(board.items, 2 * NM_PER_MM);
    }
    log("fanout: " + std::to_string(stubs.size()) + " escape stub(s) from " +
        std::to_string(tried) + " bare SMD pad(s)");
    if (options.verbose) {
      std::vector<std::pair<std::uint32_t, std::uint32_t>> fb;
      geom::violations(board.items, static_cast<double>(rules.clearance), fb);
      int mine = 0, shown = 0;
      for (const auto& [i, j] : fb) {
        if (board.items[i].legacy && board.items[j].legacy) continue;
        ++mine;
        if (shown++ < 6) {
          const Item& x = board.items[i];
          const Item& y = board.items[j];
          log("  fanout conflict: " + board.net_names[x.net] + " (" +
              std::to_string(static_cast<int>(x.kind)) + ") vs " + board.net_names[y.net] +
              " (" + std::to_string(static_cast<int>(y.kind)) + ") at " +
              std::to_string(x.a.x / NM_PER_MM) + "," + std::to_string(x.a.y / NM_PER_MM));
        }
      }
      log("fanout check: " + std::to_string(mine) + " violation(s)");
    }
  }

  // Second half of the `build` stage: pour ids and the initial cluster map.
  const auto t_build_clusters = Clock::now();
  // Pour islands: one id per cell, 0 = no island.  Filled from the spans that
  // `kicad::parse_zones` produced (validated against the shoelace area).
  const auto zone_grid = make_zone_grid(grid, options);

  std::unordered_set<std::uint32_t> zone_nets;
  for (const ZoneIsland& z : options.zones)
    if (z.net != 0) zone_nets.insert(z.net);

  // True when this piece of copper lands on a same-net pour island.  Reaching
  // a plane is a real improvement even though `clusters_of` does not model the
  // pour, so the commit guard must not roll such a route back.
  auto touches_zone = [&](std::uint32_t n, const Item& item) {
    if (zone_grid.empty() || options.zones.empty()) return false;
    const auto at = [&](int layer, Pt p) {
      const int x = static_cast<int>(p.x / grid.cell);
      const int y = static_cast<int>(p.y / grid.cell);
      if (x < 0 || y < 0 || x >= grid.W || y >= grid.H) return false;
      const std::uint16_t id =
          zone_grid[static_cast<std::size_t>(layer) * grid.N +
                    static_cast<std::size_t>(y) * grid.W + static_cast<std::size_t>(x)];
      return id != 0 && id <= options.zones.size() && !options.zones[id - 1].keepout &&
             options.zones[id - 1].net == n;
    };
    for (int layer = 0; layer < grid.L; ++layer)
      if (item.on_layer(layer) && (at(layer, item.a) || at(layer, item.b))) return true;
    return false;
  };


  std::unordered_map<std::uint32_t, std::vector<Cluster>> clusters;
  // C7: "this cluster contains a pad" is a property of the cluster list, not of
  // the caller, and `open_of` runs inside sort comparators and per-commit
  // guards.  Rescanning every cluster's items there was pure repetition.  The
  // flags are rebuilt exactly where `clusters[net]` is rebuilt, so they cannot
  // go stale relative to the item indices they point at (a commit only appends;
  // a rip/rollback refreshes every affected net).
  std::unordered_map<std::uint32_t, std::vector<std::uint8_t>> cluster_has_pad_cache;
  auto cluster_has_pad = [&](const Cluster& c) {
    for (const auto i : c)
      if (i < board.items.size() && board.items[i].kind == Kind::Pad) return true;
    return false;
  };
  auto refresh_clusters = [&](std::uint32_t net) {
    // A pour is a target, not proof of connectivity.  Treating a pad or via
    // whose centre lies in the stored fill as joined over-counted Hades by 12
    // connections after KiCad refilled around the new copper.  The router now
    // places real copper on the pour; `clusters_of` sees that copper.
    clusters[net] = clusters_of(index, net);
    std::vector<std::uint8_t>& flags = cluster_has_pad_cache[net];
    flags.clear();
    flags.reserve(clusters[net].size());
    for (const Cluster& c : clusters[net])
      flags.push_back(cluster_has_pad(c) ? std::uint8_t{1} : std::uint8_t{0});
  };
  auto refresh_all = [&] {
    for (const auto n : selected) refresh_clusters(n);
  };
  auto open_of = [&](std::uint32_t net) -> int {
    const auto it = clusters.find(net);
    if (it == clusters.end()) return 0;
    // KiCad's unconnected count is pad-to-pad.  Counting every track/via
    // cluster made the router "close" connections between pieces of dead
    // copper: the report improved while DRC did not.  A cluster with no pad is
    // not a terminal; prune removes it separately.
    const auto fit = cluster_has_pad_cache.find(net);
    const bool cached = fit != cluster_has_pad_cache.end() &&
                        fit->second.size() == it->second.size();
    int pads = 0;
    for (std::size_t k = 0; k < it->second.size(); ++k) {
      const bool pad = cached ? fit->second[k] != 0 : cluster_has_pad(it->second[k]);
      if (pad) ++pads;
    }
    return std::max(pads - 1, 0);
  };
  auto open_total = [&] {
    int total = 0;
    for (const auto n : selected) total += open_of(n);
    return total;
  };
  // Pad-to-pad open count per net, over every net.  Used by the prune gate:
  // prune walks all nets, so a net outside the current phase must not be left
  // worse.
  auto open_by_net = [&] {
    std::vector<int> out(board.net_names.size(), 0);
    for (std::uint32_t n = 1; n < board.net_names.size(); ++n) {
      refresh_clusters(n);
      out[n] = open_of(n);
    }
    return out;
  };
  auto open_total_all = [&] {
    const std::vector<int> per = open_by_net();
    int total = 0;
    for (std::size_t n = 1; n < per.size(); ++n) total += per[n];
    return total;
  };
  // The commit guard also has to see the nets a rip touched.  Rebuild only
  // those (they are not part of the pass selection) and add their open counts.
  auto open_total_with = [&](const std::vector<std::uint32_t>& extra) {
    int total = open_total();
    for (const auto n : extra) {
      if (n == 0 || std::find(selected.begin(), selected.end(), n) != selected.end()) continue;
      refresh_clusters(n);
      total += open_of(n);
    }
    return total;
  };
  for (const auto n : selected) refresh_clusters(n);
  stats.build_seconds += seconds_since(t_build_clusters);

  // C4/C8: `score_items` owns the reusable pair vector (thread-local inside it,
  // like `geom::violations` itself), so a score still never allocates.
  auto score_board = [&] {
    Score s = score_items(board.items, rules.clearance);
    s.open = open_total();
    return s;
  };
  // Whole-board version for the stages that may rip a net outside the phase
  // selection (plan/pack/window/LNS).  Those gates used the selected-only open
  // count and could accept a batch that improved this phase while opening a
  // signal net on a GND run.
  auto score_board_all = [&] {
    Score s = score_board();
    s.open = open_total_all();
    return s;
  };

  // Bridge a net that just lost copper: route its smallest cluster to its
  // largest inside `win`, without ripping anything.  If it succeeds the cut
  // costs no open connection, which is what makes a rip affordable at all.
  // Rip price used when a repair is itself allowed to cut (see `revive` below).
  std::uint32_t repair_rip_pen = 1'000u;
  auto repair_net = [&](std::uint32_t vnet, const Rect& win, bool may_rip = false,
                        std::vector<std::uint32_t>* victims_out = nullptr,
                        bool final_stitch = false) -> bool {
    if (vnet == 0) return true;
    std::vector<std::int32_t> tgt, src_cells, path;
    std::vector<Item> copper;
    std::vector<std::uint32_t> near2;
    // High enough to prefer any detour, low enough that 200 foreign cells cannot
    // overflow the uint32 field (50e6 would wrap after ~85).  The exact check
    // below rejects a repair that touches another net anyway.
    constexpr std::uint32_t kNoRip = 20'000u;
    constexpr std::uint32_t kRepairVia = 1u;
    // A7: uninitialised; each attempt's `compute_field` fills it.
    DistPlane ldist(static_cast<std::size_t>(grid.L) * static_cast<std::size_t>(grid.N));

    for (int attempt = 0; attempt < 4; ++attempt) {
      const auto groups = clusters_of(index, vnet);
      if (groups.size() < 2) return true;

      std::size_t s = 0;
      for (std::size_t i = 1; i < groups.size(); ++i)
        if (groups[i].size() < groups[s].size()) s = i;
      std::size_t d = (s == 0) ? 1 : 0;
      for (std::size_t i = 0; i < groups.size(); ++i)
        if (i != s && groups[i].size() > groups[d].size()) d = i;

      tgt.clear();
      for (const auto i : groups[d]) cached_cells(grid, index, board.items, i, tgt, false);
      if (tgt.empty()) return false;

      // Collect the source cells once: they drive both the early stop and the
      // start-cell scan, and the original order must be kept for the tie-break.
      src_cells.clear();
      for (const auto i : groups[s]) cached_cells(grid, index, board.items, i, src_cells, false);
      std::vector<std::int32_t> src_sorted(src_cells);
      std::sort(src_sorted.begin(), src_sorted.end());
      src_sorted.erase(std::unique(src_sorted.begin(), src_sorted.end()), src_sorted.end());

      FieldSpec sp;
      sp.grid = &grid;
      sp.net = static_cast<std::uint8_t>(vnet);
      // Without `may_rip` a repair may never cut: that would only move the gap.
      // With it the repair pays the pass's rip price, and the caller is told
      // which nets lost copper so it can revive them in turn.
      sp.rip_pen = may_rip ? repair_rip_pen : kNoRip;
      sp.via_cost = kRepairVia;  // a bridge is almost always a short tunnel; do not let
                        // the normal via price veto it
      sp.permissive_via = true;   // a repair may sit on rippable foreign copper
      sp.allow_via = options.allow_via;
      sp.allowed_layers = allowed_layers_for(vnet, options);
      sp.allow_rip = true;  // the rip is governed by `rip_pen` above
      sp.allow = allow_for(vnet);
      sp.layer_dirs = dirs_for(vnet);
      sp.layer_costs = options.layer_costs;
      sp.sources = std::span<const std::int32_t>(src_sorted);
      // First tries stay local; later tries get the whole board, because the
      // bridge often has to go around the new track and 6 mm is not enough.
      sp.window = (attempt >= 2) ? Rect{1, 1, 0, 0} : win;

      if (final_stitch) {
        if (options.stitch_source_proof) {
          if (source_component_excludes_targets(sp, tgt)) return false;
        } else if (!options.use_gpu) {
          const auto start = Clock::now();
          std::optional<std::uint64_t> count;
          try {
            count = count_unreachable_repair_field(sp, tgt);
          } catch (const std::bad_alloc&) {
            // The full field already has its distance plane and can proceed.
          }
          stats.field_seconds += seconds_since(start);
          if (count) {
            ++stats.fields;
            stats.field_relaxations += *count;
            return false;
          }
        }
      }
      FieldStats fs;
      if (options.focused_field && !options.use_gpu) compute_trace_field_cpu(sp, tgt, ldist.data(), fs);
      else compute_field(sp, tgt, ldist.data(), options.use_gpu, &fs);
      ++stats.fields;
      stats.field_relaxations += fs.relaxations;
      stats.field_seconds += fs.ms / 1000.0;

      std::int32_t start = -1;
      std::uint32_t bd = kDistInf;
      for (const auto c : src_cells)
        if (ldist[c] < bd) {
          bd = ldist[c];
          start = c;
        }
      if (start < 0) return false;

      path.clear();
      path.push_back(start);
      std::int32_t cur = start;
      const int N = grid.N, W = grid.W;
      int guard = 0;
      while (ldist[cur] != 0 && guard++ < 8 * N) {
        const int layer = cur / N, rem = cur % N, x = rem % W, y = rem / W;
        std::int32_t next = -1;
        std::uint32_t nd = kDistInf;
        const std::uint32_t pen = may_rip ? repair_rip_pen : kNoRip;
        const std::uint32_t here = grid.cells[static_cast<std::size_t>(cur)];
        const std::uint8_t here_occ = cell_word_occ(here);
        const std::uint32_t entry_here =
            (here_occ != 0 && here_occ != vnet) ? pen + cell_word_hist(here) : 0;
        auto nb = [&](int cx, int cy, int cl, std::uint32_t w) {
          if (cx < 0 || cy < 0 || cx >= grid.W || cy >= grid.H) return;
          if (cl == layer && !direction_allowed(sp.layer_dirs[layer], cx - x, cy - y)) return;
          if (cl != layer && (!options.allow_via ||
              !via_legal_here(grid, static_cast<std::uint8_t>(vnet), rem, true)))
            return;
          if (((allowed_layers_for(vnet, options) >> cl) & 1u) == 0) return;
          const int idx = grid.idx(cl, cx, cy);
          if (ldist[idx] == kDistInf) return;
          const std::uint64_t c = (cl == layer ? w * sp.layer_costs[layer] : w) +
                                  static_cast<std::uint64_t>(entry_here);
          if (ldist[idx] + c != ldist[cur]) return;
          if (ldist[idx] < nd) {
            nd = ldist[idx];
            next = idx;
          }
        };
        nb(x - 1, y, layer, kCostStraight);
        nb(x + 1, y, layer, kCostStraight);
        nb(x, y - 1, layer, kCostStraight);
        nb(x, y + 1, layer, kCostStraight);
        if (next < 0) {
          nb(x - 1, y - 1, layer, kCostDiagonal);
          nb(x + 1, y - 1, layer, kCostDiagonal);
          nb(x - 1, y + 1, layer, kCostDiagonal);
          nb(x + 1, y + 1, layer, kCostDiagonal);
        }
        if (next < 0) {
          for (int ol = 0; ol < grid.L && next < 0; ++ol) {
            if (ol == layer) continue;
            nb(x, y, ol, kRepairVia);
          }
        }
        if (next < 0) break;
        path.push_back(next);
        cur = next;
      }
      if (ldist[path.back()] != 0) return false;

      copper.clear();
      path_to_copper(grid, vnet, rules, path, styles[vnet], copper);
      if (copper.empty()) return false;

      bool bad = false;
      std::vector<std::uint32_t> rip_idx;
      std::vector<std::uint32_t> rip_nets;
      const std::uint8_t* limit = allow_for(vnet);
      for (const auto& it : copper) {
        // The field respects the region cell-by-cell, but a straight run between
        // two allowed cells can cut the corner of a non-convex region.  The
        // commit must be cell-exact like the main pass.
        if (!item_inside_mask(grid, it, limit)) {
          bad = true;
          break;
        }
        index.query(geom::bbox(it), query_reach(rules) + 50'000, near2);
        for (const auto oi : near2) {
          const Item& o = board.items[oi];
          if (!holes_clear(it, o, rules)) {
            bad = true;
            break;
          }
          if (o.net == it.net || !geom::shares_layer(it, o)) continue;
          if (!geom::clear_enough(it, o, needed_clearance(it, o, rules.clearance))) {
            if (!may_rip || !can_edit(o)) {
              bad = true;
              break;
            }
            if (std::find(rip_idx.begin(), rip_idx.end(), oi) == rip_idx.end()) {
              rip_idx.push_back(oi);
              if (std::find(rip_nets.begin(), rip_nets.end(), o.net) == rip_nets.end())
                rip_nets.push_back(o.net);
            }
          }
        }
        if (bad) break;
      }
      if (bad) return false;
      // Two new vias in one repair can be closer than the hole-to-hole rule even
      // when each is clear of the existing board.
      for (std::size_t a = 0; a < copper.size(); ++a)
        for (std::size_t b = a + 1; b < copper.size(); ++b)
          if (!holes_clear(copper[a], copper[b], rules)) return false;

      if (!rip_idx.empty()) {
        // Trade this blocker for the repair.  Whole items are removed (no
        // `cut_clear`): a recursive repair stays simple, and every cut net is
        // reported so the caller can revive it or roll the whole thing back.
        std::vector<Item> kept;
        kept.reserve(board.items.size());
        for (std::uint32_t i = 0; i < board.items.size(); ++i)
          if (std::find(rip_idx.begin(), rip_idx.end(), i) == rip_idx.end())
            kept.push_back(board.items[i]);
        board.items.swap(kept);
        if (victims_out != nullptr)
          for (const auto v : rip_nets) victims_out->push_back(v);
        build(grid, board.items, rules);
        index.build(board.items, 2 * NM_PER_MM);
        stats.ripped += rip_idx.size();
      }

      for (const auto& it : copper) {
        mark(grid, it, rules);
        board.items.push_back(it);
      }
      index.update(board.items);
    }
    return clusters_of(index, vnet).size() < 2;
  };


  // Recursive repair, mirroring the Python reference's `connect(net, depth)`:
  // a victim that cannot be bridged without touching another net may cut one
  // more net, and that one must then be revived too.  Any failure anywhere in
  // the subtree restores the board, so a commit is still all-or-nothing.
  int revive_budget = 0;
  std::function<bool(std::uint32_t, int, const Rect&)> revive =
      [&](std::uint32_t vnet, int depth, const Rect& win) -> bool {
    if (vnet == 0) return true;
    if (clusters_of(index, vnet).size() < 2) return true;
    if (repair_net(vnet, win)) return true;          // free bridge: no ripping
    if (!options.allow_rip || !options.allow_via) return false;
    if (depth <= 0 || revive_budget <= 0) return false;

    const std::vector<Item> snapshot = board.items;
    --revive_budget;
    std::vector<std::uint32_t> victims;
    if (!repair_net(vnet, win, true, &victims)) {
      board.items = snapshot;
      build(grid, board.items, rules);
      index.build(board.items, 2 * NM_PER_MM);
      return false;
    }
    bool ok = true;
    for (const auto v : victims) {
      if (!revive(v, depth - 1, win)) {
        ok = false;
        break;
      }
    }
    if (!ok) {
      board.items = snapshot;
      build(grid, board.items, rules);
      index.build(board.items, 2 * NM_PER_MM);
      for (const auto n2 : selected) refresh_clusters(n2);
      return false;
    }
    for (const auto v : victims) refresh_clusters(v);
    refresh_clusters(vnet);
    return true;
  };

  // Whole-route style move for the tail.  Instead of ripping a blocker (which
  // costs a connection), the blocker is *relocated* to the other layer with a via
  // at each end: same copper, same net, still connected, and the corridor is
  // free.  This is the one operation that can open a closed channel without
  // paying an open connection, so the commit survives the monotonic guard.
  auto relayer_blocker = [&](std::uint32_t net, const Rect& box) -> bool {
    std::vector<std::uint32_t> cand;
    index.query(box, 0, cand);
    std::vector<std::uint32_t> near;
    int n_cand = 0, n_seg = 0, n_got = 0, n_span = 0, n_exact = 0;

    auto via_fits = [&](std::uint32_t vnet, Pt p) {
      const int cx = static_cast<int>(p.x / grid.cell);
      const int cy = static_cast<int>(p.y / grid.cell);
      if (cx < 0 || cy < 0 || cx >= grid.W || cy >= grid.H) return false;
      if (!grid.via_ok[static_cast<std::size_t>(cy) * grid.W + cx]) return false;
      Item probe;
      probe.kind = Kind::Via;
      probe.net = vnet;
      probe.layer_mask = layers_mask(grid.L);
      probe.a = p;
      probe.b = p;
      probe.radius = rules.via_diameter / 2;
      probe.drill = rules.via_drill;
      index.query(geom::bbox(probe), query_reach(rules) + 50'000, near);
      for (const auto oi : near) {
        const Item& o = board.items[oi];
        if (!holes_clear(probe, o, rules)) return false;
        if (o.net == vnet || !geom::shares_layer(probe, o)) continue;
        if (!geom::clear_enough(probe, o, needed_clearance(probe, o, rules.clearance)))
          return false;
      }
      return true;
    };

    for (const auto i : cand) {
      ++n_cand;
      const Item& src = board.items[i];
      if (src.net == net || src.kind != Kind::Segment || !can_edit(src)) continue;
      ++n_seg;
      if ((src.layer_mask & static_cast<std::uint8_t>(src.layer_mask - 1)) != 0) continue;
      const int from = first_layer(src.layer_mask);
      // Relocating a blocker is still routing that blocker's net; it must stay
      // inside its own `--net-layers` restriction.
      const std::uint8_t src_allowed = allowed_layers_for(src.net, options);
      int to = -1;
      for (int k = 1; k < grid.L; ++k) {
        const int other_layer = (from + k) % grid.L;
        if (((src_allowed >> other_layer) & 1u) == 0) continue;
        to = other_layer;
        break;
      }
      if (to < 0) continue;

      const double len = std::hypot(static_cast<double>(src.b.x - src.a.x),
                                    static_cast<double>(src.b.y - src.a.y));
      if (len < 200'000.0) continue;
      const double ux = static_cast<double>(src.b.x - src.a.x) / len;
      const double uy = static_cast<double>(src.b.y - src.a.y) / len;

      // Walk inward from both ends instead of demanding a via at the very
      // endpoints: a track's ends usually abut a pad, where via_ok is 0.
      Pt q1{}, q2{};
      bool got1 = false, got2 = false;
      for (int t = 1; t <= 60 && !(got1 && got2); ++t) {
        const auto step = static_cast<nm>(std::llround(grid.cell)) * t;
        if (!got1) {
          const Pt p{src.a.x + static_cast<nm>(std::llround(ux * step)),
                     src.a.y + static_cast<nm>(std::llround(uy * step))};
          if (via_fits(src.net, p)) {
            q1 = p;
            got1 = true;
          }
        }
        if (!got2) {
          const Pt p{src.b.x - static_cast<nm>(std::llround(ux * step)),
                     src.b.y - static_cast<nm>(std::llround(uy * step))};
          if (via_fits(src.net, p)) {
            q2 = p;
            got2 = true;
          }
        }
      }
      if (!got1 || !got2) continue;
      ++n_got;
      const double t1 = (q1.x - src.a.x) * ux + (q1.y - src.a.y) * uy;
      const double t2 = (q2.x - src.a.x) * ux + (q2.y - src.a.y) * uy;
      if (t2 - t1 < 100'000.0) continue;
      ++n_span;

      std::vector<Item> bundle;
      auto add_seg = [&](int layer, Pt x, Pt y) {
        if (x == y) return;
        Item it;
        it.kind = Kind::Segment;
        it.net = src.net;
        it.layer_mask = static_cast<std::uint8_t>(1u << layer);
        it.a = x;
        it.b = y;
        it.radius = src.radius;
        it.legacy = src.legacy;
        it.replaces = src.uid ? src.uid : src.replaces;
        it.uid = 0;
        bundle.push_back(it);
      };
      auto add_via = [&](Pt p) {
        Item v;
        v.kind = Kind::Via;
        v.net = src.net;
        v.layer_mask = layers_mask(grid.L);
        v.a = p;
        v.b = p;
        v.radius = rules.via_diameter / 2;
        v.drill = rules.via_drill;
        v.legacy = false;
        bundle.push_back(v);
      };
      add_seg(from, src.a, q1);
      add_via(q1);
      add_seg(to, q1, q2);
      add_via(q2);
      add_seg(from, q2, src.b);

      bool ok = true;
      const std::uint8_t* limit = allow_for(src.net);
      for (const auto& it : bundle) {
        // Moving the blocker must not move it out of its own routing region.
        if (!item_inside_mask(grid, it, limit)) {
          ok = false;
          break;
        }
        index.query(geom::bbox(it), query_reach(rules) + 50'000, near);
        for (const auto oi : near) {
          if (oi == i) continue;
          const Item& o = board.items[oi];
          if (!geom::copper_hole_clear(it, o, rules.copper_to_hole)) {
            ok = false;
            break;
          }
          if (o.net == it.net || !geom::shares_layer(it, o)) continue;
          if (!geom::clear_enough(it, o, needed_clearance(it, o, rules.clearance))) {
            ok = false;
            break;
          }
        }
        if (!ok) break;
      }
      if (!ok) continue;
      // The two new vias are produced by the same move; their drills must also
      // satisfy the hole-to-hole rule.
      for (std::size_t a = 0; a < bundle.size() && ok; ++a)
        for (std::size_t b = a + 1; b < bundle.size(); ++b)
          if (!holes_clear(bundle[a], bundle[b], rules)) {
            ok = false;
            break;
          }
      if (!ok) continue;
      ++n_exact;

      std::vector<Item> kept;
      kept.reserve(board.items.size());
      for (std::uint32_t k2 = 0; k2 < board.items.size(); ++k2)
        if (k2 != i) kept.push_back(board.items[k2]);
      board.items.swap(kept);
      for (auto& it : bundle) board.items.push_back(it);
      if (options.verbose)
        log("  relayer: net " + std::to_string(src.net) + " blocker moved to layer " +
            std::to_string(to));
      return true;
    }
    if (options.verbose)
      log("    relayer: " + std::to_string(n_cand) + " candidate(s), " +
          std::to_string(n_seg) + " segment(s), " + std::to_string(n_got) +
          " with both vias, " + std::to_string(n_span) + " spanning, " +
          std::to_string(n_exact) + " exact-clean");
    return false;
  };

  stats.open_before = open_total();
  for (const auto n : selected)
    stats.open_before_by_net.emplace_back(board.net_names[n], open_of(n));
  std::sort(stats.open_before_by_net.begin(), stats.open_before_by_net.end(),
            [](const auto& a, const auto& b) { return a.second > b.second; });
  log("phase " + options.phase + ": " + std::to_string(stats.open_before) +
      " open connection(s) on " + std::to_string(selected.size()) + " net(s)");

  // --- memories ------------------------------------------------------------
  std::unordered_map<std::uint64_t, int> rip_count;  // (ripper, victim) -> times
  std::unordered_set<std::uint64_t> rip_forbidden;   // (victim, ripper)
  std::unordered_set<std::uint64_t> proven;          // (net, cluster signature)
  const std::size_t plane =
      static_cast<std::size_t>(grid.L) * static_cast<std::size_t>(grid.N);
  // A7: uninitialised; `compute_field` fills it for every field.
  DistPlane dist(plane);
  std::vector<std::int32_t> target_cells;
  std::vector<std::int32_t> source_cells;
  std::vector<std::uint64_t> source_bits;
  std::vector<std::int32_t> sorted_sources;
  std::vector<std::size_t> source_words;
  std::vector<std::uint32_t> nearby;

  // --- incumbent -----------------------------------------------------------
  std::vector<Item> best_items = board.items;
  Score best_score = score_board();
  // C4: `best_score` may name a snapshot whose violations/vias/length have not
  // been computed yet -- the mid-pass incumbent records only the open count,
  // which is the comparison's first key.  `materialise_incumbent` fills them in
  // from the snapshot itself (never from the live board) and only when a
  // comparison needs them, i.e. when the open counts tie.
  bool best_scored = true;
  auto materialise_incumbent = [&] {
    if (best_scored) return;
    Score s = score_items(best_items, rules.clearance);
    s.open = best_score.open;
    best_score = s;
    best_scored = true;
  };
  // The incumbent comparison with the deferred part materialised on demand.
  // A differing `open` decides on its own (identical to `operator<`); only an
  // exact tie needs the rest, and then it is made exact before comparing.
  auto incumbent_beats = [&](const Score& cand) {
    if (cand.open == best_score.open) materialise_incumbent();
    return cand < best_score;
  };
  const auto deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                            std::chrono::duration<double>(options.time_budget_s));

  // Difficulty is precomputed: it is a comparator input, so it must not be
  // recomputed inside std::sort.
  std::unordered_map<std::uint32_t, double> difficulty;
  for (const auto n : selected) {
    const auto it = clusters.find(n);
    if (it == clusters.end() || it->second.size() < 2) {
      difficulty[n] = -1.0;
      continue;
    }
    double best = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < it->second.size(); ++i)
      for (std::size_t j = i + 1; j < it->second.size(); ++j)
        for (const auto a : it->second[i])
          for (const auto b : it->second[j]) {
            const Pt pa = board.items[a].a, pb = board.items[b].a;
            best = std::min(best, std::abs(static_cast<double>(pa.x - pb.x)) +
                                      std::abs(static_cast<double>(pa.y - pb.y)));
          }
    difficulty[n] = best;
  }
  std::vector<std::uint32_t> order = selected;
  std::sort(order.begin(), order.end(),
            [&](std::uint32_t a, std::uint32_t b) { return difficulty[a] > difficulty[b]; });

  // Functional-block-first ordering: a net whose bounding box fits inside one
  // tile of an N x N partition is routed with its tile-mates before the nets
  // that cross tile boundaries.  This is a locality proxy, nothing is bound to
  // a tile: every net is still routed, just ordered.
  if (options.partition > 1) {
    const int P = options.partition;
    const nm tw = std::max<nm>(board.width / P, 1);
    const nm th = std::max<nm>(board.height / P, 1);
    std::unordered_map<std::uint32_t, int> tile_of;
    std::unordered_map<std::uint32_t, bool> local;
    for (const auto n : order) {
      const Rect b = net_bbox(board, n);
      const int tx = static_cast<int>(b.x0 / tw);
      const int ty = static_cast<int>(b.y0 / th);
      const int tx1 = static_cast<int>(b.x1 / tw);
      const int ty1 = static_cast<int>(b.y1 / th);
      tile_of[n] = std::clamp(ty, 0, P - 1) * P + std::clamp(tx, 0, P - 1);
      local[n] = (tx == tx1 && ty == ty1);
    }
    std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
      if (local[a] != local[b]) return local[a];
      if (local[a] && tile_of[a] != tile_of[b]) return tile_of[a] < tile_of[b];
      return difficulty[a] > difficulty[b];
    });
  }

  // Purpose-based order from `--net-order`: listed nets first, in the given
  // order; the rest keep the difficulty order.  Applied after the difficulty
  // sort so the two compose instead of replacing one another.
  if (!options.net_order.empty()) {
    std::unordered_map<std::string, int> rank;
    rank.reserve(options.net_order.size());
    for (std::size_t i = 0; i < options.net_order.size(); ++i)
      rank.emplace(options.net_order[i], static_cast<int>(i));
    std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
      const auto ia = rank.find(board.net_names[a]);
      const auto ib = rank.find(board.net_names[b]);
      const int ra = ia == rank.end() ? std::numeric_limits<int>::max() : ia->second;
      const int rb = ib == rank.end() ? std::numeric_limits<int>::max() : ib->second;
      return ra < rb;
    });
  }

  // An explicit ruin set (LNS) goes first, in exactly the order the caller
  // supplied.  `stable_partition` preserved the previous order inside the two
  // groups, which silently reordered the nets the LNS seed list had ranked.
  if (!options.first_nets.empty()) {
    std::unordered_map<std::uint32_t, std::size_t> rank;
    rank.reserve(options.first_nets.size());
    for (std::size_t i = 0; i < options.first_nets.size(); ++i)
      rank.emplace(options.first_nets[i], i);
    std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
      const auto ia = rank.find(a);
      const auto ib = rank.find(b);
      if (ia == rank.end() && ib == rank.end()) return false;
      if (ia == rank.end()) return false;
      if (ib == rank.end()) return true;
      return ia->second < ib->second;
    });
  }

  int stagnant = 0;
  // Stage timer: the whole pass loop, including the parallel precompute calls.
  const auto t_passes = Clock::now();
  for (int pass = 1; pass <= options.max_passes; ++pass) {
    if (Clock::now() > deadline) {
      log("time budget reached before pass " + std::to_string(pass));
      break;
    }
    // Rejected paths poison cells for the rest of their pass (that hard wall is
    // what steers the other nets away); rebuilding here clears those temporary
    // walls so a later pass is not permanently blocked by an early rejection.
    // `build` does not touch `hist`, so negotiated congestion survives.
    if (pass > 1) build(grid, board.items, rules);
    // PathFinder-style decay: a cell that was contested in pass 1 must not stay
    // a 400x wall for the rest of the phase.  Applied before the pass reads it.
    if (pass > 1 && options.hist_decay > 0.0 && options.hist_decay < 1.0) {
      const double k = options.hist_decay;
      // A3: the history is the high half of each packed cell; decay rewrites
      // only that lane, so `occ` and `fixed` are untouched.
      for (std::uint32_t& c : grid.cells) {
        const auto h = static_cast<std::uint16_t>(
            static_cast<double>(cell_word_hist(c)) * k);
        c = with_cell_hist(c, h);
      }
      // The GPU keeps its own copy of the history; without this the first
      // field of every pass was computed from the undecayed plane and then
      // rejected by the soundness check, silently falling back to the CPU.
      ++grid.version;
    }
    if (pass > 1 && options.reorder_nets && options.net_order.empty()) {
      std::stable_sort(order.begin(), order.end(),
                       [&](std::uint32_t a, std::uint32_t b) { return open_of(a) > open_of(b); });
    }

    const int before = open_total();
    if (before == 0) break;
    stats.passes = pass;

    // The rip price grows with the pass number, so later passes disturb the
    // committed copper less and less (FreeRouting: ripup_costs = start * pass).
    const double rip_scaled = static_cast<double>(options.rip_pen) * pass;
    const auto rip_pen = static_cast<std::uint32_t>(
        options.allow_rip ? std::min(rip_scaled, 100'000.0) : 1'000'000'000.0);
    repair_rip_pen = options.allow_rip ? rip_pen : 1'000u;

    std::uint64_t routes_this_pass = 0, ripped_this_pass = 0;
    // B4: `relayer_blocker` moves an existing track to another layer -- a board
    // change that is neither a route nor a rip.  It must veto the zero-pass
    // break below (the next pass would not see the same board).
    bool board_moved_this_pass = false;
    // FreeRouting 2.0.1: "a net whose traces were ripped up to make room waits
    // for the next pass instead of being routed again at once, which keeps two
    // nets from ripping each other up in a circle."
    std::unordered_set<std::uint32_t> ripped_nets;

    // ---- nproc: parallel field computation ---------------------------------
    // A net's field only depends on the grid it was computed from.  Nets whose
    // expanded bounding boxes are disjoint cannot disturb each other's windows,
    // so their fields can be computed at the same time against one shared grid
    // and one shared history; the commits then stay serial and keep the exact
    // clearance check.  This is deliberately *not* the phase-level clone that
    // measured 16 open vs 7: there is one board, one grid and one negotiation.
    // Chunks of `workers` nets: their fields are computed together against the
    // grid as it stands when the chunk starts, then committed one by one through
    // the exact clearance check.  Chunk size 1 (--threads 1) is the old serial
    // behaviour, which makes the A/B honest.
    std::vector<std::vector<std::uint32_t>> batches;
    {
      std::size_t workers_hint = std::thread::hardware_concurrency();
      if (workers_hint == 0) workers_hint = 1;
      if (options.threads > 0) {
        workers_hint = options.threads == 1 ? 1
                                            : std::min<std::size_t>(workers_hint, options.threads);
      }
      const std::size_t chunk =
          options.batch > 0
              ? static_cast<std::size_t>(std::max(1, options.batch))
              : std::max<std::size_t>(1, workers_hint);
      for (std::size_t i = 0; i < order.size(); i += chunk) {
        const std::size_t j = std::min(order.size(), i + chunk);
        batches.emplace_back(order.begin() + static_cast<std::ptrdiff_t>(i),
                             order.begin() + static_cast<std::ptrdiff_t>(j));
      }
    }

    const std::size_t plane_cells = static_cast<std::size_t>(grid.L) * grid.N;
    const std::size_t bytes_per_job = plane_cells * sizeof(std::uint32_t);
    std::size_t workers = std::thread::hardware_concurrency();
    if (workers == 0) workers = 1;
    // --threads 1 turns the parallel field phase off (A/B); --threads N>1 caps it.
    if (options.threads == 1) workers = 1;
    else if (options.threads > 1) workers = std::min<std::size_t>(workers, options.threads);
    const std::size_t memory_cap = (256ull << 20) / std::max<std::size_t>(bytes_per_job, 1);
    workers = std::max<std::size_t>(1, std::min(workers, memory_cap));

    // key -> precomputed field, consumed at most once by the serial loop.
    std::unordered_map<std::uint64_t, JobField> pre;
    // The CUDA kernel handles any layer count (it walks 8 + (L-1) edge
    // stages); the old `L == 2` gate meant the main pass on a four-layer board
    // silently ran on the CPU while only the repair fields used the GPU.
    bool use_gpu_field = options.use_gpu;

    // Prepare and solve a whole chunk inside the workers: `cells_of_item` for a
    // big net (GND, a power plane) is not free, and it was being done serially
    // before the parallel phase.  Everything here reads the grid only.
    auto precompute = [&](const std::vector<std::uint32_t>& batch) {
      if (options.field_extracted) return;  // diagnostic: exercise the old path only
      const std::size_t n = std::max<std::size_t>(1, std::min(workers, batch.size()));
      std::vector<NetJob> jobs(batch.size());
      std::vector<JobField> out(batch.size());
      std::vector<char> ok(batch.size(), 0);

      std::atomic<std::size_t> next{0};
      auto work = [&] {
        for (;;) {
          const std::size_t k = next.fetch_add(1, std::memory_order_relaxed);
          if (k >= batch.size()) break;
          // Reject the job the serial consumer would throw away, before the
          // target/source cell lists, the distance buffer and the field:
          //   * `ripped_nets`: the consumer skips the whole net;
          //   * `proven`: the consumer skips this very source cluster.
          // Both sets are monotone during a pass (only `insert`, never `erase`),
          // so a job dropped here cannot become consumable later in the batch;
          // and `ripped_nets` needs no cluster lookup, so it comes first.
          // Conditions that a commit can change (`open_of(net)`, the cluster
          // count) are deliberately NOT used here.
          if (ripped_nets.contains(batch[k])) continue;
          const auto it = clusters.find(batch[k]);
          if (it == clusters.end()) continue;
          // Key first (cheap, one `cluster_order`), then the cell lists.
          if (!prepare_job_source(board, batch[k], it->second, options, jobs[k])) continue;
          if (proven.contains(jobs[k].key)) continue;
          if (!prepare_job(board, grid, it->second, options, rip_pen, jobs[k], zone_grid,
                           zone_nets.contains(batch[k]), allow_for(batch[k]),
                           dirs_for(batch[k])))
            continue;
          out[k].dist.reset(plane_cells);
          compute_job_field(board, jobs[k], use_gpu_field, options.focused_field, out[k]);
          ok[k] = 1;
        }
      };
      std::vector<std::thread> pool;
      pool.reserve(n - 1);
      for (std::size_t t = 1; t < n; ++t) pool.emplace_back(work);
      work();
      for (auto& t : pool) t.join();

      // Accounting runs on the serial thread after the join.  Every field the
      // workers computed is real CPU time, whether or not the consumer below
      // ever asks for it, so it goes into the total here instead of at the
      // consume site.  `field_seconds` is therefore a sum over worker threads.
      for (std::size_t k = 0; k < batch.size(); ++k) {
        if (!ok[k]) continue;
        stats.precomputed_fields += out[k].fields;
        stats.field_seconds += out[k].ms / 1000.0;
        // B2 removed work is counted where it was removed: sealed level-0
        // fields stopped their ladder inside `compute_job_field`, whether or
        // not the serial consumer below ever asks for the result.
        stats.sealed_fields += out[k].sealed_fields;
        stats.widened_fields_skipped += out[k].widened_skipped;
        // A duplicate key can never be consumed: the map keeps the first one
        // and the serial loop erases what it takes.  Count the whole duplicate
        // as wasted right away.
        const auto ins = pre.try_emplace(jobs[k].key);
        if (!ins.second) {
          stats.wasted_fields += out[k].fields;
          stats.wasted_field_seconds += out[k].ms / 1000.0;
          continue;
        }
        ins.first->second = std::move(out[k]);
      }
    };

    for (const auto& batch : batches) {
      if (Clock::now() > deadline) break;
      const auto t_precompute = Clock::now();
      precompute(batch);
      stats.precompute_seconds += seconds_since(t_precompute);
      for (const auto net : batch) {
      if (Clock::now() > deadline) break;
      if (ripped_nets.contains(net)) continue;
      int guard = 0;
      int rejects = 0;
      bool relayered = false;
      std::vector<std::pair<int, std::uint8_t>> poisoned;
      std::unordered_set<int> poisoned_cells;
      // Source-cluster enumeration.  The old code routed only from the smallest
      // cluster and treated "no corridor from that one" as "the net is
      // unreachable", which is too strong: a small cluster is often boxed in
      // while a larger one has a clear run.  `source_try` walks the clusters in
      // ascending size, so the cheap/improbable sources still go first.
      std::size_t source_try = 0;
      while (open_of(net) > 0 && guard++ < 256) {
        if (Clock::now() > deadline) break;
        const auto group_it = clusters.find(net);
        if (group_it == clusters.end()) break;
        const std::vector<Cluster>& groups = group_it->second;
        if (groups.size() < 2) break;

        const std::vector<std::size_t> by_size = cluster_order(
            std::span<const Item>(board.items), groups, options.pair_order == 1);
        if (source_try >= by_size.size()) break;
        const std::size_t src = by_size[source_try];

        const std::uint64_t sig = cluster_signature(
            std::span<const Item>(board.items), groups[src]);
        const std::uint64_t proven_key = cluster_key(net, sig);
        if (proven.contains(proven_key)) {
          ++source_try;
          continue;
        }

        // Every cluster except the source is a target, not just the largest.
        // The Python router's goal test is `own[i] != source`, so a path to a
        // middle cluster counts; restricting the seeds to the largest cluster
        // threw those connections away and is why fewer nets closed.
        target_cells.clear();
        bool box_set = false;
        Rect box{};
        for (std::size_t g = 0; g < groups.size(); ++g) {
          if (g == src) continue;
          for (const auto i : groups[g]) {
            cached_cells(grid, index, board.items, i, target_cells, false);
            const Rect b = geom::bbox(board.items[i]);
            if (!box_set) {
              box = b;
              box_set = true;
            } else {
              box.x0 = std::min(box.x0, b.x0);
              box.y0 = std::min(box.y0, b.y0);
              box.x1 = std::max(box.x1, b.x1);
              box.y1 = std::max(box.y1, b.y1);
            }
          }
        }
        if (target_cells.empty()) break;
        Rect source_box{};
        bool source_box_set = false;
        for (const auto i : groups[src]) {
          const Rect b = geom::bbox(board.items[i]);
          box.x0 = std::min(box.x0, b.x0);
          box.y0 = std::min(box.y0, b.y0);
          box.x1 = std::max(box.x1, b.x1);
          box.y1 = std::max(box.y1, b.y1);
          if (!source_box_set) {
            source_box = b;
            source_box_set = true;
          } else {
            source_box.x0 = std::min(source_box.x0, b.x0);
            source_box.y0 = std::min(source_box.y0, b.y0);
            source_box.x1 = std::max(source_box.x1, b.x1);
            source_box.y1 = std::max(source_box.y1, b.y1);
          }
        }
        if (source_box_set && zone_nets.contains(net)) {
          std::unordered_set<std::uint16_t> skip;
          cluster_islands(grid, zone_grid, options.zones, net,
                          std::span<const Item>(board.items), groups[src], skip);
          if (append_zone_targets(grid, zone_grid, options.zones, net, source_box,
                                  target_cells, skip) > 0) {
            box.x0 = std::min(box.x0, source_box.x0 - 4 * NM_PER_MM);
            box.y0 = std::min(box.y0, source_box.y0 - 4 * NM_PER_MM);
            box.x1 = std::max(box.x1, source_box.x1 + 4 * NM_PER_MM);
            box.y1 = std::max(box.y1, source_box.y1 + 4 * NM_PER_MM);
          }
        }
        const nm board_area = board.width * board.height;
        const nm longest = std::max(box.width(), box.height());

        FieldSpec spec;
        spec.grid = &grid;
        spec.net = static_cast<std::uint8_t>(net);
        spec.rip_pen = rip_pen;
        spec.via_cost = options.via_cost;
        spec.allow_via = options.allow_via;
        spec.allowed_layers = allowed_layers_for(net, options);
        spec.allow_rip = options.allow_rip;
        spec.permissive_via = options.permissive_via;
        spec.allow = allow_for(net);
        spec.layer_dirs = dirs_for(net);
        spec.layer_costs = options.layer_costs;

        // A pad that sits inside a copper pour belongs to two clusters at once:
        // the pad's own and the pour island's.  The pour's cell set therefore
        // contains the source cell, seeding it sets dist = 0 on the source, the
        // trace-back returns a one-cell path and nothing is ever committed.  That
        // is exactly how the GND phase reported "65 opens, 0 routes" on the
        // four-layer board.  A target that coincides with a source carries no
        // information, so drop those before the search.
        source_cells.clear();
        for (const auto i : groups[src])
          cached_cells(grid, index, board.items, i, source_cells, false);
        prepare_source_cells(source_cells, target_cells, sorted_sources, source_bits, source_words,
                             plane, !pre.contains(proven_key) && !options.field_extracted);
        if (target_cells.empty()) {
          // Every target cell is already covered by the source cluster: there is
          // nothing left to connect for this pair.
          break;
        }

        // Escalation ladder: a window that only contains the two clusters can
        // cut off the detour the path needs, so widen it until the field
        // reaches the source (or give up with the whole board).  This is the
        // only part of the loop that touches the cost field, and it is
        // read-only with respect to the grid, so it is what a batch of disjoint
        // nets would run in parallel.
        // Escalation ladder: a window that only contains the two clusters can
        // cut off the detour the path needs, so widen it until the field
        // reaches the source (or give up with the whole board).
        //
        // The extracted copy lives in `compute_net_field` and `--self-check`
        // proved it picks the same cell and distance (0 disagreements on both
        // baselines), but putting it on the decision path still hits a segfault
        // at -O2 on 17-open even after it was given a private distance buffer.
        // Until that is understood the inline version below is what runs.
        std::int32_t best_cell = -1;
        std::uint32_t best_d = kDistInf;
        FieldStats fstats;

        // A field computed by the parallel phase for this exact source cluster.
        // The batch's windows are disjoint, so committing its siblings cannot
        // have changed this field; if a stale one is used anyway the exact
        // clearance check below still decides.
        bool used_pre = false;
        if (const auto pit = pre.find(proven_key); pit != pre.end()) {
          // Swap, not copy: a 4-layer board field is ~14 MB and this runs once
          // per precomputed net, so the copy alone cost more than the trace-back.
          dist.swap(pit->second.dist);
          best_cell = pit->second.cell;
          best_d = pit->second.d;
          stats.fields += pit->second.fields;
          stats.field_relaxations += pit->second.relaxations;
          // `field_seconds` was already charged when `precompute` produced this
          // field, so that a discarded one is still counted.  Only the consumed
          // counters move here.
          pre.erase(pit);
          used_pre = true;
        }
        if (!used_pre && options.field_extracted) {
          std::vector<std::int32_t> src_all;
          for (const auto i : groups[src]) cached_cells(grid, index, board.items, i, src_all, false);
          FieldPick pick;
          compute_net_field(pick, spec, target_cells, src_all, box, longest,
                            board_area, board.width, options.use_gpu, options.verbose, &stats);
          best_cell = pick.cell;
          best_d = pick.d;
          dist.swap(pick.dist);
          used_pre = true;  // the inline ladder below must not run again
        }

        if (!used_pre) {
          spec.sources = sorted_sources;

          // Loop-invariant part of the level-2 guard; see `compute_net_field`.
          const nm level2_margin = longest * 2;
          const bool level2_covered = box.x0 - level2_margin <= 0 &&
                                      box.y0 - level2_margin <= 0 &&
                                      box.x1 + level2_margin >= board.width &&
                                      box.y1 + level2_margin >= board.height;
          for (int level = 0; level < 3 && best_cell < 0; ++level) {
            if (level == 0) {
              const nm margin = std::max<nm>(2 * NM_PER_MM, longest * 3 / 4);
              spec.window = Rect{box.x0 - margin, box.y0 - margin, box.x1 + margin,
                                 box.y1 + margin};
            } else if (level == 1) {
              const nm margin = longest * 2;
              spec.window = Rect{box.x0 - margin, box.y0 - margin, box.x1 + margin,
                                 box.y1 + margin};
            } else {
              spec.window = Rect{1, 1, 0, 0};  // invalid rectangle = whole board
            }
            if (level == 2 && level2_covered) break;  // level-1 window covered the board

            pick_in_window(spec, target_cells, source_cells, dist.data(), options.use_gpu,
                           fstats, best_cell, best_d, options.focused_field);
            if (options.verbose)
              log("    field: level " + std::to_string(level) + ", " +
                  std::string(fstats.backend) + ", " + std::to_string(fstats.relaxations) +
                  " relaxation(s), " + std::to_string(fstats.ms) + " ms");
            ++stats.fields;
            stats.field_relaxations += fstats.relaxations;
            stats.field_seconds += fstats.ms / 1000.0;
            if (fstats.gpu && !stats.used_gpu) {
              stats.used_gpu = true;
              stats.backend = fstats.backend;
            }

            // B2: the level-0 field is exhausted and sealed, i.e. the reachable
            // set is the whole component and contains no source cell.  Levels
            // 1/2 are provably useless: keep the verdict (no cell, kDistInf)
            // and skip them.
            if (level == 0 && best_cell < 0 && fstats.sealed) {
              ++stats.sealed_fields;
              stats.widened_fields_skipped += level2_covered ? 1 : 2;
              if (options.verbose) log("    field: level 0 sealed, widening skipped");
              break;
            }
          }
        }
        spec.sources = {};

        if (options.self_check) {
          // Same inputs, second implementation, no effect on the run: this is
          // how the extraction is proven equivalent before it is trusted.
          std::vector<std::int32_t> src_all;
          for (const auto i : groups[src]) {
            cached_cells(grid, index, board.items, i, source_cells, true);
            src_all.insert(src_all.end(), source_cells.begin(), source_cells.end());
          }
          FieldPick alt;
          compute_net_field(alt, spec, target_cells, src_all, box, longest, board_area,
                            board.width, options.use_gpu, options.verbose, nullptr);
          if (alt.cell != best_cell || alt.d != best_d) {
            ++stats.self_check_mismatch;
            log("self-check: net " + board.net_names[net] + " old=(" +
                std::to_string(best_cell) + "," + std::to_string(best_d) + ") new=(" +
                std::to_string(alt.cell) + "," + std::to_string(alt.d) + ")");
          }
        }

        if (best_cell < 0 || best_d == kDistInf) {
          // The field says the corridor is closed.  Before recording the net as
          // unreachable, try the planning move: relocate one blocker to the
          // other layer and search again.
          if (!relayered && relayer_blocker(net, box)) {
            relayered = true;
            board_moved_this_pass = true;
            build(grid, board.items, rules);
            index.build(board.items, 2 * NM_PER_MM);
            for (const auto n2 : selected) refresh_clusters(n2);
            continue;
          }
          ++stats.search_exhausted;
          proven.insert(proven_key);
          if (options.verbose)
            log("net " + board.net_names[net] + ": unreachable from cluster " +
                std::to_string(source_try + 1) + "/" + std::to_string(groups.size()));
          // Try the next source instead of writing the whole net off.
          if (++source_try >= groups.size()) break;
          continue;
        }

        // Trace back: at every step take the neighbour whose field value
        // explains the current one.  Straight moves win ties, so the path is
        // deterministic.  If no neighbour satisfies the equality exactly (the
        // field can carry a small residue after previous commits changed the
        // cost field), fall back to the neighbour with the smallest strictly
        // lower value: it still descends, and exact legality is decided later
        // by geom::clearance, not by the raster.
        std::vector<std::int32_t> path;
        {
          std::int32_t cur = best_cell;
          path.push_back(cur);
          const int N = grid.N, W = grid.W;
          int steps = 0;
          while (dist[cur] != 0 && steps++ < 8 * N) {
            const int layer = cur / N;
            const int rem = cur % N;
            const int x = rem % W, y = rem / W;
            std::int32_t next = -1;
            std::uint32_t next_d = kDistInf;
            std::int32_t fallback = -1;
            std::uint32_t fallback_d = dist[cur];
            // The field charges the cost of *entering* a cell on that cell, so
            // stepping cur -> next satisfies
            //     dist[cur] = dist[next] + w + enter(cur).
            // Charging `enter(next)` instead (the old code) made every step onto
            // foreign copper inconsistent; the trace then fell back to a
            // "local minimum" and produced one-cell paths, which is exactly how
            // the +3.3V pads failed to connect.
            const std::uint32_t here = grid.cells[static_cast<std::size_t>(cur)];
            const std::uint8_t here_occ = cell_word_occ(here);
            const std::uint32_t entry_here =
                (here_occ != 0 && here_occ != net) ? rip_pen + cell_word_hist(here) : 0;
            auto consider = [&](int cx, int cy, int cl, std::uint32_t w) {
              if (cx < 0 || cy < 0 || cx >= grid.W || cy >= grid.H) return;
              // A layer change is only legal where a via physically fits.  This
              // must be checked here as well as in the field, because the
              // fallback below may otherwise invent an illegal via.
              if (cl == layer && !direction_allowed(spec.layer_dirs[layer], cx - x, cy - y))
                return;
              if (cl != layer && !options.allow_via) return;
              if (cl != layer &&
                  !via_legal_here(grid, static_cast<std::uint8_t>(net), cur % N,
                                  options.permissive_via))
                return;
              if (((spec.allowed_layers >> cl) & 1u) == 0) return;
              const int idx = grid.idx(cl, cx, cy);
              if (dist[idx] == kDistInf) return;
              const std::uint64_t cost = (cl == layer ? w * spec.layer_costs[layer] : w) +
                                         static_cast<std::uint64_t>(entry_here);
              if (dist[idx] + cost == dist[cur] && dist[idx] < next_d) {
                next_d = dist[idx];
                next = idx;
                return;
              }
              // A fallback may only stay on this layer.  Letting a layer-change
              // candidate set it invented a via that the field never priced and
              // that `allow_via` had not approved.
              if (cl == layer && dist[idx] < fallback_d) {
                fallback_d = dist[idx];
                fallback = idx;
              }
            };
            consider(x - 1, y, layer, kCostStraight);
            consider(x + 1, y, layer, kCostStraight);
            consider(x, y - 1, layer, kCostStraight);
            consider(x, y + 1, layer, kCostStraight);
            if (next < 0) {
              consider(x - 1, y - 1, layer, kCostDiagonal);
              consider(x + 1, y - 1, layer, kCostDiagonal);
              consider(x - 1, y + 1, layer, kCostDiagonal);
              consider(x + 1, y + 1, layer, kCostDiagonal);
            }
            if (next < 0) {
              for (int ol = 0; ol < grid.L && next < 0; ++ol) {
                if (ol == layer) continue;
                consider(x, y, ol, options.via_cost);
              }
            }
            if (next < 0) next = fallback;
            if (next < 0) {
              if (options.verbose)
                log("    trace-back reached a local minimum at (" +
                    std::to_string(x * grid.cell / NM_PER_MM) + "," +
                    std::to_string(y * grid.cell / NM_PER_MM) + ") dist " +
                    std::to_string(dist[cur]));
              break;
            }
            path.push_back(next);
            cur = next;
          }
        }

        std::vector<Item> copper;
        path_to_copper(grid, net, rules, path, styles[net], copper);
        if (options.verbose) {
          const auto tail = path.back();
          log("  path " + std::to_string(path.size()) + " cell(s), cost " +
              std::to_string(best_d) + ", head dist " + std::to_string(dist[tail]) + " at (" +
              std::to_string((tail % grid.N % grid.W) * grid.cell / NM_PER_MM) + "," +
              std::to_string((tail % grid.N / grid.W) * grid.cell / NM_PER_MM) + ")");
        }
        if (copper.empty()) break;
        // A committed route must actually arrive: the field value at the far
        // end has to be zero, i.e. that cell belongs to the target cluster.
        if (dist[path.back()] != 0) {
          ++stats.search_capped;
          break;
        }

        // --- exact conflict check -----------------------------------------
        std::vector<std::uint32_t> to_rip;
        bool rejected = false;
        std::string reject_reason;
        if (const std::uint8_t* limit = allow_for(net); limit != nullptr) {
          std::vector<std::int32_t> cells;
          for (const auto& item : copper) {
            cells_of_item(grid, item, cells, true);
            for (const auto c : cells)
              if (c >= 0 && static_cast<std::size_t>(c) < static_cast<std::size_t>(plane) &&
                  limit[c] == 0) {
                rejected = true;
                reject_reason = "outside --region";
                break;
              }
            if (rejected) break;
          }
        }
        if (rejected) {
          // Same retry path as the clearance rejection: poison the path and
          // look for another corridor, rather than writing outside the region.
          for (const auto c : path) {
            if (poisoned_cells.insert(c).second)
              poisoned.emplace_back(c, grid.cell_occ(static_cast<std::size_t>(c)));
            grid.set_cell_occ(static_cast<std::size_t>(c), kOccConflict);
          }
          ++grid.version;
          if (++rejects >= 4) break;
          continue;
        }
        for (std::size_t ci = 0; ci < copper.size() && !rejected; ++ci)
          for (std::size_t cj = ci + 1; cj < copper.size(); ++cj)
            if (!holes_clear(copper[ci], copper[cj], rules)) {
              rejected = true;
              reject_reason = "hole-to-hole (new copper)";
              break;
            }
        for (const auto& item : copper) {
          if (rejected) break;
          index.query(geom::bbox(item), query_reach(rules) + 50'000, nearby);
          for (const auto other_i : nearby) {
            const Item& other = board.items[other_i];
            if (!holes_clear(item, other, rules)) {
              rejected = true;
              reject_reason = "hole-to-hole";
              break;
            }
            if (other.net == item.net) continue;
            if (!geom::shares_layer(item, other)) continue;
            if (geom::clear_enough(item, other,
                                   needed_clearance(item, other, rules.clearance)))
              continue;
            const double d = geom::clearance(item, other);
            if (!can_edit(other)) {
              rejected = true;
              reject_reason =
                  "fixed pad net " + std::to_string(other.net) + " at (" +
                  std::to_string(other.a.x / NM_PER_MM) + "," +
                  std::to_string(other.a.y / NM_PER_MM) + ") hx=" +
                  std::to_string(other.hx) + " hy=" + std::to_string(other.hy) + " r=" +
                  std::to_string(other.radius) + " d=" + std::to_string(static_cast<int>(d)) +
                  " from " + (item.kind == Kind::Via ? "via" : "seg") + " (" +
                  std::to_string(item.a.x / NM_PER_MM) + "," +
                  std::to_string(item.a.y / NM_PER_MM) + ")-(" +
                  std::to_string(item.b.x / NM_PER_MM) + "," +
                  std::to_string(item.b.y / NM_PER_MM) + ")";
              break;
            }
            // A via cannot be *cut*: removing it detaches both layers at once,
            // and `cut_clear` only trims segments, so a ripped via costs a whole
            // connection.  Forbidding it outright is worse (most paths then have
            // no legal route on this board), so it stays rippable and the repair
            // pass is what has to rejoin it.

            const std::uint64_t forbid_key =
                (static_cast<std::uint64_t>(other.net) << 32) | net;
            if (rip_forbidden.contains(forbid_key)) {
              rejected = true;  // do not start an A<->B cycle
              break;
            }
            if (!options.allow_rip) {
              rejected = true;
              break;
            }
            if (std::find(to_rip.begin(), to_rip.end(), other_i) == to_rip.end())
              to_rip.push_back(other_i);
          }
          if (rejected) break;
        }

        if (rejected) {
          ++stats.search_capped;
          if (options.verbose)
            log("  rejected: path " + std::to_string(path.size()) + " cell(s) hits " +
                reject_reason);
          // The field proposed copper the exact check cannot accept.  Blocking
          // those cells and asking again is far better than giving up on the
          // net: without this a permissive via model yields zero routes.
          //
          // A clearance rejection is deliberately a hard wall for the rest of
          // this pass.  The rejected path is geometrically illegal against a
          // fixed pad or hole, and blocking its cells stops every other net
          // from spending fields on the same dead end; `build()` at the start
          // of the next pass clears these cells.  This is not the same policy
          // as a region rejection above: that path is geometrically legal and
          // only outside the caller's keep-in, so it is restored when the net's
          // attempt loop ends.  Measured on the zoneless four-layer board,
          // restoring clearance rejections instead costs 19 connections after
          // refill+DRC (91 -> 110 unconnected), so the wall is load-bearing.
          for (const auto c : path)
            grid.set_cell_occ(static_cast<std::size_t>(c), kOccConflict);
          // Direct plane writes must move the version, or the GPU backend keeps
          // using the cached occupancy and its field silently differs from the
          // CPU one (the self-check then throws it away on every such field).
          ++grid.version;
          if (++rejects >= 4) break;
          continue;
        }

        // --- commit --------------------------------------------------------
        // Bounded local recovery: if the rip leaves the board with more open
        // connections than it had, the whole commit is undone.  This is what
        // makes the pass loop safe by construction — whatever the rip-up did,
        // the router can never leave the board worse than it found it.
        const int open_before_net = open_of(net);
        const std::vector<Item> committed_snapshot = board.items;
        std::vector<std::uint32_t> victim_nets;
        victim_nets.reserve(to_rip.size());
        for (const auto i : to_rip) {
          const std::uint32_t vn = board.items[i].net;
          if (vn == 0) continue;
          if (std::find(victim_nets.begin(), victim_nets.end(), vn) == victim_nets.end())
            victim_nets.push_back(vn);
        }
        const int open_before_commit = open_total_with(victim_nets);
        std::vector<Gap> gaps;
        Rect cut_window{1, 1, 0, 0};

        if (!to_rip.empty()) {
          for (const auto i : to_rip) {
            const Rect b = geom::bbox(board.items[i]);
            if (!cut_window.valid()) {
              cut_window = b;
            } else {
              cut_window.x0 = std::min(cut_window.x0, b.x0);
              cut_window.y0 = std::min(cut_window.y0, b.y0);
              cut_window.x1 = std::max(cut_window.x1, b.x1);
              cut_window.y1 = std::max(cut_window.y1, b.y1);
            }
          }
          if (cut_window.valid()) cut_window.grow(6 * NM_PER_MM);

          // Price vias out of the search instead of forbidding them.  A via
          // cannot be cut (removing it detaches both layers), so every via rip
          // costs a whole connection; charging its cells makes the *next* field
          // prefer a detour.  `hist` is exactly the per-cell price array, so no
          // extra raster plane is needed.
          int hist_touched = 0;
          for (const auto i : to_rip) {
            const Item& victim = board.items[i];
            if (victim.kind != Kind::Via) continue;
            cached_cells(grid, index, board.items, i, source_cells, true);
            for (const auto c : source_cells) {
              const auto at = static_cast<std::size_t>(c);
              const unsigned v = std::min<unsigned>(grid.cell_hist(at) + 3000u, 60000u);
              grid.set_cell_hist(at, static_cast<std::uint16_t>(v));
            }
            ++hist_touched;
          }
          if (hist_touched != 0) ++grid.version;  // same reason as above
        }

        if (!to_rip.empty()) {
          if (options.verbose) {
            int nvia = 0, nseg = 0;
            for (const auto i : to_rip)
              (board.items[i].kind == Kind::Via ? nvia : nseg) += 1;
            log("  rip " + std::to_string(to_rip.size()) + " item(s): " +
                std::to_string(nvia) + " via, " + std::to_string(nseg) + " segment");
          }
          CutStats cut_all;
          std::vector<Item> kept;
          kept.reserve(board.items.size());
          bool lost_whole_net = false;
          for (std::uint32_t i = 0; i < board.items.size(); ++i) {
            if (std::find(to_rip.begin(), to_rip.end(), i) == to_rip.end()) {
              kept.push_back(board.items[i]);
              continue;
            }
            // Keep the parts of a cut track that stay clear of the new copper.
            CutStats cs;
            nm cut_limit = rules.clearance;
            for (const auto& c : copper)
              cut_limit = std::max(cut_limit,
                                   needed_clearance(board.items[i], c, rules.clearance));
            std::vector<Item> pieces =
                cut_clear(board.items[i], copper, static_cast<double>(cut_limit), &cs);
            for (auto& piece : pieces) kept.push_back(piece);
            for (std::size_t pi = 0; pi + 1 < pieces.size(); ++pi)
              {
                const double len = std::hypot(
                    static_cast<double>(pieces[pi].b.x - pieces[pi].a.x),
                    static_cast<double>(pieces[pi].b.y - pieces[pi].a.y));
                const Pt dir =
                    len > 0.0
                        ? Pt{static_cast<nm>(std::llround(
                                 (pieces[pi].b.x - pieces[pi].a.x) / len * grid.cell)),
                             static_cast<nm>(std::llround(
                                 (pieces[pi].b.y - pieces[pi].a.y) / len * grid.cell))}
                        : Pt{0, 0};
                gaps.push_back(Gap{pieces[pi].net,
                                   first_layer(pieces[pi].layer_mask),
                                   pieces[pi].b, pieces[pi + 1].a, pieces[pi].radius, dir});
              }
            cut_all.segments += cs.segments;
            cut_all.empty += cs.empty;
            cut_all.pieces += cs.pieces;
            cut_all.dropped += cs.dropped;
            cut_all.original += cs.original;
            cut_all.kept += cs.kept;
            if (board.items[i].kind != Kind::Segment) lost_whole_net = true;
          }
          (void)lost_whole_net;
          board.items.swap(kept);
          if (options.verbose)
            log("    cut: " + std::to_string(cut_all.segments) + " segment(s), " +
                std::to_string(cut_all.empty) + " emptied, " + std::to_string(cut_all.pieces) +
                " piece(s) kept, " + std::to_string(cut_all.dropped) + " run(s) below floor, " +
                std::to_string(cut_all.original / 1000) + " -> " +
                std::to_string(cut_all.kept / 1000) + " um");
          stats.ripped += to_rip.size();
          ripped_this_pass += to_rip.size();

          for (const auto victim : victim_nets) {
            if (victim == 0) continue;
            ripped_nets.insert(victim);
            const std::uint64_t pair = (static_cast<std::uint64_t>(net) << 32) | victim;
            if (++rip_count[pair] >= 2)
              // After A rips B twice, B may not rip A.  Keys are
              // (victim << 32) | ripper, so this inserts the *reverse* pair;
              // inserting (victim, net) forbade A from ripping B a third time.
              rip_forbidden.insert((static_cast<std::uint64_t>(net) << 32) | victim);
          }
          // Ripped copper invalidates the cached cell lists and every cluster
          // that lost an item, not just this net's.
          index.build(board.items, 2 * NM_PER_MM);
          build(grid, board.items, rules);  // clear the ripped copper's cells
          refresh_all();
        }

        // Negotiated congestion: charge history on the cells where this route
        // competes with another net, before the new copper changes occupancy.
        // Monotone and capped, as PathFinder's h(n) is.
        bool hist_changed = false;
        for (const auto c : path) {
          const auto at = static_cast<std::size_t>(c);
          const std::uint32_t cell = grid.cells[at];
          const std::uint8_t o = cell_word_occ(cell);
          if (o != 0 && o != net && cell_word_hist(cell) < 4000) {
            grid.set_cell_hist(at, static_cast<std::uint16_t>(cell_word_hist(cell) + 40));
            hist_changed = true;
          }
        }
        // `hist` is part of the image the GPU uploads, so a direct write has to
        // move the version; otherwise the next pass's GPU field is computed from
        // the pre-change history and its self-check rejects it.
        if (hist_changed) ++grid.version;

        for (const auto& item : copper) {
          mark(grid, item, rules);
          board.items.push_back(item);
        }
        ++stats.routes;
        ++routes_this_pass;

        index.update(board.items);

        if (!gaps.empty()) {
          int bridged = 0;
          for (const auto& gp : gaps) {
            std::vector<Item> bundle;
            if (!emit_bridge(grid, rules, styles[gp.net].clearance, gp,
                             allowed_layers_for(gp.net, options), index, bundle))
              continue;
            if (const std::uint8_t* limit = allow_for(gp.net); limit != nullptr) {
              std::vector<std::int32_t> cells;
              bool outside = false;
              for (const auto& it : bundle) {
                cells_of_item(grid, it, cells, true);
                for (const auto c : cells)
                  if (c >= 0 && static_cast<std::size_t>(c) < plane &&
                      limit[c] == 0) {
                    outside = true;
                    break;
                  }
                if (outside) break;
              }
              if (outside) continue;
            }
            for (auto& it : bundle) {
              mark(grid, it, rules);
              board.items.push_back(it);
            }
            index.update(board.items);
            ++bridged;
          }
          if (options.verbose)
            log("  bridge: " + std::to_string(bridged) + "/" + std::to_string(gaps.size()) +
                " cut gap(s) tunnelled");
        }

        // Local repair: bridge every net that the cut just disconnected, so the
        // rip costs no open connection and the commit can be kept.  This is the
        // difference between "rip and roll back" (our old behaviour) and
        // "rip, then immediately rejoin the victim" (FreeRouting/Python).
        if (!victim_nets.empty() && cut_window.valid()) {
          int repaired = 0;
          revive_budget = options.repair_budget;
          for (const auto victim : victim_nets) {
            if (!revive(victim, options.repair_depth, cut_window)) continue;
            ++repaired;
          }
          if (options.verbose)
            log("  repair: " + std::to_string(repaired) + "/" +
                std::to_string(victim_nets.size()) + " victim net(s) rejoined");
        }

        // A commit only appends, so other nets' cached indices stay valid.
        // Only a rip/repair (which replaces items) can shift them; that path
        // refreshes everything.  Refreshing 110 nets per commit was 6x the cost
        // of routing and changed the schedule for the worse.
        refresh_clusters(net);
        if (!victim_nets.empty()) refresh_all();
        source_try = 0;

        // Pass-level acceptance with a mid-pass incumbent.  A rip whose repair
        // only partially succeeded is allowed to survive to the next pass --
        // rolling it back here is what made every rip worthless on the hard
        // board.  The safety comes from the snapshot: the moment the board is
        // better than the incumbent it is recorded, and a later pass that makes
        // things worse restores it.  This is FreeRouting's scored-history
        // pattern (keep the best board, not the last one).
        {
          const int now_open = open_total_with(victim_nets);
          if (now_open < best_score.open) {
            // C4: the open count is the comparison's first key, so it is all the
            // mid-pass record needs.  The `geom::violations` sweep that used to
            // run here is deferred to the pass boundary and paid only if the
            // open counts tie there (`materialise_incumbent`).  `open` is the
            // selected-net count, exactly what `score_board()` would record --
            // `now_open` can be larger when a victim is outside the selection.
            best_score.open = open_total();
            best_items = board.items;
            best_scored = false;
            if (options.verbose)
              log("  incumbent: " + std::to_string(now_open) + " open connection(s)");
          }
          // Keep the per-commit guard as well: measured on the stripped board,
          // dropping it costs 51 connections (351->220 instead of 351->169),
          // because every rip-then-restore cycle throws away a pass.  The
          // incumbent above is what catches a *better* intermediate state; this
          // is what stops a worse one from consuming the pass budget.
          const bool reached_plane =
              std::any_of(copper.begin(), copper.end(),
                          [&](const Item& it) { return touches_zone(net, it); });
          const bool net_improved = open_of(net) < open_before_net || reached_plane;
          if (now_open > open_before_commit &&
              !((options.net_local_commit || reached_plane) && net_improved)) {
            board.items = committed_snapshot;
            index.build(board.items, 2 * NM_PER_MM);
            build(grid, board.items, rules);
            refresh_all();
            ++stats.rollbacks;
            if (options.verbose)
              log("  rolled back: the rip left more open connections (net " +
                  board.net_names[net] + " " + std::to_string(open_before_net) +
                  "->" + std::to_string(open_of(net)) + ", total " +
                  std::to_string(open_before_commit) + "->" +
                  std::to_string(now_open) + ")");
            break;
          }
        }
        if (options.verbose)
          log("  " + board.net_names[net] + ": committed " + std::to_string(copper.size()) +
              " item(s), " + std::to_string(open_of(net)) + " connection(s) left on the net");
      }
      for (const auto& [cell, value] : poisoned)
        if (cell >= 0 && static_cast<std::size_t>(cell) < grid.cells.size())
          grid.set_cell_occ(static_cast<std::size_t>(cell), value);
      if (!poisoned.empty()) ++grid.version;
      }
    }

    // Fields this pass precomputed but never asked for are still real CPU
    // seconds; they are already in `field_seconds` above.  Moving them into the
    // `wasted_*` counters here is what makes the two numbers reconcile.  This
    // must stay before the `after == 0` / stagnation breaks, which leave the
    // pass with the same unconsumed entries.
    for (const auto& entry : pre) {
      stats.wasted_fields += entry.second.fields;
      stats.wasted_field_seconds += entry.second.ms / 1000.0;
    }
    pre.clear();

    const int after = open_total();
    Score now = score_board();
    if (incumbent_beats(now)) {
      best_score = now;
      best_items = board.items;
      best_scored = true;
      stagnant = 0;
    } else {
      ++stagnant;
    }
    if (options.verbose)
      log("pass " + std::to_string(pass) + ": open " + std::to_string(before) + " -> " +
          std::to_string(after) + ", routes " + std::to_string(routes_this_pass) +
          ", ripped " + std::to_string(ripped_this_pass));

    if (after == 0) break;
    // B4: in additive mode (`--no-rip`) a pass that committed nothing and ripped
    // nothing leaves `board`, `clusters` and `hist` byte-identical to what the
    // next pass would start from, and every other pass input is pinned by
    // `allow_rip`: `rip_pen` is the 1e9 wall for every pass and
    // `repair_rip_pen` is the constant 1e3, so the next pass would repeat the
    // same work and fail the same way.  Stop instead of paying for it.
    // Vetoes, all of which make the next pass differ without a route or a rip:
    //   * `board_moved_this_pass`: `relayer_blocker` relocated a track;
    //   * `hist_decay`: the top of the next pass would decay `hist`;
    //   * `reorder_nets`: pass 1 would still be reordered into pass 2.
    // The incumbent restore is not skipped: the final `best_score` check after
    // the loop still restores `best_items` when the current board is worse.
    if (!options.allow_rip && routes_this_pass == 0 && ripped_this_pass == 0 &&
        !board_moved_this_pass && !options.reorder_nets &&
        !(options.hist_decay > 0.0 && options.hist_decay < 1.0))
      break;
    if (stagnant >= options.stagnant_limit) {
      board.items = best_items;
      index.build(board.items, 2 * NM_PER_MM);
      build(grid, board.items, rules);
      refresh_all();
      log("no progress for " + std::to_string(options.stagnant_limit) +
                  " passes; restored the best board");
      break;
    }
  }

  refresh_all();
  // C4: `best_score` may still be missing its deferred part (a mid-pass record
  // followed by no open tie).  `incumbent_beats` materialises it only when the
  // open counts tie, which is the only case where it can matter.
  if (incumbent_beats(score_board())) {
    board.items = best_items;
    index.build(board.items, 2 * NM_PER_MM);
    build(grid, board.items, rules);
    refresh_all();
  }
  index.build(board.items, 2 * NM_PER_MM);
  // The best-board restore and the final reindex belong to this stage: they run
  // on every call and would otherwise be invisible time.
  stats.pass_seconds += seconds_since(t_passes);

  // Final stitching pass.  The pass loop stops when no commit survives the
  // monotonic guard, but a net can still be split by a *short* gap (a pad to a
  // track 2 mm away, a stub left by `cut_clear`).  `repair_net` already knows how
  // to bridge such a gap without ripping anything; it was only ever called for
  // the victims of a cut.  Calling it for every net that is still open, with the
  // whole board as the window, closes exactly those leftovers.
  const auto t_stitch = Clock::now();
  if (options.stitch) {
    int stitched = 0;
    for (const auto n : selected) {
      for (int attempt = 0; attempt < 4; ++attempt) {
        if (clusters_of(index, n).size() < 2) break;
        const int before_n = open_of(n);
        if (!repair_net(n, Rect{1, 1, 0, 0}, false, nullptr, true)) break;
        refresh_clusters(n);
        if (open_of(n) >= before_n) break;
        ++stitched;
      }
    }
    if (stitched != 0) {
      index.build(board.items, 2 * NM_PER_MM);
      build(grid, board.items, rules);
      for (const auto n : selected) refresh_clusters(n);
      if (options.verbose)
        log("stitch: closed " + std::to_string(stitched) + " gap(s)");
    }
  }
  stats.stitch_seconds += seconds_since(t_stitch);

  // --- global planning ----------------------------------------------------
  // The pass loop is a sequence of local decisions: it routes one connection,
  // rips whatever is in the way, and hopes the victims can be rebuilt.  Once
  // the board is dense that hope fails, and no amount of local retrying fixes
  // it (measured: LNS and pack both closed zero connections).  This stage makes
  // the decision global and explicit:
  //
  //   1. a 1 mm coarse grid assigns each failing connection a corridor and a
  //      layer sequence (negotiated congestion at 60x60xL, milliseconds);
  //   2. the existing field router generates several exact candidates inside
  //      that corridor, each with the list of items it would rip;
  //   3. an exact selector picks a compatible subset maximising
  //      connections - lambda * rips - mu * vias;
  //   4. the whole set is committed atomically, the displaced nets are repaired
  //      without ripping, and a rejected set becomes a nogood for the next
  //      solve instead of a blind rollback.
  //
  // Widths, clearances, layer masks and via prices are the same as everywhere
  // else; nothing here is bound to a manufacturer or a net name.
  const auto t_plan_stage = Clock::now();
  if (!options.no_plan &&
      (options.plan_rounds > 0 || !options.plan_probe_out.empty())) {
    const auto t_plan = Clock::now();
    auto plan_elapsed = [&] { return seconds_since(t_plan); };
    auto out_of_budget = [&] { return plan_elapsed() > options.plan_time_s; };

    struct Failing {
      std::uint32_t net = 0;
      std::vector<std::uint32_t> a;
      std::vector<std::uint32_t> b;
      double gap = 0.0;
    };

    // The closest pair of clusters of every net that still has an open.  The
    // closest pair is the one a planner should try first: it needs the least
    // new copper.
    auto failing_connections = [&]() {
      std::vector<Failing> out;
      for (const auto n : selected) {
        const auto it = clusters.find(n);
        if (it == clusters.end()) continue;
        const auto& groups = it->second;
        if (groups.size() < 2) continue;
        std::size_t ba = 0, bb = 1;
        double best = 1e30;
        for (std::size_t i = 0; i < groups.size(); ++i) {
          for (std::size_t j = i + 1; j < groups.size(); ++j) {
            double d2 = 1e30;
            for (const auto ia : groups[i]) {
              const Rect ra = geom::bbox(board.items[ia]);
              for (const auto ib : groups[j]) {
                const Rect rb = geom::bbox(board.items[ib]);
                const double dx = static_cast<double>(
                    std::max<nm>({ra.x0 - rb.x1, rb.x0 - ra.x1, 0}));
                const double dy = static_cast<double>(
                    std::max<nm>({ra.y0 - rb.y1, rb.y0 - ra.y1, 0}));
                d2 = std::min(d2, dx * dx + dy * dy);
              }
            }
            if (options.plan_topology)
              out.push_back(Failing{n, groups[i], groups[j], std::sqrt(std::max(0.0, d2))});
            if (d2 < best) {
              best = d2;
              ba = i;
              bb = j;
            }
          }
        }
        if (!options.plan_topology)
          out.push_back(Failing{n, groups[ba], groups[bb], std::sqrt(std::max(0.0, best))});
      }
      const auto rank = [&](std::uint32_t net) {
        return std::ranges::find(options.net_order, board.net_names[net]) - options.net_order.begin();
      };
      std::stable_sort(out.begin(), out.end(),
                       [&](const Failing& x, const Failing& y) {
        if (options.plan_topology && !options.net_order.empty() && rank(x.net) != rank(y.net))
          return rank(x.net) < rank(y.net);
        return x.gap < y.gap;
      });
      return out;
    };

    // Which existing items would this copper displace?  A pad or a hole cannot
    // be ripped, so a candidate that touches one is unusable.
    // `bad` (optional) receives the candidate copper pieces that hit a pad or a
    // hole: no rip can fix those, so the caller retries with those cells
    // blocked.  Without that retry a legal field path is discarded because the
    // raster samples cell centres while copper is a capsule -- a diagonal
    // between two free cells can clip a pad corner by a few microns.
    auto scan_rips = [&](const std::vector<Item>& copper,
                         std::vector<std::uint32_t>& rips,
                         std::vector<std::uint32_t>& rip_nets,
                         std::vector<Item>* bad = nullptr) {
      rips.clear();
      rip_nets.clear();
      if (bad != nullptr) bad->clear();
      bool ok = true;
      std::vector<std::uint32_t> near;
      for (const auto& it : copper) {
        near.clear();
        index.query(geom::bbox(it), query_reach(rules) + 50'000, near);
        for (const auto oi : near) {
          const Item& o = board.items[oi];
          // Hole-to-hole applies even between two pieces of the same net: two
          // plated holes need their drill separation regardless of connectivity.
          if (!holes_clear(it, o, rules)) {
            ok = false;
            if (bad != nullptr) bad->push_back(it);
            continue;
          }
          if (o.net == it.net || !geom::shares_layer(it, o)) continue;
          if (geom::clear_enough(it, o, needed_clearance(it, o, rules.clearance)))
            continue;
          if (!can_edit(o)) {
            ok = false;
            if (bad != nullptr) bad->push_back(it);
            continue;
          }
          if (std::find(rips.begin(), rips.end(), oi) == rips.end()) {
            rips.push_back(oi);
            if (std::find(rip_nets.begin(), rip_nets.end(), o.net) == rip_nets.end())
              rip_nets.push_back(o.net);
          }
        }
      }
      return ok;
    };

    // Generate one candidate, and if its exact scan clips a pad, block the
    // nearest path cell and search again.  `attempts` of 3 closes the
    // raster/geometry gap for the paths that have a legal detour at all.
    auto make_with_repair = [&](std::uint32_t net, std::span<const std::int32_t> tgt,
                                std::span<const std::int32_t> src, std::uint32_t rip_pen,
                                bool allow_rip, std::uint32_t via, std::uint8_t layers,
                                const std::uint8_t* base_mask, int attempts,
                                const TraceStyle& style, CandidatePath& out,
                                std::vector<std::uint32_t>& rips,
                                std::vector<std::uint32_t>& rip_nets,
                                const std::uint8_t* via_mask = nullptr) -> bool {
      std::vector<std::uint8_t> scratch;
      const std::uint8_t* mask = base_mask;
      const std::size_t plane = static_cast<std::size_t>(grid.L) * grid.N;
      // One cell of clearance, not a copper-footprint disc: the violation is a
      // few microns of raster quantisation, and in a 0.5 mm corridor a 10x10
      // hole removes every alternative path.  A 3x3 nudge is enough to move the
      // trace off the pad corner while keeping the corridor open.
      const int rad = 1;
      for (int attempt = 0; attempt < attempts; ++attempt) {
        if (!field_candidate(grid, rules, options, net, tgt, src, rip_pen, allow_rip, via,
                             layers, mask, dirs_for(net),
                             !options.plan_strict_via && (!options.plan_topology || allow_rip),
                             style, out, via_mask,
                             options.plan_topology ? t_plan + std::chrono::duration_cast<Clock::duration>(
                                 std::chrono::duration<double>(options.plan_time_s)) : Clock::time_point::max()))
          return false;
        // The corridor/region masks filter cells; a straight run between two
        // allowed cells can still leave a non-convex region at a corner.
        const std::uint8_t* region = allow_for(net);
        for (const auto& it : out.copper) {
          if (!item_inside_mask(grid, it, region)) return false;
          if (options.plan_topology &&
              !geom::outline_clear(it, board.outlines, board.width, board.height, rules.edge_clearance))
            return false;
        }
        std::vector<Item> bad;
        if (scan_rips(out.copper, rips, rip_nets, &bad))
          return !options.plan_topology || allow_rip || rips.empty();
        if (bad.empty()) return false;
        if (std::getenv("OPENPDA_PLAN_DEBUG"))
          for (const Item& b : bad)
            std::fprintf(stderr,
                         "  repair %s: %s (%.3f,%.3f)-(%.3f,%.3f) diagonal=%d\n",
                         board.net_names[net].c_str(),
                         b.kind == Kind::Via ? "via" : "seg",
                         static_cast<double>(b.a.x) / NM_PER_MM,
                         static_cast<double>(b.a.y) / NM_PER_MM,
                         static_cast<double>(b.b.x) / NM_PER_MM,
                         static_cast<double>(b.b.y) / NM_PER_MM,
                         static_cast<int>(b.a.x != b.b.x && b.a.y != b.b.y));
        if (scratch.empty()) {
          scratch.assign(plane, 1);
          if (base_mask != nullptr) std::copy(base_mask, base_mask + plane, scratch.begin());
        }
        for (const Item& b : bad) {
          const Pt centre{(b.a.x + b.b.x) / 2, (b.a.y + b.b.y) / 2};
          std::int32_t best = -1;
          double best_d = 1e30;
          for (const auto c : out.cells) {
            const int rem = c % grid.N;
            const Pt p{static_cast<nm>(rem % grid.W) * grid.cell,
                       static_cast<nm>(rem / grid.W) * grid.cell};
            const double dx = static_cast<double>(p.x - centre.x);
            const double dy = static_cast<double>(p.y - centre.y);
            const double d2 = dx * dx + dy * dy;
            if (d2 < best_d) {
              best_d = d2;
              best = c;
            }
          }
          if (best < 0) continue;
          const int layer = best / grid.N, rem = best % grid.N;
          const int x = rem % grid.W, y = rem / grid.W;
          for (int dy = -rad; dy <= rad; ++dy) {
            const int yy = y + dy;
            if (yy < 0 || yy >= grid.H) continue;
            for (int dx = -rad; dx <= rad; ++dx) {
              if (dx * dx + dy * dy > rad * rad) continue;
              const int xx = x + dx;
              if (xx < 0 || xx >= grid.W) continue;
              scratch[static_cast<std::size_t>(grid.idx(layer, xx, yy))] = 0;
            }
          }
        }
        mask = scratch.data();
      }
      return false;
    };

    auto json_escape = [](const std::string& in) {
      std::string out;
      char buf[8];
      for (const char ch : in) {
        switch (ch) {
          case '"': out += "\\\""; break;
          case '\\': out += "\\\\"; break;
          case '\n': out += "\\n"; break;
          case '\r': out += "\\r"; break;
          case '\t': out += "\\t"; break;
          default:
            if (static_cast<unsigned char>(ch) < 0x20) {
              std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned char>(ch));
              out += buf;
            } else {
              out += ch;
            }
        }
      }
      return out;
    };

    // --- residual classification (M0 of PLAN_GLOBAL.md) -------------------
    // For every failing connection: is there a path with foreign copper as a
    // wall (`legal`), only a path through copper (`ripped`), or nothing at all
    // (`blocked`)?  This is what decides whether the planner can help at all.
    if (!options.plan_probe_out.empty()) {
      const auto conns = failing_connections();
      std::ofstream f(options.plan_probe_out);
      f << "{\n  \"phase\": \"" << json_escape(options.phase) << "\",\n";
      f << "  \"model\": \"raster field, foreign copper as a wall\",\n";
      f << "  \"connections\": [\n";
      int legal = 0, ripped = 0, blocked = 0;
      for (std::size_t ci = 0; ci < conns.size(); ++ci) {
        const Failing& c = conns[ci];
        std::vector<std::int32_t> src, tgt;
        for (const auto i : c.a) cached_cells(grid, index, board.items, i, src, false);
        for (const auto i : c.b) cached_cells(grid, index, board.items, i, tgt, false);
        const std::uint8_t allowed = allowed_layers_for(c.net, options);
        CandidatePath cp;
        const bool plan_perm = !options.plan_strict_via;
        const bool ok_legal =
            field_candidate(grid, rules, options, c.net, tgt, src, options.rip_pen,
                            false, options.via_cost, allowed, allow_for(c.net),
                            dirs_for(c.net), plan_perm, styles[c.net], cp);
        int nrips = -1;
        bool ok_rip = false;
        if (!ok_legal) {
          CandidatePath rp;
          ok_rip = field_candidate(grid, rules, options, c.net, tgt, src,
                                   options.rip_pen, true, options.via_cost, allowed,
                                   allow_for(c.net), dirs_for(c.net), plan_perm,
                                   styles[c.net], rp);
          if (ok_rip) {
            std::vector<std::uint32_t> rips, nets;
            ok_rip = scan_rips(rp.copper, rips, nets);
            nrips = ok_rip ? static_cast<int>(rips.size()) : -1;
          }
        }
        const char* cls = ok_legal ? "legal" : (ok_rip ? "ripped" : "blocked");
        if (ok_legal) ++legal;
        else if (ok_rip) ++ripped;
        else ++blocked;
        if (ci != 0) f << ",\n";
        f << "    {\"net\": \"" << json_escape(board.net_names[c.net])
          << "\", \"gap_mm\": " << (c.gap / static_cast<double>(NM_PER_MM))
          << ", \"class\": \"" << cls << "\", \"rips\": " << nrips << "}";
      }
      f << "\n  ],\n  \"legal\": " << legal << ", \"ripped\": " << ripped
        << ", \"blocked\": " << blocked << "\n}\n";
      log("plan probe: " + std::to_string(legal) + " legal, " + std::to_string(ripped) +
          " need a rip, " + std::to_string(blocked) + " blocked");
    }

    if (options.plan_probe_out.empty() && options.plan_rounds > 0) {
      struct PlanCand {
        std::uint32_t net = 0;
        int group = 0;
        std::vector<Item> copper;
        std::vector<std::uint32_t> rips;
        std::vector<std::uint32_t> rip_nets;
        std::uint32_t vias = 0;
        std::vector<int> branches;
      };
      int accepted_rounds = 0;
      const bool legal_only = options.plan_legal_only || !options.allow_rip;
    for (int round = 0; round < options.plan_rounds && !out_of_budget(); ++round) {
        const auto conns = failing_connections();
        if (conns.empty()) break;
        if (options.verbose)
          log("  plan round " + std::to_string(round) + ": " +
              std::to_string(conns.size()) + " failing connection(s)");

        CoarseGrid cg;
        if (!options.plan_no_corridor && !options.plan_topology) cg = make_coarse(grid, NM_PER_MM, rules);

        std::vector<PlanCand> cands;
        std::vector<double> branch_costs;
        std::vector<int> item_branch(board.items.size(), -1);
        const auto physical_resources = [&](std::span<const std::uint32_t> items) {
          std::vector<int> resources;
          for (const auto id : items) {
            if (item_branch[id] < 0) {
              auto branch = physical_branch(board, index, id);
              std::ranges::sort(branch);
              const auto impact = branch_impact(board, board.items[id].net, branch);
              const int resource = static_cast<int>(branch_costs.size());
              // A small mobilisation price, plus copper length and pad pairs
              // that must be recovered. The original UID allow-list still
              // controls every actual removal.
              double price = branch_price(branch_length_mm(board, branch), impact.pairs);
              if (impact.pairs) {
                const auto deadline = std::min(Clock::now() + std::chrono::milliseconds(250),
                    t_plan + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(options.plan_time_s)));
                const auto alternate = branch_alternative(board, rules, options, styles[board.items[id].net],
                                                            board.items[id].net, branch, impact, deadline);
                if (alternate) ++stats.topology_branch_alternates;
                else ++stats.topology_branch_unresolved;
                price += alternate.value_or(.5);
              }
              branch_costs.push_back(price);
              for (const auto member : branch) item_branch[member] = resource;
            }
            resources.push_back(item_branch[id]);
          }
          std::ranges::sort(resources);
          resources.erase(std::unique(resources.begin(), resources.end()), resources.end());
          return resources;
        };
        std::vector<int> net_candidates(board.net_names.size());
        int examined = 0;
        for (std::size_t gi = 0; gi < conns.size(); ++gi) {
          if (examined >= options.plan_nets || out_of_budget()) break;
          const Failing& c = conns[gi];
          if (options.plan_topology && net_candidates[c.net] >= options.plan_candidates) continue;
          ++examined;
          std::vector<std::int32_t> src, tgt;
          for (const auto i : c.a) cached_cells(grid, index, board.items, i, src, false);
          for (const auto i : c.b) cached_cells(grid, index, board.items, i, tgt, false);
          if (src.empty() || tgt.empty()) continue;

          if (options.plan_topology) {
            ++stats.topology_examined;
            const int max_made = options.plan_candidates - net_candidates[c.net];
            const auto allowed = allowed_layers_for(c.net, options) & layers_mask(grid.L);
            const auto dirs = dirs_for(c.net);
            const auto* region = allow_for(c.net);
            const std::uint32_t via_cost = std::max(1u, options.via_cost);
            const bool reverse_allowed = std::ranges::any_of(dirs, [](std::uint8_t m) {
              return (m & 15) != (m >> 4);
            });
            std::vector<std::vector<std::int32_t>> paths;
            std::set<std::vector<int>> realised;
            const auto add = [&](CandidatePath& cp, std::vector<std::uint32_t>& rips,
                                 std::vector<std::uint32_t>& rip_nets) {
              if (std::ranges::find(paths, cp.cells) != paths.end()) return false;
              auto branches = physical_resources(rips);
              if (branches.size() > 3) return false;
              paths.push_back(std::move(cp.cells));
              cands.push_back(PlanCand{c.net, static_cast<int>(c.net), std::move(cp.copper),
                                       std::move(rips), std::move(rip_nets), cp.vias, std::move(branches)});
              ++stats.plan_candidates;
              ++net_candidates[c.net];
              return true;
            };
            const auto full_board = [&](bool rip, std::uint32_t price, const std::uint8_t* mask = nullptr) {
              CandidatePath cp;
              std::vector<std::uint32_t> rips, victims;
              if (make_with_repair(c.net, tgt, src, options.rip_pen, rip, price, allowed,
                                   mask, 3, styles[c.net], cp, rips, victims) ||
                  (reverse_allowed && make_with_repair(c.net, src, tgt, options.rip_pen, rip, price,
                                                       allowed, mask, 3, styles[c.net], cp, rips, victims)))
                add(cp, rips, victims);
            };
            const auto unrestricted = [&](bool rip) {
              full_board(rip, via_cost);
              if (!options.plan_no_corridor) return;
              std::vector<std::uint8_t> mask(grid.cells.size());
              for (int attempt = 1; attempt <= max_made * 2 && !paths.empty() &&
                   static_cast<int>(paths.size()) < max_made && !out_of_budget(); ++attempt) {
                std::ranges::fill(mask, 1);
                const auto& path = paths[(attempt - 1) % paths.size()];
                const int centre = path[path.size() * (1 + attempt % 3) / 4];
                const int x = grid.cell_x(centre), y = grid.cell_y(centre), l = grid.cell_layer(centre);
                const int radius = 1 + attempt / 3;
                for (int yy = std::max(0, y - radius); yy <= std::min(grid.H - 1, y + radius); ++yy)
                  for (int xx = std::max(0, x - radius); xx <= std::min(grid.W - 1, x + radius); ++xx)
                    mask[grid.idx(l, xx, yy)] = 0;
                const auto price = attempt % 2 ? via_cost * 2u : std::max(1u, via_cost / 4u);
                full_board(rip, price, mask.data());
              }
            };
            const auto corridors = [&](bool rip, const Grid& layout) {
              std::vector<std::uint8_t> passable(grid.cells.size());
              for (int l = 0; l < grid.L; ++l) {
                if (!(allowed & (1u << l))) continue;
                for (int at = l * grid.N; at < (l + 1) * grid.N; ++at) {
                  const auto word = layout.cells[at];
                  const auto occ = cell_word_occ(word);
                  passable[at] = (!region || region[at]) && occ != kOccConflict &&
                      (occ == c.net || (!cell_word_fixed(word) && (!occ || rip)));
                }
              }
              std::vector<std::uint8_t> vias;
              if (options.allow_via) {
                vias.resize(grid.N);
                for (int rem = 0; rem < grid.N; ++rem) {
                  bool conflict = false;
                  for (int l = 0; l < grid.L; ++l)
                    conflict |= layout.cell_occ(l * grid.N + rem) == kOccConflict;
                  vias[rem] = !conflict && via_legal_here(layout, static_cast<std::uint8_t>(c.net), rem,
                                                         rip && !options.plan_strict_via);
                }
              }
              auto portals = make_portals(grid, rules, passable, vias, dirs, options.plan_connected);
              std::vector<int> from, to;
              if (!options.plan_connected) {
                for (int i : src)
                  if (passable[i]) from.push_back(coarse_of(portals.coarse, grid, i));
                for (int i : tgt)
                  if (passable[i]) to.push_back(coarse_of(portals.coarse, grid, i));
                for (auto* cells : {&from, &to}) {
                  std::ranges::sort(*cells);
                  cells->erase(std::unique(cells->begin(), cells->end()), cells->end());
                }
                if (from.empty() || to.empty()) return;
              }
              std::set<std::vector<int>> tried;
              std::vector<std::uint8_t> mask, via_mask;
              for (int attempt = 0; attempt < std::min(24, 4 * max_made) &&
                   static_cast<int>(paths.size()) < max_made && !out_of_budget(); ++attempt) {
                CoarsePath channel;
                const bool reverse = reverse_allowed && (attempt % 2);
                const auto coarse_via = std::max(1u, attempt % 3 == 1 ? via_cost / 4u : via_cost);
                const bool found = options.plan_connected
                    ? portal_route(portals, reverse ? tgt : src, reverse ? src : tgt,
                                   coarse_via, options.layer_costs, channel)
                    : coarse_route(portals.coarse, reverse ? to : from, reverse ? from : to,
                                   allowed, coarse_via, channel, &portals, &options.layer_costs);
                if (!found) {
                  if (reverse_allowed) continue;
                  break;
                }
                // Keep a shared bottleneck usable. The penalty is a preference
                // that diversifies later routes, while every retained path
                // participates in the same conflict-graph optimisation.
                if (channel.cells.size() > 2)
                  coarse_add_history(portals.coarse, std::span(channel.cells).subspan(1, channel.cells.size() - 2),
                                     60);
                if (!tried.insert(options.plan_connected ? channel.components : channel.cells).second) continue;
                ++stats.topology_corridors;
                const auto key = topology_signature(portals, channel.cells);
                portal_mask(portals, grid, channel, mask, via_mask);
                if (!options.plan_connected)
                  for (std::size_t i = 0; i < mask.size(); ++i) mask[i] &= passable[i];
                else
                  for (std::size_t i = 0; i < vias.size(); ++i) via_mask[i] &= vias[i];
                const auto refine = [&] {
                  CandidatePath cp;
                  std::vector<std::uint32_t> rips, victims;
                  if (!make_with_repair(c.net, reverse ? src : tgt, reverse ? tgt : src,
                                        options.rip_pen, rip, via_cost, allowed, mask.data(), 3,
                                        styles[c.net], cp, rips, victims, via_mask.data())) return false;
                  std::vector<int> fine_tiles;
                  for (int at : cp.cells) {
                    const int tile = coarse_of(portals.coarse, grid, at);
                    if (fine_tiles.empty() || fine_tiles.back() != tile) fine_tiles.push_back(tile);
                  }
                  if (topology_signature(portals, fine_tiles) != key ||
                      (!realised.insert(key).second && !options.plan_connected)) return false;
                  if (!add(cp, rips, victims)) return false;
                  ++stats.topology_candidates;
                  return true;
                };
                if (!refine() || !options.plan_connected || !options.plan_corridor_only) continue;
                // Generate nearby variants before spending another corridor.
                // The same via sites and connected tile components remain in
                // force. These alternatives share less space with other nets
                // than an unrestricted search for topologically diverse paths.
                const auto first_path = paths.back();
                for (int nudge = 1; nudge <= 7 && static_cast<int>(paths.size()) < max_made &&
                     !out_of_budget(); ++nudge) {
                  const int at = first_path[first_path.size() * nudge / 8];
                  if (!mask[at]) continue;
                  mask[at] = 0;
                  refine();
                  mask[at] = 1;
                }
              }
            };
            if (!options.plan_corridor_only) unrestricted(false);
            if (!options.plan_no_corridor && static_cast<int>(paths.size()) < max_made && !out_of_budget()) {
              std::optional<Grid> reserved;
              if (options.plan_connected) {
                for (const auto& path : cands) {
                  if (path.net == c.net || !path.rips.empty()) continue;
                  if (!reserved) reserved = grid;
                  for (const auto& item : path.copper) mark(*reserved, item, rules);
                }
              }
              if (reserved) corridors(false, *reserved);
              if (reserved && paths.empty() && options.plan_corridor_only) {
                *reserved = grid;
                std::vector<bool> anchored(board.net_names.size());
                for (const auto& path : cands) {
                  if (path.net == c.net || !path.rips.empty() || anchored[path.net]) continue;
                  for (const auto& item : path.copper) mark(*reserved, item, rules);
                  anchored[path.net] = true;
                }
                corridors(false, *reserved);
              }
              if (static_cast<int>(paths.size()) < max_made && !out_of_budget()) corridors(false, grid);
            }
            if (!legal_only && static_cast<int>(paths.size()) < max_made && !out_of_budget()) {
              if (!options.plan_corridor_only) unrestricted(true);
              if (!options.plan_no_corridor && static_cast<int>(paths.size()) < max_made && !out_of_budget())
                corridors(true, grid);
            }
            stats.topology_connections += !realised.empty();
            stats.topology_classes += realised.size();
            if (paths.size() >= 3) ++stats.topology_three_candidates;
            continue;
          }

          std::vector<std::uint8_t> mask;
          bool have_corridor = false;
          if (!options.plan_no_corridor) {
            std::vector<int> csrc, ctgt;
            coarse_of_cells(cg, grid, src, csrc);
            coarse_of_cells(cg, grid, tgt, ctgt);
            CoarsePath cp;
            if (coarse_route(cg, csrc, ctgt, allowed_layers_for(c.net, options),
                             options.via_cost, cp)) {
              corridor_mask(cg, grid, cp, 1, mask);
              coarse_add_history(cg, cp.cells);
              have_corridor = true;
            }
          }

          const std::uint8_t base = allowed_layers_for(c.net, options);
          const std::uint8_t outer =
              static_cast<std::uint8_t>((1u << std::min(grid.L, 2)) - 1u);
          const std::uint8_t inner =
              grid.L > 2
                  ? static_cast<std::uint8_t>(((1u << (grid.L - 1)) - 1u) & ~0x03u)
                  : 0;
          struct Variant {
            std::uint8_t layers;
            bool corridor;
            bool rip;
            std::uint32_t via;
          };
          std::vector<Variant> variants;
          variants.push_back({base, have_corridor, false, options.via_cost});
          if (outer != base && (base & outer) != 0)
            variants.push_back({outer, have_corridor, false, options.via_cost * 2u});
          if (inner != 0 && (base & inner) != 0)
            variants.push_back({inner, have_corridor, false, options.via_cost * 2u});
          if (have_corridor) variants.push_back({base, false, false, options.via_cost});
          if (!legal_only) {
            variants.push_back({base, have_corridor, true, options.via_cost});
            // A destructive path often leaves the corridor the coarse planner
            // chose (it may cut through a neighbouring channel); keep one
            // full-board attempt so the corridor cannot hide that option.
            if (have_corridor) variants.push_back({base, false, true, options.via_cost});
          }

          int made = 0;
          int tried = 0, field_fail = 0, rip_fail = 0;
          for (const Variant& v : variants) {
            if (made >= options.plan_candidates || out_of_budget()) break;
            ++tried;
            CandidatePath cp;
            const std::uint8_t* amask =
                v.corridor && !mask.empty() ? mask.data() : nullptr;
            std::vector<std::uint32_t> rips, rip_nets;
            if (!make_with_repair(c.net, tgt, src, options.rip_pen, v.rip, v.via,
                                  v.layers, amask, 3, styles[c.net], cp, rips,
                                  rip_nets)) {
              ++field_fail;
              continue;
            }
            if (rips.size() > 3) {
              ++rip_fail;
              continue;
            }
            PlanCand pc;
            pc.net = c.net;
            pc.group = static_cast<int>(gi);
            pc.copper = std::move(cp.copper);
            pc.rips = std::move(rips);
            pc.rip_nets = std::move(rip_nets);
            pc.vias = cp.vias;
            cands.push_back(std::move(pc));
            ++made;
            ++stats.plan_candidates;
          }
          if (std::getenv("OPENPDA_PLAN_DEBUG"))
            std::fprintf(stderr,
                         "plan %s: corridor %d, variants %d, made %d (no path %d, "
                         "too many rips %d)\n",
                         board.net_names[c.net].c_str(), static_cast<int>(have_corridor), tried,
                         made, field_fail, rip_fail);
        }
        if (cands.empty()) {
          if (options.verbose) log("  plan: no candidate survived the exact scan");
          break;
        }

        // Pairwise conflicts: two candidates of different nets whose copper
        // violates the pair clearance may not be committed together.
        auto conflicts = [&](const PlanCand& x, const PlanCand& y) {
          if (x.net == y.net) return false;
          for (const auto& a : x.copper) {
            Rect ba = geom::bbox(a);
            if (options.plan_topology) ba.grow(query_reach(rules));
            for (const auto& b : y.copper) {
              if (options.plan_topology && !holes_clear(a, b, rules)) return true;
              if (!geom::shares_layer(a, b)) continue;
              if (!ba.overlaps(geom::bbox(b))) continue;
              if (!geom::clear_enough(a, b, needed_clearance(a, b, rules.clearance)))
                return true;
            }
          }
          return false;
        };

        SelectProblem sp;
        sp.lambda = std::max(0.0, options.plan_lambda);
        sp.mu = 0.02;
        sp.exact_nogoods = options.plan_topology;
        sp.shared_resources = options.plan_topology;
        if (options.plan_topology) sp.resource_cost = std::move(branch_costs);
        else sp.resource_cost.assign(board.items.size(), 1.0);
        for (const auto& pc : cands) {
          SelectCandidate sc;
          sc.group = pc.group;
          sc.value = 1.0;
          sc.vias = pc.vias;
          if (options.plan_topology) sc.uses = pc.branches;
          else {
            sc.uses.reserve(pc.rips.size());
            for (const auto r : pc.rips) sc.uses.push_back(static_cast<int>(r));
            std::sort(sc.uses.begin(), sc.uses.end());
          }
          sp.candidates.push_back(std::move(sc));
        }
        int conflict_pairs = 0;
        for (std::size_t i = 0; i < cands.size(); ++i)
          for (std::size_t j = i + 1; j < cands.size(); ++j) {
            if (options.plan_topology && cands[i].net != cands[j].net) ++stats.topology_cross_pairs;
            if (conflicts(cands[i], cands[j])) {
              ++conflict_pairs;
              sp.candidates[i].conflicts.push_back(static_cast<int>(j));
              sp.candidates[j].conflicts.push_back(static_cast<int>(i));
            }
          }
        stats.plan_conflicts += static_cast<std::uint64_t>(conflict_pairs);

        bool improved = false;
        const auto solve = [&] {
          auto res = select_candidates(sp);
          if (options.plan_topology && res.proven_optimal) ++stats.topology_exact_solves;
          return res;
        };
        SelectResult res = solve();
        stats.plan_objective = res.objective;
        std::vector<Item> best_outlet_board;
        std::tuple<int, int, OutletImpact, int, nm> best_outlet_rank;
        std::size_t ranked_paths = 0, ranked_rips = 0;
        double ranked_objective = 0;
        for (int attempt = 0; attempt < options.plan_cegar; ++attempt) {
          if (res.chosen.empty() || out_of_budget()) break;
          ++stats.plan_cegar;

          const std::vector<Item> before = board.items;
          const Score s0 = score_board_all();
          std::vector<std::uint32_t> rip_set;
          std::vector<std::uint32_t> victims;
          for (const int ci : res.chosen) {
            for (const auto r : cands[static_cast<std::size_t>(ci)].rips)
              if (std::find(rip_set.begin(), rip_set.end(), r) == rip_set.end())
                rip_set.push_back(r);
            for (const auto v : cands[static_cast<std::size_t>(ci)].rip_nets)
              if (std::find(victims.begin(), victims.end(), v) == victims.end())
                victims.push_back(v);
          }

          std::vector<Item> kept;
          kept.reserve(board.items.size() + 16);
          for (std::uint32_t i = 0; i < board.items.size(); ++i)
            if (std::find(rip_set.begin(), rip_set.end(), i) == rip_set.end())
              kept.push_back(board.items[i]);
          const std::size_t new_begin = kept.size();
          for (const int ci : res.chosen)
            for (const auto& it : cands[static_cast<std::size_t>(ci)].copper)
              kept.push_back(it);
          // The selector sees pairwise clearance conflicts, but not the
          // hole-to-hole rule and not a clearance that only the exact integer
          // predicate catches.  Reject the whole batch before mutating.
          bool batch_legal = true;
          for (std::size_t a = new_begin; a < kept.size() && batch_legal; ++a)
            for (std::size_t b = a + 1; b < kept.size(); ++b) {
              if (!holes_clear(kept[a], kept[b], rules)) {
                batch_legal = false;
                break;
              }
              if (kept[a].net == kept[b].net || !geom::shares_layer(kept[a], kept[b]))
                continue;
              if (!geom::clear_enough(kept[a], kept[b],
                                      needed_clearance(kept[a], kept[b], rules.clearance))) {
                batch_legal = false;
                break;
              }
            }
          if (!batch_legal) {
            if (options.verbose) log("  plan commit rejected: new copper conflicts");
            sp.nogoods.push_back(res.chosen);
            res = solve();
            continue;
          }
          board.items.swap(kept);
          build(grid, board.items, rules);
          index.build(board.items, 2 * NM_PER_MM);
          for (const auto n : selected) refresh_clusters(n);

          // Repair the displaced nets without ripping anything.  `revive`
          // cannot rebuild a net whose corridor the batch now occupies, so a
          // failure here is what feeds the nogood below.
          for (const auto v : victims) {
            for (int k = 0; k < 4 && open_of(v) > 0; ++k) {
              if (!repair_net(v, Rect{1, 1, 0, 0})) break;
              refresh_clusters(v);
            }
          }
          for (const auto n : selected) refresh_clusters(n);

          const Score s1 = score_board_all();
          // Strictly fewer open connections, not the lexicographic Score: a
          // batch that trades a connection for fewer vias is board churn, and
          // the later prune can turn it into a regression (measured: bare
          // 4-layer 44 -> 44 "kept" ended at 58 against 57 for the plain run).
          // A batch may never add clearance violations either.
          bool better = s1.open < s0.open && s1.violations <= s0.violations;
          OutletImpact outlet;
          if (better && options.plan_topology) {
            auto affected = victims;
            for (const int ci : res.chosen) affected.push_back(cands[ci].net);
            std::ranges::sort(affected);
            affected.erase(std::unique(affected.begin(), affected.end()), affected.end());
            Board original = board;
            original.items = before;
            bool joined = false;
            better = preserves_connections(original, board, rules, options, affected, &joined) &&
                     joined && valid_candidate_geometry(board, rules, options);
            if (better && options.protect_last_outlet) {
              outlet = nearby_outlet_impact(original, board, rules, options, affected);
              better = !outlet.blocked;
            }
          }
          if (options.verbose)
            log("  plan commit " + std::to_string(attempt) + ": " +
                std::to_string(res.chosen.size()) + " path(s), " +
                std::to_string(rip_set.size()) + " rip(s), open " +
                std::to_string(s0.open) + "->" + std::to_string(s1.open) +
                (better ? " (passes gates)" : " (rejected)"));
          if (better && !options.protect_last_outlet) {
            stats.plan_selected += res.chosen.size();
            stats.plan_ripped += rip_set.size();
            improved = true;
            break;
          }
          if (better) {
            const auto rank = std::tuple{s1.open, s1.violations, outlet, s1.vias, s1.length};
            if (best_outlet_board.empty() || rank < best_outlet_rank) {
              best_outlet_rank = rank;
              best_outlet_board = board.items;
              ranked_paths = res.chosen.size();
              ranked_rips = rip_set.size();
              ranked_objective = res.objective;
            }
          }

          board.items = before;
          build(grid, board.items, rules);
          index.build(board.items, 2 * NM_PER_MM);
          for (const auto n : selected) refresh_clusters(n);
          sp.nogoods.push_back(res.chosen);
          res = solve();
        }
        if (!best_outlet_board.empty()) {
          board.items = std::move(best_outlet_board);
          build(grid, board.items, rules);
          index.build(board.items, 2 * NM_PER_MM);
          for (const auto n : selected) refresh_clusters(n);
          stats.plan_selected += ranked_paths;
          stats.plan_ripped += ranked_rips;
          stats.plan_objective = ranked_objective;
          stats.topology_outlet_loss += std::get<2>(best_outlet_rank).lost;
          stats.topology_outlet_detour += std::get<2>(best_outlet_rank).extra_cost;
          improved = true;
        }
        if (improved) {
          ++accepted_rounds;
        } else {
          // Another round would regenerate the same candidates against the same
          // board; the residual is structural, not a search accident.
          break;
        }
      }
      if (options.verbose || accepted_rounds != 0)
        log("plan: " + std::to_string(accepted_rounds) + " round(s) accepted, " +
            std::to_string(stats.plan_candidates) + " candidate(s), " +
            std::to_string(stats.plan_conflicts) + " conflict(s), " +
            std::to_string(stats.plan_cegar) + " CEGAR solve(s)");
    }
  }
  // `plan_seconds` is the plan *stage* wall, measured from outside the
  // conditional: it includes the budget bookkeeping and the probe path, and a
  // skipped plan reports the real (tiny) cost of the check instead of a zero.
  stats.plan_seconds = seconds_since(t_plan_stage);

  // --- candidate-path packing --------------------------------------------
  // Every failing connection is a choice among several paths, and those paths
  // interfere with each other.  Committing them one at a time makes each commit
  // pay for the previous one; this stage generates several alternatives per
  // net, packs a mutually compatible subset, commits the whole set atomically
  // and only then repairs the nets it displaced.  Score-gated like every other
  // extra stage, so it cannot make the board worse.
  const auto t_pack = Clock::now();
  if (options.allow_rip && options.pack_candidates >= 2 && options.pack_rounds > 0) {
    const int per_net = std::clamp(options.pack_candidates, 2, 6);
    // Two candidates conflict when their copper footprints can touch; a cell
    // needs this many cells of free space around it.
    const int rad = static_cast<int>(std::ceil(
        (static_cast<double>(rules.track_width) / 2.0 +
         static_cast<double>(rules.clearance)) / static_cast<double>(grid.cell))) + 1;
    int closed_total = 0;
    for (int round = 0; round < options.pack_rounds; ++round) {
      if (Clock::now() > deadline) break;
      std::vector<std::uint32_t> failing;
      for (const auto n : selected)
        if (open_of(n) > 0) failing.push_back(n);
      std::stable_sort(failing.begin(), failing.end(),
                       [&](std::uint32_t a, std::uint32_t b) { return open_of(a) > open_of(b); });
      if (failing.empty()) break;
      if (static_cast<int>(failing.size()) > options.pack_nets)
        failing.resize(static_cast<std::size_t>(options.pack_nets));

      std::vector<CandidatePath> cands;
      std::vector<std::uint32_t> cand_net;
      // Diversity comes from the layer plan: one net may be better off on the
      // outer layers, another on the inner ones, and the via price changes how
      // much a path is willing to pay to switch.  Every alternative is a legal
      // path by construction; the packer decides which combination to commit.
      const std::uint8_t inner_mask =
          grid.L > 2 ? static_cast<std::uint8_t>(((1u << (grid.L - 1)) - 1u) & ~0x03u) : 0;
      for (const auto n : failing) {
        const std::uint8_t base = allowed_layers_for(n, options);
        struct Variant {
          std::uint32_t via;
          std::uint8_t layers;
        };
        std::vector<Variant> variants;
        variants.push_back({options.via_cost, base});
        variants.push_back({options.via_cost * 4u, static_cast<std::uint8_t>(base & 0x03u)});
        if (inner_mask != 0)
          variants.push_back(
              {options.via_cost * 4u, static_cast<std::uint8_t>(base & inner_mask)});
        variants.push_back({std::max<std::uint32_t>(1, options.via_cost / 4u), base});
        if (static_cast<int>(variants.size()) > per_net)
          variants.resize(static_cast<std::size_t>(per_net));
        for (const auto& v : variants) {
          if (v.layers == 0) continue;
          CandidatePath cp;
          // A huge rip price makes the field find the cheapest *legal* path
          // even when it is much longer than the shortest one.  The pass loop
          // never looks for that path: at rip_pen 600 it prefers tearing up a
          // short blocker over a 3 mm detour.  Candidates with clashes == 0 are
          // the ones that can be committed without damaging anything.
          if (make_candidate(grid, rules, options, index, board.items, n, options.rip_pen,
                             v.via, v.layers, allow_for(n), dirs_for(n), styles[n], cp)) {
            cands.push_back(std::move(cp));
            cand_net.push_back(n);
          }
        }
      }

      if (options.verbose)
        log("  pack: " + std::to_string(failing.size()) + " failing net(s), " +
            std::to_string(cands.size()) + " candidate(s)");
      if (cands.empty()) break;

      // Greedy compatible packing: shortest candidates first, one per net.
      std::vector<int> pack_order(cands.size());
      std::iota(pack_order.begin(), pack_order.end(), 0);
      std::stable_sort(pack_order.begin(), pack_order.end(), [&](int a, int b) {
        if (cands[a].clashes != cands[b].clashes)
          return cands[a].clashes < cands[b].clashes;
        return cands[a].cost < cands[b].cost;
      });
      const std::size_t pack_plane = static_cast<std::size_t>(grid.L) * grid.N;
      std::vector<std::int16_t> owner(pack_plane, -1);
      std::vector<char> net_used(board.net_names.size(), 0);
      std::vector<int> chosen;
      for (const int ci : pack_order) {
        if (net_used[cand_net[ci]]) continue;
        bool ok = true;
        for (const auto c : cands[ci].cells) {
          const int layer = c / grid.N, rem = c % grid.N;
          const int x = rem % grid.W, y = rem / grid.W;
          for (int dy = -rad; dy <= rad && ok; ++dy) {
            const int yy = y + dy;
            if (yy < 0 || yy >= grid.H) continue;
            for (int dx = -rad; dx <= rad; ++dx) {
              if (dx * dx + dy * dy > rad * rad) continue;
              const int xx = x + dx;
              if (xx < 0 || xx >= grid.W) continue;
              const std::size_t at = static_cast<std::size_t>(layer) * grid.N +
                                     static_cast<std::size_t>(yy) * grid.W + xx;
              if (owner[at] >= 0) {
                ok = false;
                break;
              }
            }
          }
          if (!ok) break;
        }
        if (!ok) continue;
        chosen.push_back(ci);
        net_used[cand_net[ci]] = 1;
        for (const auto c : cands[ci].cells) {
          const int layer = c / grid.N, rem = c % grid.N;
          const int x = rem % grid.W, y = rem / grid.W;
          for (int dy = -rad; dy <= rad; ++dy) {
            const int yy = y + dy;
            if (yy < 0 || yy >= grid.H) continue;
            for (int dx = -rad; dx <= rad; ++dx) {
              if (dx * dx + dy * dy > rad * rad) continue;
              const int xx = x + dx;
              if (xx < 0 || xx >= grid.W) continue;
              owner[static_cast<std::size_t>(layer) * grid.N +
                    static_cast<std::size_t>(yy) * grid.W + xx] = static_cast<std::int16_t>(ci);
            }
          }
        }
      }
      if (options.verbose)
        log("  pack: " + std::to_string(chosen.size()) + " packed candidate(s)");
      if (chosen.empty()) break;

      // Exact conflict scan for the whole set before touching the board.  A
      // candidate that cannot be made legal (its copper reaches a pad) is
      // dropped; the rest of the batch is still worth committing.
      const std::vector<Item> snap = board.items;
      const Score s0 = score_board_all();
      std::vector<std::uint32_t> rip_idx, victim_nets, pack_nearby;
      std::vector<int> final_chosen;
      for (const int ci : chosen) {
        std::vector<std::uint32_t> rips;
        bool bad = false;
        const std::uint32_t net_i = cand_net[ci];
        const std::uint8_t* limit = allow_for(net_i);
        // A candidate can change layers twice; its own vias must also satisfy
        // the drill rule.
        for (std::size_t a = 0; a < cands[ci].copper.size() && !bad; ++a)
          for (std::size_t b = a + 1; b < cands[ci].copper.size(); ++b)
            if (!holes_clear(cands[ci].copper[a], cands[ci].copper[b], rules)) {
              bad = true;
              break;
            }
        if (bad) continue;
        for (const auto& item : cands[ci].copper) {
          // Cell-exact region check: the field mask is a filter, not a proof
          // that a straight run between two allowed cells stays inside.
          if (!item_inside_mask(grid, item, limit)) {
            bad = true;
            if (options.verbose)
              log("  pack: dropped " + board.net_names[net_i] + " (outside --region)");
            break;
          }
          // Candidates chosen earlier in this same batch are not in the board
          // index yet, so check the batch against itself as well.
          for (const int cj : final_chosen) {
            for (const auto& other : cands[static_cast<std::size_t>(cj)].copper) {
              if (!holes_clear(item, other, rules)) {
                bad = true;
                break;
              }
              if (item.net == other.net || !geom::shares_layer(item, other)) continue;
              if (!geom::clear_enough(item, other,
                                      needed_clearance(item, other, rules.clearance))) {
                bad = true;
                break;
              }
            }
            if (bad) break;
          }
          if (bad) break;
          index.query(geom::bbox(item), query_reach(rules) + 50'000, pack_nearby);
          for (const auto oi : pack_nearby) {
            const Item& o = board.items[oi];
            if (!holes_clear(item, o, rules)) {
              bad = true;
              if (options.verbose)
                log("  pack: dropped " + board.net_names[net_i] +
                    " (hole-to-hole with " + board.net_names[o.net] + ")");
              break;
            }
            if (o.net == item.net || !geom::shares_layer(item, o)) continue;
            if (geom::clear_enough(item, o, needed_clearance(item, o, rules.clearance)))
              continue;
            if (!can_edit(o)) {
              bad = true;
              if (options.verbose)
                log("  pack: dropped " + board.net_names[net_i] +
                    " (hits fixed/no-net copper)");
              break;
            }
            if (std::find(rips.begin(), rips.end(), oi) == rips.end()) rips.push_back(oi);
          }
          if (bad) break;
        }
        if (bad) continue;
        final_chosen.push_back(ci);
        for (const auto r : rips)
          if (std::find(rip_idx.begin(), rip_idx.end(), r) == rip_idx.end())
            rip_idx.push_back(r);
      }
      if (final_chosen.empty()) break;

      std::vector<Item> kept;
      kept.reserve(board.items.size());
      for (std::uint32_t i = 0; i < board.items.size(); ++i) {
        if (std::find(rip_idx.begin(), rip_idx.end(), i) != rip_idx.end()) {
          const std::uint32_t vn = board.items[i].net;
          if (vn != 0 && std::find(victim_nets.begin(), victim_nets.end(), vn) ==
                             victim_nets.end())
            victim_nets.push_back(vn);
          continue;
        }
        kept.push_back(board.items[i]);
      }
      board.items.swap(kept);
      for (const int ci : final_chosen)
        for (const auto& item : cands[ci].copper) board.items.push_back(item);
      build(grid, board.items, rules);
      index.build(board.items, 2 * NM_PER_MM);
      for (const auto n : selected) refresh_clusters(n);

      const int mid = open_total_all();
      repair_rip_pen = options.allow_rip ? options.rip_pen : 1'000u;
      // Honour the caller's repair policy.  The old `*2` / `max(2, depth)`
      // overrides silently ignored `--repair-budget` and `--repair-depth 0/1`.
      revive_budget = std::max(1, options.repair_budget);
      for (const auto v : victim_nets)
        (void)revive(v, options.repair_depth, Rect{1, 1, 0, 0});
      for (const auto n : selected) refresh_clusters(n);

      const Score s1 = score_board_all();
      if (options.verbose)
        log("  pack round " + std::to_string(round) + ": " + std::to_string(cands.size()) +
            " candidate(s), " + std::to_string(final_chosen.size()) + " committed, " +
            std::to_string(rip_idx.size()) + " item(s) ripped, open " +
            std::to_string(s0.open) + "->" + std::to_string(mid) + " (after rip+add) ->" +
            std::to_string(s1.open) + (s1 < s0 ? " (kept)" : " (rolled back)"));
      if (s1.open < s0.open && s1.violations <= s0.violations) {
        closed_total += s0.open - s1.open;
      } else {
        board.items = snap;
        build(grid, board.items, rules);
        index.build(board.items, 2 * NM_PER_MM);
        for (const auto n : selected) refresh_clusters(n);
        break;
      }
    }
    log("pack: closed " + std::to_string(closed_total) + " connection(s)");
  }
  stats.pack_seconds += seconds_since(t_pack);

  // Window rip-up and reroute for the last-mile opens.  The survey's diagnosis
  // was that ~12 of the residual connections close when their net does not have
  // to compete, so this gives each one a private window: rip the blockers inside
  // bbox + 2 mm, repair the net, revive every victim recursively, and keep the
  // result only when `score_board()` improves.  Nothing else can be damaged: the
  // snapshot restores the exact previous board on failure.
  const auto t_window_repair = Clock::now();
  if (options.window_repair) {
    std::vector<std::uint32_t> failing;
    for (const auto n : selected)
      if (open_of(n) > 0) failing.push_back(n);
    std::stable_sort(failing.begin(), failing.end(),
                     [&](std::uint32_t a, std::uint32_t b) { return open_of(a) > open_of(b); });
    log("window repair sweep: " + std::to_string(failing.size()) + " net(s) with opens, total " +
        std::to_string(open_total()));
    // The pass loop left this at rip_pen * pass (1800 by pass 3), which makes
    // every repair refuse to rip.  Reset to the base price for the sweep.
    repair_rip_pen = options.allow_rip ? options.rip_pen : 1000u;
    int budget = options.repair_budget > 0 ? options.repair_budget : 12;
    int closed = 0;
    auto restore = [&](const std::vector<Item>& snap) {
      board.items = snap;
      build(grid, board.items, rules);
      index.build(board.items, 2 * NM_PER_MM);
      for (const auto n : selected) refresh_clusters(n);
    };
    for (const auto n : failing) {
      if (budget-- <= 0 || Clock::now() > deadline) break;
      if (open_of(n) == 0) continue;
      const Rect b = net_bbox(board, n);
      // NTHU grows the congested region on failure.  A fixed 5 mm window could
      // not host the victims' detours (every attempt was rolled back), so the
      // window doubles until it covers the board.
      const nm base = std::max<nm>(5 * NM_PER_MM, std::max(b.width(), b.height()) / 3);
      const nm margins[] = {base, base * 2, base * 4, 0};  // 0 = whole board
      for (const nm margin : margins) {
        const Rect win =
            margin > 0 ? Rect{b.x0 - margin, b.y0 - margin, b.x1 + margin, b.y1 + margin}
                       : Rect{1, 1, 0, 0};
        const std::vector<Item> snap = board.items;
        const Score s0 = score_board_all();
        const int before_n = open_of(n);
        revive_budget = std::max(1, options.repair_budget);
        // `repair_net` reports success only when the whole net becomes one
        // cluster; a net with three clusters can still make real progress, so
        // the gate here is "open count went down".
        std::vector<std::uint32_t> victims;
        const bool repaired = repair_net(n, win, options.allow_rip, &victims);
        refresh_all();
        bool ok = repaired || open_of(n) < before_n;
        if (ok) {
          for (const auto v : victims)
            if (!revive(v, options.repair_depth, win)) { ok = false; break; }
        }
        const Score s1 = score_board_all();
        if (ok && s1.open < s0.open && s1.violations <= s0.violations) {
          closed += before_n - open_of(n);
          if (options.verbose)
            log("  window repair: net " + board.net_names[n] + " " +
                std::to_string(before_n) + "->" + std::to_string(open_of(n)) + " open");
          break;
        }
        restore(snap);
      }
    }
    if (closed != 0) {
      index.build(board.items, 2 * NM_PER_MM);
      for (const auto n : selected) refresh_clusters(n);
      if (options.verbose)
        log("window repair: closed " + std::to_string(closed) + " connection(s)");
    }
  }
  stats.window_repair_seconds += seconds_since(t_window_repair);

  // --- global re-planning: net-level ruin & recreate ----------------------
  // A local window cannot host the detours an opened net needs (measured: every
  // window-repair attempt rolled back, even with the whole board as the window),
  // so the ruin step is net-level: delete the non-legacy copper of every net
  // occupying one failing connection's neighbourhood, then let `route()` rebuild
  // them together -- seed net first, rest of the board fixed.  Accepted only on
  // a strict score improvement, so this cannot regress a board.
  const auto t_lns = Clock::now();
  if (options.lns_rounds > 0 && !options.no_lns) {
    RouteOptions sub = options;
    sub.no_lns = true;
    sub.lns_rounds = 0;
    sub.window_repair = false;
    sub.fanout = false;
    sub.pack_candidates = 0;
    sub.stitch = false;
    sub.max_passes = 6;
    sub.cycles = 1;
    sub.plan_rounds = 0;
    const double lns_used = seconds_since(t_start);
    sub.time_budget_s = std::max(5.0, options.time_budget_s - lns_used);
    sub.stagnant_limit = 2;
    sub.verbose = false;
    sub.log = nullptr;
    auto selectable = [&](std::uint32_t n) {
      return options.phase == "gnd" ? n == gnd : n != gnd;
    };
    int accepted = 0;
    for (int round = 0; round < options.lns_rounds; ++round) {
      if (Clock::now() > deadline) break;
      std::vector<std::uint32_t> failing;
      for (const auto n : selected)
        if (open_of(n) > 0) failing.push_back(n);
      if (failing.empty()) break;
      const std::uint32_t seed = failing[static_cast<std::size_t>(round) % failing.size()];

      // Region: the closest *items* of the two closest clusters, i.e. the
      // connection that is actually failing.  Using cluster bounding boxes
      // would select the whole board for a power net (a cluster of pads spread
      // across it has a board-sized box) and ruin hundreds of tracks.
      Rect region = net_bbox(board, seed);
      {
        const auto groups = clusters_of(index, seed);
        double best_d = 1e30;
        Rect best{1, 1, 0, 0};
        for (std::size_t a = 0; a < groups.size(); ++a) {
          for (std::size_t b = a + 1; b < groups.size(); ++b) {
            for (const auto ia : groups[a]) {
              const Rect ra = geom::bbox(board.items[ia]);
              for (const auto ib : groups[b]) {
                const Rect rb = geom::bbox(board.items[ib]);
                const double dx =
                    static_cast<double>(std::max<nm>({ra.x0 - rb.x1, rb.x0 - ra.x1, 0}));
                const double dy =
                    static_cast<double>(std::max<nm>({ra.y0 - rb.y1, rb.y0 - ra.y1, 0}));
                const double d2 = dx * dx + dy * dy;
                if (d2 < best_d) {
                  best_d = d2;
                  best = Rect{std::min(ra.x0, rb.x0), std::min(ra.y0, rb.y0),
                              std::max(ra.x1, rb.x1), std::max(ra.y1, rb.y1)};
                }
              }
            }
          }
        }
        if (best.valid()) region = best;
      }
      region.grow(3 * NM_PER_MM / 2);

      // Ruin set: the seed plus the few nearest nets with copper in the region.
      // Size matters more than reach: a 10-net ruin loses more connections than
      // the repair can rebuild (measured), while a 5-net ruin stays recoverable.
      std::vector<std::uint32_t> ruin{seed};
      {
        const Pt centre{(region.x0 + region.x1) / 2, (region.y0 + region.y1) / 2};
        std::vector<std::pair<double, std::uint32_t>> cand;
        for (const auto& it : board.items) {
          if (it.net == 0 || it.net == seed || !selectable(it.net)) continue;
          const Rect b = geom::bbox(it);
          if (!b.overlaps(region)) continue;
          const double dx = static_cast<double>(
              std::max<nm>({b.x0 - centre.x, centre.x - b.x1, 0}));
          const double dy = static_cast<double>(
              std::max<nm>({b.y0 - centre.y, centre.y - b.y1, 0}));
          cand.emplace_back(std::hypot(dx, dy), it.net);
        }
        std::sort(cand.begin(), cand.end());
        for (const auto& [d, n] : cand) {
          if (std::find(ruin.begin(), ruin.end(), n) != ruin.end()) continue;
          ruin.push_back(n);
          if (ruin.size() >= 6) break;
        }
      }

      const std::vector<Item> snap = board.items;
      const Score s0 = score_board_all();
      std::vector<Item> kept;
      kept.reserve(board.items.size());
      int removed = 0;
      for (const auto& it : board.items) {
        const bool in_ruin = std::find(ruin.begin(), ruin.end(), it.net) != ruin.end();
        // `legacy` only means "was already on the input board"; the ruin set is
        // exactly the copper this round is allowed to re-plan, so it has to be
        // rippable even when the input was routed.  Pads and other nets stay.
        if (in_ruin && can_edit(it) && geom::bbox(it).overlaps(region)) {
          ++removed;
          continue;
        }
        kept.push_back(it);
      }
      board.items.swap(kept);
      build(grid, board.items, rules);
      index.build(board.items, 2 * NM_PER_MM);
      for (const auto n : ruin) refresh_clusters(n);

      sub.only_nets.clear();
      for (const auto n : ruin) sub.only_nets.push_back(board.net_names[n]);
      sub.first_nets.assign(1, seed);
      sub.plan_probe_out.clear();  // a nested probe would overwrite the outer report
      bool nested_failed = false;
      try {
        (void)route(board, rules, sub);
      } catch (const std::exception& e) {
        nested_failed = true;
        if (options.verbose) log(std::string("  lns round stopped: ") + e.what());
      }
      // The nested call grows (and may reallocate) `board.items`, so the outer
      // index and grid are stale pointers and stale copper by now.
      index.build(board.items, 2 * NM_PER_MM);
      build(grid, board.items, rules);
      for (const auto n : selected) refresh_clusters(n);
      if (nested_failed) {
        board.items = snap;
        index.build(board.items, 2 * NM_PER_MM);
        build(grid, board.items, rules);
        for (const auto n : selected) refresh_clusters(n);
        continue;
      }

      const Score s1 = score_board_all();
      if (options.verbose)
        log("  lns round " + std::to_string(round) + ": net " + board.net_names[seed] +
            ", ruin " + std::to_string(ruin.size()) + " net(s), removed " +
            std::to_string(removed) + " item(s), open " + std::to_string(s0.open) + "->" +
            std::to_string(s1.open) + (s1 < s0 ? " (kept)" : " (rolled back)"));
      if (s1.open < s0.open && s1.violations <= s0.violations) {
        ++accepted;
        if (options.verbose)
          log("  lns: net " + board.net_names[seed] + ", ruin " + std::to_string(ruin.size()) +
              " net(s), removed " + std::to_string(removed) + " item(s), open " +
              std::to_string(s0.open) + "->" + std::to_string(s1.open));
      } else {
        board.items = snap;
        build(grid, board.items, rules);
        index.build(board.items, 2 * NM_PER_MM);
        for (const auto n : selected) refresh_clusters(n);
      }
    }
    log("lns: " + std::to_string(accepted) + " of " + std::to_string(options.lns_rounds) +
        " round(s) accepted");
  }
  stats.lns_seconds += seconds_since(t_lns);

  // Dead-copper cleanup, ported from the Python reference's `prune`: a rip that
  // used `cut_clear` can leave a stub whose far end touches nothing, and an
  // idle via that changes no layer.  Both are real DRC `track_dangling` /
  // `via_dangling` findings, so they are removed (or trimmed back to the last
  // attachment point) before the board is reported.
  // Prune and the remaining connectivity checks read item geometry and zone
  // membership. They only need the dimensions and pitch of this grid.
  // Each subsequent routing cycle constructs its own occupancy planes.
  auto prune_dead = [&](bool per_net_prune) {
    // The per-net gate is the one that can remove dangling copper without
    // throwing away every other net's cleanup.  It is restricted to the last
    // cycle while routing: a later `route()` may still use a dead-looking stub
    // as a target, and the all-or-nothing gate measured better there.
    refresh_all();
    const std::vector<Item> prune_snapshot = board.items;
    // Always keep the per-net baseline: the final all-or-nothing gate needs to
    // name the net that got worse, and the per-net gate uses the same vector.
    const std::vector<int> prune_before_by_net = open_by_net();
    int prune_before = 0;
    for (std::size_t n = 1; n < prune_before_by_net.size(); ++n)
      prune_before += prune_before_by_net[n];
    constexpr double kEps = 0.0;          // real overlap only: KiCad is exact
    constexpr double kMinStub = 20'000.0; // 0.02 mm: shorter than this is dead
    auto island_here = [&](std::uint32_t n, int layer, Pt p) -> bool {
      if (zone_grid.empty() || options.zones.empty()) return false;
      const int x = static_cast<int>(p.x / grid.cell);
      const int y = static_cast<int>(p.y / grid.cell);
      if (x < 0 || y < 0 || x >= grid.W || y >= grid.H) return false;
      const std::uint16_t id =
          zone_grid[static_cast<std::size_t>(layer) * grid.N +
                    static_cast<std::size_t>(y) * grid.W + static_cast<std::size_t>(x)];
      if (id == 0 || id > options.zones.size()) return false;
      const ZoneIsland& z = options.zones[id - 1];
      if (z.keepout || z.net != n) return false;
      return true;
    };

    // The prune gate.  `clusters_of` cannot see a pour, so it cannot tell that
    // removing a via removed a pad's only path to a plane.  The signature below
    // adds the same-net islands as nodes and records, for every pad, the pads
    // and islands it can reach.  A removal is accepted only when that signature
    // does not change; anything else is kept and the local scan tries again
    // next round.
    const auto links = island_links(options.zones);
    std::size_t blocked_by_gate = 0;

    // A whole connected component with no pad and no same-net pour is dead
    // copper even when every joint in it is attached: a chain of tracks and
    // vias that reaches nothing is locally held at both ends and the per-item
    // scan can never take it apart.  Removing the whole component is safe by
    // construction (the reach signature only contains pad groups) and it is
    // what removes a genuinely isolated single-layer via.  Only the final /
    // post-refill prune does this; routing still wants its dead-looking stubs
    // as targets.
    if (per_net_prune) {
      std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> orphans;
      orphans.reserve(board.net_names.size());
      for (std::uint32_t i = 0; i < board.items.size(); ++i)
        if (board.items[i].net != 0) orphans[board.items[i].net].push_back(i);
      std::vector<char> drop(board.items.size(), 0);
      std::size_t removed = 0;
      std::vector<Item> net_items;
      for (const auto& [net, list] : orphans) {
        net_items.clear();
        net_items.reserve(list.size());
        for (const std::uint32_t i : list) net_items.push_back(board.items[i]);
        const ReachModel model =
            reach_model(grid, zone_grid, options.zones, links, net_items, net);
        for (const ReachGroup& rg : model.zones) {
          if (!rg.pads.empty() || !rg.islands.empty()) continue;
          for (const std::uint32_t m : rg.members) {
            const std::uint32_t board_i = list[m];
            if (!can_edit(board.items[board_i])) continue;
            drop[board_i] = 1;
            ++removed;
          }
        }
      }
      if (removed != 0) {
        std::vector<Item> kept;
        kept.reserve(board.items.size() - removed);
        for (std::uint32_t i = 0; i < board.items.size(); ++i)
          if (!drop[i]) kept.push_back(board.items[i]);
        board.items.swap(kept);
        index.build(board.items, 2 * NM_PER_MM);

        refresh_all();
        stats.pruned += static_cast<std::uint64_t>(removed);
        if (options.verbose)
          log("prune: removed " + std::to_string(removed) +
              " item(s) in pad-less, plane-less islands");
      }
    }

    // Accepted copper of one net during a scan round.  `board.items` is only
    // swapped at the end of the round, so the gate needs its own copy to score
    // a candidate before committing it.
    struct NetState {
      std::vector<Item> items;
      std::vector<char> alive;
      std::vector<ReachGroup> copper_groups;
      std::vector<ReachGroup> zone_groups;
      std::vector<int> copper_group_of;  ///< item slot -> copper group
      std::vector<int> zone_group_of;    ///< item slot -> zone group
      ReachSignature copper_sig;
      ReachSignature zone_sig;
      std::optional<PruneReachGraph> graph;
      bool graph_attempted = false;
      bool snapshot_current = false;
      bool ready = false;
    };

    std::unordered_set<std::uint32_t> changed_nets, previous;
    std::unordered_map<std::uint32_t, std::size_t> previous_rejections;
    for (int round = 0; round < 8; ++round) {
      if (Clock::now() > deadline) break;
      previous.swap(changed_nets);
      changed_nets.clear();
      // Each contact and reach signature is local to one net. An unchanged
      // net would repeat the same scan, including the same rejected edits.
      for (auto& [net, count] : previous_rejections) {
        if (!previous.contains(net)) blocked_by_gate += count;
        else count = 0;
      }
      const auto active = [&](std::uint32_t net) { return round == 0 || previous.contains(net); };
      int changed = 0;
      std::vector<Item> kept;
      kept.reserve(board.items.size());
      // Keep board order within each active net for the connectivity gate.
      std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> by_net;
      by_net.reserve(board.net_names.size());
      for (std::uint32_t i = 0; i < board.items.size(); ++i) {
        const std::uint32_t n = board.items[i].net;
        if (n != 0 && active(n)) by_net[n].push_back(i);
      }
      std::unordered_map<std::uint32_t, NetState> state;
      state.reserve(by_net.size());
      std::vector<int> slot_of(board.items.size(), -1);
      for (const auto& [net, list] : by_net) {
        NetState& st = state[net];
        st.items.reserve(list.size());
        st.alive.assign(list.size(), 1);
        for (std::size_t k = 0; k < list.size(); ++k) {
          slot_of[list[k]] = static_cast<int>(k);
          st.items.push_back(board.items[list[k]]);
        }
      }
      // The cold oracle compresses live slots. Remap both member and pad
      // indices before comparing models against the stable-slot working copy.
      auto cold_model = [&](NetState& st) {
        std::vector<Item> live;
        std::vector<std::uint32_t> slots;
        live.reserve(st.items.size());
        slots.reserve(st.items.size());
        for (std::uint32_t i = 0; i < st.items.size(); ++i) {
          if (!st.alive[i]) continue;
          live.push_back(st.items[i]);
          slots.push_back(i);
        }
        auto model = reach_model(grid, zone_grid, options.zones, links, live, st.items.front().net);
        for (auto* groups : {&model.copper, &model.zones}) {
          for (auto& group : *groups) {
            for (auto& m : group.members) m = slots[m];
            for (auto& p : group.pads) p = slots[p];
          }
        }
        return model;
      };
      // If a trial projection cannot allocate its optional workspace, drop
      // the snapshot and compare the entire compact original model.
      auto project = [&](NetState& st, bool& local, int zone) {
        if (st.graph) {
          try {
            const auto scope = local ? std::span<const std::uint32_t>(st.zone_groups[zone].members)
                                     : st.graph->slots();
            return st.graph->project(st.items, st.alive, scope, options.zones.size(), links);
          } catch (const std::bad_alloc&) {
            st.graph.reset();
          }
        }
        local = false;
        return cold_model(st);
      };
      auto ensure = [&](NetState& st) {
        if (st.ready) return;
        if (!st.graph_attempted) {
          st.graph_attempted = true;
          try {
            st.graph.emplace();
            if (!st.graph->build(grid, zone_grid, options.zones, st.items)) st.graph.reset();
          } catch (const std::bad_alloc&) {
            st.graph.reset();
          }
        }
        bool local = false;
        auto model = project(st, local, -1);
        st.copper_groups = std::move(model.copper);
        st.zone_groups = std::move(model.zones);
        st.copper_sig = signature_of_groups(st.copper_groups, st.items);
        st.zone_sig = signature_of_groups(st.zone_groups, st.items);
        st.copper_group_of.assign(st.items.size(), -1);
        st.zone_group_of.assign(st.items.size(), -1);
        for (std::uint32_t gi = 0; gi < st.copper_groups.size(); ++gi)
          for (auto i : st.copper_groups[gi].members) st.copper_group_of[i] = gi;
        for (std::uint32_t gi = 0; gi < st.zone_groups.size(); ++gi)
          for (auto i : st.zone_groups[gi].members) st.zone_group_of[i] = gi;
        st.ready = true;
        st.snapshot_current = true;
      };
      auto accept_change = [&](std::uint32_t board_slot, const Item& it, const Item* piece) {
        if (it.net == 0) return true;
        const auto position = state.find(it.net);
        if (position == state.end() || slot_of[board_slot] < 0) return true;
        auto& st = position->second;
        const auto slot = static_cast<std::uint32_t>(slot_of[board_slot]);
        ensure(st);
        const int zone = st.zone_group_of[slot], copper = st.copper_group_of[slot];
        // Preserve the original predicate, including its saved view after an
        // ungated edit. Such an edit forces the next gated comparison global.
        const bool gate = copper < 0 || zone < 0 || st.copper_groups[copper].pads.size() >= 2 ||
            (!st.copper_groups[copper].pads.empty() && !st.zone_groups[zone].islands.empty());
        bool local = gate && st.graph && zone >= 0 && st.snapshot_current;
        PruneReachGraph::Incidence change;
        const auto exchange = [&] {
          try {
            st.graph->exchange(slot, change);
          } catch (const std::bad_alloc&) {
            st.graph.reset();
            local = false;
          }
        };
        if (piece && st.graph) {
          try {
            if (st.graph->prepare_trim(grid, zone_grid, options.zones, st.items,
                                       st.alive, slot, *piece, change)) {
              local = local && st.graph->local_trim(slot, change, st.zone_group_of);
              exchange();
            } else {
              st.graph.reset();
              local = false;
            }
          } catch (const std::bad_alloc&) {
            st.graph.reset();
            local = false;
          }
        }
        const Item previous = st.items[slot];
        if (piece) st.items[slot] = *piece;
        else st.alive[slot] = 0;

        bool accepted = true;
        if (gate) {
          const auto after = project(st, local, zone);
          if (local) {
            // All other zones and their copper groups survive this trial.
            std::vector<ReachGroup> old_copper;
            for (const auto& group : st.copper_groups)
              if (!group.pads.empty() && st.zone_group_of[group.members.front()] == zone)
                old_copper.push_back(group);
            accepted = signature_of_groups(old_copper, st.items) == signature_of_groups(after.copper, st.items) &&
                signature_of_groups(std::span(st.zone_groups).subspan(zone, 1), st.items) ==
                    signature_of_groups(after.zones, st.items);
          } else {
            accepted = st.copper_sig == signature_of_groups(after.copper, st.items) &&
                       st.zone_sig == signature_of_groups(after.zones, st.items);
          }
        }
        if (!accepted) {
          if (piece) {
            st.items[slot] = previous;
            if (st.graph) exchange();
          } else {
            st.alive[slot] = 1;
          }
          ++previous_rejections[it.net];
          ++blocked_by_gate;
          return false;
        }
        if (gate) st.ready = false;
        st.snapshot_current = false;
        return true;
      };


      std::vector<Rect> boxes;
      boxes.reserve(board.items.size());
      for (const Item& item : board.items) boxes.push_back(geom::bbox(item));
      std::vector<std::uint32_t> nearby;
      static const std::vector<std::uint32_t> kNoItems;
      for (std::uint32_t i = 0; i < board.items.size(); ++i) {
        const Item it = board.items[i];
        // Every net, not just the phase's: the stubs a GND rip leaves in a signal
        // net are exactly what DRC then reports, and pruning is connectivity
        // neutral by construction (a piece is only removed when nothing holds
        // it, and only trimmed back to a real attachment).
        if (!can_edit(it) || !active(it.net)) {
          kept.push_back(it);
          continue;
        }
        const auto net_items = by_net.find(it.net);
        const auto& group = net_items == by_net.end() ? kNoItems : net_items->second;
        const bool spatial = group.size() > 48;
        // The joint test accepts anchors up to one nanometre outside copper.
        if (spatial) index.query(boxes[i], 1, nearby);
        const auto& near = spatial ? nearby : group;

        if (it.kind == Kind::Via) {
          // An "idle" via holds fewer than two same-net contacts (or a pour
          // island) and therefore joins nothing.  Measured on the stripped
          // board, dropping them cut KiCad's unconnected 139 -> 123 and its
          // total violations 216 -> 179 (track_dangling rose 73 -> 118, but
          // via_dangling fell 117 -> 35).  Both counters moved the right way,
          // so removal is kept.
          // A via is useful only when it joins copper on at least two distinct
          // layers.  Counting touching items is not enough: two tracks on F.Cu
          // that both stop at the via rim hold two items but the via itself is
          // single-ended, which is exactly KiCad's `via_dangling`.  A pour island
          // counts as a contact on its own layer.
          std::uint8_t contact = 0;
          for (const auto oi : near) {
            const Item& o = board.items[oi];
            if (oi == i || o.net != it.net) continue;
            if (geom::touches(it, o)) {
              contact |= o.layer_mask;
              if (std::popcount(contact) >= 2) break;
            }
          }
          // Every copper layer, not just F/B: on a four-layer board a via may
          // hold on an inner pour only, and the old check removed it.
          for (int layer = 0; layer < grid.L; ++layer)
            if (island_here(it.net, layer, it.a)) contact |= (1u << layer);
          if (std::popcount(contact) < 2) {
            // Two same-layer pieces can still meet only through this via, and
            // the via can be a pad's only link to a plane.  The signature gate
            // keeps it in either case.
            if (accept_change(i, it, nullptr)) {
              changed_nets.insert(it.net);
              ++changed;
              continue;
            }
          }
          kept.push_back(it);
          continue;
        }

        const int layer = first_layer(it.layer_mask);
        const double dx = static_cast<double>(it.b.x - it.a.x);
        const double dy = static_cast<double>(it.b.y - it.a.y);
        const double l2 = dx * dx + dy * dy;
        if (l2 <= 1.0) {
          if (accept_change(i, it, nullptr)) {
            changed_nets.insert(it.net);
            ++changed;
            continue;
          }
          kept.push_back(it);
          continue;
        }

        double t0 = 1.0, t1 = 0.0;
        const auto attach = [&](double t) {
          t0 = std::min(t0, t);
          t1 = std::max(t1, t);
        };
        for (const auto& [p, t] : {std::pair<Pt, double>{it.a, 0.0},
                                   std::pair<Pt, double>{it.b, 1.0}}) {
          if (island_here(it.net, layer, p)) {
            attach(t);
            continue;
          }
          for (const auto oi : near) {
            const Item& o = board.items[oi];
            if (oi == i || o.net != it.net || !o.on_layer(layer)) continue;
            // `touches` is the geometric joint test; a pad/via centre counts
            // because its copper reaches the point.
            const Rect& b = boxes[oi];
            if (p.x < b.x0 || p.x > b.x1 || p.y < b.y0 || p.y > b.y1) continue;
            if (geom::point_distance(o, p) <= kEps) {
              attach(t);
              break;
            }
          }
        }
        // A piece is attached where same-net copper actually overlaps it, not
        // only where a centreline endpoint lands on its centreline.  Projecting
        // the other item's endpoints covers a crossing (neither endpoint is on
        // this segment), a T-joint and a parallel overlap; `touches` already
        // includes both copper radii, so a track that only meets this one at its
        // rim still counts.
        if (t0 == 0.0 && t1 == 1.0 && std::sqrt(l2) >= kMinStub) {
          kept.push_back(it);
          continue;
        }
        const Rect mine = boxes[i];
        const auto add_projection = [&](Pt q) {
          attach(std::clamp(
              (static_cast<double>(q.x - it.a.x) * dx +
               static_cast<double>(q.y - it.a.y) * dy) / l2,
              0.0, 1.0));
        };
        for (const auto oi : near) {
          const Item& o = board.items[oi];
          if (oi == i || o.net != it.net || !o.on_layer(layer)) continue;
          if (!boxes[oi].overlaps(mine)) continue;
          // `touches` only checks anchor points; two segments crossing in their
          // middles need the exact segment distance as well.
          bool copper_touch = geom::touches(it, o);
          if (!copper_touch && it.kind == Kind::Segment && o.kind == Kind::Segment)
            copper_touch = geom::clearance(it, o) <= 0.0;
          if (!copper_touch) continue;
          add_projection(o.a);
          if (o.kind == Kind::Segment) add_projection(o.b);
        }

        if (t0 > t1) {
          if (accept_change(i, it, nullptr)) {
            changed_nets.insert(it.net);
            ++changed;
            continue;
          }
          kept.push_back(it);
          continue;
        }
        if ((t1 - t0) * std::sqrt(l2) < kMinStub) {
          if (accept_change(i, it, nullptr)) {
            changed_nets.insert(it.net);
            ++changed;
            continue;
          }
          kept.push_back(it);
          continue;
        }
        if (t0 > 1e-6 || t1 < 1.0 - 1e-6) {
          Item piece = it;
          piece.a = Pt{it.a.x + static_cast<nm>(std::llround(dx * t0)),
                       it.a.y + static_cast<nm>(std::llround(dy * t0))};
          piece.b = Pt{it.a.x + static_cast<nm>(std::llround(dx * t1)),
                       it.a.y + static_cast<nm>(std::llround(dy * t1))};
          piece.replaces = it.uid ? it.uid : it.replaces;
          piece.uid = 0;
          if (accept_change(i, it, &piece)) {
            kept.push_back(piece);
            changed_nets.insert(it.net);
            ++changed;
            continue;
          }
          kept.push_back(it);
          continue;
        }
        kept.push_back(it);
      }
      if (changed == 0) break;
      stats.pruned += static_cast<std::uint64_t>(changed);
      board.items.swap(kept);
      index.build(board.items, 2 * NM_PER_MM);

    }
    if (stats.pruned != 0 && options.verbose)
      log("prune: removed or trimmed " + std::to_string(stats.pruned) + " dead item(s)");
    if (blocked_by_gate != 0 && options.verbose)
      log("prune: reach gate kept " + std::to_string(blocked_by_gate) +
          " piece(s) whose removal would have cut a pad or plane path");
    refresh_all();
    if (per_net_prune) {
      const std::vector<int> prune_after_by_net = open_by_net();
      std::vector<std::uint32_t> worse_nets;
      for (std::size_t n = 1; n < prune_after_by_net.size(); ++n)
        if (prune_after_by_net[n] > prune_before_by_net[n])
          worse_nets.push_back(static_cast<std::uint32_t>(n));
      if (!worse_nets.empty()) {
        // Do not throw away every good removal because one net's piece turned
        // out to be a bridge.  Restore only the nets that got worse, then leave
        // the cleaned copper of every other net in place.
        std::vector<Item> merged;
        merged.reserve(board.items.size() + prune_snapshot.size());
        for (const Item& it : board.items)
          if (std::find(worse_nets.begin(), worse_nets.end(), it.net) == worse_nets.end())
            merged.push_back(it);
        for (const Item& it : prune_snapshot)
          if (std::find(worse_nets.begin(), worse_nets.end(), it.net) != worse_nets.end())
            merged.push_back(it);
        board.items.swap(merged);
        index.build(board.items, 2 * NM_PER_MM);

        refresh_all();
        log("prune: restored " + std::to_string(worse_nets.size()) +
            " net(s) whose copper was load-bearing");
      }
    }
    const std::vector<int> after_by_net = open_by_net();
    int after_total = 0;
    for (std::size_t n = 1; n < after_by_net.size(); ++n) after_total += after_by_net[n];
    if (after_total > prune_before) {
      for (std::size_t n = 1; n < after_by_net.size(); ++n)
        if (after_by_net[n] > prune_before_by_net[n])
          log("prune: net " + board.net_names[n] + " opened " +
              std::to_string(prune_before_by_net[n]) + " -> " +
              std::to_string(after_by_net[n]));
      board.items = prune_snapshot;
      index.build(board.items, 2 * NM_PER_MM);

      refresh_all();
      stats.pruned = 0;
      log("prune: reverted, it opened " + std::to_string(after_total - prune_before) +
          " connection(s)");
    }
  };

  const auto t_prune = Clock::now();
  if (options.prune) prune_dead(options.cycles <= 1);
  stats.prune_seconds += seconds_since(t_prune);

  // --- outer passes -> prune -> passes cycles ----------------------------
  // One `route()` stops at the stagnation limit and then prunes.  The pruned
  // board is a different instance, and the manual chain measured that routing
  // it again is worth 57 -> 44 -> 32 -> 27 on the four-layer board.  Each
  // cycle is kept only when it strictly reduces the open count.
  const auto t_cycles = Clock::now();
  if (options.cycles > 1) {
    const double used = seconds_since(t_start);
    if (used + 5.0 <= options.time_budget_s) {
      const std::vector<Item> snap = board.items;
      const Score before = score_board_all();
      RouteOptions sub = options;
      sub.cycles = options.cycles - 1;
      sub.fanout = false;  // the stubs are already on the board
      sub.time_budget_s = std::max(5.0, options.time_budget_s - used);
      sub.verbose = false;
      sub.log = nullptr;
      RouteStats sub_stats;
      bool failed = false;
      try {
        sub_stats = route(board, rules, sub);
      } catch (const std::exception& e) {
        failed = true;
        log(std::string("cycle stopped: ") + e.what());
      }
      // Reindex the nested cycle's geometry before comparing the two boards.
      index.build(board.items, 2 * NM_PER_MM);

      for (const auto n : selected) refresh_clusters(n);
      const Score after = score_board_all();
      // Stage timers and field CPU are work that really happened, so they are
      // summed whether the cycle is kept or rolled back.  The behaviour
      // counters below stay "final board only", as before.
      stats.build_seconds += sub_stats.build_seconds;
      stats.pass_seconds += sub_stats.pass_seconds;
      stats.precompute_seconds += sub_stats.precompute_seconds;
      stats.stitch_seconds += sub_stats.stitch_seconds;
      stats.plan_seconds += sub_stats.plan_seconds;
      stats.pack_seconds += sub_stats.pack_seconds;
      stats.window_repair_seconds += sub_stats.window_repair_seconds;
      stats.lns_seconds += sub_stats.lns_seconds;
      stats.prune_seconds += sub_stats.prune_seconds;
      // `cycles_seconds` is deliberately *not* summed from the sub-run: the
      // parent's timer already measures the whole nested call, so adding the
      // child's would count the same wall twice.
      stats.field_seconds += sub_stats.field_seconds;
      stats.precomputed_fields += sub_stats.precomputed_fields;
      stats.wasted_fields += sub_stats.wasted_fields;
      stats.wasted_field_seconds += sub_stats.wasted_field_seconds;
      stats.sealed_fields += sub_stats.sealed_fields;
      stats.widened_fields_skipped += sub_stats.widened_fields_skipped;
      if (failed || after.open >= before.open || after.violations > before.violations) {
        board.items = snap;
        index.build(board.items, 2 * NM_PER_MM);

        for (const auto n : selected) refresh_clusters(n);
      } else {
        stats.routes += sub_stats.routes;
        stats.ripped += sub_stats.ripped;
        stats.rollbacks += sub_stats.rollbacks;
        stats.fields += sub_stats.fields;
        stats.field_relaxations += sub_stats.field_relaxations;
        stats.search_capped += sub_stats.search_capped;
        stats.search_exhausted += sub_stats.search_exhausted;
        stats.pruned += sub_stats.pruned;
        stats.plan_candidates += sub_stats.plan_candidates;
        stats.plan_selected += sub_stats.plan_selected;
        stats.plan_ripped += sub_stats.plan_ripped;
        stats.plan_cegar += sub_stats.plan_cegar;
        stats.topology_corridors += sub_stats.topology_corridors;
        stats.topology_candidates += sub_stats.topology_candidates;
        stats.topology_connections += sub_stats.topology_connections;
        stats.topology_examined += sub_stats.topology_examined;
        stats.topology_classes += sub_stats.topology_classes;
        stats.topology_three_candidates += sub_stats.topology_three_candidates;
        stats.topology_exact_solves += sub_stats.topology_exact_solves;
        stats.topology_cross_pairs += sub_stats.topology_cross_pairs;
        stats.topology_branch_alternates += sub_stats.topology_branch_alternates;
        stats.topology_branch_unresolved += sub_stats.topology_branch_unresolved;
        stats.topology_outlet_loss += sub_stats.topology_outlet_loss;
        stats.topology_outlet_detour += sub_stats.topology_outlet_detour;
        stats.plan_conflicts += sub_stats.plan_conflicts;
        stats.plan_objective = sub_stats.plan_objective;
        stats.passes = std::max(stats.passes, sub_stats.passes);
        stats.used_gpu = stats.used_gpu || sub_stats.used_gpu;
        if (stats.backend.empty()) stats.backend = sub_stats.backend;
        log("cycle: open " + std::to_string(before.open) + " -> " + std::to_string(after.open) +
            (after.open < before.open ? " (kept)" : " (flat)"));
      }
    }
  }
  stats.cycles_seconds += seconds_since(t_cycles);

  // A cycle may leave the final board with the same dead stubs the pre-cycle
  // prune could not remove (it uses the all-or-nothing gate so routing keeps
  // its targets).  Clean them once more now that no routing follows.
  const auto t_prune_final = Clock::now();
  if (options.prune && options.cycles > 1) prune_dead(true);
  stats.prune_seconds += seconds_since(t_prune_final);

  stats.open_after = 0;
  for (const auto n : selected) {
    refresh_clusters(n);
    const int o = open_of(n);
    stats.open_after += o;
    if (o > 0) stats.unroutable.push_back(board.net_names[n]);
    stats.open_after_by_net.emplace_back(board.net_names[n], o);
  }
  std::sort(stats.open_after_by_net.begin(), stats.open_after_by_net.end(),
            [](const auto& a, const auto& b) { return a.second > b.second; });

  stats.seconds = seconds_since(t_start);
  if (stats.backend.empty()) stats.backend = "cpu";
  return stats;
}

}  // namespace openpda






