// KiCad board I/O.  Reading parses only what the router needs; writing is a
// surgical text edit so that footprints, zones, rules and formatting survive
// byte-for-byte.
#pragma once

#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "openpda/core.hpp"

namespace openpda::kicad {

/// Byte range of one top-level `(segment ...)` or `(via ...)` node.
struct TrackSpan {
  std::uint32_t uid = 0;  ///< 1-based index into ParsedBoard::spans
  std::size_t begin = 0;  ///< offset of '('
  std::size_t end = 0;    ///< offset one past the matching ')'
  std::string uuid;       ///< KiCad uuid or legacy tstamp, if present
};

struct ParsedBoard {
  Board board;
  std::string raw;                    ///< whole file text
  std::vector<TrackSpan> spans;       ///< in file order, uid = index + 1
  std::size_t insert_at = 0;          ///< offset of the final ')' of (kicad_pcb
  /// `(version ...)` of the source file, or 0 when it has none.  The writer
  /// follows it: KiCad 5 tracks use bare layer atoms and numeric nets, KiCad
  /// 6 uses `tstamp`, 7-9 `uuid` with numeric nets, and 10 writes net names.
  int format_version = 0;
  /// Board net name -> original numeric code.  Needed because KiCad 5-9 track
  /// nodes carry only the code while `Board::net_names` is a compact internal
  /// table in first-seen order.
  std::map<std::string, int> net_codes;
};

/// Parse a .kicad_pcb.  Throws std::runtime_error with a human message on a
/// malformed file or a non-rectangular outline.
[[nodiscard]] ParsedBoard load(const std::filesystem::path& path);

/// Produce the output text: every span whose uid is absent from `final_items`
/// is deleted, and every `final_items` entry with `legacy == false` is appended
/// just before the closing paren.  Legacy items that survive are left untouched.
[[nodiscard]] std::string rewrite(const ParsedBoard& parsed,
                                  std::span<const Item> final_items);

/// Deterministic ID used when rendering a new item in a modern KiCad file.
[[nodiscard]] std::string new_copper_uuid(const Item& item, std::size_t ordinal);

}  // namespace openpda::kicad
