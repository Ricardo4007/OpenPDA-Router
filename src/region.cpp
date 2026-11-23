#include "openpda/region.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace openpda {
namespace {

[[nodiscard]] std::string trim(std::string_view text) {
  std::size_t b = 0;
  while (b < text.size() && (text[b] == ' ' || text[b] == '\t' || text[b] == '\r' ||
                             text[b] == '\n'))
    ++b;
  std::size_t e = text.size();
  while (e > b && (text[e - 1] == ' ' || text[e - 1] == '\t' || text[e - 1] == '\r' ||
                   text[e - 1] == '\n'))
    --e;
  return std::string(text.substr(b, e - b));
}

[[nodiscard]] double number(std::string_view text, const std::string& what) {
  const std::string t = trim(text);
  double value = 0.0;
  const char* first = t.data();
  const char* last = t.data() + t.size();
  const auto result = std::from_chars(first, last, value);
  if (t.empty() || result.ec != std::errc{} || result.ptr != last || !std::isfinite(value))
    throw std::runtime_error(what + ": '" + t + "' is not a finite number");
  return value;
}

[[nodiscard]] nm millimetres(std::string_view text, const std::string& what) {
  const double value = number(text, what);
  if (value < -9.0e12 || value > 9.0e12)
    throw std::runtime_error(what + ": '" + std::string(text) + "' is outside the coordinate range");
  return static_cast<nm>(std::llround(value * static_cast<double>(NM_PER_MM)));
}

[[nodiscard]] std::vector<std::string> split(std::string_view text, char sep) {
  std::vector<std::string> out;
  std::size_t p = 0;
  while (p <= text.size()) {
    const std::size_t q = text.find(sep, p);
    out.push_back(trim(text.substr(p, q == std::string_view::npos ? std::string_view::npos
                                                                 : q - p)));
    if (q == std::string_view::npos) break;
    p = q + 1;
  }
  return out;
}

// --------------------------------------------------------------- expressions
//
// Grammar: || > && > comparison > + - > * / > unary > primary.  `x`, `y` are
// millimetres.  A comparison yields 1 or 0; zero is false.  This is deliberately
// small: a region is a predicate, not a programming language.

class Expr {
 public:
  explicit Expr(std::string text) : text_(std::move(text)) {
    pos_ = 0;
    root_ = parse_or();
    skip();
    if (pos_ != text_.size())
      throw std::runtime_error("--region EXPR: unexpected '" +
                               text_.substr(pos_, 12) + "' in '" + text_ + "'");
  }

  [[nodiscard]] double eval(double x, double y) const { return root_(x, y); }

 private:
  using Fn = std::function<double(double, double)>;

  void skip() {
    while (pos_ < text_.size() &&
           (text_[pos_] == ' ' || text_[pos_] == '\t' || text_[pos_] == '\r' ||
            text_[pos_] == '\n'))
      ++pos_;
  }

  [[nodiscard]] bool take(std::string_view token) {
    skip();
    if (text_.compare(pos_, token.size(), token) != 0) return false;
    pos_ += token.size();
    return true;
  }

  [[nodiscard]] Fn parse_or() {
    Fn a = parse_and();
    while (take("||")) {
      Fn b = parse_and();
      a = [a, b](double x, double y) {
        return (a(x, y) != 0.0 || b(x, y) != 0.0) ? 1.0 : 0.0;
      };
    }
    return a;
  }

  [[nodiscard]] Fn parse_and() {
    Fn a = parse_cmp();
    while (take("&&")) {
      Fn b = parse_cmp();
      a = [a, b](double x, double y) {
        return (a(x, y) != 0.0 && b(x, y) != 0.0) ? 1.0 : 0.0;
      };
    }
    return a;
  }

  [[nodiscard]] Fn parse_cmp() {
    Fn a = parse_add();
    for (;;) {
      skip();
      if (take("<=")) {
        Fn b = parse_add();
        return [a, b](double x, double y) { return a(x, y) <= b(x, y) ? 1.0 : 0.0; };
      }
      if (take(">=")) {
        Fn b = parse_add();
        return [a, b](double x, double y) { return a(x, y) >= b(x, y) ? 1.0 : 0.0; };
      }
      if (take("==")) {
        Fn b = parse_add();
        return [a, b](double x, double y) { return a(x, y) == b(x, y) ? 1.0 : 0.0; };
      }
      if (take("!=")) {
        Fn b = parse_add();
        return [a, b](double x, double y) { return a(x, y) != b(x, y) ? 1.0 : 0.0; };
      }
      if (take("<")) {
        Fn b = parse_add();
        return [a, b](double x, double y) { return a(x, y) < b(x, y) ? 1.0 : 0.0; };
      }
      if (take(">")) {
        Fn b = parse_add();
        return [a, b](double x, double y) { return a(x, y) > b(x, y) ? 1.0 : 0.0; };
      }
      return a;
    }
  }

