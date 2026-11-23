#!/usr/bin/env python3
"""Write a minimal KiCad 8/10 .kicad_pro matching a board's routing rules.

kicad-cli only picks up the net class from a project next to the board; without
one it falls back to 0.2 mm clearance and reports every 0.15 mm board as a
violation.  This writes the same values the router was given, so DRC and the
router judge the board by the same rules.

Usage:
  python bench/make_project.py --output X.kicad_pro \
      --clearance 0.15 --track 0.25 --via 0.8 --drill 0.4 --hole 0.25 --edge 0.5
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--output", required=True)
    ap.add_argument("--clearance", type=float, default=0.15)
    ap.add_argument("--track", type=float, default=0.25)
    ap.add_argument("--via", type=float, default=0.8)
    ap.add_argument("--drill", type=float, default=0.4)
    ap.add_argument("--hole", type=float, default=0.25)
    ap.add_argument("--edge", type=float, default=0.5)
    args = ap.parse_args()

    project = {
        "board": {
            "design_settings": {
                "rules": {
                    "max_error": 0.005,
                    "min_clearance": 0.0,
                    "min_connection": 0.0,
                    "min_copper_edge_clearance": args.edge,
                    "min_groove_width": 0.0,
                    "min_hole_clearance": args.hole,
                    "min_hole_to_hole": args.hole,
                    "min_microvia_diameter": 0.2,
                    "min_microvia_drill": 0.1,
                    "min_resolved_spokes": 2,
                    "min_silk_clearance": 0.0,
                    "min_text_height": 0.8,
                    "min_text_thickness": 0.08,
                    "min_through_hole_diameter": 0.3,
                    "min_track_width": 0.2,
                    "min_via_annular_width": 0.1,
                    "min_via_diameter": 0.4,
                    "solder_mask_to_copper_clearance": 0.0,
                    "use_height_for_length_calcs": True,
                }
            }
        },
        "net_settings": {
            "classes": [
                {
                    "bus_width": 12,
                    "clearance": args.clearance,
                    "diff_pair_gap": 0.25,
                    "diff_pair_via_gap": 0.25,
                    "diff_pair_width": 0.2,
                    "line_style": 0,
                    "microvia_diameter": 0.3,
                    "microvia_drill": 0.1,
                    "name": "Default",
                    "pcb_color": "rgba(0, 0, 0, 0.000)",
                    "priority": 2147483647,
                    "schematic_color": "rgba(0, 0, 0, 0.000)",
                    "track_width": args.track,
                    "tuning_profile": "",
                    "via_diameter": args.via,
                    "via_drill": args.drill,
                    "wire_width": 6,
                }
            ],
            "meta": {"version": 5},
            "net_colors": {},
            "netclass_assignments": {},
            "netclass_patterns": [],
        },
        "meta": {"filename": Path(args.output).name, "version": 1},
    }
    Path(args.output).write_text(json.dumps(project, indent=2), encoding="utf-8")
    print("wrote", args.output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
