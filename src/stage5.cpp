#include "openpda/stage5.hpp"

#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>

#pragma comment(lib, "bcrypt.lib")

namespace openpda {
namespace {

using Bytes = std::vector<std::uint8_t>;
using Color = std::array<std::uint8_t, 3>;

void integer(Bytes& bytes, std::uint32_t value, bool little_endian = false) {
  for (int i = 0; i < 4; ++i)
    bytes.push_back(static_cast<std::uint8_t>(value >> (8 * (little_endian ? i : 3 - i))));
}

void chunk(Bytes& png, std::string_view type, std::span<const std::uint8_t> data) {
  integer(png, static_cast<std::uint32_t>(data.size()));
  const auto start = png.size();
  png.insert(png.end(), type.begin(), type.end());
  png.insert(png.end(), data.begin(), data.end());
  static const auto table = [] {
    std::array<std::uint32_t, 256> entries{};
    for (std::uint32_t i = 0; i < entries.size(); ++i) {
      std::uint32_t v = i;
      for (int bit = 0; bit < 8; ++bit) v = (v >> 1) ^ ((v & 1) ? 0xedb88320u : 0);
      entries[i] = v;
    }
    return entries;
  }();
  std::uint32_t crc = 0xffffffffu;
  for (std::size_t i = start; i < png.size(); ++i) crc = table[(crc ^ png[i]) & 255u] ^ (crc >> 8);
  integer(png, ~crc);
}

Bytes png_image(int width, int height, std::span<const std::uint8_t> rgb_rows) {
  // PNG accepts stored DEFLATE blocks. Using them keeps rendering independent
  // of third-party codecs and preserves one lossless pixel per field cell.
  Bytes zlib{0x78, 0x01};
  zlib.reserve(rgb_rows.size() + rgb_rows.size() / 65535 * 5 + 12);
  std::uint32_t a = 1, b = 0;
  for (std::size_t offset = 0; offset < rgb_rows.size();) {
    const auto count = static_cast<std::uint16_t>(std::min<std::size_t>(65535, rgb_rows.size() - offset));
    const auto inv = static_cast<std::uint16_t>(~count);
    zlib.push_back(offset + count == rgb_rows.size() ? 1 : 0);
    zlib.push_back(static_cast<std::uint8_t>(count));
    zlib.push_back(static_cast<std::uint8_t>(count >> 8));
    zlib.push_back(static_cast<std::uint8_t>(inv));
    zlib.push_back(static_cast<std::uint8_t>(inv >> 8));
    for (const auto byte : rgb_rows.subspan(offset, count)) {
      a = (a + byte) % 65521u;
      b = (b + a) % 65521u;
      zlib.push_back(byte);
    }
    offset += count;
  }
  integer(zlib, (b << 16) | a);
  Bytes png{0x89, 'P', 'N', 'G', 13, 10, 26, 10};
  png.reserve(zlib.size() + 64);
  Bytes header;
  integer(header, width);
  integer(header, height);
  header.insert(header.end(), {8, 2, 0, 0, 0});
  chunk(png, "IHDR", header);
  chunk(png, "IDAT", zlib);
  chunk(png, "IEND", {});
  return png;
}

constexpr Color unreachable{23, 30, 53}, pending{74, 91, 114}, overflow{251, 104, 57},
    fixed{36, 36, 37}, masked{111, 112, 110}, soft{116, 74, 65}, seed{255, 255, 255},
    source{252, 113, 212}, via{49, 217, 255}, frontier{255, 149, 72};

// Equally spaced samples of the viridis colormap.
constexpr std::array<Color, 9> viridis{{
    {68, 1, 84}, {71, 45, 123}, {59, 82, 139}, {44, 113, 142}, {33, 145, 140},
    {40, 174, 128}, {94, 201, 98}, {173, 220, 48}, {253, 231, 37}
}};

Color field_color(ProbeCell state, std::uint32_t cost, std::uint32_t max_cost) {
  switch (state) {
    case ProbeCell::Pending: return pending;
    case ProbeCell::Overflow: return overflow;
    case ProbeCell::Fixed: return fixed;
    case ProbeCell::Masked: return masked;
    case ProbeCell::Soft: return soft;
    case ProbeCell::Unreachable: return unreachable;
    case ProbeCell::Distance: break;
  }
  const std::uint64_t scaled = std::uint64_t{std::min(cost, max_cost)} * (viridis.size() - 1);
  const auto lo = static_cast<std::size_t>(scaled / max_cost);
  const auto hi = std::min(lo + 1, viridis.size() - 1);
  const auto part = scaled % max_cost;
  Color color;
  for (int ch = 0; ch < 3; ++ch)
    color[ch] = static_cast<std::uint8_t>((viridis[lo][ch] * (max_cost - part) +
                                          viridis[hi][ch] * part) / max_cost);
  return color;
}

std::string sha256(const std::string& raw) {
  if (raw.size() > std::numeric_limits<ULONG>::max())
    throw std::runtime_error("field probe: board is too large to hash");
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
    throw std::runtime_error("field probe: could not open SHA-256 provider");
  std::array<UCHAR, 32> digest{};
  const NTSTATUS rc = BCryptHash(algorithm, nullptr, 0,
      reinterpret_cast<PUCHAR>(const_cast<char*>(raw.data())), static_cast<ULONG>(raw.size()),
      digest.data(), static_cast<ULONG>(digest.size()));
  BCryptCloseAlgorithmProvider(algorithm, 0);
  if (rc < 0) throw std::runtime_error("field probe: could not hash the board");
  std::ostringstream hex;
  hex << std::hex << std::setfill('0');
  for (const auto byte : digest) hex << std::setw(2) << static_cast<int>(byte);
  return hex.str();
}

void write_bytes(const std::filesystem::path& path, const char* data, std::size_t size) {
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  if (!file) throw std::runtime_error("cannot write " + path.string());
  file.write(data, static_cast<std::streamsize>(size));
  file.close();
  if (!file) throw std::runtime_error("short write to " + path.string());
}

void write_bytes(const std::filesystem::path& path, const Bytes& bytes) {
  write_bytes(path, reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

void check_field_path(const std::filesystem::path& input, const std::filesystem::path& output) {
  std::error_code ec;
  const bool same_file = std::filesystem::equivalent(input, output, ec);
  if (same_file || std::filesystem::weakly_canonical(input) == std::filesystem::weakly_canonical(output))
    throw std::invalid_argument("field probe: output resolves to the input board");
}

}  // namespace

std::string json_string(std::string_view value) {
  std::ostringstream escaped;
  escaped << '"';
  for (const unsigned char c : value) {
    if (c == '"' || c == '\\') escaped << '\\' << c;
    else if (c < 0x20) escaped << "\\u" << std::hex << std::setw(4) << std::setfill('0') << unsigned(c);
    else escaped << c;
  }
  escaped << '"';
  return escaped.str();
}

std::string copper_layer(int layer, int layer_count) {
  if (layer == 0) return "F.Cu";
  if (layer == layer_count - 1) return "B.Cu";
  return "In" + std::to_string(layer) + ".Cu";
}

std::string copper_edits(const kicad::ParsedBoard& parsed, std::span<const Item> original,
                         std::span<const Item> candidate) {
  std::vector<bool> kept(parsed.spans.size() + 1);
  for (const auto& it : candidate)
    if (it.uid) kept.at(it.uid) = true;
  std::ostringstream json;
  json << '[';
  bool first = true;
  for (const auto& it : original) {
    if (!it.uid || kept[it.uid]) continue;
    json << (first ? "" : ",") << "{\"operation\":\"delete\",\"uuid\":"
         << json_string(parsed.spans[it.uid - 1].uuid) << ",\"net\":"
         << json_string(parsed.board.net_names[it.net]) << '}';
    first = false;
  }
  std::size_t ordinal = 0;
  for (const auto& it : candidate) {
    if (it.uid || it.kind == Kind::Pad) continue;
    json << (first ? "" : ",") << "{\"operation\":" << json_string(it.replaces ? "replace" : "add")
         << ",\"uuid\":" << json_string(kicad::new_copper_uuid(it, ++ordinal))
         << ",\"net\":" << json_string(parsed.board.net_names[it.net]);
    if (it.replaces)
      json << ",\"replaces\":" << json_string(parsed.spans[it.replaces - 1].uuid);
    json << '}';
    first = false;
  }
  json << ']';
  return json.str();
}

void write_return_overlay(const Board& board, const ReturnCorridor& corridor,
                          const std::string& prefix, std::uint8_t layers) {
  constexpr std::array<Color, 5> palette{{
      {33, 36, 46}, {56, 96, 101}, {150, 107, 212}, {255, 219, 81}, {252, 117, 73}
  }};
  for (int l = 0; l < board.layers; ++l) {
    if (!(layers & (1u << l))) continue;
    const std::string file = prefix + "-" + copper_layer(l, board.layers) + ".png";
    check_field_path(board.source_path, file);
  }
  if (const auto parent = std::filesystem::path(prefix).parent_path(); !parent.empty())
    std::filesystem::create_directories(parent);
  const int area = corridor.width * corridor.height;
  for (int l = 0; l < board.layers; ++l) {
    if (!(layers & (1u << l))) continue;
    Bytes rows;
    rows.reserve(static_cast<std::size_t>(area) * 3 + corridor.height);
    for (int y = 0; y < corridor.height; ++y) {
      rows.push_back(0);
      for (int x = 0; x < corridor.width; ++x) {
        const auto& color = palette[corridor.pixels[l * area + y * corridor.width + x]];
        rows.insert(rows.end(), color.begin(), color.end());
      }
    }
    write_bytes(prefix + "-" + copper_layer(l, board.layers) + ".png",
                png_image(corridor.width, corridor.height, rows));
  }
}

void write_field_probe(const kicad::ParsedBoard& parsed, const Rules& rules,
                       const RouteOptions& options, std::uint32_t net, const FieldOutput& output) {
  const Board& board = parsed.board;
  const std::string manifest = output.prefix + ".json";
  check_field_path(board.source_path, manifest);
  std::vector<std::string> images, values;
  for (int l = 0; l < board.layers; ++l) {
    const std::string leaf = output.prefix + "-" + copper_layer(l, board.layers);
    images.push_back(leaf + ".png");
    check_field_path(board.source_path, images.back());
    if (output.raw) {
      values.push_back(leaf + ".cells");
      check_field_path(board.source_path, values.back());
    }
  }
  Rect window = output.window;
  if (window.valid()) {
    window = Rect{window.x0 - board.origin_x, window.y0 - board.origin_y,
                  window.x1 - board.origin_x, window.y1 - board.origin_y};
    if (!window.overlaps(Rect{0, 0, board.width, board.height}))
      throw std::invalid_argument("field probe: window does not intersect the board");
  }
  const auto field = probe_field(board, rules, options, net, output.target, output.source,
                                 window, output.max_cells);
  std::uint32_t max_cost = output.max_cost;
  if (!max_cost) {
    max_cost = 1;
    for (const auto cost : field.costs)
      if (cost != kDistInf) max_cost = std::max(max_cost, cost);
  }
  const int area = field.width * field.height;
  std::array<std::uint64_t, 7> counts{};
  std::uint64_t seeds = 0;
  std::ostringstream json;
  json << std::setprecision(16);
  json << "{\n  \"schema\": \"openpda-field-probe/1\",\n  \"input_sha256\": " << json_string(sha256(parsed.raw))
       << ",\n  \"net\": " << json_string(board.net_names[net])
       << ",\n  \"target\": " << json_string(field.target) << ", \"source\": " << json_string(field.source)
       << ",\n  \"origin_nm\": [" << board.origin_x << ',' << board.origin_y << "],\n  \"grid_nm\": " << rules.grid
       << ",\n  \"cell_origin_nm\": [" << board.origin_x + field.x0 * rules.grid << ','
       << board.origin_y + field.y0 * rules.grid << "],\n  \"requested_window_nm\": ";
  if (output.window.valid())
    json << '[' << output.window.x0 << ',' << output.window.y0 << ',' << output.window.x1 << ','
         << output.window.y1 << ']';
  else json << "null";
  json << ",\n  \"width\": " << field.width << ", \"height\": " << field.height
       << ",\n  \"actual_grid_bounds_nm\": [" << board.origin_x + field.x0 * rules.grid << ','
       << board.origin_y + field.y0 * rules.grid << ','
       << board.origin_x + (field.x0 + field.width - 1) * rules.grid << ','
       << board.origin_y + (field.y0 + field.height - 1) * rules.grid << ']'
       << ",\n  \"pixel_axes\": \"column +X; row +Y; one pixel per cell; positions at pixel centers\""
       << ",\n  \"cost_units\": \"tenths of one grid step plus penalties\", \"color_max_cost\": " << max_cost
       << ",\n  \"backend\": " << json_string(field.stats.backend)
       << ",\n  \"search\": {\"state\": " << json_string(field.stats.capped ? "capped" : "complete")
       << ", \"settled\": " << field.stats.relaxations << ", \"ms\": " << field.stats.ms
       << ", \"time_budget_s\": " << options.time_budget_s << ", \"cell_budget\": " << output.max_cells
       << ", \"source_capped\": " << (field.source_capped ? "true" : "false")
       << ", \"source_in_window\": " << (field.source_in_window ? "true" : "false")
       << ", \"source_overflow\": " << (field.source_overflow ? "true" : "false")
       << ", \"frontier_cells\": " << field.frontier_cells << ", \"source_cost\": ";
  if (field.source_cost == kDistInf) json << "null";
  else json << field.source_cost;
  json << "},\n  \"rules\": {\"track_width_nm\": " << rules.track_width
       << ", \"clearance_nm\": " << rules.clearance << ", \"via_diameter_nm\": " << rules.via_diameter
       << ", \"via_drill_nm\": " << rules.via_drill << ", \"hole_to_hole_nm\": " << rules.hole_to_hole
       << ", \"copper_to_hole_nm\": " << rules.copper_to_hole << ", \"edge_clearance_nm\": "
       << rules.edge_clearance << ", \"rip_pen\": " << options.rip_pen << ", \"via_cost\": "
       << options.via_cost << ", \"allow_rip\": " << (options.allow_rip ? "true" : "false")
       << ", \"allow_via\": " << (options.allow_via ? "true" : "false")
       << ", \"permissive_via\": " << (options.permissive_via ? "true" : "false")
       << ", \"via_anywhere\": " << (rules.via_anywhere ? "true" : "false") << ", \"initial_history\": 0"
       << ", \"effective_regions\": [";
  const auto net_region = options.net_regions.find(net);
  const auto& regions = net_region == options.net_regions.end() ? options.regions : net_region->second;
  for (std::size_t i = 0; i < regions.size(); ++i) {
    const auto& r = regions[i];
    json << (i ? "," : "") << '{';
    switch (r.shape) {
      case RegionShape::Rect:
        json << "\"rect_nm\":[" << r.x0 + board.origin_x << ',' << r.y0 + board.origin_y << ','
             << r.x1 + board.origin_x << ',' << r.y1 + board.origin_y << ']';
        break;
      case RegionShape::Circle:
        json << "\"circle_nm\":[" << r.cx + board.origin_x << ',' << r.cy + board.origin_y << ',' << r.r << ']';
        break;
      case RegionShape::Poly:
        json << "\"polygon_nm\":[";
        for (std::size_t j = 0; j < r.poly.size(); ++j)
          json << (j ? "," : "") << '[' << r.poly[j].x + board.origin_x << ',' << r.poly[j].y + board.origin_y << ']';
        json << ']';
        break;
      case RegionShape::Expr:
        json << "\"expr_mm\":" << json_string(r.expr);
        break;
    }
    json << '}';
  }
  json << "]},\n  \"legend\": {\"unreachable\": \"#171e35\", \"distance\": \"viridis\", "
          "\"pending\": \"#4a5b72\", \"overflow\": \"#fb6839\", \"fixed\": \"#242425\", "
          "\"masked\": \"#6f706e\", \"soft\": \"#744a41\", \"seed\": \"#ffffff\", "
          "\"source\": \"#fc71d4\", \"via\": \"#31d9ff\", \"source_frontier\": \"#ff9548\"}"
       << ",\n  \"raw_encoding\": \"row-major little-endian uint32 cost, uint8 state (legend order 0-6), "
          "uint8 marks (seed=1, source=2, via=4, frontier=8)\",\n  \"clusters\": [";
  for (std::size_t i = 0; i < field.clusters.size(); ++i)
    json << (i ? "," : "") << json_string(field.clusters[i]);
  json << "],\n  \"layers\": [";
  if (const auto parent = std::filesystem::path(manifest).parent_path(); !parent.empty())
    std::filesystem::create_directories(parent);
  for (int l = 0; l < board.layers; ++l) {
    Bytes rows, raw;
    rows.reserve(static_cast<std::size_t>(area) * 3 + field.height);
    if (output.raw) raw.reserve(static_cast<std::size_t>(area) * 6);
    for (int y = 0; y < field.height; ++y) {
      rows.push_back(0);  // PNG row filter: None
      for (int x = 0; x < field.width; ++x) {
        const auto i = static_cast<std::size_t>(l) * area + y * field.width + x;
        const auto mark = field.marks[i];
        Color pixel = field_color(field.state[i], field.costs[i], max_cost);
        if (mark & 2) pixel = source;
        else if (mark & 1) pixel = seed;
        else if (mark & 8) pixel = frontier;
        else if (output.vias && (mark & 4)) pixel = via;
        rows.insert(rows.end(), pixel.begin(), pixel.end());
        ++counts[static_cast<std::size_t>(field.state[i])];
        seeds += (mark & 1) != 0;
        if (output.raw) {
          integer(raw, field.costs[i], true);
          raw.push_back(static_cast<std::uint8_t>(field.state[i]));
          raw.push_back(mark);
        }
      }
    }
    write_bytes(images[l], png_image(field.width, field.height, rows));
    json << (l ? "," : "") << "\n    {\"name\": " << json_string(copper_layer(l, board.layers))
         << ", \"enabled\": " << (((field.layers >> l) & 1) ? "true" : "false")
         << ", \"direction_mask\": " << unsigned(field.directions[l])
         << ", \"step_multiplier\": " << options.layer_costs[l]
         << ", \"png\": " << json_string(std::filesystem::path(images[l]).filename().string());
    if (output.raw) {
      write_bytes(values[l], raw);
      json << ", \"cells\": " << json_string(std::filesystem::path(values[l]).filename().string());
    }
    json << '}';
  }
  json << "\n  ],\n  \"seed_count\": " << seeds << ", \"state_counts\": [";
  for (std::size_t i = 0; i < counts.size(); ++i) json << (i ? "," : "") << counts[i];
  json << "],\n  \"blockers\": [";
  bool first = true;
  for (const auto& blocker : field.blockers) {
    const Item& it = board.items[blocker.item];
    const std::string uuid = it.uid ? parsed.spans[it.uid - 1].uuid :
        blocker.item < board.pad_ids.size() ? board.pad_ids[blocker.item].uuid : std::string{};
    json << (first ? "" : ",") << "\n    {\"uuid\": " << json_string(uuid)
         << ", \"net\": " << json_string(board.net_names[it.net])
         << ", \"protected\": " << (blocker.protected_copper ? "true" : "false")
         << ", \"kind\": \"" << (it.kind == Kind::Pad ? "pad" : it.kind == Kind::Via ? "via" : "segment")
         << "\", \"exit\": \"" << (blocker.via ? "via" : "track")
         << "\", \"layer\": " << json_string(copper_layer(blocker.layer, board.layers));
    if (blocker.item < board.pad_ids.size())
      json << ", \"endpoint\": " << json_string(board.pad_ids[blocker.item].endpoint);
    json << ", \"at_nm\": [" << blocker.at.x + board.origin_x << ',' << blocker.at.y + board.origin_y
         << "], \"a_nm\": [" << it.a.x + board.origin_x << ',' << it.a.y + board.origin_y
         << "], \"b_nm\": [" << it.b.x + board.origin_x << ',' << it.b.y + board.origin_y
         << "], \"branch_mm\": " << blocker.branch_mm << ", \"branch_price\": " << blocker.branch_price
         << ", \"branch_protected\": " << (blocker.branch_protected ? "true" : "false")
         << ", \"branch_uuids\": [";
    bool first_uuid = true;
    for (const auto i : blocker.branch) {
      const auto uid = board.items[i].uid;
      if (!uid) continue;
      json << (first_uuid ? "" : ",") << json_string(parsed.spans[uid - 1].uuid);
      first_uuid = false;
    }
    json << "], \"branch_boundary_pads\": [";
    for (std::size_t i = 0; i < blocker.boundary_pads.size(); ++i)
      json << (i ? "," : "") << json_string(blocker.boundary_pads[i]);
    json << "], \"lost_pad_pairs\": " << blocker.lost_pad_pairs << ", \"affected_pads\": [";
    for (std::size_t i = 0; i < blocker.affected_pads.size(); ++i)
      json << (i ? "," : "") << json_string(blocker.affected_pads[i]);
    json << "]}";
    first = false;
  }
  json << "\n  ]\n}\n";
  const std::string content = json.str();
  write_bytes(manifest, content.data(), content.size());
}

}  // namespace openpda