  [[nodiscard]] Fn parse_add() {
    Fn a = parse_mul();
    for (;;) {
      if (take("+")) {
        Fn b = parse_mul();
        a = [a, b](double x, double y) { return a(x, y) + b(x, y); };
      } else if (take("-")) {
        Fn b = parse_mul();
        a = [a, b](double x, double y) { return a(x, y) - b(x, y); };
      } else {
        return a;
      }
    }
  }

  [[nodiscard]] Fn parse_mul() {
    Fn a = parse_unary();
    for (;;) {
      if (take("*")) {
        Fn b = parse_unary();
        a = [a, b](double x, double y) { return a(x, y) * b(x, y); };
      } else if (take("/")) {
        Fn b = parse_unary();
        a = [a, b](double x, double y) {
          const double d = b(x, y);
          return d == 0.0 ? 0.0 : a(x, y) / d;
        };
      } else {
        return a;
      }
    }
  }

  [[nodiscard]] Fn parse_unary() {
    if (take("-")) {
      Fn a = parse_unary();
      return [a](double x, double y) { return -a(x, y); };
    }
    if (take("!")) {
      Fn a = parse_unary();
      return [a](double x, double y) { return a(x, y) == 0.0 ? 1.0 : 0.0; };
    }
    return parse_primary();
  }

  [[nodiscard]] Fn parse_primary() {
    skip();
    if (take("(")) {
      Fn a = parse_or();
      if (!take(")")) throw std::runtime_error("--region EXPR: missing ')' in '" + text_ + "'");
      return a;
    }
    if (pos_ < text_.size() && (text_[pos_] == 'x' || text_[pos_] == 'X'))
      { ++pos_; return [](double x, double) { return x; }; }
    if (pos_ < text_.size() && (text_[pos_] == 'y' || text_[pos_] == 'Y'))
      { ++pos_; return [](double, double y) { return y; }; }
    const char* first = text_.data() + pos_;
    const char* last = text_.data() + text_.size();
    double value = 0.0;
    const auto result = std::from_chars(first, last, value);
    if (result.ec != std::errc{} || result.ptr == first)
      throw std::runtime_error("--region EXPR: expected a number, x or y in '" + text_ + "'");
    pos_ = static_cast<std::size_t>(result.ptr - text_.data());
    return [value](double, double) { return value; };
  }

  std::string text_;
  std::size_t pos_ = 0;
  Fn root_;
};

}  // namespace

RouteRegion parse_region(const std::string& spec) {
  const auto colon = spec.find(':');
  if (colon == std::string::npos)
    throw std::runtime_error("--region: '" + spec +
                             "' has no shape; use RECT:, POLY:, CIRCLE: or EXPR:");
  const std::string shape = trim(std::string_view(spec).substr(0, colon));
  const std::string body = spec.substr(colon + 1);
  RouteRegion out;
  if (shape == "RECT" || shape == "rect") {
    out.shape = RegionShape::Rect;
    const auto values = split(body, ',');
    if (values.size() != 4)
      throw std::runtime_error("--region RECT: expected x0,y0,x1,y1 in '" + spec + "'");
    out.x0 = millimetres(values[0], "--region RECT");
    out.y0 = millimetres(values[1], "--region RECT");
    out.x1 = millimetres(values[2], "--region RECT");
    out.y1 = millimetres(values[3], "--region RECT");
    if (out.x0 > out.x1) std::swap(out.x0, out.x1);
    if (out.y0 > out.y1) std::swap(out.y0, out.y1);
    if (out.x0 == out.x1 || out.y0 == out.y1)
      throw std::runtime_error("--region RECT: '" + spec + "' has zero area");
    return out;
  }
  if (shape == "POLY" || shape == "poly") {
    out.shape = RegionShape::Poly;
    for (const std::string& point : split(body, ';')) {
      if (point.empty()) continue;
      const auto xy = split(point, ',');
      if (xy.size() != 2)
        throw std::runtime_error("--region POLY: '" + point + "' is not x,y");
      out.poly.push_back(Pt{millimetres(xy[0], "--region POLY"),
                            millimetres(xy[1], "--region POLY")});
    }
    if (out.poly.size() < 3)
      throw std::runtime_error("--region POLY: '" + spec + "' needs at least 3 points");
    return out;
  }
  if (shape == "CIRCLE" || shape == "circle") {
    out.shape = RegionShape::Circle;
    const auto values = split(body, ',');
    if (values.size() != 3)
      throw std::runtime_error("--region CIRCLE: expected cx,cy,r in '" + spec + "'");
    out.cx = millimetres(values[0], "--region CIRCLE");
    out.cy = millimetres(values[1], "--region CIRCLE");
    out.r = millimetres(values[2], "--region CIRCLE");
    if (out.r <= 0) throw std::runtime_error("--region CIRCLE: radius must be positive");
    return out;
  }
  if (shape == "EXPR" || shape == "expr") {
    out.shape = RegionShape::Expr;
    out.expr = trim(body);
    if (out.expr.empty()) throw std::runtime_error("--region EXPR: empty expression");
    (void)Expr(out.expr);  // validate now, not at the first cell
    return out;
  }
  throw std::runtime_error("--region: unknown shape '" + shape + "'");
}

