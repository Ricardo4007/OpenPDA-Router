// Exact cost-to-go on the raster, CPU side.  A multi-source Dijkstra with a
// radix heap: integer keys, monotone extraction, O(1) amortised per operation.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>

#include "openpda/field.hpp"
#include "openpda/region.hpp"

// The GPU backend lives in field_gpu.cpp and may be absent while the module is
// being developed; forward declare so this translation unit always compiles.
#if __has_include("openpda/field_gpu.hpp")
#include "openpda/field_gpu.hpp"
#else
namespace openpda {
bool compute_field_gpu(const FieldSpec& spec, std::span<const std::int32_t> targets,
                       std::uint32_t* dist, FieldStats* stats);
bool gpu_available();
}  // namespace openpda
#endif

namespace openpda {
namespace {

using Clock = std::chrono::steady_clock;

[[nodiscard]] inline double ms_since(Clock::time_point t0) {
  return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

/// Monotone integer queue. Keys in the current aligned 256-key page need only
/// a cell ID in their exact-key stack. Farther keys retain both key and cell
/// in radix buckets indexed by the highest bit differing from the last pop.
class RadixHeap {
 public:
  [[nodiscard]] bool empty() const { return near_count_ == 0 && far_mask_ == 0; }
  [[nodiscard]] std::size_t seed_count() const { return near_[0].size(); }

  void push(std::uint32_t key, std::int32_t cell) {
    const auto difference = key ^ last_;
    if (difference < kPageSize) {
      near_[key & kSlotMask].push_back(cell);
      ++near_count_;
    } else {
      const unsigned slot = std::bit_width(difference) - kPageBits - 1;
      far_[slot].emplace_back(key, cell);
      far_mask_ |= std::uint32_t{1} << slot;
    }
  }

  std::pair<std::uint32_t, std::int32_t> pop() {
    const auto key = minimum_key();
    auto& stack = near_[key & kSlotMask];
    const auto cell = stack.back();
    stack.pop_back();
    --near_count_;
    return {key, cell};
  }

  // The caller offers only strictly positive steps. Pushing future keys
  // cannot modify this stack, even when their low eight bits coincide.
  template <class Visit>
  bool drain_minimum(std::uint32_t limit, Visit visit) {
    const auto key = minimum_key();
    if (key > limit) return false;
    auto& stack = near_[key & kSlotMask];
    visit(key, std::span<const std::int32_t>(stack));
    near_count_ -= stack.size();
    stack.clear();
    return true;
  }

  void clear() {
    for (auto& stack : near_) stack.clear();
    for (auto& bucket : far_) bucket.clear();
    last_ = 0;
    far_mask_ = 0;
    near_count_ = 0;
  }

 private:
  std::uint32_t minimum_key() {
    if (near_count_ == 0) refill();
    while (near_[last_ & kSlotMask].empty()) ++last_;
    return last_;
  }

  [[clang::noinline]] void refill() {
    const unsigned bucket = std::countr_zero(far_mask_);
    auto& entries = far_[bucket];
    std::uint32_t best = UINT32_MAX;
    for (const auto& entry : entries) best = std::min(best, entry.first);
    last_ = best;
    far_mask_ &= ~(std::uint32_t{1} << bucket);
    // Every redistributed key now shares the chosen key's most significant
    // differing bit, so push() always targets a lower bucket or the near page.
    for (const auto& [key, cell] : entries) push(key, cell);
    entries.clear();
  }

  static constexpr unsigned kPageBits = 8;
  static constexpr std::uint32_t kPageSize = std::uint32_t{1} << kPageBits;
  static constexpr std::uint32_t kSlotMask = kPageSize - 1;
  std::vector<std::int32_t> near_[kPageSize];
  std::vector<std::pair<std::uint32_t, std::int32_t>> far_[32 - kPageBits];
  std::size_t near_count_ = 0;
  std::uint32_t last_ = 0;
  std::uint32_t far_mask_ = 0;
};

/// Exact multiply-shift division, for the two integer divisions per popped cell
/// in `compute_field_cpu` (`u / N` and `rem / W`).  A hardware `div` is 20-40
/// cycles and the pop loop runs up to ~4e8 times, so both are replaced by one
/// 32x32->64 multiply and a shift.
///
/// Scheme.  For a divisor `d >= 1` let `s = floor(log2 d)`, `Q = 2^(32+s)` and
/// `P = ceil(Q / d)`, and write `E = P*d - Q` (so `0 <= E < d`).  Then
///
///     floor(n * P / Q) == floor(n / d)        for every n in [0, 2^31)
///
/// Proof.  Write `n = q*d + t` with `0 <= t < d`.  Substituting `Q = P*d - E`:
///
///     n*P/Q = n*(Q+E)/(d*Q) = n/d + n*E/(d*Q) = q + t/d + n*E/(d*Q).
///
/// The error term is non-negative, and the fractional part is below 1 because
///
///     t/d + n*E/(d*Q) < 1  <=>  (d-1) + (2^31-1)*E/Q < d  <=>  (2^31-1)*E < Q,
///
/// and `E < d < 2^(s+1)` gives `(2^31-1)*E < 2^31 * 2^(s+1) = Q`.  Both sides
/// are integers, so the floor is exactly `q`.  The remainder is then
/// `n - q*d`, which is also exact.
///
/// `n < 2^31` holds for both call sites by construction: `plane = L*N` is a
/// positive `int` (the grid refuses `W*H > INT_MAX`), `u < plane` and
/// `rem < N <= plane`.  The setup below does not rely on that argument: it
/// re-checks `max_n * E < Q` with the real maximum numerator and sets
/// `exact = false` if it ever fails, so an out-of-domain caller degrades to `/`
/// instead of computing a wrong quotient.
///
/// Powers of two (including `d == 1`) use `P = 2^31`, `Q = 2^(31+k)`: `E = 0`,
/// so `(n * 2^31) >> (31+k) == n >> k` exactly for the whole 32-bit range, and
/// `P` still fits in a `uint32` (the generic form would need `P = 2^32`).
struct FastDiv {
  std::uint32_t magic = 0;    ///< P
  std::uint32_t shift = 0;    ///< log2(Q)
  std::uint32_t divisor = 1;  ///< d, only used by the fallback
  bool exact = false;         ///< false: use `/`, the magic is not proven
};

[[nodiscard]] FastDiv make_fast_div(std::uint32_t d, std::uint64_t max_n) {
  constexpr std::uint64_t kU32Max = 0xFFFF'FFFFull;
  FastDiv f;
  f.divisor = d;
  if (d == 0) return f;  // no caller divides by zero; stay safe anyway
  if ((d & (d - 1)) == 0) {
    // 1 and every power of two: exact over the whole 32-bit range.
    f.magic = 0x8000'0000u;  // 2^31
    f.shift = 31u + static_cast<std::uint32_t>(std::countr_zero(d));
    f.exact = true;
    return f;
  }
  const std::uint32_t s = 31u - static_cast<std::uint32_t>(std::countl_zero(d));
  const std::uint64_t q = std::uint64_t{1} << (32u + s);  // 2^(32+s), s <= 31
  const std::uint64_t p = (q + d - 1) / d;                // ceil(2^(32+s)/d)
  const std::uint64_t e = p * d - q;                      // 0 <= e < 2^(s+1)
  f.shift = 32u + s;
  max_n = std::min(max_n, kU32Max);  // keep e*max_n inside 64 bits
  if (p > kU32Max || e * max_n >= q) return f;  // not provable: plain division
  f.magic = static_cast<std::uint32_t>(p);
  f.exact = true;
  return f;
}

[[nodiscard]] inline std::uint32_t fast_div(const FastDiv& f, std::uint32_t n) {
  if (!f.exact) [[unlikely]] return n / f.divisor;
  return static_cast<std::uint32_t>((static_cast<std::uint64_t>(n) * f.magic) >> f.shift);
}

/// `layer` is the layer `idx` belongs to.  Taking it as an argument keeps the
/// hot relaxation loop free of a runtime division by `g.N` (one per neighbour,
/// tens of millions per pass); the seed and soundness loops compute it once.
[[nodiscard]] inline bool passable(const Grid& g, const FieldSpec& spec, int idx, int layer) {
  // Layer restriction first: a net told to stay on inner layers must not even
  // see F.Cu/B.Cu cells as reachable.
  if (((spec.allowed_layers >> layer) & 1u) == 0) return false;
  if (spec.allow != nullptr && spec.allow[idx] == 0) return false;
  // A3: one packed load gives all three lanes.  `occ` is the low byte and
  // `fixed` the next one; the history lane is not part of passability.
  const std::uint32_t cell = g.cells[idx];
  const std::uint8_t o = cell_word_occ(cell);
  if (o == kOccConflict) return false;
  // A fixed cell is a pad or a hole.  It is passable only for its own net:
  // a net-0 pad (mounting hole, mechanical pad) is painted as free in `occ`,
  // so testing `o == 0` first used to route straight through it, and the exact
  // commit check then rejected the whole path.
  if (cell_word_fixed(cell) != 0 && o != spec.net) return false;
  if (o == 0 || o == spec.net) return true;
  // Another net's soft copper may be ripped only when ripping is allowed.
  return spec.allow_rip;
}

/// The field window in grid cells: `spec.window` clamped to the board.  An
/// invalid rectangle (the default `{1,1,0,0}`) means the whole board; a
/// degenerate one (`x1 == x0`) is a legitimate one-cell window.
///
/// `compute_field_cpu` keeps an identical inline copy of this clamp on
/// purpose: the frozen PGO profile is keyed by each function's structural
/// hash, so any edit inside the CPU search would throw its profile counts
/// away.  The two clamps must stay in lockstep; the seal certificate and the
/// soundness check use this helper.
struct FieldWindow {
  int x0 = 0, y0 = 0, x1 = -1, y1 = -1;
};

[[nodiscard]] FieldWindow field_window(const Grid& g, const FieldSpec& spec) {
  FieldWindow w{0, 0, g.W - 1, g.H - 1};
  if (!spec.window.valid()) return w;
  w.x0 = static_cast<int>(std::clamp<std::int64_t>(spec.window.x0 / g.cell, 0, g.W - 1));
  w.y0 = static_cast<int>(std::clamp<std::int64_t>(spec.window.y0 / g.cell, 0, g.H - 1));
  w.x1 = static_cast<int>(std::clamp<std::int64_t>(spec.window.x1 / g.cell, 0, g.W - 1));
  w.y1 = static_cast<int>(std::clamp<std::int64_t>(spec.window.y1 / g.cell, 0, g.H - 1));
  if (w.x1 < w.x0 || w.y1 < w.y0) w = FieldWindow{0, 0, g.W - 1, g.H - 1};
  return w;
}

/// B2: the sealed-window certificate.
///
/// A windowed field is exact *inside* the window.  The escalation ladders
/// widen the window when the source cluster is unreachable, so an exhausted
/// field may still be missing part of the component.  This decides when it
/// cannot be.
///
/// **Criterion.**  Let S be the reachable set (dist != kDistInf) and W the
/// window in cells.  A window edge is *artificial* when it is not a board
/// edge: the left edge (`x == x0`) when `x0 > 0`, the right edge when
/// `x1 < W-1`, the top edge when `y0 > 0`, and the bottom edge when
/// `y1 < H-1`.  The field is sealed when S has no cell on an artificial edge.
///
/// **Proof.**  Every move the field offers stays inside the window by
/// construction: `relax` gates the orthogonal and diagonal neighbours on
/// `x0 <= nx <= x1` and `y0 <= ny <= y1`, and a via keeps the same (x, y).
/// Take any u in S and any grid neighbour v outside the window.  A move is one
/// step in x and/or y, so u lies on the window edge v is beyond: `v.x < x0`
/// implies `u.x == x0`, `v.x > x1` implies `u.x == x1`, and the same for y.
/// If that edge is a board edge, v is off the board and no cell at all;
/// otherwise u would be a reachable cell on an artificial edge, which the
/// criterion excludes.  Hence no move leaves S: S is closed under the move
/// relation and, together with the seeds, is the *entire* connected component
/// of the target set under the current grid.  Widening the window cannot add a
/// cell to S, so either a source cell is already in S (and the caller found a
/// route) or no wider window can reach one.  The verdict is final, and the
/// chosen `best_cell`/`best_d` are unchanged because they are `(-1, inf)`.
///
/// Cases the ladders depend on:
///   * diagonal moves: a diagonal step out of the window changes x or y by
///     one, so the cell it leaves from is on the corresponding edge.  A corner
///     is covered by the two adjacent edges; no separate corner rule is
///     needed, and no path can cut a corner through an outside cell.
///   * via edges: a via never changes (x, y), so it cannot leave the window.
///     The scan still runs on every layer, so a component that crosses layers
///     is seen on the layer where it touches the edge.
///   * `via_ok` / `via_ok_fixed`, `allow`, `allowed_layers`, `layer_dirs`, the
///     occupancy/history planes and the cost model are all window-independent,
///     so widening changes neither the move set nor the passability of a cell.
///   * a zero-cost edge cannot break it either: Dijkstra settles every
///     reachable cell regardless of cost, and the cost-bound entries saturate
///     to kDistInf rather than reaching further.
///
/// Two preconditions make the conclusion about a *widened* window sound; the
/// certificate returns `sealed = false` without them instead of assuming them:
///   1. every cell of `spec.sources` lies inside the window.  A source outside
///      is not part of this field, and widening would bring it in (the widened
///      component could reach it even when S is closed).
///   2. no passable target cell lies outside the window.  Widening would seed
///      it and grow S from a new place.
/// Both hold for every escalation ladder (`box` covers the source and every
/// target item, and the level-0/1 windows contain `box`), and both are checked
/// here so a future caller with a smaller window keeps widening on doubt.
///
/// Cost: one sweep of the window perimeter per layer plus one pass over the
/// source and target lists, and only for an exhausted field (the walk stops at
/// the first reached source).  It is never a per-cell pass over the plane.
struct SealVerdict {
  bool exhausted = false;              ///< complete component, no source reached
  bool touches_artificial_edge = false;
  bool sealed = false;                 ///< exhausted && !touches_artificial_edge
};

[[nodiscard]] SealVerdict certify_sealed(const Grid& g, const FieldSpec& spec,
                                         std::span<const std::int32_t> targets,
                                         const std::uint32_t* dist) {
  SealVerdict v;
  const int W = g.W, H = g.H, N = g.N, L = g.L;
  const int plane = L * N;
  // Without a source list there is no "did it reach the source" question, so
  // there is nothing to certify; the callers that matter always pass one.
  if (spec.sources.empty()) return v;
  const FieldWindow w = field_window(g, spec);
  // A8: this walks every source and every target on every field, and each entry
  // used to pay two hardware divides (`% N`, then `% W` and `/ W`) just to ask
  // "is it inside the window".  The A1 exact multiply-shift dividers make that
  // two multiplies (the same ones the CPU search uses, with the same proven
  // domain and a `/` fallback).  When the window covers the board -- the level-2
  // fields and every GND/plane field -- the question is a constant yes, so the
  // split is skipped altogether.
  const bool whole_board = w.x0 == 0 && w.y0 == 0 && w.x1 == W - 1 && w.y1 == H - 1;
  const std::int64_t plane64 = static_cast<std::int64_t>(L) * static_cast<std::int64_t>(N);
  const std::uint64_t max_cell =
      static_cast<std::uint64_t>(std::clamp<std::int64_t>(plane64 - 1, 0, 0xFFFF'FFFF));
  const FastDiv div_n = make_fast_div(static_cast<std::uint32_t>(N), max_cell);
  const FastDiv div_w = make_fast_div(
      static_cast<std::uint32_t>(W),
      std::min<std::uint64_t>(max_cell, static_cast<std::uint64_t>(N) - 1));
  const auto inside = [&](int x, int y) {
    return x >= w.x0 && x <= w.x1 && y >= w.y0 && y <= w.y1;
  };
  // Cells are checked `0 <= t < plane` before this, so the signed-to-unsigned
  // cast is value-preserving and the division is the same one the field uses.
  const auto cell_inside = [&](std::int32_t cell, int layer) {
    const int rem = cell - layer * N;
    const int y = static_cast<int>(fast_div(div_w, static_cast<std::uint32_t>(rem)));
    return inside(rem - y * W, y);
  };
  for (const std::int32_t s : spec.sources) {
    if (s < 0 || s >= plane) return v;  // not a cell: cannot certify
    if (!whole_board &&
        !cell_inside(s, static_cast<int>(fast_div(div_n, static_cast<std::uint32_t>(s)))))
      return v;  // widening would bring it in
    if (dist[s] != kDistInf) return v;        // a source was reached: a route exists
  }
  for (const std::int32_t t : targets) {
    if (t < 0 || t >= plane) continue;
    const int layer = static_cast<int>(fast_div(div_n, static_cast<std::uint32_t>(t)));
    if (!passable(g, spec, t, layer)) continue;  // neither backend would seed it
    if (!whole_board && !cell_inside(t, layer)) return v;  // widening would seed it
  }
  v.exhausted = true;
  const bool left = w.x0 > 0;
  const bool right = w.x1 < W - 1;
  const bool top = w.y0 > 0;
  const bool bottom = w.y1 < H - 1;
  bool touch = false;
  for (int l = 0; l < L && !touch; ++l) {
    const std::size_t base = static_cast<std::size_t>(l) * static_cast<std::size_t>(N);
    if (left)
      for (int y = w.y0; y <= w.y1 && !touch; ++y)
        touch = dist[base + static_cast<std::size_t>(y) * W + w.x0] != kDistInf;
    if (!touch && right)
      for (int y = w.y0; y <= w.y1 && !touch; ++y)
        touch = dist[base + static_cast<std::size_t>(y) * W + w.x1] != kDistInf;
    if (!touch && top)
      for (int x = w.x0; x <= w.x1 && !touch; ++x)
        touch = dist[base + static_cast<std::size_t>(w.y0) * W + x] != kDistInf;
    if (!touch && bottom)
      for (int x = w.x0; x <= w.x1 && !touch; ++x)
        touch = dist[base + static_cast<std::size_t>(w.y1) * W + x] != kDistInf;
  }
  v.touches_artificial_edge = touch;
  v.sealed = !touch;
  return v;
}

/// Publish the B2 certificate on the finished field.  Used by `compute_field`
/// for both backends, which is what keeps the CPU and GPU flags identical: the
/// decision is recomputed from the returned `dist` window, never from backend
/// internals.  Kept out of line so the hot CPU/GPU functions do not grow.
[[clang::noinline]] void publish_seal(const Grid& g, const FieldSpec& spec,
                                     std::span<const std::int32_t> targets,
                                     const std::uint32_t* dist, FieldStats* stats) {
  if (stats == nullptr) return;
  const auto t0 = Clock::now();
  const SealVerdict sv = certify_sealed(g, spec, targets, dist);
  stats->exhausted = sv.exhausted;
  stats->touches_artificial_edge = sv.touches_artificial_edge;
  stats->sealed = sv.sealed;
  // The certificate is field work, so `field_seconds` pays for it too: without
  // this the B2 side would look cheaper than it is.
  stats->ms += ms_since(t0);
}

}  // namespace

static bool source_component_excludes_targets(const FieldSpec& spec,
                                              std::span<const std::int32_t> targets,
                                              std::size_t limit) {
  // A route in the weighted field is also a walk in this undirected
  // supergraph. Ignore direction, window and via-site masks so a certificate
  // remains conservative. A capped walk gives no answer.
  const Grid& grid = *spec.grid;
  std::unordered_set<int> visited;
  std::vector<int> queue;
  auto visit = [&](int cell) {
    if (passable(grid, spec, cell, cell / grid.N) && visited.insert(cell).second)
      queue.push_back(cell);
  };
  for (const int source : spec.sources) {
    if (source >= 0 && static_cast<std::size_t>(source) < grid.cells.size()) visit(source);
    if (queue.size() > limit) return false;
  }
  for (std::size_t pos = 0; pos < queue.size(); ++pos) {
    const int cell = queue[pos], rem = cell % grid.N;
    const int x = rem % grid.W, y = rem / grid.W;
    for (int dy = -1; dy <= 1; ++dy) {
      if (y + dy < 0 || y + dy >= grid.H) continue;
      for (int dx = -1; dx <= 1; ++dx)
        if ((dx || dy) && x + dx >= 0 && x + dx < grid.W)
          visit(cell + dy * grid.W + dx);
    }
    if (spec.allow_via) {
      // Each real via uses either via_ok or an exemption that requires all
      // layers to be free of fixed copper. Allow every such layer change.
      bool fixed = false;
      for (int layer = 0; layer < grid.L; ++layer)
        fixed |= grid.cell_fixed(layer * grid.N + rem) != 0;
      if (grid.via_ok[rem] || !fixed)
        for (int layer = 0; layer < grid.L; ++layer) visit(layer * grid.N + rem);
    }
    if (queue.size() > limit) return false;
  }
  return std::none_of(targets.begin(), targets.end(),
                      [&](int t) { return visited.contains(t); });
}

bool source_component_excludes_targets(const FieldSpec& spec,
                                      std::span<const std::int32_t> targets) {
  return source_component_excludes_targets(spec, targets, 4096);
}

// Only physical layers contribute to the price bounds. A zero multiplier
// supplied through the C++ API needs the ordinary zero-cost expansion.
static auto physical_layer_costs(const FieldSpec& spec) {
  return std::span(spec.layer_costs).first(static_cast<std::size_t>(spec.grid->L));
}

// Count the actual target-reachable cells in the selected window. Every
// cell in shell h has a path of at most 15 + 16*h original edges.
static std::optional<UnreachableWindow> prove_unreachable_window(
    const FieldSpec& spec, std::span<const std::int32_t> targets, std::size_t source_limit) {
  const Grid& grid = *spec.grid;
  if (spec.sources.empty() || spec.diagnostics || spec.allow || spec.via_allow ||
      grid.L < 2 || grid.L > 4 || std::ranges::min(physical_layer_costs(spec)) == 0 ||
      !std::ranges::all_of(spec.layer_dirs, [](auto m) { return m == kAllDirections; }))
    return std::nullopt;
  constexpr int width_bits = 16;
  constexpr std::size_t max_words = 700'000;
  const auto window = field_window(grid, spec);
  const int width = window.x1 - window.x0 + 1, height = window.y1 - window.y0 + 1;
  const auto stride64 = (static_cast<std::uint64_t>(width) + width_bits - 1) / width_bits + 2;
  const auto layer_words64 = (static_cast<std::uint64_t>(height) + 2) * stride64;
  if (layer_words64 * grid.L > max_words) return std::nullopt;
  // Most repairs have a route. Run the cheaper source-side exclusion test
  // before allocating the target-side support planes.
  if (!source_component_excludes_targets(spec, targets, source_limit)) return std::nullopt;
  const int stride = static_cast<int>(stride64), layer_words = static_cast<int>(layer_words64);
  const int word_count = layer_words * grid.L;
  using Word = std::uint16_t;
  constexpr unsigned low_bit = 1u, high_bit = 1u << (width_bits - 1);
  struct Event { int word; Word cells; };
  // Several batch workers can ask for a proof on the same grid. Refuse the
  // optional storage before allocating any of its planes or event lists.
  static std::atomic<std::size_t> reserved_bytes{0};
  constexpr std::size_t budget = 32u << 20;
  const std::size_t bytes = word_count * (3 * sizeof(Word) + sizeof(int) + sizeof(Event)) +
                            layer_words * sizeof(Word);
  if (bytes > budget) return std::nullopt;
  if (reserved_bytes.fetch_add(bytes, std::memory_order_relaxed) > budget - bytes) {
    reserved_bytes.fetch_sub(bytes, std::memory_order_relaxed);
    return std::nullopt;
  }
  struct Reservation {
    std::size_t bytes;
    ~Reservation() { reserved_bytes.fetch_sub(bytes, std::memory_order_relaxed); }
  } reservation{bytes};
  std::vector<Word> allowed(word_count), via(layer_words), seen(word_count), pending(word_count);
  std::vector<int> next;
  std::vector<Event> current;
  next.reserve(word_count);
  current.reserve(word_count);
  std::uint64_t max_entry = 0;
  for (int y = window.y0; y <= window.y1; ++y) {
    int block = (y - window.y0 + 1) * stride + 1;
    for (int start = window.x0; start <= window.x1; start += width_bits, ++block) {
      Word permitted[4]{}, via_cells = 0;
      const int end = std::min(width_bits, window.x1 - start + 1);
      for (int dx = 0; dx < end; ++dx) {
        const Word bit = static_cast<Word>(1u << dx);
        const int rem = y * grid.W + start + dx;
        bool own = false, fixed = false, conflict = false;
        for (int layer = 0; layer < grid.L; ++layer) {
          const auto cell = grid.cells[layer * grid.N + rem];
          const auto net = cell_word_occ(cell);
          const bool is_fixed = cell_word_fixed(cell) != 0;
          own |= net == spec.net;
          fixed |= is_fixed;
          conflict |= net == kOccConflict;
          if (!passable(grid, spec, layer * grid.N + rem, layer)) continue;
          permitted[layer] |= bit;
          if (net != 0 && net != spec.net) {
            const auto fee = static_cast<std::uint64_t>(spec.rip_pen) + cell_word_hist(cell);
            max_entry = std::max(max_entry, fee);
          }
        }
        if (spec.allow_via && !conflict &&
            (grid.via_ok[rem] || (!fixed && (spec.permissive_via || (own && grid.via_ok_fixed[rem])))))
          via_cells |= bit;
      }
      for (int layer = 0; layer < grid.L; ++layer)
        allowed[layer * layer_words + block] = permitted[layer];
      via[block] = via_cells;
    }
  }
  const auto location = [&](int cell) {
    const int layer = cell / grid.N, rem = cell - layer * grid.N;
    const int y = rem / grid.W, x = rem - y * grid.W;
    if (x < window.x0 || x > window.x1 || y < window.y0 || y > window.y1)
      return std::pair{-1, Word{0}};
    const int offset = x - window.x0;
    return std::pair{layer * layer_words + (y - window.y0 + 1) * stride + 1 + offset / width_bits,
                     static_cast<Word>(1u << (offset % width_bits))};
  };
  std::uint64_t reached = 0;
  const auto offer = [&](int word, unsigned seed) {
    const unsigned pass = allowed[word];
    seed &= pass & ~static_cast<unsigned>(seen[word]);
    if (!seed) return;
    // Within each contiguous passable run touching a seed, all cells can be
    // joined using at most 15 horizontal moves. Propagate in both directions.
    unsigned filled = pass;
    const unsigned lowest_bit = pass & (0u - pass);
    const bool single_run = (pass & (pass + lowest_bit)) == 0;
    if (!single_run) {
      unsigned left = seed, right = seed, left_mask = pass, right_mask = pass;
      for (unsigned shift : {1u, 2u, 4u, 8u}) {
        left |= (left << shift) & left_mask;
        right |= (right >> shift) & right_mask;
        left_mask &= left_mask << shift;
        right_mask &= right_mask >> shift;
      }
      filled = left | right;
    }
    const Word fresh = static_cast<Word>(filled & ~static_cast<unsigned>(seen[word]));
    if (!pending[word]) next.push_back(word);
    pending[word] |= fresh;
    seen[word] |= fresh;
    reached += std::popcount(static_cast<unsigned>(fresh));
  };
  bool terminals_inside = true;
  for (int t : targets) {
    if (t < 0 || static_cast<std::size_t>(t) >= grid.cells.size()) continue;
    const auto [word, bit] = location(t);
    if (word >= 0) offer(word, bit);
    else if (passable(grid, spec, t, t / grid.N)) terminals_inside = false;
  }
  const auto max_planar = kCostDiagonal * std::ranges::max(physical_layer_costs(spec));
  const auto max_cost = max_entry + std::max(max_planar, spec.allow_via ? spec.via_cost : 0u);
  // A witness below the sentinel for every visited cell proves the exact
  // number of finite distances, even though their individual prices are unused.
  const auto max_edges = (static_cast<std::uint64_t>(kDistInf) - 1) / max_cost;
  std::uint64_t witness_edges = width_bits - 1;
  while (!next.empty()) {
    if (witness_edges > max_edges) return std::nullopt;
    current.clear();
    for (const int word : next) {
      current.push_back({word, pending[word]});
      pending[word] = 0;
    }
    next.clear();
    for (const auto& event : current) {
      const int word = event.word;
      const unsigned bits = event.cells;
      if (bits & low_bit) offer(word - 1, high_bit);
      if (bits & high_bit) offer(word + 1, low_bit);
      for (const int dy : {-stride, stride}) {
        offer(word + dy, bits | (bits << 1) | (bits >> 1));
        if (bits & low_bit) offer(word + dy - 1, high_bit);
        if (bits & high_bit) offer(word + dy + 1, low_bit);
      }
      const int rem = word % layer_words;
      const unsigned vias = bits & via[rem];
      if (vias)
        for (int layer = 0; layer < grid.L; ++layer)
          if (layer * layer_words + rem != word) offer(layer * layer_words + rem, vias);
    }
    witness_edges += width_bits;
  }
  // Also independently establish source disjointness before publishing.
  for (int s : spec.sources) {
    if (s < 0 || static_cast<std::size_t>(s) >= grid.cells.size()) {
      terminals_inside = false;
      continue;
    }
    const auto [word, bit] = location(s);
    if (word < 0) terminals_inside = false;
    else if (seen[word] & bit) return std::nullopt;
  }
  const auto reached_cell = [&](int layer, int x, int y) {
    const auto [word, bit] = location(grid.idx(layer, x, y));
    return (seen[word] & bit) != 0;
  };
  bool touches_edge = false;
  const bool left = window.x0 > 0, right = window.x1 < grid.W - 1;
  const bool top = window.y0 > 0, bottom = window.y1 < grid.H - 1;
  for (int layer = 0; terminals_inside && !touches_edge && layer < grid.L; ++layer) {
    if (left || right)
      for (int y = window.y0; !touches_edge && y <= window.y1; ++y)
        touches_edge = (left && reached_cell(layer, window.x0, y)) ||
                       (right && reached_cell(layer, window.x1, y));
    if (top || bottom)
      for (int x = window.x0; !touches_edge && x <= window.x1; ++x)
        touches_edge = (top && reached_cell(layer, x, window.y0)) ||
                       (bottom && reached_cell(layer, x, window.y1));
  }
  return UnreachableWindow{reached, terminals_inside, touches_edge};
}

std::optional<std::uint64_t> count_unreachable_repair_field(
    const FieldSpec& spec, std::span<const std::int32_t> targets) {
  if (spec.window.valid()) return std::nullopt;
  const auto proof = prove_unreachable_window(spec, targets, 4096);
  if (!proof) return std::nullopt;
  return proof->settled;
}

std::optional<UnreachableWindow> count_unreachable_window(
    const FieldSpec& spec, std::span<const std::int32_t> targets, bool focused) {
  if (focused && !spec.diagnostics && !spec.sources.empty() && spec.sources.size() <= 1024) {
    const Grid& grid = *spec.grid;
    const auto window = field_window(grid, spec);
    if (window.x0 == 0 && window.y0 == 0 && window.x1 == grid.W - 1 && window.y1 == grid.H - 1) {
      // With no artificial edge the source-side exclusion already determines
      // the complete seal verdict. No weighted target cells were settled.
      if (!source_component_excludes_targets(spec, targets, 1024)) return std::nullopt;
      const bool inside = std::ranges::all_of(spec.sources, [&](int cell) {
        return cell >= 0 && static_cast<std::size_t>(cell) < grid.cells.size();
      });
      return UnreachableWindow{0, inside, false};
    }
  }
  // Bound the speculative work on reachable main-pass fields. Larger source
  // lists and small target lists go straight to the ordinary field.
  if (spec.sources.size() > 512 || targets.size() < 256) return std::nullopt;
  return prove_unreachable_window(spec, targets, 256);
}

namespace {

constexpr std::uint32_t kEntryMask = (std::uint32_t{1} << 26) - 1;
constexpr std::uint32_t kViaAllowed = std::uint32_t{1} << 26;
constexpr std::uint32_t kTopEdge = std::uint32_t{1} << 28;
constexpr std::uint32_t kBottomEdge = std::uint32_t{1} << 29;
constexpr std::uint32_t kLeftEdge = std::uint32_t{1} << 30;
constexpr std::uint32_t kRightEdge = std::uint32_t{1} << 31;
constexpr std::uint64_t kPrepareAfterSettled = 2048;
constexpr std::size_t kMaxPreparedCells = 8'000'000;

// The prepared loop owns the heap until this field completes. Entries left
// by the general loop are ordinary cell indices, with the tag bits zero.
enum class Arrival : int { untagged, north, northwest, northeast, south,
                           southwest, southeast, west, east, via };
constexpr int kCellIdBits = 24;
constexpr int kCellIdMask = (1 << kCellIdBits) - 1;
static_assert(kMaxPreparedCells <= kCellIdMask + 1);
static_assert(static_cast<int>(Arrival::via) <= (INT32_MAX >> kCellIdBits));

// Each worker owns its allocation, including row flags. Limit their combined
// capacity so several large simultaneous fields can fall back to the same heap.
std::uint32_t* prepared_cell_storage(std::size_t count) {
  constexpr std::size_t max_words = (64u << 20) / sizeof(std::uint32_t);
  if (count > max_words) return nullptr;
  static std::atomic<std::size_t> reserved_words{0};
  struct WorkerRows {
    std::unique_ptr<std::uint32_t[]> cells;
    std::size_t capacity = 0;
    ~WorkerRows() {
      cells.reset();
      reserved_words.fetch_sub(capacity, std::memory_order_relaxed);
    }
  };
  thread_local WorkerRows storage;
  if (count <= storage.capacity) return storage.cells.get();
  const auto growth = count - storage.capacity;
  if (reserved_words.fetch_add(growth, std::memory_order_relaxed) > max_words - growth) {
    reserved_words.fetch_sub(growth, std::memory_order_relaxed);
    return nullptr;
  }
  storage.cells.reset();
  storage.cells.reset(new (std::nothrow) std::uint32_t[count]);
  if (!storage.cells) {
    reserved_words.fetch_sub(count, std::memory_order_relaxed);
    storage.capacity = 0;
    return nullptr;
  }
  storage.capacity = count;
  return storage.cells.get();
}

// Continue the current Dijkstra search. The heap, global cell indices, source
// set, and partially filled distance plane remain valid across the handoff.
// A prepared cell carries its entering penalty (kEntryMask denotes blocked),
// via permission, and any edges of the search window it lies on.
template <int Layers>
void continue_with_prepared_rows(const FieldSpec& spec, FieldWindow window,
                                 const FastDiv& divide_width, const std::uint64_t* source_bits,
                                 std::uint32_t* entries, std::uint32_t* dist, RadixHeap& heap,
                                 std::uint64_t& settled, std::uint32_t& best_source) {
  static_assert(Layers == 2 || Layers == 4);
  const Grid& grid = *spec.grid;
  const int width = grid.W;
  const int cells_per_layer = grid.N;
  constexpr unsigned char row_prepared = 1, neighbours_ready = 2;
  auto* row_flags = reinterpret_cast<unsigned char*>(
      entries + static_cast<std::size_t>(cells_per_layer) * Layers);
  std::fill_n(row_flags, grid.H, static_cast<unsigned char>(0));

  const auto prepare_row = [&](int y) {
    if (row_flags[y] & row_prepared) return;
    row_flags[y] |= row_prepared;
    const int first = y * width + window.x0;
    const int end = y * width + window.x1 + 1;
    const std::uint32_t row_edges = (y == window.y0 ? kTopEdge : 0) |
                                    (y == window.y1 ? kBottomEdge : 0);

    for (int column_cell = first; column_cell < end; ++column_cell) {
      std::array<std::uint32_t, Layers> words;
      bool any_own = false;
      bool any_fixed = false;
      bool any_conflict = false;
      for (int layer = 0; layer < Layers; ++layer) {
        const auto word = grid.cells[layer * cells_per_layer + column_cell];
        words[layer] = word;
        const auto owner = cell_word_occ(word);
        any_own |= owner == spec.net;
        any_fixed |= cell_word_fixed(word) != 0;
        any_conflict |= owner == kOccConflict;
      }
      const bool exempt = !any_fixed && (spec.permissive_via ||
                                        (any_own && grid.via_ok_fixed[column_cell]));
      const bool can_via = spec.allow_via && !any_conflict &&
                           (grid.via_ok[column_cell] || exempt);
      const auto flags = row_edges | (can_via ? kViaAllowed : 0);
      for (int layer = 0; layer < Layers; ++layer) {
        const auto word = words[layer];
        const auto owner = cell_word_occ(word);
        const bool foreign = owner != 0 && owner != spec.net;
        const bool blocked = owner == kOccConflict ||
                             (cell_word_fixed(word) != 0 && owner != spec.net) ||
                             (!spec.allow_rip && foreign);
        std::uint32_t entry = 0;
        if (blocked) entry = kEntryMask;
        else if (foreign) entry = spec.rip_pen + cell_word_hist(word);
        entries[layer * cells_per_layer + column_cell] = flags | entry;
      }
    }
    for (int layer = 0; layer < Layers; ++layer) {
      entries[layer * cells_per_layer + first] |= kLeftEdge;
      entries[layer * cells_per_layer + end - 1] |= kRightEdge;
    }
  };

  const auto expand = [&](std::uint32_t distance, int tagged_cell) {
    const int cell = tagged_cell & kCellIdMask;
    if (distance > dist[cell]) return;
    ++settled;

    // Two or four contiguous layer planes; comparisons avoid an integer divide.
    int layer = cell >= cells_per_layer;
    if constexpr (Layers == 4)
      layer += (cell >= 2 * cells_per_layer) + (cell >= 3 * cells_per_layer);
    const int column_cell = cell - layer * cells_per_layer;
    const int y = static_cast<int>(fast_div(divide_width, static_cast<std::uint32_t>(column_cell)));
    if (!(row_flags[y] & neighbours_ready)) {
      if (y > window.y0) prepare_row(y - 1);
      prepare_row(y);
      if (y < window.y1) prepare_row(y + 1);
      row_flags[y] |= neighbours_ready;
    }
    if (source_bits && ((source_bits[cell >> 6] >> (cell & 63)) & 1u))
      best_source = distance;

    const auto relax = [&](int next, std::uint32_t step, Arrival arrival) {
      const auto lower = static_cast<std::uint64_t>(distance) + step;
      if (dist[next] <= lower) return;
      const auto entry = entries[next] & kEntryMask;
      if (entry == kEntryMask) return;
      const auto candidate = lower + entry;
      if (candidate < dist[next]) {
        dist[next] = static_cast<std::uint32_t>(candidate);
        heap.push(dist[next], next | (static_cast<int>(arrival) << kCellIdBits));
      }
    };

    // For p -> cell -> next, p can reach a shared neighbour directly for
    // at most 14 planar units plus its entry fee. Going through cell costs
    // at least 20 units on the same layer, with the same final entry fee.
    // The direct relaxation already set an equal or better bound.
    const auto flags = entries[cell];
    const auto straight = kCostStraight * spec.layer_costs[layer];
    const auto diagonal = kCostDiagonal * spec.layer_costs[layer];
    const auto planar = [&]<int from_dx, int from_dy>() {
      const auto move = [&]<int dx, int dy, Arrival tag>() {
        constexpr int x_from_parent = from_dx + dx;
        constexpr int y_from_parent = from_dy + dy;
        if constexpr ((from_dx == 0 && from_dy == 0) || x_from_parent < -1 ||
                      x_from_parent > 1 || y_from_parent < -1 || y_from_parent > 1) {
          constexpr auto boundary = (dx < 0 ? kLeftEdge : dx > 0 ? kRightEdge : 0u) |
                                    (dy < 0 ? kTopEdge : dy > 0 ? kBottomEdge : 0u);
          if (!(flags & boundary))
            relax(cell + dy * width + dx, dx && dy ? diagonal : straight, tag);
        }
      };
      // Keep the order of all successful queue insertions, including ties.
      move.template operator()<0, -1, Arrival::north>();
      move.template operator()<-1, -1, Arrival::northwest>();
      move.template operator()<1, -1, Arrival::northeast>();
      move.template operator()<0, 1, Arrival::south>();
      move.template operator()<-1, 1, Arrival::southwest>();
      move.template operator()<1, 1, Arrival::southeast>();
      move.template operator()<-1, 0, Arrival::west>();
      move.template operator()<1, 0, Arrival::east>();
    };
    const auto arrival = static_cast<Arrival>(tagged_cell >> kCellIdBits);
    switch (arrival) {
      case Arrival::north:     planar.template operator()<0, -1>(); break;
      case Arrival::northwest: planar.template operator()<-1, -1>(); break;
      case Arrival::northeast: planar.template operator()<1, -1>(); break;
      case Arrival::south:     planar.template operator()<0, 1>(); break;
      case Arrival::southwest: planar.template operator()<-1, 1>(); break;
      case Arrival::southeast: planar.template operator()<1, 1>(); break;
      case Arrival::west:      planar.template operator()<-1, 0>(); break;
      case Arrival::east:      planar.template operator()<1, 0>(); break;
      default:                 planar.template operator()<0, 0>(); break;
    }
    // The first settled layer at this coordinate has the lowest price. It
    // offers all other layers the same via cost plus their own entry fee.
    // A later layer cannot improve any of those offers or the first cell.
    if (flags & kViaAllowed) {
      for (int other = 0; other < Layers; ++other) {
        if (other == layer) continue;
        const int next = other * cells_per_layer + column_cell;
        const auto destination = entries[next];
        entries[next] = destination & ~kViaAllowed;
        // An arrival by via already received the complete offer, including
        // when its predecessor was expanded before the prepared-row handoff.
        if (arrival == Arrival::via) continue;
        const auto fee = destination & kEntryMask;
        const auto candidate = static_cast<std::uint64_t>(distance) + spec.via_cost + fee;
        if (fee != kEntryMask && candidate < dist[next]) {
          dist[next] = static_cast<std::uint32_t>(candidate);
          heap.push(dist[next], next | (static_cast<int>(Arrival::via) << kCellIdBits));
        }
      }
    }
  };
  if (spec.allow_via && spec.via_cost == 0) {
    while (!heap.empty()) {
      const auto [distance, tagged_cell] = heap.pop();
      if (distance > best_source) break;
      expand(distance, tagged_cell);
    }
    return;
  }
  while (!heap.empty()) {
    const bool processed = heap.drain_minimum(best_source, [&](auto distance, auto group) {
      constexpr std::size_t lookahead = 5;
      for (std::size_t end = group.size(); end > 0; --end) {
        if (end > lookahead) {
          const int next = group[end - 1 - lookahead] & kCellIdMask;
          __builtin_prefetch(dist + next, 0, 1);
          __builtin_prefetch(entries + next, 0, 1);
        }
        expand(distance, group[end - 1]);
      }
    });
    if (!processed) break;
  }
}

}  // namespace


bool compute_field_cpu(const FieldSpec& spec, std::span<const std::int32_t> targets,
                       std::uint32_t* dist, FieldStats* stats) {
  const auto t0 = Clock::now();
  const Grid& g = *spec.grid;
  const int W = g.W, H = g.H, N = g.N;
  const int L = g.L;
  const int plane = L * N;

  // Exact fast division for the pop loop.  `max_n` is the real upper bound of
  // each numerator, not the generic 32-bit one: the helper proves exactness on
  // exactly that range and drops to `/` if it cannot (see `FastDiv`).
  const std::int64_t plane64 = static_cast<std::int64_t>(L) * static_cast<std::int64_t>(N);
  const std::uint64_t max_cell =
      static_cast<std::uint64_t>(std::clamp<std::int64_t>(plane64 - 1, 0, 0xFFFF'FFFF));
  const FastDiv div_n = make_fast_div(static_cast<std::uint32_t>(N), max_cell);
  const FastDiv div_w = make_fast_div(
      static_cast<std::uint32_t>(W),
      std::min<std::uint64_t>(max_cell, static_cast<std::uint64_t>(N) - 1));

  std::fill(dist, dist + static_cast<std::size_t>(plane), kDistInf);

  // Window: clamp the rectangle to the board, then derive row bounds.  A
  // degenerate window means "whole board".
  int x0 = 0, y0 = 0, x1 = W - 1, y1 = H - 1;
  if (spec.window.valid()) {
    x0 = static_cast<int>(std::clamp<std::int64_t>(spec.window.x0 / g.cell, 0, W - 1));
    y0 = static_cast<int>(std::clamp<std::int64_t>(spec.window.y0 / g.cell, 0, H - 1));
    x1 = static_cast<int>(std::clamp<std::int64_t>(spec.window.x1 / g.cell, 0, W - 1));
    y1 = static_cast<int>(std::clamp<std::int64_t>(spec.window.y1 / g.cell, 0, H - 1));
    if (x1 < x0 || y1 < y0) {
      x0 = 0;
      y0 = 0;
      x1 = W - 1;
      y1 = H - 1;
    }
  }

  if (std::getenv("OPENPDA_WIN_DEBUG"))
    std::fprintf(stderr, "cpu window x%d..%d y%d..%d\n", x0, x1, y0, y1);

  // Optional source set for the early stop.  A per-thread bitset over the plane
  // marks exactly the source cells, and a bbox of the same cells prunes the
  // per-pop test cheaply: four register compares reject almost every pop, and
  // only a cell inside the source box pays the one bit load.  The old code paid
  // the box test plus a `std::binary_search` over the sorted source list (and
  // the `std::sort` + de-duplication of that list once per field).
  //
  // The bitset is per worker (thread_local) and reused: `compute_field_cpu`
  // runs concurrently in the precompute batch, and each worker owns one plane.
  // It is cleared per field, which is `plane/8` bytes (166 KB on the STM32
  // board, 500 KB on the 4-layer Hades board) against millions of pops.
  thread_local std::vector<std::uint64_t> src_bits;
  bool any_src = false;
  int sx0 = 0, sy0 = 0, sx1 = -1, sy1 = -1;
  if (!spec.sources.empty()) {
    const std::size_t words = (static_cast<std::size_t>(plane) + 63u) / 64u;
    src_bits.assign(words, 0);
    for (const std::int32_t t : spec.sources) {
      if (t < 0 || t >= plane) continue;
      const auto u = static_cast<std::size_t>(t);
      src_bits[u >> 6] |= std::uint64_t{1} << (u & 63u);
      any_src = true;
      // Same coordinate split as the pop loop, via the exact fast dividers.
      const int tr = t - static_cast<int>(fast_div(div_n, static_cast<std::uint32_t>(t))) * N;
      const int ty = static_cast<int>(fast_div(div_w, static_cast<std::uint32_t>(tr)));
      const int tx = tr - ty * W;
      if (sx1 < sx0) {
        sx0 = sx1 = tx;
        sy0 = sy1 = ty;
      } else {
        sx0 = std::min(sx0, tx);
        sx1 = std::max(sx1, tx);
        sy0 = std::min(sy0, ty);
        sy1 = std::max(sy1, ty);
      }
    }
  }
  std::uint32_t best_src = kDistInf;

  // Every worker reuses its heap across fields. An early stop may leave
  // pending keys, so reset the stacks, page position and occupancy mask.
  thread_local RadixHeap tls_heap;
  RadixHeap& heap = tls_heap;
  heap.clear();
  for (const std::int32_t t : targets) {
    if (t < 0 || t >= plane) continue;
    const int tl = static_cast<int>(fast_div(div_n, static_cast<std::uint32_t>(t)));
    if (!passable(g, spec, t, tl)) continue;
    // A seed outside the window is not part of this computation.  The GPU
    // already refuses to seed it (`fg_prep` marks it impassable), and seeding it
    // here gave the two backends different fields.
    {
      const int tr = t - tl * N;
      const int ty = static_cast<int>(fast_div(div_w, static_cast<std::uint32_t>(tr)));
      const int tx = tr - ty * W;
      if (tx < x0 || tx > x1 || ty < y0 || ty > y1) continue;
    }
    if (dist[t] == 0) continue;
    dist[t] = 0;
    heap.push(0, t);
  }
  if (heap.empty()) {
    if (stats) {
      stats->ms = ms_since(t0);
      stats->gpu = false;
      stats->backend = "cpu";
    }
    return true;
  }

  std::uint64_t relaxations = 0;
  const auto* diagnostics = spec.diagnostics;
  bool capped = false;
  const std::uint8_t net = spec.net;
  const std::uint32_t rip = spec.rip_pen;
  // Hoist the bitset pointer out of the pop loop: a `thread_local` vector
  // indexed per pop would re-do the TLS lookup and reload `data()` on every
  // cell (three dependent loads instead of one).
  const std::uint64_t* const src_bits_ptr = src_bits.data();

  // The compact entry word must represent every finite soft-copper fee.
  // Diagnostics, zero-price layers and restricted masks use the ordinary loop.
  const bool prepare_rows = !diagnostics && (L == 2 || L == 4) &&
      spec.allowed_layers == 0xFF && !spec.allow && !spec.via_allow &&
      std::ranges::min(physical_layer_costs(spec)) > 0 &&
      std::ranges::all_of(spec.layer_dirs, [](auto mask) { return mask == kAllDirections; }) &&
      (!spec.allow_rip || spec.rip_pen < kEntryMask - UINT16_MAX) &&
      static_cast<std::size_t>(plane) <= kMaxPreparedCells;
  // Every valid seed has distance zero. When the initial group itself reaches
  // the threshold we can prepare its rows before the first pop.
  auto handoff_after = prepare_rows ? kPrepareAfterSettled : UINT64_MAX;
  if (prepare_rows && heap.seed_count() >= kPrepareAfterSettled) handoff_after = 0;
  while (!heap.empty()) {
    if (relaxations == handoff_after) {
      const auto flag_words = (static_cast<std::size_t>(H) + sizeof(std::uint32_t) - 1) /
                              sizeof(std::uint32_t);
      if (auto* entries = prepared_cell_storage(static_cast<std::size_t>(plane) + flag_words)) {
        const FieldWindow window{x0, y0, x1, y1};
        const auto* sources = any_src ? src_bits_ptr : nullptr;
        if (L == 2) {
          continue_with_prepared_rows<2>(spec, window, div_w, sources, entries, dist, heap,
                                         relaxations, best_src);
        } else {
          continue_with_prepared_rows<4>(spec, window, div_w, sources, entries, dist, heap,
                                         relaxations, best_src);
        }
        break;
      }
      // Other workers can own the available scratch. Continue this exact heap
      // through the general loop without retrying the allocation on stale pops.
      handoff_after = UINT64_MAX;
    }
    const auto [d, u] = heap.pop();
    // Early stop: once the smallest unsettled key is larger than the closest
    // source cell already reached, no remaining cell can produce a shorter
    // path.  Every cell with a smaller distance is final, so the caller's
    // source scan and trace-back see exactly the same result as a full field.
    if (best_src != kDistInf && d > best_src) break;
    if (d > dist[u]) continue;
    if (diagnostics) {
      if ((diagnostics->max_settled && relaxations >= diagnostics->max_settled) ||
          ((relaxations & 1023u) == 0 &&
           std::chrono::steady_clock::now() >= diagnostics->deadline)) {
        capped = true;
        break;
      }
      diagnostics->state[u] = d == kDistInf ? FieldCell::Overflow : FieldCell::Settled;
    }
    ++relaxations;

    // `fast_div` returns the quotient: `rem / W` is the row, `rem % W` the column.
    const int layer = static_cast<int>(fast_div(div_n, static_cast<std::uint32_t>(u)));
    const int rem = u - layer * N;
    const int uy = static_cast<int>(fast_div(div_w, static_cast<std::uint32_t>(rem)));
    const int ux = rem - uy * W;
    // Early-stop source test: a bbox reject, then one bit from the per-field
    // bitset.  The distance condition is unchanged (first reached source wins,
    // and `d` is popped in nondecreasing order, so this is the minimum over all
    // reached sources).
    if (any_src && ux >= sx0 && ux <= sx1 && uy >= sy0 && uy <= sy1 && d < best_src) {
      const auto uu = static_cast<std::size_t>(u);
      if ((src_bits_ptr[uu >> 6] >> (uu & 63u)) & 1u) best_src = d;
    }

    const int row_base = layer * N + uy * W;
    const bool all_dirs = spec.layer_dirs[static_cast<std::size_t>(layer)] == kAllDirections;
    const std::uint32_t layer_cost = spec.layer_costs[layer];


    // One pass over the cell: layer mask, occupancy and entry price together.
    // The old version called `passable` (a division by N) and then re-read
    // `occ` for the entry cost, i.e. two extra random loads per edge.
    auto relax = [&](int v, int vlayer, std::uint32_t w, int dx, int dy) {
      if (v < 0 || v >= plane) return;
      const std::uint32_t step = vlayer == layer ? w * layer_cost : w;
      const std::uint64_t lower_bound = static_cast<std::uint64_t>(d) + step;
      // All entry penalties are nonnegative. Diagnostics must still record
      // overflow even when the stored distance is the infinity sentinel.
      if (!diagnostics && dist[v] <= lower_bound) return;
      // The field is solved backwards from the targets: relaxing u -> v is the
      // same move as travelling v -> u.  Gate on the travel direction, which is
      // what the trace-back checks; using (dx,dy) here enforced the negated mask
      // and broke asymmetric directions such as `--direction 0,90`.
      if (!all_dirs && !direction_allowed(spec.layer_dirs[static_cast<std::size_t>(layer)], -dx, -dy))
        return;
      if (((spec.allowed_layers >> vlayer) & 1u) == 0) return;
      if (spec.allow != nullptr && spec.allow[v] == 0) return;
      // A3: one packed load for occupancy, fixed and history.  `hist` is only
      // needed for foreign soft copper, but it lives in the same word.
      const std::uint32_t cell = g.cells[v];
      const std::uint8_t o = cell_word_occ(cell);
      if (o == kOccConflict) return;
      if (cell_word_fixed(cell) != 0 && o != net) return;  // pads and holes, incl. net-0 pads
      std::uint64_t entry = 0;
      if (o != 0 && o != net) {
        if (!spec.allow_rip) return;
        entry = static_cast<std::uint64_t>(rip) + cell_word_hist(cell);
      }
      // Saturate instead of wrapping: a huge `--rip-pen` used to turn the
      // penalty into a tiny number and made the router rip a wall it was told
      // to avoid.
      const std::uint64_t nd64 = lower_bound + entry;
      if (nd64 >= kDistInf) {
        if (diagnostics && dist[v] == kDistInf && diagnostics->state[v] == FieldCell::Unseen) {
          diagnostics->state[v] = FieldCell::OverflowQueued;
          heap.push(kDistInf, v);
        }
        return;
      }
      const std::uint32_t nd = static_cast<std::uint32_t>(nd64);
      if (nd < dist[v]) {
        dist[v] = nd;
        heap.push(nd, v);
      }
    };

    // Orthogonal and diagonal within the layer, bounded by the window on each
    // side independently.  A single "inside" flag would drop the diagonals that
    // point *into* the window from its edge, which makes the field strictly
    // worse than a per-neighbour bounds check.
    if (uy > y0) {
      relax(row_base - W + ux, layer, kCostStraight, 0, -1);
      if (ux > x0) relax(row_base - W + ux - 1, layer, kCostDiagonal, -1, -1);
      if (ux < x1) relax(row_base - W + ux + 1, layer, kCostDiagonal, 1, -1);
    }
    if (uy < y1) {
      relax(row_base + W + ux, layer, kCostStraight, 0, 1);
      if (ux > x0) relax(row_base + W + ux - 1, layer, kCostDiagonal, -1, 1);
      if (ux < x1) relax(row_base + W + ux + 1, layer, kCostDiagonal, 1, 1);
    }
    if (ux > x0) relax(row_base + ux - 1, layer, kCostStraight, -1, 0);
    if (ux < x1) relax(row_base + ux + 1, layer, kCostStraight, 1, 0);

    // Layer change.  The caller gates the orthogonal and diagonal moves by the
    // window bounds; the via edge must be gated too, otherwise the field leaks
    // outside the window one layer at a time.
    // Where a via may go.  The conservative mask forbids one near any copper;
    // the own-copper exemption lets a via sit on the net's own track (the mask
    // is net-agnostic), and the permissive mode additionally accepts a cell
    // holding foreign *soft* copper, because the commit check can rip it.  All
    // three paths stay off pads (`fixed`).
    // A via on the net's own copper must still clear every pad and hole within
    // its diameter; `via_ok_fixed` is exactly that test (pads and holes only,
    // soft copper ignored).  One pass over the layers serves all three
    // questions (own copper, any fixed pad/hole, any conflict); three separate
    // helpers were three L-deep reads per popped cell.
    bool any_own = false;
    bool any_fixed = false;
    bool any_conflict = false;
    for (int l = 0; l < L; ++l) {
      const std::size_t at = static_cast<std::size_t>(l) * N + rem;
      // A3: one load per layer instead of two (occ + fixed).
      const std::uint32_t cell = g.cells[at];
      const std::uint8_t o = cell_word_occ(cell);
      any_own = any_own || o == net;
      any_fixed = any_fixed || cell_word_fixed(cell) != 0;
      any_conflict = any_conflict || o == kOccConflict;
    }
    const bool own_here = any_own && !any_fixed && g.via_ok_fixed[rem];
    const bool soft_foreign = spec.permissive_via && !any_fixed;
    if (spec.allow_via && (!spec.via_allow || spec.via_allow[rem]) &&
        (g.via_ok[rem] || own_here || soft_foreign) &&
        !any_conflict && ux >= x0 && ux <= x1 && uy >= y0 && uy <= y1) {
      // A through via offers one edge to every other copper layer.
      for (int other = 0; other < L; ++other) {
        if (other == layer) continue;
        if (((spec.allowed_layers >> other) & 1u) == 0) continue;
        relax(other * N + rem, other, spec.via_cost, 0, 0);
      }
    }
  }

  if (stats) {
    stats->relaxations += relaxations;
    stats->capped = capped;
    stats->ms = ms_since(t0);
    stats->gpu = false;
    stats->early_stopped = best_src != kDistInf;
    stats->stop_distance = best_src;
    // Preserve the diagnostic set when the GPU field was rejected, so a silent
    // fallback is visible in the report.
    if (stats->backend == nullptr || stats->backend[0] == '\0') stats->backend = "cpu";
  }
  return true;
}

namespace {

/// Verify a computed field against the Bellman condition on a stride sample.
/// A wrong field silently produces illegal routes, so an unverifiable backend
/// result is thrown away rather than trusted.
[[nodiscard]] bool field_is_sound(const FieldSpec& spec, std::span<const std::int32_t> targets,
                                  const std::uint32_t* dist) {
  const Grid& g = *spec.grid;
  const int W = g.W, H = g.H, N = g.N;
  const std::size_t total = static_cast<std::size_t>(g.L) * static_cast<std::size_t>(N);
  const std::size_t step = std::max<std::size_t>(1, total / 4000);

  for (std::size_t i = 0; i < total; i += step) {
    const int layer = static_cast<int>(i / static_cast<std::size_t>(N));
    const int rem = static_cast<int>(i % static_cast<std::size_t>(N));
    const int x = rem % W, y = rem / W;
    const std::uint32_t d = dist[i];
    if (d == kDistInf || d == 0) continue;

    // The Bellman check must charge the entry cost of *this* cell, not of the
    // predecessor: entering `i` is what costs rip_pen + hist[i].  Getting this
    // backwards made the checker reject a correct field by a constant offset.
    // A3: the same packed word carries occ and hist, so this stays one load.
    // The plain `/` and `%` above stay on purpose: this function is the
    // independent validator, not the hot path.
    const std::uint32_t self = g.cells[i];
    std::uint32_t entry = 0;
    {
      const std::uint8_t oi = cell_word_occ(self);
      if (oi != 0 && oi != spec.net) entry = spec.rip_pen + cell_word_hist(self);
    }
    std::uint32_t best = kDistInf;
    for (int dy = -1; dy <= 1; ++dy) {
      for (int dx = -1; dx <= 1; ++dx) {
        if (!dx && !dy) continue;
        const int nx = x + dx, ny = y + dy;
        if (nx < 0 || ny < 0 || nx >= W || ny >= H) continue;
        const int v = g.idx(layer, nx, ny);
        const std::uint32_t dv = dist[v];
        if (dv == kDistInf) continue;
        const std::uint32_t w = (dx && dy) ? kCostDiagonal : kCostStraight;
        best = std::min(best, dv + w + entry);
      }
    }
    if (spec.allow_via && (!spec.via_allow || spec.via_allow[rem])) {
      // Mirror `compute_field_cpu`: a net-owned copper cell may hold a via when
      // no fixed pad/hole is there.  Using `via_ok` alone rejected the CPU's
      // own-copper bridge and made the GPU field look unsound.
      bool any = false, any_fixed = false;
      for (int l = 0; l < g.L; ++l) {
        const std::uint32_t cell = g.cells[static_cast<std::size_t>(l) * N + rem];
        any = any || cell_word_occ(cell) == spec.net;
        any_fixed = any_fixed || cell_word_fixed(cell) != 0;
      }
      const bool own_here = any && !any_fixed && g.via_ok_fixed[rem];
      const bool soft_foreign = spec.permissive_via && !any_fixed;
      if (g.via_ok[rem] || own_here || soft_foreign) {
        for (int ol = 0; ol < g.L; ++ol) {
          if (ol == layer) continue;
          const int ov = g.idx(ol, x, y);
          if (dist[ov] != kDistInf)
            best = std::min(best, dist[ov] + spec.via_cost + entry);
        }
      }
    }
    if (best != d) {
      {
        const std::uint32_t cell = g.cells[i];
        std::fprintf(stderr,
                     "field mismatch cell %zu L%d (%d,%d): dist=%u best=%u occ=%u fixed=%u "
                     "via_ok=%u\n",
                     i, layer, x, y, d, best, static_cast<unsigned>(cell_word_occ(cell)),
                     static_cast<unsigned>(cell_word_fixed(cell)), g.via_ok[rem]);
      }
      return false;
    }
  }
  const FieldWindow fw = field_window(g, spec);
  const int wx0 = fw.x0, wy0 = fw.y0, wx1 = fw.x1, wy1 = fw.y1;
  for (const auto t : targets) {
    if (t < 0 || static_cast<std::size_t>(t) >= total) continue;
    {
      const int rem = t % N;
      const int tx = rem % W;
      const int ty = rem / W;
      if (tx < wx0 || tx > wx1 || ty < wy0 || ty > wy1) continue;
    }
    // Both backends skip a seed they cannot enter; do not demand a 0 there.
    if (!passable(g, spec, t, t / N)) continue;
    if (dist[t] != 0) {
      if (std::getenv("OPENPDA_FIELD_DEBUG"))
        std::fprintf(stderr, "field: seed %d not zero (dist=%u occ=%u)\n", t, dist[t],
                     static_cast<unsigned>(g.cell_occ(static_cast<std::size_t>(t))));
      return false;
    }
  }
  return true;
}

}  // namespace

namespace {
std::size_t g_gpu_min_area = 5'000'000;
}  // namespace

void set_gpu_min_area(std::size_t cells) { g_gpu_min_area = cells; }
std::size_t gpu_min_area() { return g_gpu_min_area; }

namespace {

// Octile distance in an unobstructed grid of tile origins. Padding avoids
// special cases at the four edges in both sweeps.
constexpr int kTraceTile = 16;
constexpr int kNoTerminal = INT32_MAX / 4;

void terminal_lower_bounds(std::vector<int>& price, int stride, int rows) {
  const int columns = stride - 2;
  for (int y = 1; y <= rows; ++y) {
    for (int x = 1; x <= columns; ++x) {
      const int i = y * stride + x;
      price[i] = std::min({price[i], price[i - 1] + 10, price[i - stride] + 10,
                           std::min(price[i - stride - 1], price[i - stride + 1]) + 14});
    }
  }
  for (int y = rows; y >= 1; --y) {
    for (int x = columns; x >= 1; --x) {
      const int i = y * stride + x;
      price[i] = std::min({price[i], price[i + 1] + 10, price[i + stride] + 10,
                           std::min(price[i + stride - 1], price[i + stride + 1]) + 14});
    }
  }
  // Moving both endpoints from their tile origins to actual cells can
  // shorten their relative displacement by at most one tile diagonal.
  for (int& v : price) {
    if (v != kNoTerminal) v = std::max(0, v * kTraceTile - 14 * (kTraceTile - 1));
  }
}

bool try_terminal_window(const FieldSpec& spec, std::span<const std::int32_t> targets,
                         std::uint32_t* dist, FieldStats& stats) {
  const Grid& grid = *spec.grid;
  const FieldWindow window = field_window(grid, spec);
  // Tile bounds are expressed in unit planar prices. Even a path that
  // changes layers must pay the smallest physical multiplier for each move.
  const auto min_price = std::ranges::min(physical_layer_costs(spec));
  if (min_price == 0) return false;
  const int columns = (window.x1 - window.x0) / kTraceTile + 1;
  const int rows = (window.y1 - window.y0) / kTraceTile + 1;
  const int stride = columns + 2;
  const int words = stride * (rows + 2);
  // Bound reusable scratch in a worker, including both target index lists.
  if (columns * rows < 32 || words > 262'144 || targets.size() > 524'288) return false;
  struct TileRun { int tile; std::uint32_t end; };
  thread_local std::vector<int> from_source, from_target, seeds;
  thread_local std::vector<TileRun> target_runs;
  from_source.assign(words, kNoTerminal);
  from_target.assign(words, kNoTerminal);
  target_runs.clear();
  const auto by_layer = make_fast_div(grid.N, grid.cells.size() - 1);
  const auto by_width = make_fast_div(grid.W, grid.N - 1);
  // Items tend to emit consecutive cells on the same row. Every ID in
  // [first, first+count) shares its layer, row and tile in the clipped window.
  const auto visit_runs = [&](std::span<const int> cells, auto visit) {
    for (std::size_t i = 0; i < cells.size();) {
      const int cell = cells[i++];
      int tile = -1;
      if (cell >= 0 && static_cast<std::size_t>(cell) < grid.cells.size()) {
        const int xy = cell - static_cast<int>(fast_div(by_layer, cell)) * grid.N;
        const int y = static_cast<int>(fast_div(by_width, xy)), x = xy - y * grid.W;
        if (x >= window.x0 && x <= window.x1 && y >= window.y0 && y <= window.y1) {
          const int column = (x - window.x0) / kTraceTile;
          tile = ((y - window.y0) / kTraceTile + 1) * stride + column + 1;
          const int first_x = window.x0 + column * kTraceTile;
          const auto first = static_cast<unsigned>(cell - x + first_x);
          const auto count = static_cast<unsigned>(std::min(kTraceTile, window.x1 - first_x + 1));
          while (i < cells.size() && static_cast<unsigned>(cells[i]) - first < count) ++i;
        }
      }
      visit(tile, i);
    }
  };
  bool have_source = false;
  visit_runs(spec.sources, [&](int tile, std::size_t) {
    if (tile >= 0) {
      from_source[tile] = 0;
      have_source = true;
    }
  });
  if (!have_source) return false;
  terminal_lower_bounds(from_source, stride, rows);
  int nearest = kNoTerminal;
  visit_runs(targets, [&](int tile, std::size_t end) {
    const auto stop = static_cast<std::uint32_t>(end);  // targets.size() is capped above.
    if (!target_runs.empty() && target_runs.back().tile == tile) target_runs.back().end = stop;
    else target_runs.push_back({tile, stop});
    if (tile >= 0) {
      from_target[tile] = 0;
      nearest = std::min(nearest, from_source[tile]);
    }
  });
  if (nearest == kNoTerminal) return false;
  terminal_lower_bounds(from_target, stride, rows);
  std::uint64_t budget = std::max(1000, nearest + 600);
  for (int attempt = 0; attempt < 3; ++attempt) {
    FieldWindow tiles{columns, rows, 0, 0};
    for (int y = 1; y <= rows; ++y) {
      for (int x = 1; x <= columns; ++x) {
        const int i = y * stride + x;
        if (static_cast<std::uint64_t>(from_source[i]) + from_target[i] > budget) continue;
        tiles.x0 = std::min(tiles.x0, x);
        tiles.y0 = std::min(tiles.y0, y);
        tiles.x1 = std::max(tiles.x1, x);
        tiles.y1 = std::max(tiles.y1, y);
      }
    }
    // The tile containing the nearest target always meets this budget.
    const FieldWindow crop{window.x0 + (tiles.x0 - 1) * kTraceTile,
                           window.y0 + (tiles.y0 - 1) * kTraceTile,
                           std::min(window.x1, window.x0 + tiles.x1 * kTraceTile - 1),
                           std::min(window.y1, window.y0 + tiles.y1 * kTraceTile - 1)};
    // A cheaper or tied route missing from the trial must either start at
    // an omitted target or visit a tile immediately outside the rectangle.
    std::uint64_t omitted = UINT64_MAX;
    seeds.clear();
    std::size_t first = 0, keep_from = 0;
    for (const auto& run : target_runs) {
      if (run.tile < 0 || static_cast<unsigned>(from_source[run.tile]) > budget) {
        if (keep_from < first) seeds.insert(seeds.end(), targets.begin() + keep_from, targets.begin() + first);
        keep_from = run.end;
        if (run.tile >= 0) omitted = std::min<std::uint64_t>(omitted, from_source[run.tile]);
      }
      first = run.end;
    }
    seeds.insert(seeds.end(), targets.begin() + keep_from, targets.end());
    const auto boundary = [&](int x, int y) {
      const int i = y * stride + x;
      const auto lower = static_cast<std::uint64_t>(from_source[i]) + from_target[i];
      omitted = std::min(omitted, lower);
    };
    for (int y = std::max(1, tiles.y0 - 1); y <= std::min(rows, tiles.y1 + 1); ++y) {
      if (tiles.x0 > 1) boundary(tiles.x0 - 1, y);
      if (tiles.x1 < columns) boundary(tiles.x1 + 1, y);
    }
    for (int x = tiles.x0; x <= tiles.x1; ++x) {
      if (tiles.y0 > 1) boundary(x, tiles.y0 - 1);
      if (tiles.y1 < rows) boundary(x, tiles.y1 + 1);
    }
    if (omitted == UINT64_MAX) return false;  // The ordinary window already suffices.
    auto local = spec;
    local.window = Rect{crop.x0 * grid.cell, crop.y0 * grid.cell,
                        crop.x1 * grid.cell, crop.y1 * grid.cell};
    FieldStats trial;
    compute_field_cpu(local, seeds, dist, &trial);
    const auto work = stats.relaxations + trial.relaxations;
    const auto unit_price = trial.stop_distance / min_price;
    if (trial.early_stopped && unit_price < omitted) {
      stats = trial;
      stats.relaxations = work;
      return true;
    }
    stats.relaxations = work;
    budget = trial.early_stopped ? unit_price : budget * 3;
  }
  return false;
}
}  // namespace

void compute_trace_field_cpu(const FieldSpec& spec, std::span<const std::int32_t> targets,
                             std::uint32_t* dist, FieldStats& stats) {
  const auto start = Clock::now();
  if (spec.grid && spec.grid->cell > 0 && !spec.grid->cells.empty() && !spec.diagnostics &&
      !spec.sources.empty() && !targets.empty() &&
      spec.grid->cells.size() <= kMaxPreparedCells) {
    try {
      if (try_terminal_window(spec, targets, dist, stats)) {
        stats.ms = ms_since(start);
        return;
      }
    } catch (const std::bad_alloc&) {
      // The ordinary field can reuse the caller's distance plane.
    }
  }
  compute_field(spec, targets, dist, false, &stats);
  stats.ms = ms_since(start);
}

void compute_field(const FieldSpec& spec, std::span<const std::int32_t> targets,
                   std::uint32_t* dist, bool use_gpu, FieldStats* stats) {
  const std::size_t cells_guard =
      spec.grid == nullptr || spec.grid->cell <= 0
          ? 0
          : static_cast<std::size_t>(spec.grid->L) * static_cast<std::size_t>(spec.grid->N);
  if (cells_guard == 0) {
    if (stats != nullptr) {
      stats->relaxations = 0;
      stats->ms = 0.0;
      stats->gpu = false;
      stats->backend = "cpu";
    }
    return;
  }
  const Grid& g = *spec.grid;
  const std::size_t cells = static_cast<std::size_t>(g.L) * static_cast<std::size_t>(g.N);

  // The field is only worth a GPU trip when the region is large; below that the
  // launch and copy dominate.
  std::size_t area = cells;
  if (spec.window.valid()) {
    const auto cw = static_cast<std::size_t>(spec.window.width() / g.cell + 1);
    const auto ch = static_cast<std::size_t>(spec.window.height() / g.cell + 1);
    area = static_cast<std::size_t>(g.L) * cw * ch;
  }

  // The CUDA kernels walk every via edge now, so a thicker stack is supported;
  // the soundness check still guards against a wrong field.

  // The GPU kernel does not implement the layer mask, the permissive via model
  // or the own-copper via exemption.  Declining those fields is correct (the
  // CPU computes them); letting the GPU price a forbidden layer was not.
  const bool gpu_supports_case =
      spec.allowed_layers == 0xFF && !spec.permissive_via && !spec.diagnostics && !spec.via_allow &&
      spec.layer_costs == kUnitLayerCosts &&
      std::all_of(spec.layer_dirs.begin(), spec.layer_dirs.end(),
                  [](std::uint8_t v) { return v == 0xFF; });
  const bool field_dbg = std::getenv("OPENPDA_FIELD_DEBUG") != nullptr;
  if (use_gpu && gpu_supports_case && spec.allow == nullptr && area >= g_gpu_min_area &&
      gpu_available()) {
    if (field_dbg) std::fprintf(stderr, "  [field] area=%zu -> trying gpu\n", area);
    if (compute_field_gpu(spec, targets, dist, stats)) {
      // A wrong field silently produces illegal routes, so an unverifiable
      // backend result is thrown away rather than trusted.
      if (field_is_sound(spec, targets, dist)) {
        // B2: certify the seal on the returned host copy with the same routine
        // the CPU path uses, so the two backends cannot disagree about it.
        publish_seal(g, spec, targets, dist, stats);
        return;
      }
      if (field_dbg) std::fprintf(stderr, "  [field] gpu rejected by self-check\n");
      if (stats) {
        stats->backend = "cpu (gpu field rejected by self-check)";
        stats->gpu = false;
      }
    } else if (field_dbg) {
      std::fprintf(stderr, "  [field] gpu declined\n");
    }
  }
  compute_field_cpu(spec, targets, dist, stats);
  if (spec.diagnostics) return;
  // B2: same certificate on the CPU field.  The certificate itself is cold: it
  // walks the source/target lists and, only when no source was reached, the
  // window perimeter.  This is also why `compute_field_cpu` keeps its original
  // body: the frozen PGO profile is keyed by the structural hash of each
  // function, and an edit there would silently throw its profile counts away.
  publish_seal(g, spec, targets, dist, stats);
}

}  // namespace openpda

