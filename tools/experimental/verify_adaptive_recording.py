#!/usr/bin/env python3
"""Strict checks for sparse adaptive MP4 output; leaves CFR verification unchanged."""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
from decimal import Decimal, InvalidOperation
from pathlib import Path
from typing import Any


def dec(value: Any) -> Decimal | None:
    if value in (None, "N/A", ""):
        return None
    try:
        return Decimal(str(value))
    except InvalidOperation:
        return None


def analyze(document: dict[str, Any], max_heartbeat_ms: int) -> dict[str, Any]:
    streams = document.get("streams", [])
    packets = document.get("packets", [])
    video_streams = [s for s in streams if s.get("codec_type") == "video"]
    audio_streams = [s for s in streams if s.get("codec_type") == "audio"]
    if len(video_streams) != 1 or len(audio_streams) != 1:
        raise ValueError("expected exactly one video and one audio stream")
    video_idx, audio_idx = int(video_streams[0]["index"]), int(audio_streams[0]["index"])

    def timeline(stream_idx: int, label: str) -> list[tuple[Decimal, Decimal]]:
        result = []
        for packet in packets:
            if int(packet.get("stream_index", -1)) != stream_idx:
                continue
            pts, duration = dec(packet.get("pts_time")), dec(packet.get("duration_time"))
            if pts is None or duration is None or duration <= 0:
                raise ValueError(f"{label} packet missing valid presentation timestamp/duration")
            result.append((pts, duration))
        result.sort(key=lambda row: row[0])
        if not result:
            raise ValueError(f"no {label} packets")
        for previous, current in zip(result, result[1:]):
            if current[0] <= previous[0]:
                raise ValueError(f"{label} presentation timestamps are not strictly increasing")
        return result

    video = timeline(video_idx, "video")
    audio = timeline(audio_idx, "audio")
    heartbeat = Decimal(max_heartbeat_ms) / Decimal(1000)
    # r_frame_rate is the stream's nominal timestamp quantum. avg_frame_rate
    # falls as intended VFR samples become sparse and is unsuitable here.
    rate_text = str(video_streams[0].get("r_frame_rate", "0/1"))
    rate = None
    if "/" in rate_text:
        numerator, denominator = rate_text.split("/", 1)
        num, den = dec(numerator), dec(denominator)
        rate = num / den if num and den else None
    frame_quantum = (Decimal(1) / rate) if rate and rate > 0 else Decimal("0.034")
    video_gaps = []
    for i, (pts, duration) in enumerate(video):
        if duration > heartbeat + frame_quantum:
            video_gaps.append({"pts": str(pts), "duration": str(duration)})
        if i + 1 < len(video):
            next_pts = video[i + 1][0]
            if next_pts - (pts + duration) > frame_quantum:
                video_gaps.append({"pts": str(pts), "uncovered_gap": str(next_pts - (pts + duration))})
    audio_gaps = []
    for (pts, duration), (next_pts, _) in zip(audio, audio[1:]):
        gap = next_pts - (pts + duration)
        # AAC packetization is 1024 samples; allow one packet plus 1 ms.
        if gap > Decimal("0.023"):
            audio_gaps.append({"pts": str(pts), "uncovered_gap": str(gap)})
    video_start, video_end = video[0][0], video[-1][0] + video[-1][1]
    audio_start, audio_end = audio[0][0], audio[-1][0] + audio[-1][1]
    end_delta = abs(video_end - audio_end)
    av_end_tolerance = frame_quantum + Decimal("0.023")
    result = {
        "video_packets": len(video),
        "audio_packets": len(audio),
        "video_start_seconds": str(video_start),
        "video_end_seconds": str(video_end),
        "audio_start_seconds": str(audio_start),
        "audio_end_seconds": str(audio_end),
        "absolute_av_end_delta_seconds": str(end_delta),
        "av_end_tolerance_seconds": str(av_end_tolerance),
        "max_video_sample_seconds": str(max(duration for _, duration in video)),
        "video_gaps": video_gaps,
        "audio_gaps": audio_gaps,
        "valid": not video_gaps and not audio_gaps and end_delta <= av_end_tolerance,
    }
    return result


def run_self_tests() -> None:
    fixture = {
        "streams": [
            {"index": 0, "codec_type": "video", "r_frame_rate": "60/1", "avg_frame_rate": "2/1"},
            {"index": 1, "codec_type": "audio"},
        ],
        "packets": [
            {"stream_index": 0, "pts_time": "0", "duration_time": "0.5"},
            {"stream_index": 0, "pts_time": "0.5", "duration_time": "0.5"},
            {"stream_index": 1, "pts_time": "-0.021333", "duration_time": "1.021333"},
        ],
    }
    assert analyze(fixture, 500)["valid"]
    gap = json.loads(json.dumps(fixture))
    gap["packets"][1]["pts_time"] = "1"
    assert not analyze(gap, 500)["valid"]
    sparse = json.loads(json.dumps(fixture))
    sparse["packets"][0]["duration_time"] = "0.75"
    assert not analyze(sparse, 500)["valid"]
    print("adaptive verifier self-tests: 3/3 passed")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("media", nargs="?", type=Path)
    parser.add_argument("--max-heartbeat-ms", type=int, default=500)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--ffprobe", default="ffprobe")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--skip-decode", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        run_self_tests()
        return 0
    if not args.media or args.max_heartbeat_ms <= 0:
        parser.error("media and a positive --max-heartbeat-ms are required")
    probe = subprocess.run(
        [args.ffprobe, "-v", "error", "-show_streams", "-show_packets", "-of", "json", str(args.media)],
        check=False, capture_output=True, text=True,
    )
    if probe.returncode:
        print(probe.stderr, file=sys.stderr)
        return probe.returncode
    try:
        result = analyze(json.loads(probe.stdout), args.max_heartbeat_ms)
    except (ValueError, KeyError, TypeError, json.JSONDecodeError) as exc:
        print(f"adaptive verification failed: {exc}", file=sys.stderr)
        return 1
    if not args.skip_decode:
        decoded = subprocess.run(
            [args.ffmpeg, "-v", "error", "-xerror", "-i", str(args.media), "-f", "null", "NUL"],
            check=False,
        )
        result["full_decode_passed"] = decoded.returncode == 0
        result["valid"] = result["valid"] and decoded.returncode == 0
    print(json.dumps(result, indent=2))
    return 0 if result["valid"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
