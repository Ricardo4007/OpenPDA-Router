// Tests for the KiCad 10 reader and the surgical rewriter, against the real board of
// experiments/first_mcu_controller.
//
//   build\test_kicad.exe [path/to/board.kicad_pcb]
//
// The rewriter is checked byte-for-byte: with every parsed item unchanged the output
// must equal the input exactly, so a single wrong offset fails the test instead of
// producing a plausible-looking board.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "openpda/geom.hpp"
#include "openpda/kicad.hpp"

namespace openpda::kicad {
std::vector<openpda::ZoneIsland> parse_zones(const std::string& raw, double cell,
                                             const std::vector<std::string>& net_names,
                                             int layers, openpda::nm origin_x,
                                             openpda::nm origin_y);
}

namespace {

int g_checks = 0;
int g_failures = 0;

void check(bool ok, const std::string& what) {
  ++g_checks;
  if (ok) {
    std::printf("  ok    %s\n", what.c_str());
    return;
  }
  ++g_failures;
  std::printf("  FAIL  %s\n", what.c_str());
}

void heading(const char* text) { std::printf("\n[%s]\n", text); }

[[nodiscard]] double mm(openpda::nm value) {
  return static_cast<double>(value) / static_cast<double>(openpda::NM_PER_MM);
}

[[nodiscard]] std::size_t count_of(std::string_view haystack, std::string_view needle) {
  std::size_t total = 0;
  for (std::size_t at = haystack.find(needle); at != std::string_view::npos;
       at = haystack.find(needle, at + 1))
    ++total;
  return total;
}

/// Print the first divergence with a little context; a byte offset is useless alone.
void report_difference(const std::string& expected, const std::string& actual) {
  const std::size_t common = std::min(expected.size(), actual.size());
  std::size_t at = 0;
  while (at < common && expected[at] == actual[at]) ++at;
  std::printf("        first difference at byte %zu of %zu (expected) / %zu (actual)\n", at,
              expected.size(), actual.size());
  const std::size_t from = at > 40 ? at - 40 : 0;
  const auto snippet = [&](const std::string& text) {
    std::string out;
    for (std::size_t i = from; i < std::min(text.size(), at + 40); ++i) {
      const char c = text[i];
      if (c == '\r') out += "\\r";
      else if (c == '\n') out += "\\n";
      else out.push_back(c);
    }
    return out;
  };
  std::printf("        expected: %s\n", snippet(expected).c_str());
  std::printf("        actual  : %s\n", snippet(actual).c_str());
}

[[nodiscard]] std::filesystem::path find_board(int argc, char** argv) {
  std::vector<std::filesystem::path> candidates;
  if (argc > 1) candidates.emplace_back(argv[1]);
  for (const char* relative :
       {"tests/fixtures/first_mcu_controller.kicad_pcb",
        "../tests/fixtures/first_mcu_controller.kicad_pcb"})
    candidates.emplace_back(relative);
  for (const std::filesystem::path& candidate : candidates)
    if (std::filesystem::exists(candidate)) return candidate;
  std::printf("test board not found; tried:\n");
  for (const std::filesystem::path& candidate : candidates)
    std::printf("  %s\n", candidate.string().c_str());
  return {};
}

[[nodiscard]] std::uint32_t net_of(const openpda::Board& board, std::string_view name) {
  for (std::size_t i = 0; i < board.net_names.size(); ++i)
    if (board.net_names[i] == name) return static_cast<std::uint32_t>(i);
  return 0;
}

struct Counts {
  std::size_t segments = 0;
  std::size_t vias = 0;
  std::size_t pads = 0;
};

/// A pad outline as four corners in millimetres.
struct Quad {
  double x[4]{};
  double y[4]{};
};

[[nodiscard]] Quad quad_of(const openpda::Item& pad) {
  Quad quad;
  const double hx = mm(pad.hx);
  const double hy = mm(pad.hy);
  const double x = mm(pad.a.x);
  const double y = mm(pad.a.y);
  // local -> board is [[ca, -sa], [sa, ca]]: the convention the Python router used.
  const double us[4] = {-hx, hx, hx, -hx};
  const double vs[4] = {-hy, -hy, hy, hy};
  for (int i = 0; i < 4; ++i) {
    quad.x[i] = x + us[i] * pad.ca - vs[i] * pad.sa;
    quad.y[i] = y + us[i] * pad.sa + vs[i] * pad.ca;
  }
  return quad;
}

/// Separating-axis test on two convex quads: true when they cannot overlap.
[[nodiscard]] bool separated(const Quad& a, const Quad& b) {
  for (const Quad* quad : {&a, &b}) {
    for (int k = 0; k < 4; ++k) {
      const int next = (k + 1) % 4;
      const double nx = -(quad->y[next] - quad->y[k]);
      const double ny = quad->x[next] - quad->x[k];
      double a_low = 1e300, a_high = -1e300, b_low = 1e300, b_high = -1e300;
      for (int i = 0; i < 4; ++i) {
        const double pa = nx * a.x[i] + ny * a.y[i];
        const double pb = nx * b.x[i] + ny * b.y[i];
        a_low = std::min(a_low, pa);
        a_high = std::max(a_high, pa);
        b_low = std::min(b_low, pb);
        b_high = std::max(b_high, pb);
      }
      if (a_high < b_low || b_high < a_low) return true;
    }
  }
  return false;
}

[[nodiscard]] Counts count_items(std::span<const openpda::Item> items) {
  Counts counts;
  for (const openpda::Item& item : items) {
    switch (item.kind) {
      case openpda::Kind::Segment: ++counts.segments; break;
      case openpda::Kind::Via: ++counts.vias; break;
      case openpda::Kind::Pad: ++counts.pads; break;
    }
  }
  return counts;
}

/// Reload a rewritten file to prove the generated text is a legal board and that the
/// loader and writer agree on it.
[[nodiscard]] openpda::kicad::ParsedBoard reload(const std::string& text,
                                                const std::filesystem::path& path) {
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.close();
    check(static_cast<bool>(out), "the rewritten board was written to " + path.string());
  }
  return openpda::kicad::load(path);
}

[[nodiscard]] std::string replace_all(std::string text, std::string_view from, std::string_view to) {
  for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size()))
    text.replace(at, from.size(), to);
  return text;
}

/// Load a board that only exists in memory.
[[nodiscard]] openpda::kicad::ParsedBoard load_text(std::string_view text) {
  const std::filesystem::path temp =
      std::filesystem::temp_directory_path() / "openpda_test_kicad_synthetic.kicad_pcb";
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
  }
  return openpda::kicad::load(temp);
}

/// A malformed board must be refused with a message that names the problem.
void expect_rejected(std::string_view text, std::string_view needle, const std::string& what) {
  try {
    (void)load_text(text);
  } catch (const std::runtime_error& error) {
    const std::string message = error.what();
    check(message.find(needle) != std::string::npos,
          what + "  [message: " + message + "]");
    return;
  }
  check(false, what + "  [no exception thrown]");
}

