// KiCad 10 `.kicad_pcb` reader and surgical text rewriter.
//
// Reading recovers only what the router needs: pads, segments, vias and the board
// rectangle.  Writing never re-serialises the file: it deletes the byte ranges of
// ripped-up tracks and appends the new ones just before the final ')', so
// footprints, zones, rules and formatting survive byte-for-byte.
//
// Two format facts were measured on experiments/first_mcu_controller (KiCad 10,
// version 20260206) instead of assumed:
//
//  * A pad's `(at px py angle)` position is relative to the footprint origin and is
//    rotated by the footprint angle, in the y-down sense used by KiCad's
//    RotatePoint:  x = fx + px*cos(f) + py*sin(f),  y = fy - px*sin(f) + py*cos(f).
//    The mirrored form is impossible: it puts pads at x = 124 mm on a 65 mm board.
//  * The pad's `angle` is ALREADY ABSOLUTE; it is not added to the footprint angle.
//    With the file value used as-is all 328 pads of the reference board are
//    disjoint; with `footprint + pad` 61 pairs overlap, because the USON-10 pads
//    (`(at 0.385 -1 180)` in a footprint at -90) would then be 0.55 mm wide on a
//    0.5 mm pitch instead of 0.3 mm.
//
// `Item::ca`/`sa` are cos/sin of the *negated* KiCad angle, so that local -> board
// is [[ca, -sa], [sa, ca]].  That is the same packed convention as the Python
// router (`_local`, `_box` in src/openpda/pcb/maze_router.py), which was validated
// against KiCad's own pad polygons there.

#include "openpda/kicad.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <map>
#include <locale>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace openpda::kicad {
namespace {

constexpr double kPi = 3.14159265358979323846;

[[noreturn]] void fail(std::string_view message) {
  throw std::runtime_error("kicad: " + std::string(message));
}

// ------------------------------------------------------------------ scanning

[[nodiscard]] constexpr bool is_space(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

[[nodiscard]] std::size_t skip_space(std::string_view text, std::size_t i) {
  while (i < text.size() && is_space(text[i])) ++i;
  return i;
}

[[nodiscard]] bool is_whitespace_only(std::string_view text, std::size_t from, std::size_t to) {
  for (std::size_t i = from; i < to; ++i)
    if (!is_space(text[i])) return false;
  return true;
}

/// Offset of the ')' matching the '(' at `open`.
///
/// Quoted strings are skipped, so a parenthesis inside a description or a net name
/// ("Resistor ... square (rectangular) ...") cannot change the depth.
[[nodiscard]] std::size_t close_of(std::string_view text, std::size_t open) {
  if (open >= text.size() || text[open] != '(') fail("internal: expected '('");
  std::size_t depth = 0;
  for (std::size_t i = open; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '"') {
      ++i;
      while (i < text.size() && text[i] != '"') {
        if (text[i] == '\\') ++i;
        ++i;
      }
      if (i >= text.size()) fail("unterminated quoted string");
      continue;
    }
    if (c == '(') {
      ++depth;
    } else if (c == ')') {
      --depth;
      if (depth == 0) return i;
    }
  }
  fail("unbalanced '(' (truncated file?)");
}

/// Strip the quotes of an atom and decode the escapes KiCad writes.
[[nodiscard]] std::string decode(std::string_view raw) {
  if (raw.size() < 2 || raw.front() != '"' || raw.back() != '"') return std::string(raw);
  std::string out;
  out.reserve(raw.size() - 2);
  for (std::size_t i = 1; i + 1 < raw.size(); ++i) {
    const char c = raw[i];
    if (c == '\\' && i + 2 < raw.size()) {
      const char escaped = raw[++i];
      switch (escaped) {
        case 'n': out.push_back('\n'); break;
        case 't': out.push_back('\t'); break;
        case 'r': out.push_back('\r'); break;
        default: out.push_back(escaped); break;
      }
    } else {
      out.push_back(c);
    }
  }
  return out;
}

/// One direct child of a node: either a sublist or a bare atom.
struct Elem {
  bool is_list = false;
  bool quoted = false;  ///< atom was written as a "..." string
  std::string text;     ///< atom text, or the head symbol of a list
  std::size_t begin = 0;
  std::size_t end = 0;  ///< one past the ')' for a list, one past the atom otherwise
};

/// Direct children of the list that occupies [begin, end).  Nesting is walked but
/// never materialised, so a 200 kB zone polygon costs one pass and one Elem.
[[nodiscard]] std::vector<Elem> children(std::string_view text, std::size_t begin, std::size_t end) {
  std::vector<Elem> out;
  std::size_t i = begin + 1;
  for (;;) {
    i = skip_space(text, i);
    if (i >= end) fail("unterminated list");
    const char c = text[i];
    if (c == ')') break;
    if (c == '(') {
      const std::size_t close = close_of(text, i);
      if (close >= end) fail("list runs past its parent");
      Elem elem;
      elem.is_list = true;
      elem.begin = i;
      elem.end = close + 1;
      const std::size_t head = skip_space(text, i + 1);
      std::size_t head_end = head;
      while (head_end < close && !is_space(text[head_end]) && text[head_end] != '(' &&
             text[head_end] != ')' && text[head_end] != '"')
        ++head_end;
      elem.text = decode(text.substr(head, head_end - head));
      out.push_back(std::move(elem));
      i = close + 1;
      continue;
    }
    const std::size_t atom_begin = i;
    if (c == '"') {
      ++i;
      while (i < end && text[i] != '"') {
        if (text[i] == '\\') ++i;
        ++i;
      }
      if (i >= end) fail("unterminated quoted string");
      ++i;
    } else {
      while (i < end && !is_space(text[i]) && text[i] != '(' && text[i] != ')' && text[i] != '"')
        ++i;
    }
    Elem elem;
    elem.begin = atom_begin;
    elem.end = i;
    elem.quoted = c == '"';
    elem.text = decode(text.substr(atom_begin, i - atom_begin));
    out.push_back(std::move(elem));
  }
  return out;
}

[[nodiscard]] const Elem* find_list(const std::vector<Elem>& elems, std::string_view name) {
  for (const Elem& elem : elems)
    if (elem.is_list && elem.text == name) return &elem;
  return nullptr;
}

// ------------------------------------------------------------------- numbers

[[nodiscard]] double to_number(std::string_view text, std::string_view where) {
  double value = 0.0;
  const char* first = text.data();
  const char* last = text.data() + text.size();
  const std::from_chars_result result = std::from_chars(first, last, value);
  if (result.ec != std::errc{} || result.ptr != last)
    fail(std::string(where) + ": '" + std::string(text) + "' is not a number");
  if (!std::isfinite(value))
    fail(std::string(where) + ": '" + std::string(text) + "' is not finite");
  return value;
}

[[nodiscard]] nm to_nm(std::string_view text, std::string_view where) {
  const double millimetres = to_number(text, where);
  return static_cast<nm>(std::llround(millimetres * static_cast<double>(NM_PER_MM)));
}

/// mm as the double the stream prints, with the 1 nm grid kept by six decimals.
[[nodiscard]] double to_mm(nm value) {
  return static_cast<double>(value) / static_cast<double>(NM_PER_MM);
}

/// KiCad string literal.  `"` and `\` are escaped, and the whitespace control
/// characters get their canonical `\n`/`\r`/`\t` escapes.  Every other C0 byte
/// is refused: writing it raw would produce a malformed node, and KiCad's own
/// reader has no portable escape for it.
[[nodiscard]] std::string quote_string(std::string_view value) {
  std::string out;
  out.reserve(value.size() + 2);
  out.push_back('"');
  for (const char c : value) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20)
          fail("a net or layer name contains an unrepresentable control byte (0x" +
               std::to_string(static_cast<unsigned char>(c)) + ")");
        out.push_back(c);
    }
  }
  out.push_back('"');
  return out;
}

