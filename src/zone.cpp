// Zone (copper pour) inspection.  Parsed from the raw document so it cannot
// disturb `kicad::rewrite`, which must stay byte-identical.
//
// This is the first half of GND support (see GOAL.md §8): prove that the
// zone net, layer and filled-polygon points are read correctly before any of it
// is fed to the router.
#include <cctype>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include "openpda/core.hpp"

#include <cstdio>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace openpda::kicad {

namespace {

struct Span {
  std::size_t begin = 0;
  std::size_t end = 0;
};

/// `s[i]` is a quote; return one past its closing quote.  Backslash escapes the
/// next byte, so `\"` and `\\)` cannot terminate the string early.
std::size_t skip_quoted(const std::string& s, std::size_t i) {
  if (i >= s.size() || s[i] != '"') return i;
  for (++i; i < s.size(); ++i) {
    if (s[i] == '\\') {
      if (i + 1 < s.size()) ++i;
      continue;
    }
    if (s[i] == '"') return i + 1;
  }
  return s.size();
}

/// Decode the escapes `kicad.cpp` writes, so a zone name is compared against the
/// same text the board parser produced.
std::string decode_quoted(const std::string& raw) {
  if (raw.size() < 2 || raw.front() != '"' || raw.back() != '"') return raw;
  std::string out;
  out.reserve(raw.size() - 2);
  for (std::size_t i = 1; i + 1 < raw.size(); ++i) {
    if (raw[i] == '\\' && i + 2 < raw.size()) {
      const char escaped = raw[++i];
      switch (escaped) {
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        default: out.push_back(escaped); break;
      }
    } else {
      out.push_back(raw[i]);
    }
  }
  return out;
}

/// Read one atom at `p`, advancing past it.  Quoted atoms are decoded.
bool read_atom(const std::string& s, std::size_t& p, std::size_t end, std::string& out) {
  while (p < end && std::isspace(static_cast<unsigned char>(s[p]))) ++p;
  if (p >= end || s[p] == '(' || s[p] == ')') return false;
  const std::size_t begin = p;
  if (s[p] == '"') {
    p = skip_quoted(s, p);
    out = decode_quoted(s.substr(begin, std::min(p, end) - begin));
    return true;
  }
  while (p < end && !std::isspace(static_cast<unsigned char>(s[p])) && s[p] != '(' &&
         s[p] != ')')
    ++p;
  out = s.substr(begin, p - begin);
  return true;
}

/// Byte range of a balanced `(...)` group starting at `open`.  Quoted strings
/// are skipped, so a zone name containing parentheses cannot change the depth.
Span balanced(const std::string& s, std::size_t open) {
  int depth = 0;
  for (std::size_t i = open; i < s.size();) {
    if (s[i] == '"') {
      i = skip_quoted(s, i);
      continue;
    }
    if (s[i] == '(') {
      ++depth;
    } else if (s[i] == ')') {
      if (--depth == 0) return {open, i + 1};
    }
    ++i;
  }
  return {open, s.size()};
}

/// The first direct child atom after `(key`, with surrounding quotes removed.
/// Unlike a substring search this also accepts `(net 3)`, `(net_name GND)` and
/// a value on the next line, and ignores a matching key inside a description or
/// a net name.
std::string atom_of(const std::string& body, const char* key) {
  const std::string wanted(key);
  int depth = 0;
  for (std::size_t i = 0; i < body.size();) {
    if (body[i] == '"') {
      i = skip_quoted(body, i);
      continue;
    }
    if (body[i] == '(') {
      std::size_t h = i + 1;
      while (h < body.size() && std::isspace(static_cast<unsigned char>(body[h]))) ++h;
      std::size_t e = h;
      while (e < body.size() && !std::isspace(static_cast<unsigned char>(body[e])) &&
             body[e] != '(' && body[e] != ')' && body[e] != '"')
        ++e;
      const std::string head = body.substr(h, e - h);
      if (depth == 1 && head == wanted) {
        std::string value;
        if (read_atom(body, e, body.size(), value)) return value;
        return {};
      }
      ++depth;
      i = e;
      continue;
    }
    if (body[i] == ')') {
      if (depth > 0) --depth;
      ++i;
      continue;
    }
    ++i;
  }
  return {};
}

/// True when the list has a direct child list whose head is `key`.  Used for
/// `(keepout ...)` and `(is_rule_area ...)`: a substring test would also match
/// a property string such as "covers the (keepout) ring".
bool has_child_list(const std::string& body, const char* key) {
  const std::string wanted(key);
  int depth = 0;
  for (std::size_t i = 0; i < body.size();) {
    if (body[i] == '"') {
      i = skip_quoted(body, i);
      continue;
    }
    if (body[i] == '(') {
      std::size_t h = i + 1;
      while (h < body.size() && std::isspace(static_cast<unsigned char>(body[h]))) ++h;
      std::size_t e = h;
      while (e < body.size() && !std::isspace(static_cast<unsigned char>(body[e])) &&
             body[e] != '(' && body[e] != ')' && body[e] != '"')
        ++e;
      if (depth == 1 && body.compare(h, e - h, wanted) == 0) return true;
      ++depth;
      i = e;
      continue;
    }
    if (body[i] == ')') {
      if (depth > 0) --depth;
      ++i;
      continue;
    }
    ++i;
  }
  return false;
}

[[nodiscard]] bool all_digits(const std::string& s) {
  if (s.empty()) return false;
  for (const char c : s)
    if (c < '0' || c > '9') return false;
  return true;
}

/// One footprint's placement.  A zone stored inside a footprint uses the same
/// local frame as its pads and graphics, so its `(xy ...)` points have to be
/// rotated and translated before they become board coordinates.
struct FootprintFrame {
  std::size_t begin = 0;
  std::size_t end = 0;
  double x = 0.0;       ///< mm
  double y = 0.0;       ///< mm
  double c = 1.0;
  double s = 0.0;
};

/// Byte range of the first direct child list with head `key`.
[[nodiscard]] bool direct_child(const std::string& s, std::size_t begin, std::size_t end,
                                const char* key, Span& out) {
  const std::string wanted(key);
  std::size_t i = begin + 1;
  while (i < end) {
    if (s[i] == '"') {
      i = skip_quoted(s, i);
      continue;
    }
    if (s[i] != '(') {
      ++i;
      continue;
    }
    const std::size_t close = balanced(s, i).end;
    std::size_t p = i + 1;
    std::string head;
    if (read_atom(s, p, close, head) && head == wanted) {
      out = Span{i, close};
      return true;
    }
    i = close;
  }
  return false;
}

/// Every top-level footprint/module and its placement.
[[nodiscard]] std::vector<FootprintFrame> footprint_frames(const std::string& raw) {
  std::vector<FootprintFrame> out;
  std::size_t root = 0;
  if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
      static_cast<unsigned char>(raw[1]) == 0xBB && static_cast<unsigned char>(raw[2]) == 0xBF)
    root = 3;
  while (root < raw.size() && std::isspace(static_cast<unsigned char>(raw[root]))) ++root;
  if (root >= raw.size() || raw[root] != '(') return out;
  const std::size_t root_end = balanced(raw, root).end;
  std::size_t i = root + 1;
  while (i < root_end) {
    if (raw[i] == '"') {
      i = skip_quoted(raw, i);
      continue;
    }
    if (raw[i] != '(') {
      ++i;
      continue;
    }
    const std::size_t child_end = balanced(raw, i).end;
    std::size_t p = i + 1;
    std::string head;
    if (!read_atom(raw, p, child_end, head) ||
        (head != "footprint" && head != "module")) {
      i = child_end;
      continue;
    }
    FootprintFrame frame;
    frame.begin = i;
    frame.end = child_end;
    Span at;
    if (direct_child(raw, i, child_end, "at", at)) {
      std::size_t q = at.begin + 1;
      std::string h, xs, ys, as;
      if (read_atom(raw, q, at.end, h) && read_atom(raw, q, at.end, xs) &&
          read_atom(raw, q, at.end, ys)) {
        frame.x = std::strtod(xs.c_str(), nullptr);
        frame.y = std::strtod(ys.c_str(), nullptr);
        double angle = 0.0;
        if (read_atom(raw, q, at.end, as) && !as.empty() && as[0] != '(') angle = std::strtod(as.c_str(), nullptr);
        const double rad = angle * 3.14159265358979323846 / 180.0;
        frame.c = std::cos(rad);
        frame.s = std::sin(rad);
      }
    }
    out.push_back(frame);
    i = child_end;
  }
  return out;
}