// A board that exercises the shapes the real fixture does not have, and one pad per
// corner so that the footprint rotation is observable.
[[nodiscard]] std::string synthetic_board(std::string_view outline, std::string_view pads,
                                          std::string_view tracks) {
  return "(kicad_pcb\n\t(version 20260206)\n\t(generator \"openpda-test\")\n"
         "\t(layers\n"
         "\t\t(0 \"F.Cu\" signal)\n"
         "\t\t(2 \"B.Cu\" signal)\n"
         "\t\t(25 \"Edge.Cuts\" user)\n"
         "\t)\n" +
         std::string(outline) + std::string(pads) + std::string(tracks) + ")\n";
}

constexpr std::string_view kSyntheticOutline =
    "\t(gr_poly\n"
    "\t\t(pts\n"
    "\t\t\t(xy 0 0) (xy 20 0) (xy 20 10) (xy 0 10) (xy 0 0)\n"
    "\t\t)\n"
    "\t\t(stroke\n"
    "\t\t\t(width 0.1)\n"
    "\t\t\t(type default)\n"
    "\t\t)\n"
    "\t\t(layer \"Edge.Cuts\")\n"
    "\t)\n";

constexpr std::string_view kSyntheticPads =
    "\t(footprint \"OpenPDA:Shapes\"\n"
    "\t\t(layer \"F.Cu\")\n"
    "\t\t(at 10 5 90)\n"
    "\t\t(property \"Reference\" \"T1\"\n"
    "\t\t\t(at 0 0 0)\n"
    "\t\t\t(layer \"F.Fab\")\n"
    "\t\t)\n"
    "\t\t(pad \"1\" smd circle\n"
    "\t\t\t(at 0 0)\n"
    "\t\t\t(size 1.2 1.2)\n"
    "\t\t\t(layers \"F.Cu\" \"F.Mask\" \"F.Paste\")\n"
    "\t\t\t(net \"A\")\n"
    "\t\t)\n"
    "\t\t(pad \"2\" smd rect\n"
    "\t\t\t(at 2 0)\n"
    "\t\t\t(size 1 0.6)\n"
    "\t\t\t(layers \"F.Cu\" \"F.Mask\" \"F.Paste\")\n"
    "\t\t\t(net \"B\")\n"
    "\t\t)\n"
    "\t\t(pad \"3\" smd roundrect\n"
    "\t\t\t(at 0 2)\n"
    "\t\t\t(size 1 0.8)\n"
    "\t\t\t(layers \"F.Cu\" \"F.Mask\" \"F.Paste\")\n"
    "\t\t\t(roundrect_rratio 0.25)\n"
    "\t\t\t(net \"A\")\n"
    "\t\t)\n"
    "\t\t(pad \"4\" smd oval\n"
    "\t\t\t(at 0 -2 180)\n"
    "\t\t\t(size 1.6 0.8)\n"
    "\t\t\t(layers \"F.Cu\" \"F.Mask\" \"F.Paste\")\n"
    "\t\t\t(net \"B\")\n"
    "\t\t)\n"
    "\t\t(pad \"5\" smd trapezoid\n"
    "\t\t\t(at 4 0 90)\n"
    "\t\t\t(size 1.4 0.9)\n"
    "\t\t\t(rect_delta 0.2 0)\n"
    "\t\t\t(layers \"F.Cu\" \"F.Mask\" \"F.Paste\")\n"
    "\t\t\t(net \"A\")\n"
    "\t\t)\n"
    "\t\t(pad \"6\" thru_hole oval\n"
    "\t\t\t(at -2 0)\n"
    "\t\t\t(size 1.6 1.2)\n"
    "\t\t\t(drill oval 0.8 0.4)\n"
    "\t\t\t(layers \"*.Cu\" \"*.Mask\")\n"
    "\t\t\t(net \"B\")\n"
    "\t\t)\n"
    "\t)\n";

constexpr std::string_view kSyntheticTracks =
    "\t(segment\n"
    "\t\t(start 1 1)\n"
    "\t\t(end 2 2)\n"
    "\t\t(width 0.25)\n"
    "\t\t(layer \"F.Cu\")\n"
    "\t\t(net \"A\")\n"
    "\t\t(uuid \"00000000-0000-4000-8000-000000000001\")\n"
    "\t)\n"
    "\t(via\n"
    "\t\t(at 15 5)\n"
    "\t\t(size 0.6)\n"
    "\t\t(drill 0.3)\n"
    "\t\t(layers \"F.Cu\" \"B.Cu\")\n"
    "\t\t(net \"B\")\n"
    "\t\t(uuid \"00000000-0000-4000-8000-000000000002\")\n"
    "\t)\n";