// ------------------------------------------------------- footprint placement

/// A footprint origin and rotation, in the y-down sense of `RotatePoint`.
struct Frame {
  nm x = 0;
  nm y = 0;
  double c = 1.0;
  double s = 0.0;
};

/// Board position of a pad whose `(at ...)` is relative to the footprint origin.
[[nodiscard]] Pt place(const Frame& frame, nm px, nm py) {
  const double x = static_cast<double>(frame.x) + static_cast<double>(px) * frame.c +
                   static_cast<double>(py) * frame.s;
  const double y = static_cast<double>(frame.y) - static_cast<double>(px) * frame.s +
                   static_cast<double>(py) * frame.c;
  return Pt{static_cast<nm>(std::llround(x)), static_cast<nm>(std::llround(y))};
}

// --------------------------------------------------------------- pad shapes

enum class Shape { Circle, Rect, RoundRect, Oval, Trapezoid };

[[nodiscard]] Shape shape_of(std::string_view name, std::string_view where) {
  if (name == "circle") return Shape::Circle;
  if (name == "rect") return Shape::Rect;
  if (name == "roundrect") return Shape::RoundRect;
  if (name == "oval") return Shape::Oval;
  if (name == "trapezoid") return Shape::Trapezoid;
  if (name == "custom") fail(std::string(where) + ": custom pad shapes are not supported");
  if (name == "chamfered_rect")
    fail(std::string(where) + ": chamfered-rect pad shapes are not supported");
  fail(std::string(where) + ": unsupported pad shape '" + std::string(name) + "'");
}

// ------------------------------------------------------------------ pads

/// Copper layers a KiCad layer name refers to, as a bitmask.
///
/// KiCad numbers copper F.Cu, In1.Cu, In2.Cu, ..., B.Cu, so the index of a name
/// depends on the board's copper count.  Getting this wrong on a four-layer
/// board would silently put inner-layer copper on the back layer.
[[nodiscard]] std::uint8_t named_layer_mask(std::string_view name, int layers) {
  const int L = std::clamp(layers, 2, kMaxLayers);
  const auto all = static_cast<std::uint8_t>((1u << L) - 1u);
  if (name == "*.Cu" || name == "F&B.Cu") return all;
  if (name == "F.Cu") return 1u << 0;
  if (name == "B.Cu") return static_cast<std::uint8_t>(1u << (L - 1));
  if (name.size() > 5 && name.compare(0, 2, "In") == 0 &&
      name.compare(name.size() - 3, 3, ".Cu") == 0) {
    const std::string digits(name.substr(2, name.size() - 5));
    const int n = std::atoi(digits.c_str());
    if (n >= 1 && n <= L - 2) return static_cast<std::uint8_t>(1u << n);
  }
  return 0;
}

/// Inverse of `named_layer_mask` for one layer index, used when writing copper.
[[nodiscard]] std::string layer_name_of(int index, int layers) {
  const int L = std::clamp(layers, 2, kMaxLayers);
  if (index == 0) return "F.Cu";
  if (index == L - 1) return "B.Cu";
  return "In" + std::to_string(index) + ".Cu";
}

/// Largest copper layer count the text declares.  Only counts `*.Cu` entries in
/// the top-level `(layers ...)` list, where KiCad writes one per copper layer.
[[nodiscard]] int copper_layer_count(std::string_view text, const Elem& root) {
  int copper = 0;
  for (const Elem& kid : children(text, root.begin, root.end)) {
    if (!kid.is_list || kid.text != "layers") continue;
    for (const Elem& l : children(text, kid.begin, kid.end)) {
      if (!l.is_list) continue;
      for (const Elem& atom : children(text, l.begin, l.end)) {
        if (atom.is_list) continue;
        const std::string& t = atom.text;
        if (t.size() > 3 && t.compare(t.size() - 3, 3, ".Cu") == 0) ++copper;
      }
    }
    break;
  }
  return copper;
}

using NetCodes = std::map<int, std::string>;

/// Net name from a `(net ...)` group.  The three shapes in the wild are
/// `(net 3 GND)` / `(net 3 "GND")` (pads, KiCad 5-9), `(net "GND")` (KiCad 10)
/// and `(net 3)` on a KiCad 5-9 track, whose name lives only in the board's
/// top-level `(net 3 GND)` table.  Reading that last form as the name "3" split
/// every net into a pad half and a track half.
[[nodiscard]] std::string net_name_of(std::string_view text, const Elem& net,
                                      const NetCodes& codes) {
  const std::vector<Elem> kids = children(text, net.begin, net.end);
  if (kids.size() < 2) fail("empty (net ...)");
  if (kids.size() >= 3) return kids[2].text;
  if (kids[1].quoted) return kids[1].text;
  bool numeric = !kids[1].text.empty();
  for (const char c : kids[1].text)
    if (!(c >= '0' && c <= '9')) numeric = false;
  if (!numeric) return kids[1].text;
  const int code = std::atoi(kids[1].text.c_str());
  const auto it = codes.find(code);
  if (it == codes.end())
    fail("net code " + std::to_string(code) + " is not in the board net table");
  return it->second;
}

