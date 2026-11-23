// Tests for runtime routing regions and the 45-degree direction masks.
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "openpda/region.hpp"
#include "openpda/raster.hpp"

namespace {
using namespace openpda;

int g_checks = 0;
int g_failures = 0;

void check(bool ok, const char* what, int line) {
  ++g_checks;
  if (ok) return;
  ++g_failures;
  std::printf("FAIL line %d: %s\n", line, what);
}

#define CHECK(cond) check((cond), #cond, __LINE__)

nm mm(double v) { return static_cast<nm>(v * 1'000'000.0); }

}  // namespace

int main() {
  const RouteRegion rect = parse_region("RECT:1,2,3,4");
  CHECK(region_contains(rect, Pt{mm(2), mm(3)}));
  CHECK(!region_contains(rect, Pt{mm(0.5), mm(3)}));
  CHECK(!region_contains(rect, Pt{mm(2), mm(4.5)}));

  const RouteRegion poly = parse_region("POLY:0,0;4,0;4,4;1,2;0,4");
  CHECK(region_contains(poly, Pt{mm(2), mm(1)}));
  CHECK(!region_contains(poly, Pt{mm(2), mm(3)}));

  const RouteRegion circle = parse_region("CIRCLE:5,5,2");
  CHECK(region_contains(circle, Pt{mm(6), mm(5)}));
  CHECK(!region_contains(circle, Pt{mm(8), mm(5)}));

  const RouteRegion expr = parse_region("EXPR:x>=1 && x<=3 && y>2 && y<4");
  CHECK(region_contains(expr, Pt{mm(2), mm(3)}));
  CHECK(!region_contains(expr, Pt{mm(4), mm(3)}));
  CHECK(!region_contains(expr, Pt{mm(2), mm(1)}));

  const std::uint8_t ns = parse_directions("0,90");
  CHECK(direction_allowed(ns, 1, 0));
  CHECK(direction_allowed(ns, 0, 1));
  CHECK(!direction_allowed(ns, 1, 1));
  CHECK(direction_allowed(ns, 0, 0));  // layer change
  CHECK(direction_of(1, 0) == 0 && direction_of(1, 1) == 1 &&
        direction_of(0, 1) == 2 && direction_of(-1, 1) == 3 &&
        direction_of(-1, 0) == 4 && direction_of(-1, -1) == 5 &&
        direction_of(0, -1) == 6 && direction_of(1, -1) == 7);
  CHECK(direction_allowed(parse_directions("45,225"), 1, 1));
  CHECK(!direction_allowed(parse_directions("45,225"), 0, 1));

  // A mask is built per layer and only covers the region.
  Rules rules;
  std::vector<std::vector<Pt>> dummy;
  Grid grid = make_grid(mm(10), mm(10), mm(0.5), rules, 2, &dummy);
  const auto mask = build_region_mask(grid, {parse_region("RECT:2,2,4,4")});
  CHECK(mask.size() == static_cast<std::size_t>(2) * grid.N);
  const int inside = grid.idx(0, 6, 6);   // 3 mm, 3 mm
  const int outside = grid.idx(0, 1, 1);  // 0.5 mm, 0.5 mm
  CHECK(mask[inside] == 1);
  CHECK(mask[outside] == 0);
  CHECK(mask[grid.idx(1, 6, 6)] == 1);

  // A malformed spec is a hard error, not an empty region.
  bool threw = false;
  try {
    (void)parse_region("RECT:1,2,3");
  } catch (const std::exception&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {
    (void)parse_directions("30");
  } catch (const std::exception&) {
    threw = true;
  }
  CHECK(threw);

  std::printf("region: %d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