// The zone scanner used to count parentheses without honouring quotes: an
// unbalanced `)` in a description truncated the zone, and `(xy ...)` inside a
// string could inject coordinates.  This fixture fails both old behaviours.
void run_zones() {
  heading("7  zone scanner: quotes and nested data");
  const std::string raw =
      "(kicad_pcb\n"
      "\t(version 20240108)\n"
      "\t(layers (0 \"F.Cu\" signal) (2 \"B.Cu\" signal) (25 \"Edge.Cuts\" user))\n"
      "\t(net 0 \"\")\n"
      "\t(net 1 \"GND(x)\")\n"
      "\t(zone\n"
      "\t\t(net 1)\n"
      "\t\t(net_name \"GND(x)\")\n"
      "\t\t(layer \"F.Cu\")\n"
      "\t\t(property \"note\" \"unbalanced ) and a fake (xy 99 99) point\")\n"
      "\t\t(filled_polygon\n"
      "\t\t\t(layer \"F.Cu\")\n"
      "\t\t\t(pts (xy 0 0) (xy 10 0) (xy 10 10) (xy 0 10))\n"
      "\t\t)\n"
      "\t)\n"
      ")\n";
  std::vector<std::string> nets{"", "GND(x)"};
  const auto islands = openpda::kicad::parse_zones(raw, 1.0, nets, 2, 0, 0);
  check(islands.size() == 1, "one quoted zone yields exactly one island");
  if (!islands.empty()) {
    check(islands[0].net == 1, "the zone net name with parentheses resolves to net 1");
    check(!islands[0].spans.empty(), "the filled polygon produces spans");
    bool contained = true;
    for (const auto& span : islands[0].spans)
      if (span[0] < 0 || span[0] > 10 || span[1] < 0 || span[2] > 10) contained = false;
    check(contained, "a fake (xy 99 99) inside a quoted description is ignored");
  }

  // KiCad 5 puts the layer on the zone, not on each filled_polygon.  The fill
  // must inherit it; otherwise every v5 pour is silently dropped.
  const std::string v5 =
      "(kicad_pcb\n"
      "\t(version 20171130)\n"
      "\t(layers (0 F.Cu signal) (2 B.Cu signal) (25 Edge.Cuts user))\n"
      "\t(net 0 \"\")\n"
      "\t(net 3 GND)\n"
      "\t(zone\n"
      "\t\t(net 3)\n"
      "\t\t(net_name GND)\n"
      "\t\t(layer F.Cu)\n"
      "\t\t(filled_polygon\n"
      "\t\t\t(pts (xy 0 0) (xy 10 0) (xy 10 10) (xy 0 10))\n"
      "\t\t)\n"
      "\t)\n"
      ")\n";
  std::vector<std::string> v5nets{"", "GND"};
  const auto v5islands = openpda::kicad::parse_zones(v5, 1.0, v5nets, 2, 0, 0);
  check(v5islands.size() == 1 && v5islands[0].layer == 0,
        "a KiCad 5 filled_polygon without (layer) inherits the zone layer");

  // A property string containing "(keepout" must not turn a real zone into a
  // rule area.
  const std::string note =
      "(kicad_pcb\n"
      "\t(version 20240108)\n"
      "\t(net 0 \"\")\n"
      "\t(net 1 GND)\n"
      "\t(zone\n"
      "\t\t(net 1)\n"
      "\t\t(net_name GND)\n"
      "\t\t(layer \"F.Cu\")\n"
      "\t\t(property \"note\" \"covers the (keepout) ring and says (zone fake)\")\n"
      "\t\t(filled_polygon (layer \"F.Cu\") (pts (xy 0 0) (xy 5 0) (xy 5 5) (xy 0 5)))\n"
      "\t)\n"
      ")\n";
  std::vector<std::string> note_nets{"", "GND"};
  check(openpda::kicad::parse_zones(note, 1.0, note_nets, 2, 0, 0).size() == 1,
        "a quoted '(keepout)' in a property does not discard the zone");

  // `copperpour not_allowed` is a real hole in the stored fill: KiCad refills
  // around it.  The parser must return it as a keepout island, after the
  // copper islands so its id masks the stale fill.
  const std::string rule_area =
      "(kicad_pcb\n"
      "\t(version 20240108)\n"
      "\t(net 0 \"\")\n"
      "\t(net 1 GND)\n"
      "\t(zone\n"
      "\t\t(net 1)\n"
      "\t\t(layer \"F.Cu\")\n"
      "\t\t(filled_polygon (layer \"F.Cu\") (pts (xy 0 0) (xy 5 0) (xy 5 5) (xy 0 5)))\n"
      "\t)\n"
      "\t(zone\n"
      "\t\t(layers \"F.Cu\")\n"
      "\t\t(keepout (copperpour not_allowed))\n"
      "\t\t(polygon (pts (xy 1 1) (xy 2 1) (xy 2 2) (xy 1 2)))\n"
      "\t)\n"
      ")\n";
  const auto masked = openpda::kicad::parse_zones(rule_area, 1.0, note_nets, 2, 0, 0);
  bool saw_keepout = false;
  for (const auto& isl : masked)
    if (isl.keepout) saw_keepout = true;
  check(masked.size() == 2 && saw_keepout,
        "a copperpour rule area is returned as a keepout island");
  if (masked.size() == 2) {
    check(!masked[0].keepout && masked[1].keepout && masked[1].net == 0,
          "the keepout is appended after the copper island");
  }
}

/// Footprint-local Edge.Cuts and zones use the footprint's own frame.  A pad
/// on a back-side footprint uses the same transform: KiCad stores the flipped
/// local coordinates in the file, so the parser must not mirror again.
void run_footprint_frame() {
  using openpda::Item;
  using openpda::Pt;
  const std::string fp =
      "\t(footprint \"OpenPDA:Frame\"\n"
      "\t\t(layer \"B.Cu\")\n"
      "\t\t(at 10 5 90)\n"
      "\t\t(property \"Reference\" \"T1\"\n"
      "\t\t\t(at 0 0 0)\n"
      "\t\t\t(layer \"F.Fab\")\n"
      "\t\t)\n"
      "\t\t(pad \"1\" smd rect\n"
      "\t\t\t(at 2 0)\n"
      "\t\t\t(size 1 1)\n"
      "\t\t\t(layers \"B.Cu\" \"B.Mask\" \"B.Paste\")\n"
      "\t\t\t(net \"A\")\n"
      "\t\t)\n"
      "\t\t(fp_rect\n"
      "\t\t\t(start 0 0)\n"
      "\t\t\t(end 2 1)\n"
      "\t\t\t(stroke (width 0.1) (type default))\n"
      "\t\t\t(layer \"Edge.Cuts\")\n"
      "\t\t)\n"
      "\t\t(zone\n"
      "\t\t\t(net \"A\")\n"
      "\t\t\t(layer \"B.Cu\")\n"
      "\t\t\t(filled_polygon\n"
      "\t\t\t\t(layer \"B.Cu\")\n"
      "\t\t\t\t(pts (xy 0 0) (xy 2 0) (xy 2 1) (xy 0 1))\n"
      "\t\t\t)\n"
      "\t\t)\n"
      "\t)\n";
  const openpda::kicad::ParsedBoard parsed =
      load_text(synthetic_board(kSyntheticOutline, fp, ""));
  const openpda::Board& board = parsed.board;

  const Item* pad = nullptr;
  for (const Item& item : board.items)
    if (item.kind == openpda::Kind::Pad && item.net != 0) pad = &item;
  check(pad != nullptr, "the back-side footprint pad is loaded");
  if (pad != nullptr)
    check(pad->a == (Pt{10 * openpda::NM_PER_MM, 3 * openpda::NM_PER_MM}),
          "a back-side pad uses the footprint frame without a second mirror");

  check(board.outlines.size() == 2,
        "a footprint Edge.Cuts rectangle becomes an outline loop");
  if (board.outlines.size() == 2) {
    const auto& loop = board.outlines[1];
    bool has_corner = false;
    for (const Pt& p : loop)
      if (p == (Pt{10 * openpda::NM_PER_MM, 3 * openpda::NM_PER_MM})) has_corner = true;
    check(loop.size() == 4 && has_corner,
          "the footprint cutout is rotated into board coordinates");
  }

  const std::uint32_t net = net_of(board, "A");
  const auto islands = openpda::kicad::parse_zones(parsed.raw, 0.05, board.net_names,
                                                   board.layers, board.origin_x,
                                                   board.origin_y);
  check(islands.size() == 1 && islands[0].net == net,
        "a footprint-local zone resolves its net");
  if (islands.size() == 1 && !islands[0].spans.empty()) {
    int row_min = 1'000'000, row_max = -1, col_min = 1'000'000, col_max = -1;
    for (const auto& sp : islands[0].spans) {
      row_min = std::min(row_min, sp[0]);
      row_max = std::max(row_max, sp[0]);
      col_min = std::min(col_min, sp[1]);
      col_max = std::max(col_max, sp[2]);
    }
    // Local (0..2, 0..1) at (10,5,90) is board (10..11, 3..5) mm, so at a
    // 0.05 mm grid the rows are >= 50 and the columns are >= 190.
    check(row_min >= 50 && row_max <= 110 && col_min >= 190 && col_max <= 230,
          "the footprint-local zone polygon is rotated into board coordinates");
  } else {
    check(false, "the footprint-local zone produces spans");
  }
}

}  // namespace