/// One `(pad ...)` node.  Returns std::nullopt for a pad with no copper layer: such
/// a pad is mechanical and the router has nothing to keep clear of.
[[nodiscard]] std::optional<Item> parse_pad(std::string_view text, const Elem& node,
                                            const Frame& frame, const std::string& reference,
                                            std::vector<std::string>& nets, const NetCodes& codes,
                                            int copper_layers) {
  const std::vector<Elem> kids = children(text, node.begin, node.end);
  if (kids.size() < 4) fail("malformed pad node");
  const std::string where = "pad " + kids[1].text + " of " + reference;
  const std::string& attribute = kids[2].text;
  const std::string& shape_name = kids[3].text;

  // Non-plated holes (mounting holes) have no copper and no net, but they are
  // still obstacles: a track cannot cross the hole and a via cannot share it.
  // They are kept as pads with net 0 so the raster treats them as fixed copper,
  // which is conservative by exactly the annulus the file does not ask for.
  const bool npth = (attribute == "np_thru_hole");
  if (attribute != "smd" && attribute != "thru_hole" && attribute != "connect" && !npth)
    fail(where + ": unknown pad attribute '" + attribute + "'");

  const Elem* at = find_list(kids, "at");
  if (at == nullptr) fail(where + ": missing (at ...)");
  const std::vector<Elem> at_kids = children(text, at->begin, at->end);
  if (at_kids.size() < 3) fail(where + ": (at ...) needs an x and a y");
  const nm px = to_nm(at_kids[1].text, where + " at");
  const nm py = to_nm(at_kids[2].text, where + " at");
  const double angle_degrees = at_kids.size() >= 4 ? to_number(at_kids[3].text, where + " at") : 0.0;

  const Elem* size = find_list(kids, "size");
  if (size == nullptr) fail(where + ": missing (size ...)");
  const std::vector<Elem> size_kids = children(text, size->begin, size->end);
  if (size_kids.size() < 3) fail(where + ": (size ...) needs a width and a height");
  nm sx = to_nm(size_kids[1].text, where + " size");
  nm sy = to_nm(size_kids[2].text, where + " size");
  if (sx <= 0 || sy <= 0) fail(where + ": pad size must be positive");

  nm radius = 0;
  switch (shape_of(shape_name, where)) {
    case Shape::Circle:
      // A disc: the corner radius is the whole half-extent, and KiCad forces sy = sx.
      sy = sx;
      radius = sx / 2;
      break;
    case Shape::Rect:
      radius = 0;
      break;
    case Shape::RoundRect: {
      double ratio = 0.25;  // KiCad's default when a file predates roundrect_rratio
      if (const Elem* r = find_list(kids, "roundrect_rratio")) {
        const std::vector<Elem> r_kids = children(text, r->begin, r->end);
        if (r_kids.size() < 2) fail(where + ": empty (roundrect_rratio ...)");
        ratio = to_number(r_kids[1].text, where + " roundrect_rratio");
      }
      if (!(ratio >= 0.0) || ratio > 0.5)
        fail(where + ": roundrect_rratio outside [0, 0.5]");
      radius = static_cast<nm>(
          std::llround(static_cast<double>(std::min(sx, sy)) * ratio));
      break;
    }
    case Shape::Oval:
      // A stadium is the rounded-box model with r = min(w, h) / 2.
      radius = std::min(sx, sy) / 2;
      break;
    case Shape::Trapezoid:
      // APPROXIMATION: KiCad's trapezoid is the (size ...) rectangle with its corners
      // moved by (rect_delta dx dy); the size rectangle bounds it, so the router keeps
      // the trapezoid clear as if it were that rectangle.  This is conservative in the
      // same way the Python router's bounding box was, and it is only ever a filter.
      radius = 0;
      break;
  }

  nm drill = 0;
  nm drill_y = 0;
  Pt drill_offset{};
  if (const Elem* d = find_list(kids, "drill")) {
    const std::vector<Elem> drill_kids = children(text, d->begin, d->end);
    if (drill_kids.size() < 2) fail(where + ": empty (drill ...)");
    if (drill_kids[1].text == "oval") {
      if (drill_kids.size() < 4) fail(where + ": (drill oval ...) needs two sizes");
      drill = to_nm(drill_kids[2].text, where + " drill");
      drill_y = to_nm(drill_kids[3].text, where + " drill");
      if (drill_y <= 0) fail(where + ": invalid oval drill height");
    } else {
      drill = to_nm(drill_kids[1].text, where + " drill");
    }
    if (drill < 0) fail(where + ": negative drill");
    if (const Elem* offset = find_list(drill_kids, "offset")) {
      const auto xy = children(text, offset->begin, offset->end);
      if (xy.size() != 3) fail(where + ": malformed drill offset");
      drill_offset = Pt{to_nm(xy[1].text, where), to_nm(xy[2].text, where)};
    }
  }

  const Elem* layers = find_list(kids, "layers");
  if (layers == nullptr) fail(where + ": missing (layers ...)");
  std::uint8_t mask = 0;
  for (const Elem& layer : children(text, layers->begin, layers->end)) {
    if (layer.is_list) continue;
    mask |= named_layer_mask(layer.text, copper_layers);
  }
  const std::uint8_t all =
      static_cast<std::uint8_t>((1u << std::clamp(copper_layers, 2, kMaxLayers)) - 1u);
  if (npth) mask = all;  // a mechanical drill crosses the full stack
  if (mask == 0) {
    // An NPTH with no copper layer is still a hole: make it a net-less
    // all-layer obstacle so a track or via cannot be placed through it.
    if (!npth) return std::nullopt;
    mask = all;
  }
  if (drill > 0 && mask != all) fail(where + ": a plated hole must span every copper layer");
  if (attribute == "thru_hole" && drill <= 0) fail(where + ": through-hole pad without a drill");
  if (npth && drill <= 0) fail(where + ": non-plated hole without a drill");

  nm local_clearance = 0;
  if (const Elem* cl = find_list(kids, "clearance")) {
    const std::vector<Elem> cl_kids = children(text, cl->begin, cl->end);
    if (cl_kids.size() >= 2) local_clearance = to_nm(cl_kids[1].text, where + " clearance");
  }

  std::uint32_t net = 0;
  if (npth) {
    // no net, whatever the file says
  } else if (const Elem* n = find_list(kids, "net")) {
    net = net_index(nets, net_name_of(text, *n, codes));
  }

  // A pad's stored angle is absolute (see the file header); ca/sa carry the
  // negated angle so that local -> board is [[ca, -sa], [sa, ca]].
  const double radians = -angle_degrees * kPi / 180.0;

  Item item;
  item.kind = Kind::Pad;
  item.net = net;
  item.clearance = local_clearance;
  item.layer_mask = mask;
  item.a = place(frame, px, py);
  item.b = item.a;
  item.radius = radius;
  item.hx = sx / 2;
  item.hy = sy / 2;
  item.ca = std::cos(radians);
  item.sa = std::sin(radians);
  item.drill = drill;
  item.drill_y = drill_y;
  item.drill_offset = place(Frame{0, 0, item.ca, -item.sa}, drill_offset.x, drill_offset.y);
  item.npth = npth;
  item.smd = drill == 0;
  item.legacy = true;
  item.uid = 0;  // pads are never rewritten, so they need no span id
  return item;
}

// -------------------------------------------------------------- footprints

// Defined with the outline collector below; declared here because a footprint
// can contribute Edge.Cuts graphics to the board outline.
struct Edge;
void collect_outline(std::string_view text, const Elem& node, const std::string& path,
                     std::vector<Edge>& edges, const Frame* frame = nullptr);

std::string object_uuid(std::string_view text, const std::vector<Elem>& kids) {
  const Elem* field = find_list(kids, "uuid");
  if (!field) field = find_list(kids, "tstamp");
  if (!field) return {};
  const auto value = children(text, field->begin, field->end);
  return value.size() == 2 ? value[1].text : std::string{};
}

void parse_footprint(std::string_view text, const Elem& node, Board& board,
                     const NetCodes& codes, const std::string& path,
                     std::vector<Edge>& outline_edges) {
  const std::vector<Elem> kids = children(text, node.begin, node.end);

  const Elem* at = find_list(kids, "at");
  if (at == nullptr) fail(path + ": footprint without (at ...)");
  const std::vector<Elem> at_kids = children(text, at->begin, at->end);
  if (at_kids.size() < 3) fail(path + ": footprint (at ...) needs an x and a y");

  Frame frame;
  frame.x = to_nm(at_kids[1].text, "footprint at");
  frame.y = to_nm(at_kids[2].text, "footprint at");
  const double angle_degrees = at_kids.size() >= 4 ? to_number(at_kids[3].text, "footprint at") : 0.0;
  const double radians = angle_degrees * kPi / 180.0;
  frame.c = std::cos(radians);
  frame.s = std::sin(radians);

  // The reference only appears in error messages, but a bare "unsupported pad shape"
  // would not say which footprint to fix.
  std::string reference = "?";
  for (const Elem& kid : kids) {
    if (!kid.is_list) continue;
    if (kid.text == "property") {
      const std::vector<Elem> fields = children(text, kid.begin, kid.end);
      if (fields.size() >= 3 && fields[1].text == "Reference") reference = fields[2].text;
    } else if (kid.text == "fp_text") {
      const std::vector<Elem> fields = children(text, kid.begin, kid.end);
      if (fields.size() >= 3 && fields[1].text == "reference") reference = fields[2].text;
    }
  }

  for (const Elem& kid : kids) {
    if (!kid.is_list) continue;
    if (kid.text == "pad") {
      if (std::optional<Item> pad =
              parse_pad(text, kid, frame, reference, board.net_names, codes, board.layers)) {
        const auto fields = children(text, kid.begin, kid.end);
        board.pad_ids.push_back({reference + "." + fields[1].text, object_uuid(text, fields)});
        board.items.push_back(*pad);
      }
      continue;
    }
    // Footprint-local Edge.Cuts (a connector slot, for example) is a real
    // cutout in board coordinates: the graphic is stored in the footprint's
    // local frame, so apply the same `place()` transform the pads use.  A
    // single open line still fails in `chain_loops`, which is the honest
    // answer for an invalid outline.
    if (kid.text == "fp_line" || kid.text == "fp_rect" || kid.text == "fp_poly" ||
        kid.text == "fp_arc" || kid.text == "fp_circle" || kid.text == "fp_curve") {
      const std::vector<Elem> fields = children(text, kid.begin, kid.end);
      const Elem* layer = find_list(fields, "layer");
      if (layer != nullptr) {
        const std::vector<Elem> layer_fields = children(text, layer->begin, layer->end);
        if (layer_fields.size() >= 2 && layer_fields[1].text == "Edge.Cuts") {
          Elem board_edge = kid;
          board_edge.text = "gr_" + kid.text.substr(3);
          collect_outline(text, board_edge, path, outline_edges, &frame);
        }
      }
    }
  }
}

