#!/usr/bin/env python3
"""Read-only bounded ISO BMFF box inventory for local crash experiments."""
from __future__ import annotations

import argparse
import json
import struct
from pathlib import Path

CONTAINERS = {"moov", "moof", "traf", "trak", "mdia", "minf", "stbl", "mvex", "edts", "dinf"}


def parse_boxes(data: bytes, begin: int, end: int, depth: int, max_depth: int,
                budget: list[int]) -> list[dict]:
    result: list[dict] = []
    pos = begin
    while pos < end and budget[0] > 0:
        budget[0] -= 1
        if end - pos < 8:
            result.append({"offset": pos, "type": "<trailing>", "size": end - pos,
                           "complete": False})
            break
        size32, raw_type = struct.unpack_from(">I4s", data, pos)
        name = raw_type.decode("ascii", errors="replace")
        header = 8
        if size32 == 1:
            if end - pos < 16:
                result.append({"offset": pos, "type": name, "size": None,
                               "complete": False, "error": "truncated extended header"})
                break
            size = struct.unpack_from(">Q", data, pos + 8)[0]
            header = 16
        elif size32 == 0:
            size = end - pos
        else:
            size = size32
        if size < header:
            result.append({"offset": pos, "type": name, "size": size,
                           "complete": False, "error": "box smaller than header"})
            break
        box_end = pos + size
        complete = box_end <= end
        item = {"offset": pos, "type": name, "size": size,
                "complete": complete}
        if name in CONTAINERS and depth < max_depth and complete:
            item["children"] = parse_boxes(data, pos + header, box_end,
                                            depth + 1, max_depth, budget)
        result.append(item)
        if not complete:
            item["available_bytes"] = end - pos
            break
        pos = box_end
    if budget[0] == 0 and pos < end:
        result.append({"offset": pos, "type": "<limit>", "size": end - pos,
                       "complete": False})
    return result


def walk(items: list[dict]):
    for item in items:
        yield item
        yield from walk(item.get("children", []))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("path", type=Path)
    parser.add_argument("--max-boxes", type=int, default=10000)
    parser.add_argument("--max-depth", type=int, default=8)
    args = parser.parse_args()
    if args.max_boxes < 1 or args.max_depth < 0:
        parser.error("limits must be nonnegative and max-boxes must be positive")
    data = args.path.read_bytes()
    budget = [args.max_boxes]
    boxes = parse_boxes(data, 0, len(data), 0, args.max_depth, budget)
    flat = list(walk(boxes))
    counts: dict[str, int] = {}
    for item in flat:
        counts[item["type"]] = counts.get(item["type"], 0) + 1
    report = {
        "path": str(args.path.resolve()),
        "bytes": len(data),
        "max_box_count": args.max_boxes,
        "max_depth": args.max_depth,
        "box_count": len(flat),
        "counts": counts,
        "has_initialization_moov": any(x["type"] == "moov" for x in boxes),
        "fragment_count": counts.get("moof", 0),
        "complete_top_level_boxes": all(x.get("complete", False) for x in boxes),
        "boxes": boxes,
    }
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