/// Code -> name for every top-level `(net <code> <name>)` in the file.  A zone on
/// a KiCad 5-9 board only carries the code; without this table its name is
/// unresolvable and the pour was silently dropped (every Hades zone did).  The
/// walk is quote- and nesting-aware: `(net ...)` inside a description, a pad or
/// a zone cannot invent a board-level entry.
std::map<int, std::string> net_code_table(const std::string& raw) {
  std::map<int, std::string> out;
  std::size_t root = 0;
  if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
      static_cast<unsigned char>(raw[1]) == 0xBB && static_cast<unsigned char>(raw[2]) == 0xBF)
    root = 3;
  while (root < raw.size() && std::isspace(static_cast<unsigned char>(raw[root]))) ++root;
  if (root >= raw.size() || raw[root] != '(') return out;
  const std::size_t root_end = balanced(raw, root).end;
  std::size_t i = root + 1;
  while (i < root_end) {
    if (raw[i] == '"') {
      i = skip_quoted(raw, i);
      continue;
    }
    if (raw[i] != '(') {
      ++i;
      continue;
    }
    const std::size_t child_end = balanced(raw, i).end;
    std::size_t p = i + 1;
    std::string head;
    if (!read_atom(raw, p, child_end, head) || head != "net") {
      i = child_end;
      continue;
    }
    std::string code, name;
    if (read_atom(raw, p, child_end, code) && read_atom(raw, p, child_end, name) &&
        all_digits(code))
      out[std::atoi(code.c_str())] = name;
    i = child_end;
  }
  return out;
}