// ---------------------------------------------------------------- tracks

[[nodiscard]] std::uint8_t copper_mask(std::string_view text, const Elem& layers, int copper_layers,
                                       std::string_view where) {
  std::uint8_t mask = 0;
  for (const Elem& layer : children(text, layers.begin, layers.end)) {
    if (layer.is_list) continue;
    mask |= named_layer_mask(layer.text, copper_layers);
  }
  if (mask == 0) fail(std::string(where) + ": no copper layer");
  return mask;
}

[[nodiscard]] Item parse_track(std::string_view text, const Elem& node, TrackSpan& span,
                               std::vector<std::string>& nets, const NetCodes& codes,
                               int copper_layers) {
  const std::vector<Elem> kids = children(text, node.begin, node.end);
  const std::string where = node.text + " #" + std::to_string(span.uid);
  span.uuid = object_uuid(text, kids);

  std::uint32_t net = 0;
  if (const Elem* n = find_list(kids, "net")) {
    net = net_index(nets, net_name_of(text, *n, codes));
  }

  Item item;
  item.net = net;
  item.legacy = true;
  item.uid = span.uid;
  for (const auto& child : kids) {
    if (child.text != "locked") continue;
    if (!child.is_list) item.locked = true;
    else {
      const auto value = children(text, child.begin, child.end);
      item.locked = value.size() == 1 || value[1].text != "no";
    }
  }

  if (node.text == "segment") {
    const Elem* start = find_list(kids, "start");
    const Elem* end = find_list(kids, "end");
    const Elem* width = find_list(kids, "width");
    const Elem* layer = find_list(kids, "layer");
    if (start == nullptr || end == nullptr || width == nullptr || layer == nullptr)
      fail(where + ": a segment needs (start), (end), (width) and (layer)");
    const std::vector<Elem> start_kids = children(text, start->begin, start->end);
    const std::vector<Elem> end_kids = children(text, end->begin, end->end);
    const std::vector<Elem> width_kids = children(text, width->begin, width->end);
    const std::vector<Elem> layer_kids = children(text, layer->begin, layer->end);
    if (start_kids.size() < 3 || end_kids.size() < 3)
      fail(where + ": (start)/(end) need an x and a y");
    if (width_kids.size() < 2) fail(where + ": empty (width ...)");
    if (layer_kids.size() < 2) fail(where + ": empty (layer ...)");

    item.kind = Kind::Segment;
    item.a = Pt{to_nm(start_kids[1].text, where), to_nm(start_kids[2].text, where)};
    item.b = Pt{to_nm(end_kids[1].text, where), to_nm(end_kids[2].text, where)};
    item.radius = to_nm(width_kids[1].text, where) / 2;
    if (item.radius <= 0) fail(where + ": track width must be positive");
    const std::string& layer_name = layer_kids[1].text;
    item.layer_mask = named_layer_mask(layer_name, copper_layers);
    if (item.layer_mask == 0)
      fail(where + ": track on '" + layer_name + "'; that is not a copper layer of this board");
    return item;
  }

  // (via ...)
  const Elem* at = find_list(kids, "at");
  const Elem* size = find_list(kids, "size");
  const Elem* drill = find_list(kids, "drill");
  const Elem* layers = find_list(kids, "layers");
  if (at == nullptr || size == nullptr || drill == nullptr || layers == nullptr)
    fail(where + ": a via needs (at), (size), (drill) and (layers)");
  const std::vector<Elem> at_kids = children(text, at->begin, at->end);
  const std::vector<Elem> size_kids = children(text, size->begin, size->end);
  const std::vector<Elem> drill_kids = children(text, drill->begin, drill->end);
  if (at_kids.size() < 3) fail(where + ": (at ...) needs an x and a y");
  if (size_kids.size() < 2) fail(where + ": empty (size ...)");
  if (drill_kids.size() < 2) fail(where + ": empty (drill ...)");

  item.kind = Kind::Via;
  item.a = Pt{to_nm(at_kids[1].text, where), to_nm(at_kids[2].text, where)};
  item.b = item.a;
  item.radius = to_nm(size_kids[1].text, where) / 2;
  item.drill = to_nm(drill_kids[1].text, where);
  item.layer_mask = copper_mask(text, *layers, copper_layers, where);
  const int L = std::clamp(copper_layers, 2, kMaxLayers);
  const std::uint8_t all = static_cast<std::uint8_t>((1u << L) - 1u);
  if (item.layer_mask == static_cast<std::uint8_t>(kBitF | (1u << (L - 1))))
    item.layer_mask = all;  // "F.Cu" "B.Cu" means a through via
  if (item.layer_mask != all) fail(where + ": only through vias are supported");
  if (item.radius <= 0) fail(where + ": via size must be positive");
  if (item.drill <= 0) fail(where + ": via drill must be positive");
  if (item.drill >= 2 * item.radius) fail(where + ": via drill is not inside the pad");
  return item;
}

// ---------------------------------------------------------------- outline

/// One straight Edge.Cuts piece.  Arcs and circles are flattened into pieces
/// before they reach this struct.
struct Edge {
  Pt a{};
  Pt b{};
};

[[nodiscard]] Pt endpoint_of(std::string_view text, const Elem& list, const std::string& where,
                             const char* what) {
  const std::vector<Elem> kids = children(text, list.begin, list.end);
  if (kids.size() < 3) fail(where + ": " + what + " needs an x and a y");
  return Pt{to_nm(kids[1].text, where), to_nm(kids[2].text, where)};
}

void add_polyline(std::vector<Edge>& edges, const std::vector<Pt>& pts, const Frame* frame = nullptr) {
  const auto map = [&](Pt p) { return frame == nullptr ? p : place(*frame, p.x, p.y); };
  for (std::size_t i = 0; i + 1 < pts.size(); ++i) {
    const Pt a = map(pts[i]);
    const Pt b = map(pts[i + 1]);
    if (!(a == b)) edges.push_back(Edge{a, b});
  }
}

/// Maximum chord error when an arc is flattened: 10 um.  That is below the
/// grid (50 um) and far below the edge clearance, so the polygon is a faithful
/// stand-in for the arc.  The cap keeps a full circle from exploding.
constexpr double kArcChordNm = 10'000.0;
constexpr double kPiD = 3.14159265358979323846;

[[nodiscard]] int arc_steps(double radius_nm, double sweep_rad) {
  if (!(radius_nm > 0.0) || !(std::isfinite(sweep_rad))) return 2;
  const double ratio = 1.0 - kArcChordNm / radius_nm;
  double step = ratio > -1.0
                    ? 2.0 * std::acos(std::max(-1.0, std::min(1.0, ratio)))
                    : 5.0 * kPiD / 180.0;
  step = std::min(step, 5.0 * kPiD / 180.0);
  step = std::max(step, 1.0e-3);
  const auto n = static_cast<int>(std::ceil(std::abs(sweep_rad) / step));
  return std::clamp(n, 2, 2048);
}

