// Exact geometry: signed point distances, copper-to-copper clearance,
// connectivity and the pair-wise legality gate.
//
// This is a port of the reference Python implementation in
// `src/openpda/pcb/maze_router.py`: `_pt_seg`, `_orient`, `_seg_seg`,
// `_local`, `point_distance`, `_seg_pad`, `clearance`, `shares_layer`,
// `touches`, `_edge_gap`, and the bbox rule from `Item.__init__`.  Lengths are
// nanometres where the reference uses mm; the maths is otherwise unchanged,
// including the places where the reference deliberately short-cuts (for
// example `_seg_pad` reports the whole overlap as soon as a segment endpoint
// lies inside the pad's inner rectangle, instead of the true penetration).
#include "openpda/geom.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>
#include <utility>
#include <vector>

namespace openpda::geom {
namespace {

/// The reference tests connectivity with `_EPS = 1e-6` mm, i.e. one nanometre:
/// an anchor within a nanometre of the copper counts as inside it.
constexpr double kTouchEps = 1.0;

/// A point in nm as a double, so the arithmetic below mirrors the reference
/// exactly (which works in mm floats) instead of re-quantising to whole nm.
struct P2 {
  double x = 0.0;
  double y = 0.0;
};

[[nodiscard]] P2 as_p2(Pt p) {
  return P2{static_cast<double>(p.x), static_cast<double>(p.y)};
}

/// `Item::b` is only meaningful for a segment; a via and a pad are points.  The
/// reference enforces that in its constructor (`x2, y2 = x1, y1` for non-SEG).
[[nodiscard]] Pt end_of(const Item& item) {
  return item.kind == Kind::Segment ? item.b : item.a;
}

/// Twice the signed area of (a, b, c); positive when a->b->c turns left.
[[nodiscard]] double orient(P2 a, P2 b, P2 c) {
  return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

/// Reference `_pt_seg`: distance from `p` to the closed segment s0-s1.
[[nodiscard]] double pt_seg(P2 p, P2 s0, P2 s1) {
  const double dx = s1.x - s0.x;
  const double dy = s1.y - s0.y;
  const double l2 = dx * dx + dy * dy;
  if (l2 <= 1e-18) return std::hypot(p.x - s0.x, p.y - s0.y);
  double t = ((p.x - s0.x) * dx + (p.y - s0.y) * dy) / l2;
  t = t < 0.0 ? 0.0 : (t > 1.0 ? 1.0 : t);
  return std::hypot(p.x - (s0.x + t * dx), p.y - (s0.y + t * dy));
}

/// Reference `_seg_seg`: 0 for a proper crossing, else the smallest of the four
/// point-to-segment distances.  Touching counts as 0.
[[nodiscard]] double seg_seg(P2 a0, P2 a1, P2 b0, P2 b1) {
  const double d1 = orient(b0, b1, a0);
  const double d2 = orient(b0, b1, a1);
  const double d3 = orient(a0, a1, b0);
  const double d4 = orient(a0, a1, b1);
  if (d1 * d2 < 0.0 && d3 * d4 < 0.0) return 0.0;
  return std::min({pt_seg(a0, b0, b1), pt_seg(a1, b0, b1), pt_seg(b0, a0, a1),
                   pt_seg(b1, a0, a1)});
}

/// Reference `_local`: the point in the pad's own (rotated) frame.
[[nodiscard]] P2 local(const Item& pad, Pt p) {
  const double dx = static_cast<double>(p.x - pad.a.x);
  const double dy = static_cast<double>(p.y - pad.a.y);
  return P2{dx * pad.ca + dy * pad.sa, -dx * pad.sa + dy * pad.ca};
}

/// Reference `_seg_pad`: a track against a rounded pad.
[[nodiscard]] double seg_pad(const Item& s, const Item& pad) {
  const P2 a = local(pad, s.a);
  const P2 b = local(pad, end_of(s));
  // Inner (unrounded) rectangle of the pad.
  const double hx = static_cast<double>(pad.hx - pad.radius);
  const double hy = static_cast<double>(pad.hy - pad.radius);
  if ((std::fabs(a.x) <= hx && std::fabs(a.y) <= hy) ||
      (std::fabs(b.x) <= hx && std::fabs(b.y) <= hy)) {
    return -static_cast<double>(pad.radius) - static_cast<double>(s.radius);
  }
  const P2 c0{-hx, -hy};
  const P2 c1{hx, -hy};
  const P2 c2{hx, hy};
  const P2 c3{-hx, hy};
  const double d = std::min({seg_seg(a, b, c0, c1), seg_seg(a, b, c1, c2),
                             seg_seg(a, b, c2, c3), seg_seg(a, b, c3, c0)});
  return d - static_cast<double>(pad.radius) - static_cast<double>(s.radius);
}

}  // namespace

double point_segment(Pt p, Pt a, Pt b) { return pt_seg(as_p2(p), as_p2(a), as_p2(b)); }

double point_distance(const Item& item, Pt p) {
  if (item.kind == Kind::Pad) {
    const P2 uv = local(item, p);
    const double qx = std::fabs(uv.x) - static_cast<double>(item.hx - item.radius);
    const double qy = std::fabs(uv.y) - static_cast<double>(item.hy - item.radius);
    const double outside = std::hypot(std::max(qx, 0.0), std::max(qy, 0.0));
    return outside + std::min(std::max(qx, qy), 0.0) - static_cast<double>(item.radius);
  }
  return pt_seg(as_p2(p), as_p2(item.a), as_p2(end_of(item))) -
         static_cast<double>(item.radius);
}

double clearance(const Item& a, const Item& b) {
  // The reference sorts by kind (SEG < VIA < PAD) so the pad, if any, is second.
  const Item* lo = &a;
  const Item* hi = &b;
  if (lo->kind > hi->kind) std::swap(lo, hi);
  const Item& first = *lo;
  const Item& second = *hi;

  if (second.kind == Kind::Pad) {
    if (first.kind == Kind::Segment) return seg_pad(first, second);
    return point_distance(second, first.a) - static_cast<double>(first.radius);
  }
  const double radii =
      static_cast<double>(first.radius) + static_cast<double>(second.radius);
  if (first.kind == Kind::Segment && second.kind == Kind::Segment) {
    return seg_seg(as_p2(first.a), as_p2(first.b), as_p2(second.a), as_p2(second.b)) -
           radii;
  }
  // A via against a segment (or another via): a disc against a capsule/disc.
  return pt_seg(as_p2(second.a), as_p2(first.a), as_p2(end_of(first))) - radii;
}

// ------------------------------------------------------- exact integer geometry
//
// Every accept/reject decision in the router goes through the predicates below.
// They work on the integer-nm coordinates directly, so the answer for a given
// board is a pure function of the board and cannot change when PGO re-inlines
// the caller or the linker moves a function.  A pad rotation is the one double
// input; it is quantised to 1/2^24 before use, which bounds the error to less
// than one nanometre.

namespace {

using i128 = __int128;

struct IPt {
  std::int64_t x = 0;
  std::int64_t y = 0;
};

/// Pad rotation is stored as cos/sin in a fixed-point circle.  2^24 keeps the
/// product coordinate * cos inside int64 for any board smaller than ~500 m and
/// makes the local coordinate error below 1 nm.
constexpr std::int64_t kRotScale = 1LL << 24;

[[nodiscard]] IPt ipt(Pt p) { return IPt{p.x, p.y}; }

/// Nearest integer of `v / d`, halves away from zero.  `d` is positive.
[[nodiscard]] std::int64_t round_div(i128 v, std::int64_t d) {
  const i128 half = d / 2;
  if (v >= 0) return static_cast<std::int64_t>((v + half) / d);
  return static_cast<std::int64_t>(-((-v + half) / d));
}

/// The point in the pad's own frame, rounded to whole nm.  The rotation is
/// quantised first, so this is integer arithmetic after two rounding steps.
[[nodiscard]] IPt local_i(const Item& pad, Pt p) {
  const std::int64_t qc = std::llround(pad.ca * static_cast<double>(kRotScale));
  const std::int64_t qs = std::llround(pad.sa * static_cast<double>(kRotScale));
  const std::int64_t dx = p.x - pad.a.x;
  const std::int64_t dy = p.y - pad.a.y;
  const i128 lx = static_cast<i128>(dx) * qc + static_cast<i128>(dy) * qs;
  const i128 ly = static_cast<i128>(-dx) * qs + static_cast<i128>(dy) * qc;
  return IPt{round_div(lx, kRotScale), round_div(ly, kRotScale)};
}

/// Twice the signed area; positive when a->b->c turns left.
[[nodiscard]] i128 orient_i(IPt a, IPt b, IPt c) {
  return static_cast<i128>(b.x - a.x) * (c.y - a.y) -
         static_cast<i128>(b.y - a.y) * (c.x - a.x);
}

/// True when the distance from `p` to the closed segment a-b is at least `need`.
[[nodiscard]] bool point_seg_at_least(IPt p, IPt a, IPt b, i128 need) {
  if (need <= 0) return true;
  const std::int64_t dx = b.x - a.x;
  const std::int64_t dy = b.y - a.y;
  const std::int64_t wx = p.x - a.x;
  const std::int64_t wy = p.y - a.y;
  const i128 l2 = static_cast<i128>(dx) * dx + static_cast<i128>(dy) * dy;
  if (l2 == 0) return static_cast<i128>(wx) * wx + static_cast<i128>(wy) * wy >= need * need;
  const i128 dot = static_cast<i128>(wx) * dx + static_cast<i128>(wy) * dy;
  if (dot <= 0) return static_cast<i128>(wx) * wx + static_cast<i128>(wy) * wy >= need * need;
  if (dot >= l2) {
    const std::int64_t vx = p.x - b.x;
    const std::int64_t vy = p.y - b.y;
    return static_cast<i128>(vx) * vx + static_cast<i128>(vy) * vy >= need * need;
  }
  const i128 cross = static_cast<i128>(wx) * dy - static_cast<i128>(wy) * dx;
  return cross * cross >= need * need * l2;
}

/// True when the distance between the two closed segments is at least `need`.
/// A proper crossing answers false; every other case is the minimum of the four
/// endpoint-to-segment distances, exactly as `seg_seg` defines it.
[[nodiscard]] bool seg_seg_at_least(IPt a0, IPt a1, IPt b0, IPt b1, i128 need) {
  if (need <= 0) return true;
  const i128 d1 = orient_i(b0, b1, a0);
  const i128 d2 = orient_i(b0, b1, a1);
  const i128 d3 = orient_i(a0, a1, b0);
  const i128 d4 = orient_i(a0, a1, b1);
  if (d1 * d2 < 0 && d3 * d4 < 0) return false;
  return point_seg_at_least(a0, b0, b1, need) && point_seg_at_least(a1, b0, b1, need) &&
         point_seg_at_least(b0, a0, a1, need) && point_seg_at_least(b1, a0, a1, need);
}

/// True when the distance from `p` to the rounded rectangle is at least `req`.
/// `req` already includes the probe's copper radius; the pad's own corner
/// radius is part of the shape.
[[nodiscard]] bool pad_point_at_least(const Item& pad, Pt p, i128 req) {
  if (req <= 0) return true;
  const IPt l = local_i(pad, p);
  const std::int64_t rx = std::max<std::int64_t>(pad.hx - pad.radius, 0);
  const std::int64_t ry = std::max<std::int64_t>(pad.hy - pad.radius, 0);
  const std::int64_t qx = std::llabs(l.x) - rx;
  const std::int64_t qy = std::llabs(l.y) - ry;
  if (qx <= 0 && qy <= 0) {
    // Inside the inner rectangle: signed distance is max(qx,qy) - radius.
    return static_cast<i128>(std::max(qx, qy)) - pad.radius >= req;
  }
  const i128 ox = std::max<std::int64_t>(qx, 0);
  const i128 oy = std::max<std::int64_t>(qy, 0);
  const i128 r = req + pad.radius;
  if (r <= 0) return true;
  return ox * ox + oy * oy >= r * r;
}

/// True when the distance from the capsule `s` to the rounded pad is at least
/// `need`.  Mirrors `seg_pad`: the inner-rectangle shortcut reports the maximum
/// penetration, which cannot satisfy a non-negative requirement.
[[nodiscard]] bool pad_seg_at_least(const Item& s, const Item& pad, i128 need) {
  if (need <= 0) return true;
  const IPt a = local_i(pad, s.a);
  const IPt b = local_i(pad, end_of(s));
  const std::int64_t rx = std::max<std::int64_t>(pad.hx - pad.radius, 0);
  const std::int64_t ry = std::max<std::int64_t>(pad.hy - pad.radius, 0);
  const auto inside = [&](const IPt& q) {
    return std::llabs(q.x) <= rx && std::llabs(q.y) <= ry;
  };
  if (inside(a) || inside(b))
    return static_cast<i128>(-pad.radius) - s.radius >= need;
  const i128 req = need + pad.radius + s.radius;
  if (req <= 0) return true;
  const IPt c0{-rx, -ry};
  const IPt c1{rx, -ry};
  const IPt c2{rx, ry};
  const IPt c3{-rx, ry};
  return seg_seg_at_least(a, b, c0, c1, req) && seg_seg_at_least(a, b, c1, c2, req) &&
         seg_seg_at_least(a, b, c2, c3, req) && seg_seg_at_least(a, b, c3, c0, req);
}

}  // namespace

bool clear_enough(const Item& a, const Item& b, nm need) {
  if (need <= 0) return true;
  const Item* lo = &a;
  const Item* hi = &b;
  if (lo->kind > hi->kind) std::swap(lo, hi);
  if (hi->kind == Kind::Pad) {
    if (lo->kind == Kind::Segment) return pad_seg_at_least(*lo, *hi, need);
    return pad_point_at_least(*hi, lo->a, static_cast<i128>(need) + lo->radius);
  }
  const i128 req = static_cast<i128>(need) + lo->radius + hi->radius;
  if (req <= 0) return true;
  if (lo->kind == Kind::Segment && hi->kind == Kind::Segment)
    return seg_seg_at_least(ipt(lo->a), ipt(lo->b), ipt(hi->a), ipt(hi->b), req);
  // A via against a segment (or another via): a disc against a capsule.
  return point_seg_at_least(ipt(hi->a), ipt(lo->a), ipt(end_of(*lo)), req);
}

bool inside_outline(std::span<const std::vector<Pt>> loops, Pt p) {
  bool inside = false;
  for (const auto& loop : loops) {
    if (loop.size() < 3) continue;
    for (std::size_t i = 0; i < loop.size(); ++i) {
      const Pt a = loop[i];
      const Pt b = loop[(i + 1) % loop.size()];
      if ((a.y > p.y) == (b.y > p.y)) continue;
      const i128 lhs = static_cast<i128>(p.x - a.x) * (b.y - a.y);
      const i128 rhs = static_cast<i128>(b.x - a.x) * (p.y - a.y);
      if (b.y > a.y ? lhs < rhs : lhs > rhs) inside = !inside;
    }
  }
  return inside;
}

bool point_clear_of(std::span<const std::vector<Pt>> loops, Pt p, nm need) {
  for (const auto& loop : loops) {
    if (loop.size() < 2) continue;
    for (std::size_t i = 0; i < loop.size(); ++i) {
      if (!point_seg_at_least(ipt(p), ipt(loop[i]), ipt(loop[(i + 1) % loop.size()]),
                              need))
        return false;
    }
  }
  return true;
}

bool outline_clear(const Item& item, std::span<const std::vector<Pt>> loops, nm width,
                   nm height, nm need) {
  std::vector<std::vector<Pt>> rect;
  if (loops.empty()) {
    if (width <= 0 || height <= 0) return false;
    rect.push_back({Pt{0, 0}, Pt{width, 0}, Pt{width, height}, Pt{0, height}});
    loops = rect;
  }
  const nm grown = item.radius + need;
  if (item.kind == Kind::Segment) {
    for (const auto& loop : loops)
      for (std::size_t i = 0; i < loop.size(); ++i)
        if (!seg_seg_at_least(ipt(item.a), ipt(item.b), ipt(loop[i]),
                              ipt(loop[(i + 1) % loop.size()]), grown))
          return false;
    return inside_outline(loops, item.a) && inside_outline(loops, item.b);
  }
  if (item.kind == Kind::Via) {
    for (const auto& loop : loops)
      for (std::size_t i = 0; i < loop.size(); ++i)
        if (!point_seg_at_least(ipt(item.a), ipt(loop[i]),
                                ipt(loop[(i + 1) % loop.size()]), grown))
          return false;
    return inside_outline(loops, item.a);
  }
  // A pad: its centre and the four corners of its unrotated envelope are a
  // conservative sample (pads are fixed by definition; this exists for callers
  // that validate an input board).
  const std::array<Pt, 4> corners{Pt{item.a.x - item.hx, item.a.y - item.hy},
                                  Pt{item.a.x + item.hx, item.a.y - item.hy},
                                  Pt{item.a.x + item.hx, item.a.y + item.hy},
                                  Pt{item.a.x - item.hx, item.a.y + item.hy}};
  for (const Pt p : corners)
    if (!point_clear_of(loops, p, need) || !inside_outline(loops, p)) return false;
  return true;
}

Item drill_shape(const Item& item) {
  Item hole;
  hole.kind = Kind::Pad;
  hole.a = hole.b = Pt{item.a.x + item.drill_offset.x, item.a.y + item.drill_offset.y};
  hole.hx = item.drill / 2;
  hole.hy = (item.drill_y > 0 ? item.drill_y : item.drill) / 2;
  hole.radius = std::min(hole.hx, hole.hy);
  hole.ca = item.ca;
  hole.sa = item.sa;
  hole.layer_mask = item.layer_mask;
  return hole;
}

bool copper_hole_clear(const Item& copper, const Item& hole, nm need) {
  return need <= 0 || !hole.npth || copper.npth || !shares_layer(copper, hole) ||
         clear_enough(copper, drill_shape(hole), need);
}

bool drills_clear(const Item& a, const Item& b, nm need) {
  if (a.drill <= 0 || b.drill <= 0) return true;
  if (a.drill_y || b.drill_y || a.drill_offset != Pt{} || b.drill_offset != Pt{})
    return clear_enough(drill_shape(a), drill_shape(b), need);
  const __int128 distance = (static_cast<__int128>(a.drill) + b.drill) / 2 + need;
  const __int128 dx = static_cast<__int128>(a.a.x) - b.a.x;
  const __int128 dy = static_cast<__int128>(a.a.y) - b.a.y;
  return dx * dx + dy * dy >= distance * distance;
}

bool touches(const Item& a, const Item& b) {  if (!shares_layer(a, b)) return false;
  if (a.kind == Kind::Pad && b.kind == Kind::Pad) return false;

  const auto anchor_hits = [](const Item& first, const Item& second) {
    const auto hit = [&second](Pt p) { return point_distance(second, p) <= kTouchEps; };
    if (first.kind == Kind::Segment) return hit(first.a) || hit(first.b);
    return hit(first.a);
  };
  return anchor_hits(a, b) || anchor_hits(b, a);
}

Rect bbox(const Item& item) {
  // Pads use the diagonal of their half extents (the reference does not rotate
  // the box); everything else uses the copper radius.  Rounding the diagonal
  // outwards keeps the box a superset, which the `violations` sweep relies on.
  nm ext = item.radius;
  if (item.kind == Kind::Pad) {
    const double hx = static_cast<double>(item.hx);
    const double hy = static_cast<double>(item.hy);
    ext = static_cast<nm>(std::ceil(std::hypot(hx, hy)));
  }
  const Pt p2 = end_of(item);
  Rect box;
  box.x0 = std::min(item.a.x, p2.x) - ext;
  box.y0 = std::min(item.a.y, p2.y) - ext;
  box.x1 = std::max(item.a.x, p2.x) + ext;
  box.y1 = std::max(item.a.y, p2.y) + ext;
  if (item.npth && (item.drill_y || item.drill_offset != Pt{} || item.drill / 2 > ext)) {
    const Rect drill = bbox(drill_shape(item));
    box.x0 = std::min(box.x0, drill.x0);
    box.y0 = std::min(box.y0, drill.y0);
    box.x1 = std::max(box.x1, drill.x1);
    box.y1 = std::max(box.y1, drill.y1);
  }
  return box;
}

void violations(std::span<const Item> items, nm limit,
                std::vector<std::pair<std::uint32_t, std::uint32_t>>& out) {
  out.clear();
  const std::size_t n = items.size();
  if (n < 2) return;

  // Items may ask for more than the board default (a pad override such as a
  // mounting hole, or a --net-clearance value).  The sweep must reach the
  // largest requirement on the board, not the default, or a wide-clearance
  // pair is skipped before it is ever tested.
  nm reach = limit;
  for (const Item& it : items)
    if (it.clearance > 0) reach = std::max(reach, it.clearance);

  // The boxes already contain the copper, so two items whose boxes are further
  // apart than `reach` cannot violate.  Sort by left edge and sweep.
  //
  // C8: the box and order vectors are reusable scratch.  `violations` is not
  // re-entrant (the final gate and `score_board` are serial), and they are pure
  // temporaries; per-thread storage keeps a concurrent caller correct anyway.
  // `resize` is a no-op once the capacity exists, which is the allocation the
  // old version paid on every score.
  thread_local std::vector<Rect> boxes;
  thread_local std::vector<std::uint32_t> order;
  boxes.resize(n);
  order.resize(n);
  for (std::size_t i = 0; i < n; ++i) boxes[i] = bbox(items[i]);
  // A thread_local cannot be captured by a lambda; sort through a local alias.
  std::vector<Rect>& bx = boxes;

  std::iota(order.begin(), order.end(), std::uint32_t{0});
  std::sort(order.begin(), order.end(),
            [&bx](std::uint32_t lhs, std::uint32_t rhs) {
              if (bx[lhs].x0 != bx[rhs].x0) return bx[lhs].x0 < bx[rhs].x0;
              return lhs < rhs;
            });

  for (std::size_t s = 0; s < n; ++s) {
    const std::uint32_t i = order[s];
    const Rect bi = boxes[i];
    for (std::size_t t = s + 1; t < n; ++t) {
      const std::uint32_t j = order[t];
      const Rect bj = boxes[j];
      // `order` is sorted by x0, so once this fails no later item can reach.
      if (static_cast<double>(bj.x0) > static_cast<double>(bi.x1) + static_cast<double>(reach))
        break;
      if (static_cast<double>(bj.y0) > static_cast<double>(bi.y1) + static_cast<double>(reach))
        continue;
      if (static_cast<double>(bi.y0) > static_cast<double>(bj.y1) + static_cast<double>(reach))
        continue;

      const Item& it_i = items[i];
      const Item& it_j = items[j];
      if (it_i.net == it_j.net) continue;
      if (it_i.kind == Kind::Pad && it_j.kind == Kind::Pad) continue;
      if (!shares_layer(it_i, it_j)) continue;
      // Pair requirement: the larger of the two explicit values, with an
      // unset item falling back to the board default.
      const nm need = std::max(it_i.clearance > 0 ? it_i.clearance : limit,
                               it_j.clearance > 0 ? it_j.clearance : limit);
      if (clear_enough(it_i, it_j, need)) continue;
      out.emplace_back(std::min(i, j), std::max(i, j));
    }
  }
  std::sort(out.begin(), out.end());
}

nm edge_gap(const Item& item, nm width, nm height) {
  const Rect box = bbox(item);
  return std::min({box.x0, box.y0, width - box.x1, height - box.y1});
}

}  // namespace openpda::geom