namespace {

struct Xy {
  double x = 0.0;
  double y = 0.0;
};

/// Every `(xy X Y)` in `body`, in mm as written in the file.  The scan skips
/// quoted strings and only treats an actual `xy` list as a point, so a
/// description or a property cannot inject coordinates.
std::vector<Xy> xy_points(const std::string& body) {
  std::vector<Xy> out;
  for (std::size_t i = 0; i < body.size();) {
    if (body[i] == '"') {
      i = skip_quoted(body, i);
      continue;
    }
    if (body[i] != '(') {
      ++i;
      continue;
    }
    std::size_t p = i + 1;
    std::string head;
    if (!read_atom(body, p, body.size(), head) || head != "xy") {
      ++i;
      continue;
    }
    std::string xs, ys;
    if (!read_atom(body, p, body.size(), xs) || !read_atom(body, p, body.size(), ys)) {
      ++i;
      continue;
    }
    char* end = nullptr;
    const double x = std::strtod(xs.c_str(), &end);
    if (end == xs.c_str() || *end != '\0') {
      ++i;
      continue;
    }
    const double y = std::strtod(ys.c_str(), &end);
    if (end == ys.c_str() || *end != '\0') {
      ++i;
      continue;
    }
    out.push_back({x, y});
    i = p;
  }
  return out;
}

/// Shoelace area in mm^2 (absolute) and the bounding box in mm.
void bbox_area(const std::vector<Xy>& pts, double& x0, double& y0, double& x1, double& y1,
               double& area) {
  x0 = y0 = 1e18;
  x1 = y1 = -1e18;
  double a = 0.0;
  const std::size_t n = pts.size();
  for (std::size_t i = 0; i < n; ++i) {
    const Xy& p = pts[i];
    const Xy& q = pts[(i + 1) % n];
    x0 = std::min(x0, p.x);
    y0 = std::min(y0, p.y);
    x1 = std::max(x1, p.x);
    y1 = std::max(y1, p.y);
    a += p.x * q.y - q.x * p.y;
  }
  area = std::abs(a) * 0.5;
}

}  // namespace