void arc_points(std::vector<Pt>& out, double cx, double cy, double radius, double a0,
                double sweep) {
  const int n = arc_steps(radius, sweep);
  for (int k = 1; k < n; ++k) {
    const double a = a0 + sweep * static_cast<double>(k) / static_cast<double>(n);
    out.push_back(Pt{static_cast<nm>(std::llround(cx + radius * std::cos(a))),
                     static_cast<nm>(std::llround(cy + radius * std::sin(a)))});
  }
}

/// Centre and sweep of the circle through three points.  `mid` selects which of
/// the two arcs (the one that passes through it) is meant.  False when the
/// points are collinear.
[[nodiscard]] bool arc_through(Pt p0, Pt pm, Pt p1, double& cx, double& cy, double& radius,
                               double& a0, double& sweep) {
  const double ax = static_cast<double>(p0.x), ay = static_cast<double>(p0.y);
  const double bx = static_cast<double>(pm.x), by = static_cast<double>(pm.y);
  const double dx = static_cast<double>(p1.x), dy = static_cast<double>(p1.y);
  const double d = 2.0 * (ax * (by - dy) + bx * (dy - ay) + dx * (ay - by));
  if (std::fabs(d) < 1.0) return false;
  const double a2 = ax * ax + ay * ay;
  const double b2 = bx * bx + by * by;
  const double c2 = dx * dx + dy * dy;
  cx = (a2 * (by - dy) + b2 * (dy - ay) + c2 * (ay - by)) / d;
  cy = (a2 * (dx - bx) + b2 * (ax - dx) + c2 * (bx - ax)) / d;
  radius = std::hypot(ax - cx, ay - cy);
  a0 = std::atan2(ay - cy, ax - cx);
  const double am = std::atan2(by - cy, bx - cx);
  const double a1 = std::atan2(dy - cy, dx - cx);
  const double two_pi = 2.0 * kPiD;
  const double pos = std::fmod(a1 - a0 + two_pi, two_pi);
  const double mid = std::fmod(am - a0 + two_pi, two_pi);
  sweep = mid <= pos ? pos : pos - two_pi;
  return true;
}

/// Flatten one Edge.Cuts graphical shape into straight edges.
void collect_outline(std::string_view text, const Elem& node, const std::string& path,
                     std::vector<Edge>& edges, const Frame* frame) {
  const std::string where = path + ": " + node.text;
  const std::vector<Elem> kids = children(text, node.begin, node.end);
  const Elem* layer = find_list(kids, "layer");
  if (layer == nullptr) fail(where + ": no (layer ...)");
  const std::vector<Elem> layer_kids = children(text, layer->begin, layer->end);
  if (layer_kids.size() < 2) fail(where + ": empty (layer ...)");
  if (layer_kids[1].text != "Edge.Cuts") return;
  if (node.text != "gr_line" && node.text != "gr_rect" && node.text != "gr_poly" &&
      node.text != "gr_arc" && node.text != "gr_circle")
    fail(where + ": only gr_line, gr_rect, gr_poly, gr_arc and gr_circle board edges are supported");

  if (node.text == "gr_line") {
    const Elem* a = find_list(kids, "start");
    const Elem* b = find_list(kids, "end");
    if (a == nullptr || b == nullptr)
      fail(where + ": a board edge needs (start ...) and (end ...)");
    add_polyline(edges, {endpoint_of(text, *a, where, "(start ...)"),
                         endpoint_of(text, *b, where, "(end ...)")}, frame);
    return;
  }
  if (node.text == "gr_rect") {
    const Elem* a = find_list(kids, "start");
    const Elem* b = find_list(kids, "end");
    if (a == nullptr || b == nullptr)
      fail(where + ": a board rectangle needs (start ...) and (end ...)");
    const Pt p0 = endpoint_of(text, *a, where, "(start ...)");
    const Pt p1 = endpoint_of(text, *b, where, "(end ...)");
    add_polyline(edges, {p0, Pt{p1.x, p0.y}, p1, Pt{p0.x, p1.y}, p0}, frame);
    return;
  }
  if (node.text == "gr_poly") {
    const Elem* pts = find_list(kids, "pts");
    if (pts == nullptr) fail(where + ": (gr_poly) without (pts ...)");
    std::vector<Pt> poly;
    for (const Elem& point : children(text, pts->begin, pts->end)) {
      if (!point.is_list) continue;
      if (point.text != "xy")
        fail(where + ": (gr_poly (pts ...)) only accepts (xy ...) points; '" + point.text +
             "' must be written as a separate gr_arc/gr_line edge");
      const std::vector<Elem> xy = children(text, point.begin, point.end);
      if (xy.size() < 3) fail(where + ": (xy ...) needs an x and a y");
      poly.push_back(Pt{to_nm(xy[1].text, where), to_nm(xy[2].text, where)});
    }
    if (!poly.empty()) poly.push_back(poly.front());
    add_polyline(edges, poly, frame);
    return;
  }
  if (node.text == "gr_circle") {
    const Elem* centre = find_list(kids, "center");
    const Elem* end = find_list(kids, "end");
    if (centre == nullptr || end == nullptr)
      fail(where + ": a board circle needs (center ...) and (end ...)");
    const Pt c = endpoint_of(text, *centre, where, "(center ...)");
    const Pt e = endpoint_of(text, *end, where, "(end ...)");
    const double radius = std::hypot(static_cast<double>(e.x - c.x),
                                     static_cast<double>(e.y - c.y));
    if (!(radius > 0.0)) fail(where + ": a board circle has zero radius");
    const double step = std::min(5.0 * kPiD / 180.0,
                                 std::max(1.0e-3,
                                          2.0 * std::acos(std::max(
                                                    -1.0, std::min(1.0, 1.0 - kArcChordNm / radius)))));
    const int n = std::clamp(static_cast<int>(std::ceil(2.0 * kPiD / step)), 16, 4096);
    std::vector<Pt> poly;
    poly.reserve(static_cast<std::size_t>(n) + 1);
    for (int k = 0; k < n; ++k) {
      const double a = 2.0 * kPiD * static_cast<double>(k) / static_cast<double>(n);
      poly.push_back(Pt{static_cast<nm>(std::llround(static_cast<double>(c.x) + radius * std::cos(a))),
                        static_cast<nm>(std::llround(static_cast<double>(c.y) + radius * std::sin(a)))});
    }
    poly.push_back(poly.front());
    add_polyline(edges, poly, frame);
    return;
  }
  // gr_arc
  const Elem* a = find_list(kids, "start");
  const Elem* b = find_list(kids, "end");
  const Elem* mid = find_list(kids, "mid");
  if (a == nullptr || b == nullptr)
    fail(where + ": a board arc needs (start ...) and (end ...)");
  const Pt pa = endpoint_of(text, *a, where, "(start ...)");
  const Pt pb = endpoint_of(text, *b, where, "(end ...)");
  std::vector<Pt> poly;
  if (mid != nullptr) poly.push_back(pa);  // KiCad 7+: (start) is on the arc
  if (mid != nullptr) {
    const Pt pm = endpoint_of(text, *mid, where, "(mid ...)");
    double cx = 0.0, cy = 0.0, radius = 0.0, a0 = 0.0, sweep = 0.0;
    if (arc_through(pa, pm, pb, cx, cy, radius, a0, sweep)) {
      arc_points(poly, cx, cy, radius, a0, sweep);
    }
    poly.push_back(pb);
  } else {
    // KiCad 5: `(start)` is the centre, `(end)` is one endpoint, `(angle)` the
    // sweep.  Positive angles turn counter-clockwise in the file's y-down
    // frame, which is the same rotation the format uses.  `pb` is the first
    // point of the arc, not the centre: pushing `pa` here inserted a spurious
    // edge from the corner centre and left the outline open.
    poly.push_back(pb);
    const Elem* angle = find_list(kids, "angle");
    if (angle == nullptr) fail(where + ": a KiCad 5 arc needs (angle ...)");
    const std::vector<Elem> ang = children(text, angle->begin, angle->end);
    if (ang.size() < 2) fail(where + ": (angle) needs a value");
    const double sweep = std::atof(ang[1].text.c_str()) * kPiD / 180.0;
    const double radius = std::hypot(static_cast<double>(pb.x - pa.x),
                                     static_cast<double>(pb.y - pa.y));
    if (!(radius > 0.0)) fail(where + ": a board arc has zero radius");
    const double a0 = std::atan2(static_cast<double>(pb.y - pa.y),
                                 static_cast<double>(pb.x - pa.x));
    arc_points(poly, static_cast<double>(pa.x), static_cast<double>(pa.y), radius, a0, sweep);
    poly.push_back(Pt{pa.x + static_cast<nm>(std::llround(radius * std::cos(a0 + sweep))),
                      pa.y + static_cast<nm>(std::llround(radius * std::sin(a0 + sweep)))});
  }
  add_polyline(edges, poly, frame);
}

