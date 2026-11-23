// Tests for openpda::geom.  No framework on purpose: `build_tests_llvm.ps1`
// builds this file into a plain executable and the script only looks at the exit
// status.  Every check prints a PASS line so a failing run shows where it
// stopped and what the geometry actually returned.
//
// The first three blocks port the assertions of
// `tests/pcb/test_maze_router.py::test_point_distance_of_rotated_rounded_pad`,
// `::test_clearance_between_item_kinds` and
// `::test_touches_follows_anchor_rule`, translated from mm to nm.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

#include "openpda/geom.hpp"

namespace {

using openpda::Item;
using openpda::Kind;
using openpda::Pt;
using openpda::Rect;
using openpda::nm;

namespace geom = openpda::geom;

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond, name)                                                    \
  do {                                                                       \
    ++g_checks;                                                              \
    if (cond) {                                                              \
      std::printf("PASS  %s\n", (name));                                     \
    } else {                                                                 \
      ++g_failures;                                                          \
      std::printf("FAIL  %s  (%s:%d)  %s\n", (name), __FILE__, __LINE__,     \
                  #cond);                                                    \
    }                                                                        \
  } while (false)

constexpr double kPi = 3.14159265358979323846;

/// 1e-3 nm == 1e-9 mm, the tolerance the Python tests use for exact answers.
constexpr double kTight = 1e-3;

nm mm(double value) { return static_cast<nm>(std::llround(value * 1e6)); }

double deg_cos(double deg) { return std::cos(deg * kPi / 180.0); }
double deg_sin(double deg) { return std::sin(deg * kPi / 180.0); }

bool near(double got, double want, double tol = kTight) {
  if (std::fabs(got - want) <= tol) return true;
  std::printf("      got %.6f nm, want %.6f nm, tolerance %.6f nm\n", got, want, tol);
  return false;
}

Pt pt(double x, double y) { return Pt{mm(x), mm(y)}; }

/// A track; `layers` is a kBit* mask.
Item make_seg(std::uint32_t net, std::uint8_t layers, double x1, double y1, double x2,
              double y2, double width) {
  Item item;
  item.kind = Kind::Segment;
  item.net = net;
  item.layer_mask = layers;
  item.a = pt(x1, y1);
  item.b = pt(x2, y2);
  item.radius = mm(width / 2.0);
  return item;
}

Item make_via(std::uint32_t net, double x, double y, double diameter, double drill = 0.3) {
  Item item;
  item.kind = Kind::Via;
  item.net = net;
  item.layer_mask = static_cast<std::uint8_t>(openpda::kBitF | 2u);
  item.a = pt(x, y);
  item.b = item.a;
  item.radius = mm(diameter / 2.0);
  item.drill = mm(drill);
  item.smd = false;
  return item;
}

/// An SMD pad: `size_x`/`size_y` are the full extents before the corner radius.
Item make_pad(std::uint32_t net, std::uint8_t layers, double x, double y, double size_x,
              double size_y, double corner_radius, double rot_deg) {
  Item item;
  item.kind = Kind::Pad;
  item.net = net;
  item.layer_mask = layers;
  item.a = pt(x, y);
  item.b = item.a;
  item.radius = mm(corner_radius);
  item.hx = mm(size_x / 2.0);
  item.hy = mm(size_y / 2.0);
  item.ca = deg_cos(rot_deg);
  item.sa = deg_sin(rot_deg);
  item.smd = true;
  return item;
}

/// `_smd` from the Python tests: 0.8 mm square, 0.2 mm corner radius, F.Cu only.
Item smd(std::uint32_t net, double x, double y) {
  return make_pad(net, openpda::kBitF, x, y, 0.8, 0.8, 0.2, 0.0);
}

// ----------------------------------------------------------------------- point distance

void test_rotated_rounded_pad() {
  // pad(1, (0,), 5.0, 5.0, 1.55, 0.3, corner_radius=0.075, rot_deg=45.0)
  const Item pad = make_pad(1, openpda::kBitF, 5.0, 5.0, 1.55, 0.3, 0.075, 45.0);
  const double c = deg_cos(45.0);

  CHECK(near(geom::point_distance(pad, pt(5.0, 5.0)), -150'000.0),
        "rotated rounded pad: centre is 0.15 mm inside");

  // On the long axis, one half extent (0.775 mm) out along the pad frame.
  // The probe is quantised to whole nm, hence the 2 nm tolerance.
  CHECK(near(geom::point_distance(pad, pt(5.0 + 0.775 * c, 5.0 + 0.775 * c)), 0.0, 2.0),
        "rotated rounded pad: long-axis boundary is distance 0");

  CHECK(near(geom::point_distance(pad, pt(5.0 - 0.5 * c, 5.0 + 0.5 * c)), 350'000.0, 1.0),
        "rotated rounded pad: 0.5 mm out along the short axis is 0.35 mm outside");

  // Same pad, unrotated: the rounded box degenerates to a 1.55 x 0.3 stadium-ish
  // shape whose half height is 0.15 mm.
  const Item flat = make_pad(1, openpda::kBitF, 5.0, 5.0, 1.55, 0.3, 0.075, 0.0);
  CHECK(near(geom::point_distance(flat, pt(5.0, 5.0)), -150'000.0),
        "unrotated pad: centre is 0.15 mm inside");
  CHECK(near(geom::point_distance(flat, pt(5.0 + 0.775, 5.0)), 0.0),
        "unrotated pad: end of the long axis is distance 0");
  CHECK(near(geom::point_distance(flat, pt(5.0, 5.0 + 0.275)), 125'000.0),
        "unrotated pad: 0.275 mm off the short axis is 0.125 mm outside");
}

void test_oval_and_circle_pad() {
  // Oval ("stadium") pad 2.0 x 0.6 with corner radius 0.3, so hx - r = 0.7.
  const Item oval = make_pad(1, openpda::kBitF, 0.0, 0.0, 2.0, 0.6, 0.3, 0.0);
  CHECK(near(geom::point_distance(oval, pt(0.0, 0.0)), -300'000.0),
        "oval pad: centre is 0.3 mm inside");
  CHECK(near(geom::point_distance(oval, pt(1.0, 0.0)), 0.0),
        "oval pad: tip of the long axis is distance 0");
  CHECK(near(geom::point_distance(oval, pt(1.2, 0.0)), 200'000.0),
        "oval pad: 0.2 mm past the tip is 0.2 mm outside");
  CHECK(near(geom::point_distance(oval, pt(0.0, 0.5)), 200'000.0),
        "oval pad: 0.5 mm off the short axis is 0.2 mm outside");
  CHECK(near(geom::point_distance(oval, pt(0.9, 0.2)),
             (std::hypot(0.2, 0.2) - 0.3) * 1e6),
        "oval pad: inside the rounded end cap");

  // Circle pad: 1.0 x 1.0 with corner radius 0.5.
  const Item circle = make_pad(1, openpda::kBitF, 0.0, 0.0, 1.0, 1.0, 0.5, 0.0);
  CHECK(near(geom::point_distance(circle, pt(0.0, 0.0)), -500'000.0),
        "circle pad: centre is 0.5 mm inside");
  CHECK(near(geom::point_distance(circle, pt(0.5, 0.0)), 0.0),
        "circle pad: on the rim is distance 0");
  CHECK(near(geom::point_distance(circle, pt(1.0, 0.0)), 500'000.0),
        "circle pad: 1 mm out is 0.5 mm outside");
  CHECK(near(geom::point_distance(circle, pt(0.3, 0.4)), 0.0),
        "circle pad: (0.3, 0.4) is on the rim");

  // Via: a disc.
  const Item via = make_via(1, 0.0, 0.0, 0.6);
  CHECK(near(geom::point_distance(via, pt(0.0, 0.0)), -300'000.0),
        "via: centre is 0.3 mm inside");
  CHECK(near(geom::point_distance(via, pt(0.3, 0.0)), 0.0), "via: rim is distance 0");
  CHECK(near(geom::point_distance(via, pt(0.5, 0.0)), 200'000.0),
        "via: 0.2 mm outside the rim");
}

void test_rotated_diamond_pad() {
  // 1.0 mm square, no corner radius, turned 45 degrees: vertices at 0.7071 mm.
  const Item diamond = make_pad(1, openpda::kBitF, 0.0, 0.0, 1.0, 1.0, 0.0, 45.0);
  const double s2 = std::sqrt(2.0);
  CHECK(near(geom::point_distance(diamond, pt(0.0, 0.0)), -500'000.0),
        "diamond pad: centre is half the short diagonal inside");
  CHECK(near(geom::point_distance(diamond, pt(0.5, 0.0)), -(0.5 - 0.5 / s2) * 1e6),
        "diamond pad: (0.5, 0) is 0.1465 mm inside the edge");
  CHECK(near(geom::point_distance(diamond, pt(0.5 * s2, 0.0)), 0.0, 2.0),
        "diamond pad: vertex is distance 0");

  // A via 1.5 mm along +x sees the vertex, not the (unrotated) half extent.
  const Item via = make_via(2, 1.5, 0.0, 0.6);
  CHECK(near(geom::clearance(via, diamond), (1.5 - 0.5 * s2 - 0.3) * 1e6, 1.0),
        "diamond pad: via clearance uses the rotated surface");
}

// --------------------------------------------------------------------------- clearance

void test_clearance_between_item_kinds() {
  const Item a = make_seg(1, openpda::kBitF, 1.0, 1.0, 5.0, 1.0, 0.2);
  const Item parallel = make_seg(2, openpda::kBitF, 1.0, 1.5, 5.0, 1.5, 0.2);
  const Item crossing = make_seg(2, openpda::kBitF, 3.0, 0.0, 3.0, 2.0, 0.2);
  const Item via = make_via(2, 3.0, 1.7, 0.6);
  const Item pad = smd(2, 3.0, 2.0);

  CHECK(near(geom::clearance(a, parallel), 300'000.0),
        "clearance: parallel tracks 0.5 mm apart leave 0.3 mm");
  CHECK(geom::clearance(a, crossing) < 0.0,
        "clearance: perpendicular crossing tracks overlap");
  CHECK(near(geom::clearance(a, via), 300'000.0),
        "clearance: track to via centre 0.7 mm off is 0.3 mm");
  CHECK(near(geom::clearance(a, pad), 500'000.0),
        "clearance: track 1 mm below a 0.8 mm pad is 0.5 mm");

  CHECK(near(geom::clearance(parallel, a), geom::clearance(a, parallel)),
        "clearance: track/track is symmetric");
  CHECK(near(geom::clearance(via, a), geom::clearance(a, via)),
        "clearance: track/via is symmetric");
  CHECK(near(geom::clearance(pad, a), geom::clearance(a, pad)),
        "clearance: track/pad is symmetric");

  // Touching closed sets are distance 0, overlapping ones negative.
  const Item t1 = make_seg(1, openpda::kBitF, 0.0, 0.0, 1.0, 0.0, 0.2);
  const Item t2 = make_seg(2, openpda::kBitF, 0.0, 0.2, 1.0, 0.2, 0.2);
  CHECK(near(geom::clearance(t1, t2), 0.0), "clearance: touching capsules are 0");
  const Item t3 = make_seg(2, openpda::kBitF, 0.0, 0.15, 1.0, 0.15, 0.2);
  CHECK(near(geom::clearance(t1, t3), -50'000.0),
        "clearance: overlapping capsules are negative");
}

void test_segment_segment_distances() {
  // Parallel, no copper width: 1 mm apart.
  CHECK(near(geom::clearance(make_seg(1, openpda::kBitF, 0.0, 0.0, 4.0, 0.0, 0.0),
                             make_seg(2, openpda::kBitF, 0.0, 1.0, 4.0, 1.0, 0.0)),
             1'000'000.0),
        "seg/seg: parallel bare segments 1 mm apart");
  // Same pair, now 0.2 mm and 0.6 mm wide: 0.6 mm between the copper edges.
  CHECK(near(geom::clearance(make_seg(1, openpda::kBitF, 0.0, 0.0, 4.0, 0.0, 0.2),
                             make_seg(2, openpda::kBitF, 0.0, 1.0, 4.0, 1.0, 0.6)),
             600'000.0),
        "seg/seg: parallel capsules subtract both radii");
  // Perpendicular proper crossing: 0 minus both radii.
  CHECK(near(geom::clearance(make_seg(1, openpda::kBitF, 0.0, 0.0, 4.0, 0.0, 0.2),
                             make_seg(2, openpda::kBitF, 2.0, -2.0, 2.0, 2.0, 0.2)),
             -200'000.0),
        "seg/seg: perpendicular crossing is negative");
  // Collinear, endpoint to endpoint: segment distance 0.
  CHECK(near(geom::clearance(make_seg(1, openpda::kBitF, 0.0, 0.0, 2.0, 0.0, 0.0),
                             make_seg(2, openpda::kBitF, 2.0, 0.0, 4.0, 0.0, 0.0)),
             0.0),
        "seg/seg: collinear touching bare segments are 0");
  CHECK(near(geom::clearance(make_seg(1, openpda::kBitF, 0.0, 0.0, 2.0, 0.0, 0.2),
                             make_seg(2, openpda::kBitF, 2.0, 0.0, 4.0, 0.0, 0.2)),
             -200'000.0),
        "seg/seg: collinear touching capsules overlap by both radii");
  // Standalone point-to-segment, including the clamp at both ends.
  CHECK(near(geom::point_segment(pt(2.0, 2.0), pt(0.0, 0.0), pt(4.0, 0.0)), 2'000'000.0),
        "point_segment: perpendicular foot inside the segment");
  CHECK(near(geom::point_segment(pt(-1.0, 0.0), pt(0.0, 0.0), pt(4.0, 0.0)), 1'000'000.0),
        "point_segment: before the start clamps to the start");
  CHECK(near(geom::point_segment(pt(6.0, 0.0), pt(0.0, 0.0), pt(4.0, 0.0)), 2'000'000.0),
        "point_segment: after the end clamps to the end");
  CHECK(near(geom::point_segment(pt(3.0, 2.0), pt(2.0, 2.0), pt(2.0, 2.0)), 1'000'000.0),
        "point_segment: degenerate segment is a point");
}

// ---------------------------------------------------------------------------- touches

void test_touches_follows_anchor_rule() {
  const Item pad = smd(1, 2.0, 2.0);

  CHECK(geom::touches(pad, make_seg(1, openpda::kBitF, 2.2, 2.0, 5.0, 2.0, 0.2)),
        "touches: track end inside the pad");
  CHECK(!geom::touches(pad, make_seg(1, openpda::kBitF, 2.6, 2.0, 5.0, 2.0, 0.2)),
        "touches: track end outside the pad");
  CHECK(!geom::touches(pad, make_seg(1, 2u, 2.0, 2.0, 5.0, 2.0, 0.2)),
        "touches: track on another layer");
  CHECK(geom::touches(make_via(1, 5.0, 2.0, 0.6),
                      make_seg(1, 2u, 5.0, 2.0, 8.0, 2.0, 0.2)),
        "touches: via centre on a back-layer track");

  CHECK(!geom::touches(smd(1, 2.0, 2.0), smd(1, 2.2, 2.0)),
        "touches: pad to pad never connects");
  CHECK(!geom::touches(pad, make_seg(1, 2u, 2.6, 2.0, 5.0, 2.0, 0.2)),
        "touches: near but disconnected");
  CHECK(!geom::touches(make_seg(1, openpda::kBitF, 2.6, 2.0, 5.0, 2.0, 0.2), pad),
        "touches: anchor rule is symmetric (negative case)");
  CHECK(geom::touches(make_seg(1, openpda::kBitF, 2.2, 2.0, 5.0, 2.0, 0.2), pad) ==
            geom::touches(pad, make_seg(1, openpda::kBitF, 2.2, 2.0, 5.0, 2.0, 0.2)),
        "touches: anchor rule is symmetric");
  // End to end: the shared endpoint is an anchor of both.
  CHECK(geom::touches(make_seg(1, openpda::kBitF, 0.0, 0.0, 2.0, 0.0, 0.2),
                      make_seg(1, openpda::kBitF, 2.0, 0.0, 4.0, 0.0, 0.2)),
        "touches: collinear tracks sharing an endpoint");
  CHECK(!geom::touches(make_seg(1, openpda::kBitF, 0.0, 0.0, 2.0, 0.0, 0.2),
                       make_seg(1, openpda::kBitF, 2.0, 0.5, 4.0, 0.5, 0.2)),
        "touches: parallel tracks are not connected");
}

// ------------------------------------------------------------------------------ bbox

void test_bbox() {
  const Rect seg_box =
      geom::bbox(make_seg(1, openpda::kBitF, 1.0, 1.0, 5.0, 3.0, 0.2));
  CHECK(seg_box.x0 == 900'000 && seg_box.y0 == 900'000 && seg_box.x1 == 5'100'000 &&
            seg_box.y1 == 3'100'000,
        "bbox: segment grows by the half width");
  CHECK(seg_box.valid() && seg_box.width() == 4'200'000 && seg_box.height() == 2'200'000,
        "bbox: segment extent");

  const Rect via_box = geom::bbox(make_via(1, 2.0, 2.0, 0.6));
  CHECK(via_box.x0 == 1'700'000 && via_box.y0 == 1'700'000 && via_box.x1 == 2'300'000 &&
            via_box.y1 == 2'300'000,
        "bbox: via grows by the via radius");

  const Item pad = make_pad(1, openpda::kBitF, 5.0, 5.0, 1.55, 0.3, 0.075, 45.0);
  const nm ext = static_cast<nm>(std::ceil(std::hypot(775'000.0, 150'000.0)));
  const Rect pad_box = geom::bbox(pad);
  CHECK(pad_box.x0 == 5'000'000 - ext && pad_box.y0 == 5'000'000 - ext &&
            pad_box.x1 == 5'000'000 + ext && pad_box.y1 == 5'000'000 + ext,
        "bbox: pad grows by hypot(hx, hy)");
  CHECK(pad_box.width() == 2 * ext,
        "bbox: pad box is square, rotation-independent (conservative)");
  CHECK(ext > 150'000, "bbox: pad box is much wider than the pad's short half extent");
  CHECK(geom::bbox(pad).x0 == geom::bbox(make_pad(1, openpda::kBitF, 5.0, 5.0, 1.55, 0.3,
                                                  0.075, 0.0))
                                     .x0,
        "bbox: pad box does not depend on the rotation");
}

// ------------------------------------------------------------------------ violations

void test_violations() {
  const double limit = 210'000.0;
  std::vector<std::pair<std::uint32_t, std::uint32_t>> out;

  // 0 and 1 are 0.15 mm apart centre to centre -> -0.05 mm copper to copper.
  // 2 is the same track on the other layer, so it pairs with nobody.
  std::vector<Item> items;
  items.push_back(make_seg(1, openpda::kBitF, 0.0, 0.0, 4.0, 0.0, 0.2));
  items.push_back(make_seg(2, openpda::kBitF, 0.0, 0.15, 4.0, 0.15, 0.2));
  items.push_back(make_seg(3, 2u, 0.0, 0.15, 4.0, 0.15, 0.2));

  geom::violations(items, limit, out);
  CHECK(out.size() == 1, "violations: exactly one pair");
  const std::pair<std::uint32_t, std::uint32_t> expected{0, 1};
  CHECK(out.size() == 1 && out[0] == expected, "violations: the reported pair is (0, 1)");

  // Same copper, but 0 and 1 belong to the same net.
  std::vector<Item> same_net;
  same_net.push_back(make_seg(1, openpda::kBitF, 0.0, 0.0, 4.0, 0.0, 0.2));
  same_net.push_back(make_seg(1, openpda::kBitF, 0.0, 0.15, 4.0, 0.15, 0.2));
  geom::violations(same_net, limit, out);
  CHECK(out.empty(), "violations: same net is not a violation");

  // Two overlapping fixed pads: KiCad DRC's problem, not the router's.
  std::vector<Item> pads;
  pads.push_back(smd(1, 0.0, 0.0));
  pads.push_back(smd(2, 0.5, 0.0));
  geom::violations(pads, limit, out);
  CHECK(out.empty(), "violations: pad to pad is skipped");

  // A 0.3 mm gap is legal at 0.21 mm and illegal at 0.35 mm.
  std::vector<Item> wide;
  wide.push_back(make_seg(1, openpda::kBitF, 0.0, 0.0, 4.0, 0.0, 0.2));
  wide.push_back(make_seg(2, openpda::kBitF, 0.0, 0.5, 4.0, 0.5, 0.2));
  geom::violations(wide, limit, out);
  CHECK(out.empty(), "violations: 0.3 mm gap passes the 0.21 mm rule");
  geom::violations(wide, 350'000.0, out);
  CHECK(out.size() == 1 && out[0] == expected,
        "violations: 0.3 mm gap fails the 0.35 mm rule");

  // Explicit clearance replaces the default and the pair needs the larger of
  // the two.  A 0.15 mm copper gap is illegal at the 0.21 mm default, legal
  // when both items are in a 0.1 mm class, and illegal again if one side moves
  // to a 0.4 mm class.
  std::vector<Item> narrow;
  narrow.push_back(make_seg(1, openpda::kBitF, 0.0, 0.0, 4.0, 0.0, 0.2));
  narrow.push_back(make_seg(2, openpda::kBitF, 0.0, 0.35, 4.0, 0.35, 0.2));
  geom::violations(narrow, limit, out);
  CHECK(out.size() == 1, "violations: 0.15 mm gap fails the default class");
  narrow[0].clearance = 100'000;
  narrow[1].clearance = 100'000;
  geom::violations(narrow, limit, out);
  CHECK(out.empty(), "violations: both items in the 0.1 mm class pass");
  narrow[0].clearance = 400'000;
  geom::violations(narrow, limit, out);
  CHECK(out.size() == 1, "violations: the larger explicit clearance governs");

  // Degenerate inputs.
  std::vector<Item> single;
  single.push_back(make_seg(1, openpda::kBitF, 0.0, 0.0, 1.0, 0.0, 0.2));
  geom::violations(single, limit, out);
  CHECK(out.empty(), "violations: one item gives no pairs");
  out.emplace_back(7, 8);  // must be cleared, not appended to
  geom::violations(single, limit, out);
  CHECK(out.empty(), "violations: out is cleared on entry");
}

// -------------------------------------------------------------------------- edge gap

void test_edge_gap() {
  const nm width = mm(12.0);
  const nm height = mm(10.0);
  CHECK(geom::edge_gap(make_via(1, 0.4, 5.0, 0.6), width, height) == 100'000,
        "edge_gap: 0.1 mm from the left edge");
  CHECK(geom::edge_gap(make_via(1, 0.2, 5.0, 0.6), width, height) == -100'000,
        "edge_gap: copper 0.1 mm past the left edge is negative");
  CHECK(geom::edge_gap(make_via(1, 6.0, 9.7, 0.6), width, height) == 0,
        "edge_gap: via ring touching the top edge is 0");
}

void test_exact_clearance() {
  // 0.2 mm tracks, centres 0.5 mm apart: copper gap is exactly 0.3 mm.
  const Item a = make_seg(1, openpda::kBitF, 0.0, 0.0, 4.0, 0.0, 0.2);
  const Item b = make_seg(2, openpda::kBitF, 0.0, 0.5, 4.0, 0.5, 0.2);
  CHECK(geom::clear_enough(a, b, 300'000), "exact: a 0.3 mm gap passes 0.3 mm");
  CHECK(!geom::clear_enough(a, b, 300'001), "exact: a 0.3 mm gap fails 0.300001 mm");
  CHECK(geom::clear_enough(a, b, 299'999), "exact: a 0.3 mm gap passes 0.299999 mm");

  // Touching capsules: the distance is 0, not a positive epsilon.
  const Item t1 = make_seg(1, openpda::kBitF, 0.0, 0.0, 1.0, 0.0, 0.2);
  const Item t2 = make_seg(2, openpda::kBitF, 0.0, 0.2, 1.0, 0.2, 0.2);
  CHECK(geom::clear_enough(t1, t2, 0), "exact: touching copper clears 0");
  CHECK(!geom::clear_enough(t1, t2, 1), "exact: touching copper fails 1 nm");

  // Rotated pad: a via on the diamond vertex boundary.
  const Item diamond = make_pad(1, openpda::kBitF, 0.0, 0.0, 1.0, 1.0, 0.0, 45.0);
  const Item via = make_via(2, 1.5, 0.0, 0.6);
  const double d = geom::clearance(via, diamond);
  CHECK(geom::clear_enough(via, diamond, static_cast<nm>(std::floor(d)) - 10),
        "exact: rotated pad passes a requirement 10 nm below the true gap");
  CHECK(!geom::clear_enough(via, diamond, static_cast<nm>(std::ceil(d)) + 10),
        "exact: rotated pad rejects a requirement 10 nm above the true gap");

  // Outline: a via 0.6 mm from the edge of a 10 mm rectangle needs 0.5 mm.
  const Item edge_via = make_via(1, 0.8, 5.0, 0.6);
  const std::vector<std::vector<Pt>> no_loops;
  CHECK(geom::outline_clear(edge_via, no_loops, mm(10.0), mm(10.0), 500'000),
        "exact: rectangle edge clearance at 0.5 mm passes");
  CHECK(!geom::outline_clear(edge_via, no_loops, mm(10.0), mm(10.0), 500'001),
        "exact: rectangle edge clearance at 0.500001 mm fails");

  // Cross-check the predicate against the reporting function over a grid of
  // pairs, excluding the one-nanometre band where the two definitions may
  // legitimately disagree (the predicate is the exact one).
  std::uint32_t seed = 12345;
  auto rnd = [&seed](int lo, int hi) {
    seed = seed * 1664525u + 1013904223u;
    return lo + static_cast<int>(seed % static_cast<std::uint32_t>(hi - lo + 1));
  };
  int mismatches = 0;
  for (int k = 0; k < 500; ++k) {
    Item x = make_seg(1, openpda::kBitF, rnd(-2000, 2000) / 100.0, rnd(-2000, 2000) / 100.0,
                      rnd(-2000, 2000) / 100.0, rnd(-2000, 2000) / 100.0,
                      rnd(10, 80) / 100.0);
    Item y;
    if (k % 2 == 0) {
      y = make_seg(2, openpda::kBitF, rnd(-2000, 2000) / 100.0, rnd(-2000, 2000) / 100.0,
                   rnd(-2000, 2000) / 100.0, rnd(-2000, 2000) / 100.0,
                   rnd(10, 80) / 100.0);
    } else {
      y = make_via(2, rnd(-2000, 2000) / 100.0, rnd(-2000, 2000) / 100.0, rnd(20, 80) / 100.0);
    }
    const nm need = rnd(0, 600) * 1000;
    const double d2 = geom::clearance(x, y);
    if (std::fabs(d2 - static_cast<double>(need)) > 2.0) {
      const bool want = d2 >= static_cast<double>(need);
      if (geom::clear_enough(x, y, need) != want) ++mismatches;
    }
  }
  CHECK(mismatches == 0, "exact: 500 random pairs agree with the double clearance");
}

}  // namespace

int main() {
  test_rotated_rounded_pad();
  test_oval_and_circle_pad();
  test_rotated_diamond_pad();
  test_clearance_between_item_kinds();
  test_segment_segment_distances();
  test_touches_follows_anchor_rule();
  test_bbox();
  test_violations();
  test_edge_gap();
  test_exact_clearance();

  std::printf("\n%d checks, %d failed\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