bool region_contains(const RouteRegion& region, Pt p) {
  switch (region.shape) {
    case RegionShape::Rect:
      return p.x >= region.x0 && p.x <= region.x1 && p.y >= region.y0 && p.y <= region.y1;
    case RegionShape::Circle: {
      const std::int64_t dx = p.x - region.cx;
      const std::int64_t dy = p.y - region.cy;
      const __int128 r = region.r;
      return static_cast<__int128>(dx) * dx + static_cast<__int128>(dy) * dy <= r * r;
    }
    case RegionShape::Poly: {
      bool inside = false;
      const std::size_t n = region.poly.size();
      for (std::size_t i = 0; i < n; ++i) {
        const Pt a = region.poly[i];
        const Pt b = region.poly[(i + 1) % n];
        if ((a.y > p.y) == (b.y > p.y)) continue;
        const __int128 lhs = static_cast<__int128>(p.x - a.x) * (b.y - a.y);
        const __int128 rhs = static_cast<__int128>(b.x - a.x) * (p.y - a.y);
        if (b.y > a.y ? lhs < rhs : lhs > rhs) inside = !inside;
      }
      return inside;
    }
    case RegionShape::Expr: {
      const double x = static_cast<double>(p.x + region.expr_dx) /
                       static_cast<double>(NM_PER_MM);
      const double y = static_cast<double>(p.y + region.expr_dy) /
                       static_cast<double>(NM_PER_MM);
      return Expr(region.expr).eval(x, y) != 0.0;
    }
  }
  return false;
}

std::vector<std::uint8_t> build_region_mask(const Grid& grid,
                                            const std::vector<RouteRegion>& regions) {
  std::vector<std::uint8_t> mask;
  if (regions.empty() || grid.W <= 0 || grid.H <= 0 || grid.L <= 0) return mask;
  mask.assign(static_cast<std::size_t>(grid.L) * static_cast<std::size_t>(grid.N), 0);
  std::vector<std::unique_ptr<Expr>> exprs(regions.size());
  for (std::size_t i = 0; i < regions.size(); ++i)
    if (regions[i].shape == RegionShape::Expr)
      exprs[i] = std::make_unique<Expr>(regions[i].expr);
  // Regions are xy-only, so one plane is computed and copied to every layer.
  // The old loop evaluated every EXPR L times per cell.
  std::vector<std::uint8_t> plane(static_cast<std::size_t>(grid.N), 0);
  for (int y = 0; y < grid.H; ++y)
    for (int x = 0; x < grid.W; ++x) {
      const Pt p{static_cast<nm>(x) * grid.cell, static_cast<nm>(y) * grid.cell};
      bool inside = false;
      for (std::size_t r = 0; r < regions.size() && !inside; ++r) {
        if (regions[r].shape == RegionShape::Expr)
          inside = exprs[r]->eval(static_cast<double>(p.x + regions[r].expr_dx) / NM_PER_MM,
                                  static_cast<double>(p.y + regions[r].expr_dy) / NM_PER_MM) != 0.0;
        else
          inside = region_contains(regions[r], p);
      }
      if (inside) plane[static_cast<std::size_t>(y) * grid.W + static_cast<std::size_t>(x)] = 1;
    }
  for (int layer = 0; layer < grid.L; ++layer)
    std::copy(plane.begin(), plane.end(),
              mask.begin() + static_cast<std::ptrdiff_t>(layer) * grid.N);
  return mask;
}

int direction_of(int dx, int dy) {
  const int sx = (dx > 0) - (dx < 0);
  const int sy = (dy > 0) - (dy < 0);
  if (sx == 0 && sy == 0) return -1;
  if (sx > 0) return sy == 0 ? 0 : (sy > 0 ? 1 : 7);
  if (sx < 0) return sy == 0 ? 4 : (sy > 0 ? 3 : 5);
  return sy > 0 ? 2 : 6;
}

std::uint8_t parse_directions(const std::string& spec) {
  const std::string t = trim(spec);
  if (t == "*" || t == "all" || t == "ALL") return kAllDirections;
  std::uint8_t mask = 0;
  for (const std::string& part : split(t, ',')) {
    const double value = number(part, "--direction");
    if (value != std::floor(value))
      throw std::runtime_error("--direction: '" + part + "' is not an integer number of degrees");
    const int angle = static_cast<int>(value);
    if (angle < 0 || angle > 315 || angle % 45 != 0)
      throw std::runtime_error("--direction: '" + part + "' is not 0..315 in steps of 45");
    mask = static_cast<std::uint8_t>(mask | (1u << (angle / 45)));
  }
  if (mask == 0) throw std::runtime_error("--direction: empty direction list");
  return mask;
}

}  // namespace openpda