/// Walk the edge graph into closed loops.  Every vertex must have exactly two
/// incident edges; an open chain or a T-junction is an error, because treating
/// it as a boundary would silently invent board area.
[[nodiscard]] std::vector<std::vector<Pt>> chain_loops(const std::vector<Edge>& edges,
                                                       const std::string& path) {
  if (edges.empty()) fail(path + ": no Edge.Cuts outline");

  // Arcs are flattened with trigonometry, so their ends can land one or two
  // nanometres away from the straight edge that continues the same corner.
  // Snap vertices within 10 um onto one canonical point before building the
  // graph; without this every rounded rectangle looked like an open outline.
  constexpr nm kSnap = 10'000;
  std::map<std::pair<long long, long long>, Pt> canon;
  auto snap = [&](Pt p) {
    const long long qx = p.x / kSnap;
    const long long qy = p.y / kSnap;
    for (long long dx = -1; dx <= 1; ++dx)
      for (long long dy = -1; dy <= 1; ++dy) {
        const auto it = canon.find({qx + dx, qy + dy});
        if (it == canon.end()) continue;
        if (std::llabs(it->second.x - p.x) <= kSnap &&
            std::llabs(it->second.y - p.y) <= kSnap)
          return it->second;
      }
    canon[{qx, qy}] = p;
    return p;
  };
  std::vector<Edge> snapped;
  snapped.reserve(edges.size());
  for (const Edge& e : edges) {
    const Pt a = snap(e.a);
    const Pt b = snap(e.b);
    if (!(a == b)) snapped.push_back(Edge{a, b});
  }
  if (snapped.empty()) fail(path + ": Edge.Cuts has no non-degenerate edge");
  const std::vector<Edge>& use = snapped;

  std::map<std::pair<nm, nm>, std::vector<std::size_t>> at;
  for (std::size_t i = 0; i < use.size(); ++i) {
    at[{use[i].a.x, use[i].a.y}].push_back(i);
    at[{use[i].b.x, use[i].b.y}].push_back(i);
  }
  for (const auto& [key, list] : at)
    if (list.size() > 2)
      fail(path + ": Edge.Cuts branches at (" + std::to_string(key.first) + ", " +
           std::to_string(key.second) + "); a board outline must be a set of simple loops");

  std::vector<char> used(use.size(), 0);
  std::vector<std::vector<Pt>> loops;
  for (std::size_t seed = 0; seed < use.size(); ++seed) {
    if (used[seed]) continue;
    std::vector<Pt> loop;
    const Pt start = use[seed].a;
    Pt cur = start;
    std::size_t e = seed;
    bool closed = false;
    for (std::size_t guard = 0; guard <= use.size(); ++guard) {
      used[e] = 1;
      loop.push_back(cur);
      const Pt next = (use[e].a == cur) ? use[e].b : use[e].a;
      if (next == start) {
        closed = true;
        break;
      }
      cur = next;
      std::size_t nxt = use.size();
      for (const auto k : at[{cur.x, cur.y}]) {
        if (used[k]) continue;
        if (nxt != use.size())
          fail(path + ": Edge.Cuts is not a simple loop near (" + std::to_string(cur.x) +
               ", " + std::to_string(cur.y) + ")");
        nxt = k;
      }
      if (nxt == use.size())
        fail(path + ": Edge.Cuts is not closed near (" + std::to_string(cur.x) + ", " +
             std::to_string(cur.y) + ")");
      e = nxt;
    }
    if (!closed) fail(path + ": Edge.Cuts did not close");
    if (loop.size() < 3) fail(path + ": a board outline loop has fewer than 3 points");
    loops.push_back(std::move(loop));
  }
  return loops;
}

/// True when `loop` is exactly the axis-aligned rectangle (0,0)-(w,h).  Such a
/// board keeps the historical rectangle fast path in the raster, so existing
/// two-layer benchmarks stay byte-for-byte comparable.
[[nodiscard]] bool is_axis_rectangle(const std::vector<Pt>& loop, nm w, nm h) {
  if (loop.size() != 4) return false;
  const Pt want[4] = {Pt{0, 0}, Pt{w, 0}, Pt{w, h}, Pt{0, h}};
  for (const Pt& p : want) {
    int n = 0;
    for (const Pt& q : loop)
      if (q == p) ++n;
    if (n != 1) return false;
  }
  return true;
}

/// Turn the edge set into board coordinates, translate the whole board to
/// (0,0), and require a sane extent.  `Board::origin_*` remembers the shift so
/// the writer can put router-created copper back where the user's file expects
/// it.
void finish_outline(Board& board, const std::vector<Edge>& edges, const std::string& path) {
  std::vector<std::vector<Pt>> loops = chain_loops(edges, path);
  nm x_min = loops.front().front().x, x_max = x_min;
  nm y_min = loops.front().front().y, y_max = y_min;
  for (const auto& loop : loops)
    for (const Pt& p : loop) {
      x_min = std::min(x_min, p.x);
      x_max = std::max(x_max, p.x);
      y_min = std::min(y_min, p.y);
      y_max = std::max(y_max, p.y);
    }
  if (x_max <= x_min || y_max <= y_min) fail(path + ": the board outline is degenerate");
  board.origin_x = x_min;
  board.origin_y = y_min;
  board.width = x_max - x_min;
  board.height = y_max - y_min;
  if (board.width <= 0 || board.height <= 0) fail(path + ": the board outline is degenerate");
  for (auto& loop : loops)
    for (Pt& p : loop) {
      p.x -= board.origin_x;
      p.y -= board.origin_y;
    }
  for (Item& item : board.items) {
    item.a.x -= board.origin_x;
    item.b.x -= board.origin_x;
    item.a.y -= board.origin_y;
    item.b.y -= board.origin_y;
  }
  if (loops.size() == 1 && is_axis_rectangle(loops.front(), board.width, board.height))
    board.outlines.clear();  // keep the rectangle fast path
  else
    board.outlines = std::move(loops);
}

// --------------------------------------------------------------- rendering