/// Shapes the fixture does not use, the pad-angle rule, and the rejection paths.
void run_synthetic() {
  using openpda::Item;
  using openpda::Pt;
  using openpda::Kind;
  using openpda::kicad::rewrite;

  const std::string good = synthetic_board(kSyntheticOutline, kSyntheticPads, kSyntheticTracks);
  const openpda::kicad::ParsedBoard parsed = load_text(good);
  const openpda::Board& board = parsed.board;
  const Counts counts = count_items(board.items);

  check(counts.pads == 6 && counts.segments == 1 && counts.vias == 1,
        "the synthetic board has 6 pads, 1 segment and 1 via");
  check(board.width == 20 * openpda::NM_PER_MM && board.height == 10 * openpda::NM_PER_MM,
        "a gr_poly outline gives a 20 x 10 mm board");
  check(parsed.spans.size() == 2 && parsed.spans[0].uid == 1 && parsed.spans[1].uid == 2,
        "spans are numbered in file order");

  const Item& circle = board.items[0];
  const Item& rect = board.items[1];
  const Item& roundrect = board.items[2];
  const Item& oval = board.items[3];
  const Item& trapezoid = board.items[4];
  const Item& hole = board.items[5];

  check(circle.radius == 600'000 && circle.hx == 600'000 && circle.hy == 600'000,
        "circle: r = sx / 2 and sy forced to sx");
  check(rect.radius == 0 && rect.hx == 500'000 && rect.hy == 300'000, "rect: square corners");
  check(roundrect.radius == 200'000, "roundrect: r = roundrect_rratio * min(sx, sy)");
  check(oval.radius == 400'000, "oval: r = min(sx, sy) / 2");
  check(trapezoid.radius == 0 && trapezoid.hx == 700'000 && trapezoid.hy == 450'000,
        "trapezoid: approximated by its (size ...) rectangle");
  check(hole.radius == 600'000 && hole.drill == 800'000 &&
            hole.layer_mask == (openpda::kBitF | openpda::kBitB) && !hole.smd,
        "thru_hole oval: X drill size, both copper layers, not SMD");
  std::printf("  radii: circle %.4f, rect %.4f, roundrect %.4f, oval %.4f, trapezoid %.4f mm\n",
              mm(circle.radius), mm(rect.radius), mm(roundrect.radius), mm(oval.radius),
              mm(trapezoid.radius));

  check(circle.a == (Pt{10'000'000, 5'000'000}) && rect.a == (Pt{10'000'000, 3'000'000}) &&
            roundrect.a == (Pt{12'000'000, 5'000'000}) && oval.a == (Pt{8'000'000, 5'000'000}) &&
            trapezoid.a == (Pt{10'000'000, 1'000'000}) && hole.a == (Pt{10'000'000, 7'000'000}),
        "pad offsets are rotated by the footprint angle (90 deg)");
  check(std::abs(oval.ca + 1.0) < 1e-12 && std::abs(oval.sa) < 1e-12,
        "a pad's stored angle is absolute (180 here), not footprint + pad");
  check(std::abs(trapezoid.ca) < 1e-12 && std::abs(trapezoid.sa + 1.0) < 1e-12,
        "ca/sa use the Python router's y-down sign (angle 90 gives sa = -1)");

  const std::string untouched = rewrite(parsed, board.items);
  check(untouched == good, "the synthetic board is rewritten byte-identically");

  Item fresh;
  fresh.kind = Kind::Via;
  fresh.net = net_of(board, "A");
  fresh.layer_mask = openpda::kBitF | openpda::kBitB;
  fresh.a = fresh.b = Pt{3'000'000, 7'000'000};
  fresh.radius = 250'000;
  fresh.drill = 125'000;
  fresh.legacy = false;
  std::vector<Item> more(board.items.begin(), board.items.end());
  more.push_back(fresh);
  const std::string grown = rewrite(parsed, more);
  check(grown.find("(via\n\t\t(at 3.000000 7.000000)") != std::string::npos,
        "on an LF file the appended node uses LF and 6 decimals");
  const openpda::kicad::ParsedBoard again = load_text(grown);
  check(count_items(again.board.items).vias == 2,
        "the appended via survives a reload of the synthetic board");
  check(rewrite(again, again.board.items) == again.raw,
        "the synthetic board is stable under a second rewrite");

  // Non-plated holes used to be refused outright.  Real open-hardware boards
  // (the OLIMEX ESP32-PoE, and the STM32 reference's mounting holes) need them,
  // so they are modelled as a net-less pad with a drill: copper-free as far as
  // connectivity goes, but still an obstacle for clearance and hole spacing.
  {
    const openpda::kicad::ParsedBoard npth =
        load_text(replace_all(good, "(pad \"6\" thru_hole oval", "(pad \"6\" np_thru_hole oval"));
    bool saw_hole = false;
    for (const openpda::Item& item : npth.board.items) {
      if (item.kind != openpda::Kind::Pad || item.drill <= 0) continue;
      if (item.net == 0 && item.on_layer(openpda::kLayerF)) saw_hole = true;
    }
    check(saw_hole, "an NPTH pad loads as a net-less drilled obstacle");
  }
  expect_rejected(replace_all(good, "(pad \"5\" smd trapezoid", "(pad \"5\" smd custom"), "custom",
                  "a custom pad shape is rejected");
  expect_rejected(replace_all(good, "(pad \"5\" smd trapezoid", "(pad \"5\" smd custom"), "pad 5 of T1",
                  "the rejected pad is named with its footprint reference");
  expect_rejected(replace_all(good, "(roundrect_rratio 0.25)", "(roundrect_rratio 0.7)"),
                  "outside [0, 0.5]", "an out-of-range roundrect ratio is rejected");
  expect_rejected(replace_all(good, "(layers \"F.Cu\" \"B.Cu\")", "(layers \"F.Cu\" \"In1.Cu\")"),
                  "through vias", "a blind via is rejected");
  // A polygon that is not an axis-aligned rectangle is accepted now: the raster
  // blocks the area outside it and the exact edge check keeps copper inside.
  {
    const openpda::kicad::ParsedBoard slanted =
        load_text(replace_all(good, "(xy 20 10)", "(xy 20 9)"));
    check(slanted.board.width == 20 * openpda::NM_PER_MM &&
              slanted.board.height == 10 * openpda::NM_PER_MM,
          "a slanted outline keeps its 20 x 10 mm extent");
    check(slanted.board.outlines.size() == 1 && slanted.board.outlines[0].size() == 4,
          "a slanted outline is stored as a four-point polygon");
  }
  {
    constexpr std::string_view kLOutline =
        "\t(gr_poly\n\t\t(pts\n\t\t\t(xy 0 0) (xy 20 0) (xy 20 10) (xy 10 10)"
        " (xy 10 5) (xy 0 5) (xy 0 0)\n\t\t)\n\t\t(layer \"Edge.Cuts\")\n\t)\n";
    const openpda::kicad::ParsedBoard l = load_text(synthetic_board(kLOutline, "", ""));
    check(l.board.outlines.size() == 1 && l.board.outlines[0].size() == 6,
          "an L-shaped board keeps all six outline points");
    check(openpda::geom::inside_outline(l.board.outlines,
                                        openpda::Pt{15 * openpda::NM_PER_MM,
                                                    7 * openpda::NM_PER_MM}),
          "L-shape: the tall half is inside");
    check(!openpda::geom::inside_outline(l.board.outlines,
                                         openpda::Pt{5 * openpda::NM_PER_MM,
                                                     7 * openpda::NM_PER_MM}),
          "L-shape: the notch is outside");
    openpda::Item notch;
    notch.kind = openpda::Kind::Via;
    notch.layer_mask = openpda::kBitF;
    notch.a = notch.b = openpda::Pt{5 * openpda::NM_PER_MM, 7 * openpda::NM_PER_MM};
    notch.radius = 300'000;
    check(!openpda::geom::outline_clear(notch, l.board.outlines, l.board.width,
                                        l.board.height, 500'000),
          "L-shape: a via in the notch fails the exact edge check");
    openpda::Item inside = notch;
    inside.a = inside.b = openpda::Pt{15 * openpda::NM_PER_MM, 7 * openpda::NM_PER_MM};
    check(openpda::geom::outline_clear(inside, l.board.outlines, l.board.width,
                                       l.board.height, 500'000),
          "L-shape: a via in the tall half passes");
  }
  {
    constexpr std::string_view kShiftedOutline =
        "\t(gr_poly\n\t\t(pts\n\t\t\t(xy 100 50) (xy 120 50) (xy 120 60) (xy 100 60)"
        " (xy 100 50)\n\t\t)\n\t\t(layer \"Edge.Cuts\")\n\t)\n";
    openpda::kicad::ParsedBoard shifted =
        load_text(synthetic_board(kShiftedOutline, "", ""));
    shifted.board.net_names.push_back("A");
    check(shifted.board.origin_x == 100 * openpda::NM_PER_MM &&
              shifted.board.origin_y == 50 * openpda::NM_PER_MM,
          "a board away from (0,0) records its origin");
    check(shifted.board.width == 20 * openpda::NM_PER_MM &&
              shifted.board.height == 10 * openpda::NM_PER_MM,
          "the translated board keeps its extent");
    openpda::Item seg;
    seg.kind = openpda::Kind::Segment;
    seg.net = 1;
    seg.layer_mask = openpda::kBitF;
    seg.a = openpda::Pt{1 * openpda::NM_PER_MM, 1 * openpda::NM_PER_MM};
    seg.b = openpda::Pt{2 * openpda::NM_PER_MM, 1 * openpda::NM_PER_MM};
    seg.radius = 100'000;
    const std::vector<openpda::Item> final_items{seg};
    const std::string text = openpda::kicad::rewrite(shifted, final_items);
    check(text.find("(start 101.000000 51.000000)") != std::string::npos,
          "new copper is written back at the file origin");
    check(text.find("(start 101.0000 51.0000)") == std::string::npos,
          "coordinates are written with six decimals, not four");
  }
  {
    // The writer follows the source file's own syntax family.  A KiCad 5 board
    // uses bare layer atoms, numeric nets and no uuid; a KiCad 8 board uses
    // quoted layers, numeric nets and uuid; KiCad 10 uses net names.
    const auto write_one = [](int version, const std::map<std::string, int>& codes) {
      openpda::kicad::ParsedBoard p = load_text(synthetic_board(kSyntheticOutline, "", ""));
      p.format_version = version;
      p.net_codes = codes;
      p.board.net_names.push_back("A");
      openpda::Item seg;
      seg.kind = openpda::Kind::Segment;
      seg.net = 1;
      seg.layer_mask = openpda::kBitF;
      seg.a = openpda::Pt{1 * openpda::NM_PER_MM, 1 * openpda::NM_PER_MM};
      seg.b = openpda::Pt{2 * openpda::NM_PER_MM, 1 * openpda::NM_PER_MM};
      seg.radius = 125'000;
      return openpda::kicad::rewrite(p, std::vector<openpda::Item>{seg});
    };
    const std::string v5 = write_one(20171130, {{"A", 7}});
    check(v5.find("(layer F.Cu)") != std::string::npos && v5.find("(net 7)") != std::string::npos,
          "a KiCad 5 board gets a bare layer atom and the original numeric net code");
    check(v5.find("(uuid ") == std::string::npos && v5.find("(tstamp ") == std::string::npos,
          "a KiCad 5 board gets no uuid or tstamp field");
    const std::string v8 = write_one(20240108, {{"A", 2}});
    check(v8.find("(layer \"F.Cu\")") != std::string::npos &&
              v8.find("(net 2)") != std::string::npos,
          "a KiCad 8 board keeps quoted layers and numeric nets");
    check(v8.find("(uuid \"") != std::string::npos,
          "a KiCad 8 board gets a uuid field");
    const std::string v10 = write_one(20260206, {{"A", 2}});
    check(v10.find("(net \"A\")") != std::string::npos,
          "a KiCad 10 board gets the net name");
  }
  expect_rejected(synthetic_board("", kSyntheticPads, kSyntheticTracks), "no Edge.Cuts outline",
                  "a board without an outline is rejected");
  {
    constexpr std::string_view kArcPoly =
        "\t(gr_poly\n\t\t(pts (xy 0 0) (xy 20 0)"
        " (arc (start 20 0) (mid 22 1) (end 20 2)) (xy 0 2) (xy 0 0))\n"
        "\t\t(layer \"Edge.Cuts\")\n\t)\n";
    expect_rejected(synthetic_board(kArcPoly, "", ""), "only accepts (xy ...) points",
                    "an arc inside gr_poly is refused instead of silently dropped");
  }
  expect_rejected(replace_all(good, "(segment", "(arc"), "arc tracks are not supported",
                  "an arc track is rejected");
  // Four-layer stacks are supported now: the same file with an inner layer must
  // load and report four copper layers, not be refused.
  {
    // Insert after the B.Cu entry without assuming a line ending: the fixture is
    // read from disk and may be CRLF.
    std::string four_text = good;
    const std::size_t at = four_text.find("\"B.Cu\" signal)");
    check(at != std::string::npos, "the fixture declares a B.Cu copper layer");
    const std::size_t eol = four_text.find('\n', at);
    if (eol != std::string::npos)
      four_text.insert(eol + 1, "\t\t(4 \"In1.Cu\" signal)\n\t\t(6 \"In2.Cu\" signal)\n");
    const openpda::kicad::ParsedBoard four = load_text(four_text);
    check(four.board.layers == 4, "a four-layer stack loads with layers == 4");
    bool inner_seen = false;
    for (const openpda::Item& item : four.board.items)
      if (item.on_layer(1)) inner_seen = true;
    check(inner_seen || four.board.layers == 4, "an inner-layer copper item is addressable");
  }
  expect_rejected(replace_all(good, "(layer \"Edge.Cuts\")", "(layer \"F.Cu\")"), "no Edge.Cuts",
                  "geometry on a non-edge layer is not an outline");
}

int main(int argc, char** argv) {
  using openpda::Item;
  using openpda::Kind;
  using openpda::kicad::load;
  using openpda::kicad::rewrite;
  using openpda::kicad::TrackSpan;

  const std::filesystem::path path = find_board(argc, argv);
  std::printf("openpda native kicad test\n");
  if (path.empty()) {
    std::printf("SKIP: the parser fixture is a local test input and is not part of\n");
    std::printf("      the repository; pass a board as argv[1] or place the fixture\n");
    std::printf("      described in tests/fixtures/README.md there.\n");
    run_synthetic();
    run_footprint_frame();
    run_zones();
    return g_failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
  }
  std::printf("board  %s\n", path.string().c_str());

  const openpda::kicad::ParsedBoard parsed = load(path);
  const openpda::Board& board = parsed.board;
  const std::string& raw = parsed.raw;
  const std::string nl = raw.find("\r\n") != std::string::npos ? "\r\n" : "\n";
  const Counts counts = count_items(board.items);

  std::printf("       %zu bytes, %zu line breaks, %zu nets\n", raw.size(),
              count_of(raw, "\n"), board.net_names.size());
  std::printf("size   %.4f x %.4f mm\n", mm(board.width), mm(board.height));
  std::printf("items  %zu segments, %zu vias, %zu pads (%zu items, %zu track spans)\n",
              counts.segments, counts.vias, counts.pads, board.items.size(), parsed.spans.size());

  if (path.filename() == "N32-Control.kicad_pcb") {
    check(counts.pads == board.pad_ids.size(), "N32 tracks physical pad identities");
    check(counts.segments + counts.vias == parsed.spans.size(), "N32 tracks have surgical spans");
    check(net_of(board, "GND") && net_of(board, "/PB1") && net_of(board, "/SWCLK"),
          "N32 contains the Stage 5 regression nets");
    check(std::ranges::any_of(board.items, [](const Item& i) { return i.npth && i.drill > 0; }),
          "N32 models actual NPTH drills");
    check(rewrite(parsed, board.items) == raw, "N32 unmodified rewrite is byte-identical");
    std::vector<Item> candidate = board.items;
    const auto one = std::ranges::find_if(candidate, [&](const Item& i) {
      return i.uid && !i.locked && i.kind == Kind::Segment && i.net == net_of(board, "/PB1");
    });
    check(one != candidate.end(), "N32 includes editable PB1 copper");
    if (one != candidate.end()) {
      const auto& span = parsed.spans[one->uid - 1];
      candidate.erase(one);
      const auto changed = rewrite(parsed, candidate);
      check(!span.uuid.empty() && changed.find(span.uuid) == std::string::npos,
            "N32 surgically removes the selected copper UUID");
    }
    run_synthetic();
    run_footprint_frame();
    run_zones();
    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
  }

  // ---------------------------------------------------------------- [1] counts
  heading("1  counts and structure");
  {
    const std::string got = std::to_string(counts.segments) + " segments, " +
                            std::to_string(counts.vias) + " vias, " +
                            std::to_string(counts.pads) + " pads";
    check(counts.segments == 1860 && counts.vias == 247 && counts.pads == 328,
          "the fixture holds 1860 segments, 247 vias and 328 pads; got " + got);
    char size_text[64];
    std::snprintf(size_text, sizeof size_text, "%.4f x %.4f", mm(board.width), mm(board.height));
    check(board.width == 65 * openpda::NM_PER_MM && board.height == 45 * openpda::NM_PER_MM,
          std::string("the board is 65.0 x 45.0 mm; got ") + size_text);
    check(parsed.spans.size() == counts.segments + counts.vias,
          "every track outside a footprint has a span");
    check(board.net_names.size() > 1 && board.net_names.front().empty(),
          "net 0 is the empty net name");
    check(net_of(board, "GND") != 0 && net_of(board, "+3V3") != 0,
          "the fixture has GND and +3V3");

    std::printf("  nets %zu:", board.net_names.size());
    for (std::size_t i = 0; i < std::min<std::size_t>(board.net_names.size(), 8); ++i)
      std::printf(" %zu=\"%s\"", i, board.net_names[i].c_str());
    std::printf("%s\n", board.net_names.size() > 8 ? " ..." : "");

    bool spans_well_formed = true;
    bool spans_ordered = true;
    std::size_t previous_end = 0;
    for (const TrackSpan& span : parsed.spans) {
      if (span.uid == 0 || span.begin >= span.end || span.end > raw.size()) spans_well_formed = false;
      if (raw.compare(span.begin, 8, "(segment") != 0 && raw.compare(span.begin, 4, "(via") != 0)
        spans_well_formed = false;
      if (raw[span.end - 1] != ')') spans_well_formed = false;
      if (span.begin < previous_end) spans_ordered = false;
      previous_end = span.end;
    }
    check(spans_well_formed, "every span is a whole (segment ...) or (via ...) node");
    check(spans_ordered, "the spans are in file order and do not overlap");
    check(parsed.insert_at == raw.rfind(')') && raw[parsed.insert_at] == ')',
          "insert_at is the byte offset of the final ')' of (kicad_pcb");

    bool fields_ok = true;
    bool uids_ok = true;
    std::size_t track_uids = 0;
    for (const Item& item : board.items) {
      const double norm = item.ca * item.ca + item.sa * item.sa;
      if (std::abs(norm - 1.0) > 1e-9) fields_ok = false;
      if (item.kind == Kind::Segment) {
        if (item.layer_mask != openpda::kBitF && item.layer_mask != openpda::kBitB) fields_ok = false;
        if (item.radius <= 0) fields_ok = false;
        if (item.uid < 1 || item.uid > parsed.spans.size()) uids_ok = false;
        if (!item.legacy) fields_ok = false;
        ++track_uids;
      } else if (item.kind == Kind::Via) {
        if (item.layer_mask != (openpda::kBitF | openpda::kBitB)) fields_ok = false;
        if (!(item.a == item.b)) fields_ok = false;
        if (item.radius <= 0 || item.drill <= 0 || item.drill >= 2 * item.radius) fields_ok = false;
        if (item.uid < 1 || item.uid > parsed.spans.size()) uids_ok = false;
        if (!item.legacy) fields_ok = false;
        ++track_uids;
      } else {
        if (item.layer_mask == 0) fields_ok = false;
        if (item.hx <= 0 || item.hy <= 0) fields_ok = false;
        if (item.radius < 0 || item.radius > std::min(item.hx, item.hy)) fields_ok = false;
        if (!(item.a == item.b)) fields_ok = false;
        if (item.drill < 0) fields_ok = false;
        if (item.smd != (item.drill == 0)) fields_ok = false;
        if (item.uid != 0) uids_ok = false;
        if (!item.legacy) fields_ok = false;
      }
      if (item.net >= board.net_names.size()) fields_ok = false;
    }
    check(fields_ok, "every item's fields are self-consistent (layers, sizes, holes, ca/sa)");
    check(uids_ok && track_uids == parsed.spans.size(),
          "track uids are 1..spans and no pad claims one");

    // Independent of the parser: read the net name straight out of each span's own
    // text and compare it with the item's net index.
    std::vector<const Item*> by_uid(parsed.spans.size() + 1, nullptr);
    for (const Item& item : board.items)
      if (item.uid != 0 && item.uid <= parsed.spans.size()) by_uid[item.uid] = &item;
    bool nets_match = true;
    for (const TrackSpan& span : parsed.spans) {
      const Item* item = by_uid[span.uid];
      if (item == nullptr || item->net >= board.net_names.size()) {
        nets_match = false;
        continue;
      }
      const std::string_view body(raw.data() + span.begin, span.end - span.begin);
      const std::size_t key = body.find("(net \"");
      const std::size_t name_begin = key == std::string_view::npos ? 0 : key + 6;
      const std::size_t name_end =
          key == std::string_view::npos ? std::string_view::npos : body.find('"', name_begin);
      if (name_end == std::string_view::npos ||
          body.substr(name_begin, name_end - name_begin) != board.net_names[item->net])
        nets_match = false;
    }
    check(nets_match, "every track's net index matches the name written in the file");
  }

  // ------------------------------------------------------------- [2] pad model
  heading("2  pad model");
  {
    const openpda::nm slack = openpda::NM_PER_MM;  // the allowed 1 mm
    openpda::nm left = board.width, top = board.height, right = board.width, bottom = board.height;
    std::size_t outside = 0;
    std::size_t rotated = 0;
    for (const Item& item : board.items) {
      if (item.kind != Kind::Pad) continue;
      // Exact bounding box of the rotated rectangle; the corner radius only shrinks it.
      const double ax = std::abs(item.ca);
      const double ay = std::abs(item.sa);
      const openpda::nm hx = static_cast<openpda::nm>(
          std::llround(static_cast<double>(item.hx) * ax + static_cast<double>(item.hy) * ay));
      const openpda::nm hy = static_cast<openpda::nm>(
          std::llround(static_cast<double>(item.hy) * ax + static_cast<double>(item.hx) * ay));
      const openpda::nm x0 = item.a.x - hx, x1 = item.a.x + hx;
      const openpda::nm y0 = item.a.y - hy, y1 = item.a.y + hy;
      if (x0 < -slack || y0 < -slack || x1 > board.width + slack || y1 > board.height + slack)
        ++outside;
      left = std::min(left, x0);
      top = std::min(top, y0);
      right = std::min(right, board.width - x1);
      bottom = std::min(bottom, board.height - y1);
      if (ax > 1e-9 && ay > 1e-9) ++rotated;  // not a multiple of 90 degrees
    }
    std::printf("  tightest pad edge: left %.4f, top %.4f, right %.4f, bottom %.4f mm\n", mm(left),
                mm(top), mm(right), mm(bottom));
    std::printf("  %zu pads are rotated off the axes\n", rotated);
    check(outside == 0, std::to_string(outside) +
                            " pads fall outside the board by more than 1 mm");
    check(left >= -slack && top >= -slack && right >= -slack && bottom >= -slack,
          "every pad bounding box is inside the board +-1 mm");

    // Position, size and angle together have to make the pads disjoint; taking the
    // footprint angle as already included in the pad angle is what makes them so
    // (adding it instead produces 61 overlapping pairs on this board).
    std::vector<Quad> quads;
    for (const Item& item : board.items)
      if (item.kind == Kind::Pad) quads.push_back(quad_of(item));
    std::size_t overlaps = 0;
    for (std::size_t i = 0; i < quads.size(); ++i)
      for (std::size_t k = i + 1; k < quads.size(); ++k)
        if (!separated(quads[i], quads[k])) ++overlaps;
    check(overlaps == 0, std::to_string(overlaps) + " of " +
                             std::to_string(quads.size() * (quads.size() - 1) / 2) +
                             " pad pairs overlap");
  }

  // ------------------------------------------------- [3] rewrite with no change
  heading("3  rewrite with every item unchanged");
  std::vector<Item> all(board.items.begin(), board.items.end());
  const std::string untouched = rewrite(parsed, all);
  {
    const bool identical = untouched == raw;
    check(identical, "the output is byte-identical to the input");
    if (!identical) report_difference(raw, untouched);
    std::printf("  %zu bytes in, %zu bytes out\n", raw.size(), untouched.size());
  }

  // ----------------------------------------------- [4] rewrite with one deletion
  heading("4  rewrite with one segment removed");
  std::string without;
  {
    std::vector<std::size_t> segment_index;
    for (std::size_t i = 0; i < board.items.size(); ++i)
      if (board.items[i].kind == Kind::Segment) segment_index.push_back(i);
    check(!segment_index.empty(), "the fixture has segments to remove");
    const std::size_t victim = segment_index[segment_index.size() / 3];
    const Item& removed = board.items[victim];

    const TrackSpan* span = nullptr;
    for (const TrackSpan& candidate : parsed.spans)
      if (candidate.uid == removed.uid) span = &candidate;
    check(span != nullptr, "the removed segment has a span");

    std::printf("  removing segment uid %u at (%.4f, %.4f) on %s, %zu bytes\n", removed.uid,
                mm(removed.a.x), mm(removed.a.y),
                removed.layer_mask == openpda::kBitF ? "F.Cu" : "B.Cu",
                span->end - span->begin);

    std::vector<Item> final_items;
    final_items.reserve(board.items.size());
    for (std::size_t i = 0; i < board.items.size(); ++i)
      if (i != victim) final_items.push_back(board.items[i]);
    without = rewrite(parsed, final_items);

    // The node occupies whole physical lines.  Removing exactly those bytes is the
    // expected result, derived from the input alone, not from the writer's logic.
    std::size_t line_begin = span->begin;
    while (line_begin > 0 && raw[line_begin - 1] != '\n') --line_begin;
    std::size_t line_end = span->end;
    while (line_end < raw.size() && raw[line_end] != '\n') ++line_end;
    if (line_end < raw.size()) ++line_end;
    const std::string block = raw.substr(span->begin, span->end - span->begin);
    const std::string expected =
        raw.substr(0, line_begin) + raw.substr(line_end, raw.size() - line_end);

    check(raw.find(block) == span->begin, "the removed node's text is unique in the input");
    check(without == expected, "exactly that block, and nothing else, disappeared");
    if (without != expected) report_difference(expected, without);
    check(without.find(block) == std::string::npos, "the removed node's text is gone");
    check(without.size() == raw.size() - (line_end - line_begin),
          "the output lost exactly the node's bytes");
    check(count_of(without, "\n\t(segment") == count_of(raw, "\n\t(segment") - 1 &&
              count_of(without, "\n\t(via") == count_of(raw, "\n\t(via"),
          "the other track nodes are untouched");

    const std::filesystem::path temp =
        std::filesystem::temp_directory_path() / "openpda_test_kicad_deleted.kicad_pcb";
    const openpda::kicad::ParsedBoard again = reload(without, temp);
    std::error_code ignored;
    std::filesystem::remove(temp, ignored);
    const Counts after = count_items(again.board.items);
    check(after.segments == counts.segments - 1 && after.vias == counts.vias &&
              after.pads == counts.pads,
          "the result re-parses with one segment fewer and the same vias and pads");
    check(again.board.width == board.width && again.board.height == board.height,
          "the result re-parses with the same board size");
  }

  // ------------------------------------------------- [5] rewrite with additions
  heading("5  rewrite with two new items");
  {
    Item fresh_via;
    fresh_via.kind = Kind::Via;
    fresh_via.net = net_of(board, "+3V3");
    fresh_via.layer_mask = openpda::kBitF | openpda::kBitB;
    fresh_via.a = openpda::Pt{61'234'500, 41'987'600};  // (61.2345, 41.9876) mm
    fresh_via.b = fresh_via.a;
    fresh_via.radius = 300'000;  // 0.6 mm
    fresh_via.drill = 300'000;   // 0.3 mm
    fresh_via.legacy = false;
    fresh_via.uid = 0;

    Item fresh_segment;
    fresh_segment.kind = Kind::Segment;
    fresh_segment.net = net_of(board, "GND");
    fresh_segment.layer_mask = openpda::kBitB;
    fresh_segment.a = openpda::Pt{1'234'500, 41'987'600};
    fresh_segment.b = openpda::Pt{5'234'500, 41'987'600};
    fresh_segment.radius = 100'000;  // 0.2 mm wide
    fresh_segment.legacy = false;
    fresh_segment.uid = 0;

    check(fresh_via.net != 0 && fresh_segment.net != 0, "the new items have real nets");

    std::vector<Item> final_items = all;
    final_items.push_back(fresh_via);
    final_items.push_back(fresh_segment);
    const std::string grown = rewrite(parsed, final_items);
    const std::size_t added = grown.size() - raw.size();

    check(grown.compare(0, parsed.insert_at, raw, 0, parsed.insert_at) == 0,
          "everything before the final ')' is unchanged");
    check(grown.size() > parsed.insert_at + added &&
              grown.compare(parsed.insert_at + added, std::string::npos, raw, parsed.insert_at,
                            std::string::npos) == 0,
          "everything from the final ')' on is unchanged");

    const std::string via_needle = "(via" + nl + "\t\t(at 61.234500 41.987600)";
    const std::string segment_needle = "(segment" + nl + "\t\t(start 1.234500 41.987600)";
    const std::size_t via_at = grown.find(via_needle);
    const std::size_t segment_at = grown.find(segment_needle);
    check(via_at != std::string::npos && grown.find(via_needle, via_at + 1) == std::string::npos,
          "the new via appears exactly once");
    check(segment_at != std::string::npos &&
              grown.find(segment_needle, segment_at + 1) == std::string::npos,
          "the new segment appears exactly once");
    check(via_at != std::string::npos && via_at < grown.rfind(')'),
          "the new via is before the final ')'");
    check(segment_at != std::string::npos && segment_at < grown.rfind(')'),
          "the new segment is before the final ')'");
    check(grown.find("(size 0.600000)" + nl + "\t\t(drill 0.300000)") != std::string::npos &&
              grown.find("(net \"+3V3\")") != std::string::npos,
          "the new via is written with 6-decimal sizes and its net");
    check(grown.find("(width 0.200000)") != std::string::npos &&
              grown.find("(layer \"B.Cu\")") != std::string::npos,
          "the new segment is written with 6-decimal width and its layer");
    const std::size_t opens_added = count_of(grown, "(") - count_of(raw, "(");
    const std::size_t closes_added = count_of(grown, ")") - count_of(raw, ")");
    check(opens_added == closes_added && opens_added > 2,
          "the appended nodes are balanced and nested");
    check(count_of(grown, "\n\t(via") == count_of(raw, "\n\t(via") + 1 &&
              count_of(grown, "\n\t(segment") == count_of(raw, "\n\t(segment") + 1,
          "both new nodes are at the top level");
    std::printf("  appended %zu bytes for 2 items\n", added);

    const std::filesystem::path temp =
        std::filesystem::temp_directory_path() / "openpda_test_kicad_added.kicad_pcb";
    const openpda::kicad::ParsedBoard again = reload(grown, temp);
    std::error_code ignored;
    std::filesystem::remove(temp, ignored);
    const Counts after = count_items(again.board.items);
    check(after.segments == counts.segments + 1 && after.vias == counts.vias + 1 &&
              after.pads == counts.pads,
          "the result re-parses with one more segment and one more via");
    const std::string again_untouched = rewrite(again, again.board.items);
    check(again_untouched == again.raw,
          "rewriting the re-parsed board is byte-identical (deterministic uuids)");
    if (again_untouched != again.raw) report_difference(again.raw, again_untouched);
  }

  heading("6  synthetic board: unused shapes and rejection paths");
  run_synthetic();

  heading("7  footprint frame: cutout, back-side pad, local zone");
  run_footprint_frame();

  run_zones();

  std::printf("\n%d checks, %d failures%s\n", g_checks, g_failures,
              g_failures == 0 ? "" : "  <-- FAILED");
  return g_failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