namespace {

/// Even-odd scanline of a polygon onto a square grid of `cell` mm.
/// Returns inclusive (row, col0, col1) spans — the shape ZoneIsland will hold.
std::vector<std::array<int, 3>> spans_of(const std::vector<Xy>& pts, double cell) {
  std::vector<std::array<int, 3>> out;
  if (pts.size() < 3) return out;
  double y0 = 1e18, y1 = -1e18;
  for (const auto& p : pts) {
    y0 = std::min(y0, p.y);
    y1 = std::max(y1, p.y);
  }
  if (!(std::isfinite(y0) && std::isfinite(y1) && cell > 0.0)) return out;
  // A hand-edited file can put a polygon kilometres away.  Refuse instead of
  // casting an out-of-range double to int (undefined behaviour).
  const double iy0d = std::ceil(y0 / cell);
  const double iy1d = std::floor(y1 / cell);
  if (!(iy0d >= -1.0e9 && iy1d <= 1.0e9 && iy0d <= iy1d)) return out;
  const int iy0 = static_cast<int>(iy0d);
  const int iy1 = static_cast<int>(iy1d);
  // A hand-edited polygon that spans a billion rows would take forever; the
  // caller only needs the board-sized part, and `parse_zones` clips to the grid.
  if (iy1 - iy0 > 10'000'000) return out;
  std::vector<double> xs;
  const std::size_t n = pts.size();
  for (int iy = iy0; iy <= iy1; ++iy) {
    const double y = iy * cell;
    xs.clear();
    for (std::size_t i = 0; i < n; ++i) {
      const Xy& a = pts[i];
      const Xy& b = pts[(i + 1) % n];
      if ((a.y <= y && b.y > y) || (b.y <= y && a.y > y))
        xs.push_back(a.x + (y - a.y) * (b.x - a.x) / (b.y - a.y));
    }
    std::sort(xs.begin(), xs.end());
    for (std::size_t k = 0; k + 1 < xs.size(); k += 2) {
      const double ix0d = std::ceil(xs[k] / cell);
      const double ix1d = std::floor(xs[k + 1] / cell);
      if (!(ix0d >= -1.0e9 && ix1d <= 1.0e9 && ix0d <= ix1d)) continue;
      out.push_back({iy, static_cast<int>(ix0d), static_cast<int>(ix1d)});
    }
  }
  return out;
}

}  // namespace

}  // namespace

/// Print one line per zone and per filled polygon.  Returns the polygon count.
std::size_t zone_report(const std::string& raw) {
  std::size_t zones = 0;
  std::size_t polys = 0;
  std::size_t i = 0;
  while ((i = raw.find("(zone", i)) != std::string::npos) {
    // Reject "(zone_something".
    if (i + 5 < raw.size() && (std::isalnum(static_cast<unsigned char>(raw[i + 5])) ||
                               raw[i + 5] == '_'))
      { i += 5; continue; }
    const Span z = balanced(raw, i);
    const std::string body = raw.substr(z.begin, z.end - z.begin);
    const bool keepout = has_child_list(body, "keepout") ||
                         has_child_list(body, "is_rule_area");
    ++zones;
    std::string net = atom_of(body, "net_name");
    if (net.empty()) net = atom_of(body, "net");
    std::printf("zone %zu: net=\"%s\"%s\n", zones, net.c_str(),
                keepout ? " [keepout/rule-area, skipped]" : "");

    std::size_t j = 0;
    while ((j = body.find("(filled_polygon", j)) != std::string::npos) {
      const Span f = balanced(body, j);
      const std::string fb = body.substr(f.begin, f.end - f.begin);
      const std::string layer = atom_of(fb, "layer");
      std::size_t pts = 0;
      for (std::size_t k = 0; (k = fb.find("(xy ", k)) != std::string::npos; ++k) ++pts;
      const auto xy = xy_points(fb);
      double bx0 = 0, by0 = 0, bx1 = 0, by1 = 0, area = 0;
      bbox_area(xy, bx0, by0, bx1, by1, area);
      std::printf("  filled_polygon on %s: %zu point(s), bbox %.3f,%.3f..%.3f,%.3f mm, area %.2f mm2\n",
                  layer.c_str(), pts, bx0, by0, bx1, by1, area);
      // Cross-check the scanline against the exact shoelace area; they must
      // agree to within the grid quantisation, otherwise the spans are wrong.
      if (pts > 500) {
        constexpr double kCell = 0.05;
        const auto sp = spans_of(xy, kCell);
        double cells = 0.0;
        for (const auto& s2 : sp) cells += (s2[2] - s2[1] + 1);
        const double cellArea = cells * kCell * kCell;
        std::printf("    spans: %zu, covered %.2f mm2 (shoelace %.2f, delta %.1f%%)\n", sp.size(),
                    cellArea, area, std::abs(cellArea - area) / (area > 0 ? area : 1) * 100.0);
      }
      ++polys;
      j = f.end;
    }
    i = z.end;
  }
  std::printf("zones: %zu, filled polygons: %zu\n", zones, polys);
  return polys;
}

}  // namespace openpda::kicad