/// Deterministic UUID, so that rewriting the same router result twice produces the
/// same bytes.  Mixed from every geometric field plus the item's ordinal.
[[nodiscard]] std::string make_uuid(const Item& item, std::size_t ordinal) {
  std::uint64_t hash = 0xcbf29ce484222325ull;  // FNV-1a
  const auto mix = [&hash](std::uint64_t value) {
    for (int byte = 0; byte < 8; ++byte) {
      hash ^= (value >> (8 * byte)) & 0xffu;
      hash *= 0x100000001b3ull;
    }
  };
  mix(ordinal);
  mix(static_cast<std::uint64_t>(item.kind));
  mix(item.net);
  mix(item.layer_mask);
  mix(static_cast<std::uint64_t>(item.a.x));
  mix(static_cast<std::uint64_t>(item.a.y));
  mix(static_cast<std::uint64_t>(item.b.x));
  mix(static_cast<std::uint64_t>(item.b.y));
  mix(static_cast<std::uint64_t>(item.radius));
  mix(static_cast<std::uint64_t>(item.drill));
  mix(static_cast<std::uint64_t>(item.hx));
  mix(static_cast<std::uint64_t>(item.hy));
  const std::uint64_t high = hash;
  mix(0x9e3779b97f4a7c15ull);
  const std::uint64_t low = hash ^ (high * 0x9e3779b97f4a7c15ull);

  std::uint8_t bytes[16];
  for (int i = 0; i < 8; ++i) {
    bytes[i] = static_cast<std::uint8_t>((high >> (8 * i)) & 0xffu);
    bytes[8 + i] = static_cast<std::uint8_t>((low >> (8 * i)) & 0xffu);
  }
  bytes[6] = static_cast<std::uint8_t>((bytes[6] & 0x0f) | 0x40);  // version 4
  bytes[8] = static_cast<std::uint8_t>((bytes[8] & 0x3f) | 0x80);  // RFC 4122 variant

  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(36);
  for (int i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) out.push_back('-');
    out.push_back(kHex[bytes[i] >> 4]);
    out.push_back(kHex[bytes[i] & 0x0f]);
  }
  return out;
}

[[nodiscard]] const std::string& net_name_of(const Board& board, std::uint32_t net) {
  if (net >= board.net_names.size())
    fail("item net " + std::to_string(net) + " is not in the net table");
  return board.net_names[net];
}

/// Net field in the syntax the source file uses.  KiCad 5-9 store the numeric
/// code in every track node; KiCad 10 stores the name.  The code is looked up in
/// the file's own table instead of being derived from the compact internal id.
[[nodiscard]] std::string net_field(const ParsedBoard& parsed, const Item& item) {
  const std::string& name = net_name_of(parsed.board, item.net);
  if (parsed.format_version > 0 && parsed.format_version < 20260000) {
    const auto it = parsed.net_codes.find(name);
    if (it == parsed.net_codes.end())
      fail("net '" + name + "' has no numeric code in the source board table");
    return "(net " + std::to_string(it->second) + ')';
  }
  return "(net " + quote_string(name) + ')';
}

/// Canonical text for one router-created segment or via, in the syntax family of
/// the input file.  A bounded board cannot invent a version: when `(version ...)`
/// is absent the current KiCad 10 shape is used.
[[nodiscard]] std::string render_item(const Item& item, const ParsedBoard& parsed,
                                      std::string_view nl, std::size_t ordinal) {
  const Board& board = parsed.board;
  const int version = parsed.format_version;
  const bool v5 = version > 0 && version <= 20171130;
  const bool v6 = version > 20171130 && version <= 20221018;
  std::ostringstream out;
  out.imbue(std::locale::classic());
  // Six decimals keep the 1 nm decision grid intact: four decimals quantise to
  // 0.1 um and can move a line pair 50 nm closer on paper than the gate allowed.
  out << std::fixed << std::setprecision(6);
  const std::string uuid = make_uuid(item, ordinal);
  const std::string net = net_field(parsed, item);

  const nm ox = board.origin_x;
  const nm oy = board.origin_y;
  const auto layer_atom = [&](const std::string& name) {
    return v5 ? name : quote_string(name);
  };
  const auto stamp_field = [&]() -> std::string {
    if (v5) return {};
    if (v6) return "\t\t(tstamp " + uuid + ')' + std::string(nl);
    return "\t\t(uuid " + quote_string(uuid) + ')' + std::string(nl);
  };

  if (item.kind == Kind::Segment) {
    // One bit must be set; the name follows the board's copper count so a
    // segment on an inner layer is written as In1.Cu rather than B.Cu.
    int index = -1;
    for (int bit = 0; bit < kMaxLayers; ++bit) {
      if ((item.layer_mask & (1u << bit)) == 0) continue;
      if (index >= 0)
        fail("a new segment must be on exactly one copper layer (mask " +
             std::to_string(item.layer_mask) + ", net " + std::to_string(item.net) +
             ", from (" + std::to_string(item.a.x) + "," + std::to_string(item.a.y) +
             ") to (" + std::to_string(item.b.x) + "," + std::to_string(item.b.y) + "))");
      index = bit;
    }
    if (index < 0)
      fail("a new segment must be on exactly one copper layer (mask " +
           std::to_string(item.layer_mask) + ", net " + std::to_string(item.net) +
           ", from (" + std::to_string(item.a.x) + "," + std::to_string(item.a.y) +
           ") to (" + std::to_string(item.b.x) + "," + std::to_string(item.b.y) + "))");
    if (index >= board.layers)
      fail("a new segment is on layer " + std::to_string(index) + " but the board has " +
           std::to_string(board.layers) + " copper layers");
    const std::string layer = layer_name_of(index, board.layers);
    if (item.radius <= 0) fail("a new segment needs a positive half width");
    out << "\t(segment" << nl << "\t\t(start " << to_mm(item.a.x + ox) << ' '
        << to_mm(item.a.y + oy) << ')' << nl << "\t\t(end " << to_mm(item.b.x + ox) << ' '
        << to_mm(item.b.y + oy) << ')' << nl
        << "\t\t(width " << to_mm(2 * item.radius) << ')' << nl << "\t\t(layer "
        << layer_atom(layer) << ')' << nl << "\t\t" << net << nl << stamp_field() << "\t)" << nl;
    return out.str();
  }

  if (item.kind == Kind::Via) {
    const std::uint8_t all =
        static_cast<std::uint8_t>((1u << std::clamp(board.layers, 2, kMaxLayers)) - 1u);
    if (item.layer_mask != all) fail("a new via must be a through via");
    if (item.radius <= 0) fail("a new via needs a positive radius");
    if (item.drill <= 0) fail("a new via needs a positive drill");
    if (item.drill >= 2 * item.radius) fail("a new via's drill does not fit in its pad");
    out << "\t(via" << nl << "\t\t(at " << to_mm(item.a.x + ox) << ' '
        << to_mm(item.a.y + oy) << ')' << nl
        << "\t\t(size " << to_mm(2 * item.radius) << ')' << nl << "\t\t(drill " << to_mm(item.drill)
        << ')' << nl << "\t\t(layers " << layer_atom("F.Cu") << ' ' << layer_atom("B.Cu") << ')'
        << nl << "\t\t" << net << nl << stamp_field() << "\t)" << nl;
    return out.str();
  }

  fail("a pad cannot be written as a new board item");
}

}  // namespace

std::string new_copper_uuid(const Item& item, std::size_t ordinal) {
  return make_uuid(item, ordinal);
}

// ---------------------------------------------------------------------- load

ParsedBoard load(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) fail("cannot open '" + path.string() + "'");
  ParsedBoard parsed;
  parsed.raw.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  if (in.bad()) fail("cannot read '" + path.string() + "'");
  parsed.board.source_path = path.string();

  const std::string& text = parsed.raw;
  const std::string name = path.filename().string();

  std::size_t root = 0;
  if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
      static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF)
    root = 3;  // UTF-8 BOM
  root = skip_space(text, root);
  if (root >= text.size() || text[root] != '(') fail(name + ": not an S-expression");
  const std::size_t root_end = close_of(text, root);
  {
    std::size_t head = skip_space(text, root + 1);
    const std::size_t head_begin = head;
    while (head < root_end && !is_space(text[head]) && text[head] != '(' && text[head] != ')') ++head;
    if (text.compare(head_begin, head - head_begin, "kicad_pcb") != 0)
      fail(name + ": the top-level node is not (kicad_pcb ...)");
  }
  if (!is_whitespace_only(text, root_end + 1, text.size()))
    fail(name + ": trailing data after the (kicad_pcb ...) node");
  parsed.insert_at = root_end;
  parsed.board.net_names.emplace_back();  // index 0 is the empty net, as net_index expects

  // `(version 20260206)` drives the writer's syntax family.  A file without one
  // is not a KiCad board, but synthetic fixtures still load; they get the
  // current (name-based) shape.
  for (const Elem& kid : children(text, root, root_end + 1)) {
    if (!kid.is_list || kid.text != "version") continue;
    const std::vector<Elem> fields = children(text, kid.begin, kid.end);
    if (fields.size() >= 2 && !fields[1].is_list)
      parsed.format_version = std::atoi(fields[1].text.c_str());
    break;
  }

  // Copper layer count.  Everything that used to assume two layers sizes itself
  // from this now (see `Grid::L`), and a stack outside 2..kMaxLayers is refused
  // rather than silently truncated.
  parsed.board.layers =
      copper_layer_count(text, Elem{true, false, "kicad_pcb", root, root_end + 1});
  if (parsed.board.layers < 2 || parsed.board.layers > kMaxLayers)
    fail(name + ": " + std::to_string(parsed.board.layers) + " copper layers; the router supports 2.." +
         std::to_string(kMaxLayers));

  // The board-level net table: `(net 0 "") (net 1 +3V3) (net 3 GND)`.  KiCad
  // 5-9 tracks only carry the numeric code, so this table is the only place
  // their name exists.
  NetCodes net_codes;
  for (const Elem& kid : children(text, root, root_end + 1)) {
    if (!kid.is_list || kid.text != "net") continue;
    const std::vector<Elem> fields = children(text, kid.begin, kid.end);
    if (fields.size() < 3 || fields[1].is_list) continue;
    bool numeric = !fields[1].text.empty();
    for (const char c : fields[1].text)
      if (!(c >= '0' && c <= '9')) numeric = false;
    if (numeric) net_codes[std::atoi(fields[1].text.c_str())] = fields[2].text;
  }

  std::vector<Item> tracks;
  std::vector<Edge> outline_edges;
  for (const Elem& kid : children(text, root, root_end + 1)) {
    if (!kid.is_list) continue;
    const std::string& node = kid.text;
    if (node == "segment" || node == "via") {
      TrackSpan span;
      span.uid = static_cast<std::uint32_t>(parsed.spans.size() + 1);
      span.begin = kid.begin;
      span.end = kid.end;
      tracks.push_back(parse_track(text, kid, span, parsed.board.net_names, net_codes,
                                   parsed.board.layers));
      parsed.spans.push_back(std::move(span));
    } else if (node == "footprint" || node == "module") {
      // `module` is the KiCad 5 spelling of `footprint`; the pad syntax inside is
      // the same (including `(net 5 GND)` without quotes).
      parse_footprint(text, kid, parsed.board, net_codes, name, outline_edges);
    } else if (node == "layers") {
      // counted before the walk, see `board.layers`
    } else if (node == "arc") {
      fail(name + ": arc tracks are not supported");
    } else if (node == "gr_line" || node == "gr_rect" || node == "gr_poly" || node == "gr_arc" ||
               node == "gr_circle" || node == "gr_curve") {
      collect_outline(text, kid, name, outline_edges);
    }
  }

  parsed.board.items.insert(parsed.board.items.end(), tracks.begin(), tracks.end());
  // Invert the board's own net table for the legacy writer.  Duplicate names
  // would make the export ambiguous, and KiCad does not produce them; the first
  // code wins so the result is deterministic.
  for (const auto& [code, net_name] : net_codes)
    parsed.net_codes.emplace(net_name, code);
  finish_outline(parsed.board, outline_edges, name);
  return parsed;
}

// ------------------------------------------------------------------- rewrite

std::string rewrite(const ParsedBoard& parsed, std::span<const Item> final_items) {
  const std::string& raw = parsed.raw;
  if (parsed.insert_at >= raw.size() || raw[parsed.insert_at] != ')')
    fail("the parsed board has no (kicad_pcb ...) closing paren");

  std::vector<std::uint32_t> alive;
  alive.reserve(final_items.size());
  for (const Item& item : final_items)
    if (item.uid != 0) alive.push_back(item.uid);
  std::sort(alive.begin(), alive.end());
  alive.erase(std::unique(alive.begin(), alive.end()), alive.end());

  // Delete a ripped-up node together with its own line: the indentation before it and
  // the line break after it, but only when nothing else shares those bytes.  Every
  // other byte of the file is copied verbatim.
  std::vector<std::pair<std::size_t, std::size_t>> cuts;
  cuts.reserve(parsed.spans.size());
  std::size_t last_cut_end = 0;
  for (const TrackSpan& span : parsed.spans) {
    if (std::binary_search(alive.begin(), alive.end(), span.uid)) continue;
    if (span.end > raw.size() || span.begin >= span.end)
      fail("corrupt track span in the parsed board");
    std::size_t line_begin = span.begin;
    while (line_begin > last_cut_end && raw[line_begin - 1] != '\n') --line_begin;
    std::size_t line_end = span.end;
    while (line_end < raw.size() && raw[line_end] != '\n') ++line_end;
    const bool whole_line = is_whitespace_only(raw, line_begin, span.begin) &&
                            is_whitespace_only(raw, span.end, line_end) &&
                            (line_begin == 0 || raw[line_begin - 1] == '\n');
    if (!whole_line) {
      cuts.emplace_back(span.begin, span.end);
      last_cut_end = span.end;
      continue;
    }
    if (line_end < raw.size()) ++line_end;  // the '\n' itself
    cuts.emplace_back(line_begin, line_end);
    last_cut_end = line_end;
  }

  const std::string nl = raw.find("\r\n") != std::string::npos ? "\r\n" : "\n";
  std::string appendix;
  std::size_t ordinal = 0;
  for (const Item& item : final_items) {
    // uid == 0 means "this geometry has no text in `raw` yet".  It covers both
    // router-created copper and replacement pieces cut out of a legacy track
    // (rip / prune / relayer), whose original span was just deleted.
    if (item.uid != 0) continue;
    if (item.kind == Kind::Pad) continue;
    appendix += render_item(item, parsed, nl, ++ordinal);
  }

  std::string out;
  out.reserve(raw.size() + appendix.size() + 2);
  std::size_t cursor = 0;
  for (const auto& cut : cuts) {
    if (cut.first < cursor) fail("overlapping track spans in the parsed board");
    out.append(raw, cursor, cut.first - cursor);
    cursor = cut.second;
  }
  out.append(raw, cursor, parsed.insert_at - cursor);
  if (!appendix.empty()) {
    if (out.empty() || out.back() != '\n') out += nl;
    out += appendix;
  }
  out.append(raw, parsed.insert_at, raw.size() - parsed.insert_at);
  return out;
}

}  // namespace openpda::kicad