namespace openpda::kicad {

/// Every filled pour polygon as a ZoneIsland, net resolved through `net_names`.
/// `spans_of` has already been validated against the shoelace area (1.0 % at
/// 0.05 mm), so this is pure collection.
std::vector<ZoneIsland> parse_zones(const std::string& raw, double cell,
                                    const std::vector<std::string>& net_names, int layers,
                                    nm origin_x, nm origin_y) {
  std::vector<ZoneIsland> out;
  std::vector<ZoneIsland> keepouts;
  const std::map<int, std::string> codes = net_code_table(raw);
  const std::vector<FootprintFrame> frames = footprint_frames(raw);
  // A property or description can contain the literal text "(zone"; only a
  // real list head outside a quoted string is a zone.
  std::vector<char> quoted(raw.size(), 0);
  {
    bool in_quote = false;
    for (std::size_t k = 0; k < raw.size(); ++k) {
      if (raw[k] == '"') {
        quoted[k] = 1;
        in_quote = !in_quote;
        continue;
      }
      quoted[k] = in_quote ? 1 : 0;
    }
  }
  std::size_t i = 0;
  while ((i = raw.find("(zone", i)) != std::string::npos) {
    if (quoted[i] != 0 ||
        (i + 5 < raw.size() &&
         (std::isalnum(static_cast<unsigned char>(raw[i + 5])) || raw[i + 5] == '_'))) {
      i += 5;
      continue;
    }
    const Span z = balanced(raw, i);
    const FootprintFrame* frame = nullptr;
    for (const FootprintFrame& f : frames)
      if (i > f.begin && i < f.end) {
        frame = &f;
        break;
      }
    const std::string body = raw.substr(z.begin, z.end - z.begin);
    if (has_child_list(body, "keepout") || has_child_list(body, "is_rule_area")) {
      // A rule area that forbids copper pour is a hole in the stored fill.
      // KiCad's refill removes the pour there; the router must do the same or a
      // via/track that only touched the stale fill is kept as "connected" and
      // DRC then reports it dangling.
      std::string compact;
      compact.reserve(body.size());
      for (const char c : body)
        if (!std::isspace(static_cast<unsigned char>(c))) compact.push_back(c);
      if (compact.find("copperpournot_allowed") != std::string::npos) {
        std::vector<Xy> pts = xy_points(body);
        if (frame != nullptr) {
          for (Xy& q : pts) {
            const double lx = q.x;
            const double ly = q.y;
            q.x = frame->x + lx * frame->c + ly * frame->s;
            q.y = frame->y - lx * frame->s + ly * frame->c;
          }
        }
        const double dx = static_cast<double>(origin_x) / 1e6;
        const double dy = static_cast<double>(origin_y) / 1e6;
        for (Xy& q : pts) {
          q.x -= dx;
          q.y -= dy;
        }
        const auto spans = spans_of(pts, cell);
        if (!spans.empty()) {
          std::vector<std::string> names;
          Span ls;
          if (direct_child(body, 0, body.size(), "layers", ls)) {
            std::size_t p = ls.begin + 1;
            std::string head, atom;
            read_atom(body, p, ls.end, head);
            while (read_atom(body, p, ls.end, atom)) names.push_back(atom);
          } else {
            const std::string one = atom_of(body, "layer");
            if (!one.empty()) names.push_back(one);
          }
          for (const std::string& name : names) {
            int li = -1;
            if (name == "F.Cu") li = 0;
            else if (name == "B.Cu") li = std::max(1, layers) - 1;
            else if (name.size() > 5 && name.compare(0, 2, "In") == 0 &&
                     name.compare(name.size() - 3, 3, ".Cu") == 0) {
              const int k = std::atoi(name.substr(2, name.size() - 5).c_str());
              if (k >= 1 && k <= std::max(1, layers) - 2) li = k;
            }
            if (li < 0) continue;
            ZoneIsland k;
            k.net = 0;
            k.layer = li;
            k.keepout = true;
            k.spans = spans;
            keepouts.push_back(std::move(k));
          }
        }
      }
      i = z.end;
      continue;
    }
    std::string net = atom_of(body, "net_name");
    if (net.empty()) net = atom_of(body, "net");
    if (all_digits(net)) {
      const auto it = codes.find(std::atoi(net.c_str()));
      net = it == codes.end() ? std::string{} : it->second;
    }
    std::uint32_t net_id = 0;
    for (std::size_t k = 1; k < net_names.size(); ++k)
      if (net_names[k] == net) {
        net_id = static_cast<std::uint32_t>(k);
        break;
      }
    if (net_id != 0) {
      // Same numbering as the router's grid: F=0, In<k>=k, B=L-1.  The old
      // two-layer mapping put B.Cu on layer 1 even on a four-layer board and
      // dropped every inner-layer pour, which silently broke GND connectivity
      // there.
      auto layer_index = [&](const std::string& layer) {
        if (layer == "F.Cu") return 0;
        if (layer == "B.Cu") return std::max(1, layers) - 1;
        if (layer.size() > 5 && layer.compare(0, 2, "In") == 0 &&
            layer.compare(layer.size() - 3, 3, ".Cu") == 0) {
          const int k = std::atoi(layer.substr(2, layer.size() - 5).c_str());
          if (k >= 1 && k <= std::max(1, layers) - 2) return k;
        }
        return -1;
      };
      auto add_island = [&](const std::string& text, const std::string& layer) {
        const int li = layer_index(layer);
        if (li < 0) return false;
        ZoneIsland isl;
        isl.net = net_id;
        isl.layer = li;
        std::vector<Xy> pts = xy_points(text);
        if (frame != nullptr) {
          for (Xy& q : pts) {
            const double lx = q.x;
            const double ly = q.y;
            q.x = frame->x + lx * frame->c + ly * frame->s;
            q.y = frame->y - lx * frame->s + ly * frame->c;
          }
        }
        const double dx = static_cast<double>(origin_x) / 1e6;
        const double dy = static_cast<double>(origin_y) / 1e6;
        for (Xy& q : pts) {
          q.x -= dx;
          q.y -= dy;
        }
        isl.spans = spans_of(pts, cell);
        if (isl.spans.empty()) return false;
        out.push_back(std::move(isl));
        return true;
      };

      bool any = false;
      // KiCad 5 stores the layer on the zone, not on each filled_polygon; a
      // fill without its own layer inherits the zone's.  Without this fallback
      // every v5 pour is silently discarded (38 fills on Hades read as 0).
      const std::string zone_layer = atom_of(body, "layer");
      std::size_t j = 0;
      while ((j = body.find("(filled_polygon", j)) != std::string::npos) {
        const Span f = balanced(body, j);
        const std::string fb = body.substr(f.begin, f.end - f.begin);
        std::string fill_layer = atom_of(fb, "layer");
        if (fill_layer.empty()) fill_layer = zone_layer;
        any |= add_island(fb, fill_layer);
        j = f.end;
      }
      // A zone with no stored fill is generated when KiCad opens the board;
      // treating the outline as solid copper over-merged clusters (Hades GND
      // 11 -> 29 unconnected).  Report it and leave it out until a refill bakes
      // the polygon into the file.
      if (!any && body.find("(fill no") == std::string::npos)
        std::fprintf(stderr,
                     "zone net \"%s\" has no usable filled_polygon; "
                     "it is ignored for connectivity -- refill the board first\n",
                     net.c_str());
    }
    i = z.end;
  }
  // Keepouts come last so their ids overwrite the copper islands in the
  // router's `zone_grid`.
  out.insert(out.end(), keepouts.begin(), keepouts.end());
  return out;
}

}  // namespace openpda::kicad
