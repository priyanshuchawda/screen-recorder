#!/usr/bin/env python3
"""Strict packet, boundary, decode and optional AV-marker checks for adaptive MP4."""

from __future__ import annotations

import argparse
import json
import math
import re
import struct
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


def _quantum(stream: dict[str, Any]) -> Decimal:
    value = str(stream.get("time_base", "0/1"))
    if "/" not in value:
        return Decimal("0.000001")
    n, d = (dec(part) for part in value.split("/", 1))
    return n / d if n and d else Decimal("0.000001")


def analyze(document: dict[str, Any], max_heartbeat_ms: int, max_fps: int,
            stop_cutoff: Decimal | None = None) -> dict[str, Any]:
    streams = document.get("streams", [])
    packets = document.get("packets", [])
    video_streams = [s for s in streams if s.get("codec_type") == "video"]
    audio_streams = [s for s in streams if s.get("codec_type") == "audio"]
    if len(video_streams) != 1 or len(audio_streams) != 1:
        raise ValueError("expected exactly one video and one audio stream")
    vs, aus = video_streams[0], audio_streams[0]
    video_idx, audio_idx = int(vs["index"]), int(aus["index"])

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

    video, audio = timeline(video_idx, "video"), timeline(audio_idx, "audio")
    vq, aq = _quantum(vs), _quantum(aus)
    # Two container ticks accommodate decimal serialization/rescaling only; this is
    # deliberately unrelated to nominal FPS or a missing AAC packet.
    vround, around = 2 * vq, 2 * aq
    heartbeat = Decimal(max_heartbeat_ms) / Decimal(1000)
    frame = Decimal(1) / Decimal(max_fps)

    def intervals(rows: list[tuple[Decimal, Decimal]], eps: Decimal, label: str):
        gaps, overlaps = [], []
        for (pts, duration), (next_pts, _) in zip(rows, rows[1:]):
            delta = next_pts - (pts + duration)
            if delta > eps:
                gaps.append({"at": str(pts + duration), "seconds": str(delta)})
            elif delta < -eps:
                overlaps.append({"at": str(next_pts), "seconds": str(-delta)})
        return gaps, overlaps

    vg, vo = intervals(video, vround, "video")
    ag, ao = intervals(audio, around, "audio")
    video_gaps = list(vg)
    video_overlaps = list(vo)
    max_video_duration = max(d for _, d in video)
    for pts, duration in video:
        if duration > heartbeat + frame + vround:
            video_gaps.append({"at": str(pts), "sample_exceeds_heartbeat": str(duration)})
    video_start, video_end = video[0][0], video[-1][0] + video[-1][1]
    audio_start, audio_end = audio[0][0], audio[-1][0] + audio[-1][1]
    # MP4 AAC priming may put the first encoded packet before media time zero;
    # report that packet explicitly. End padding may extend one AAC access unit.
    aac_packet = Decimal(1024) / Decimal(int(aus.get("sample_rate", 48000)))
    audio_priming = max(Decimal(0), -audio_start)
    boundary_errors: dict[str, str] = {}
    if abs(video_start) > frame + vround:
        boundary_errors["video_start_vs_common_origin"] = str(video_start)
    if audio_start > around or audio_priming > aac_packet + around:
        boundary_errors["audio_start_vs_common_origin_or_aac_priming"] = str(audio_start)
    if stop_cutoff is not None:
        if abs(video_end - stop_cutoff) > frame + vround:
            boundary_errors["video_end_vs_stop_cutoff"] = str(video_end - stop_cutoff)
        # The mixer submits complete 10 ms PCM blocks. AAC may add one encoded
        # access unit of trailing padding, but a complete missing AAC packet must
        # not be hidden by that allowance.
        if audio_end < stop_cutoff - Decimal("0.010") - around or audio_end > stop_cutoff + aac_packet + around:
            boundary_errors["audio_end_vs_stop_cutoff"] = str(audio_end - stop_cutoff)
    result = {
        "max_fps_configured": max_fps,
        "max_heartbeat_ms_configured": max_heartbeat_ms,
        "video_packets": len(video), "audio_packets": len(audio),
        "video_time_base": str(vq), "audio_time_base": str(aq),
        "timestamp_rounding_tolerance_seconds": {"video": str(vround), "audio": str(around)},
        "aac_packet_duration_seconds": str(aac_packet),
        "aac_negative_start_priming_seconds": str(audio_priming),
        "video_start_seconds": str(video_start), "video_end_seconds": str(video_end),
        "audio_start_seconds": str(audio_start), "audio_end_seconds": str(audio_end),
        "signed_av_end_delta_seconds": str(audio_end - video_end),
        "absolute_av_end_delta_seconds": str(abs(audio_end - video_end)),
        "stop_cutoff_seconds": str(stop_cutoff) if stop_cutoff is not None else None,
        "max_video_sample_seconds": str(max_video_duration),
        "video_gaps_or_heartbeat_violations": video_gaps, "video_overlaps": video_overlaps,
        "audio_gaps": ag, "audio_overlaps": ao, "boundary_errors": boundary_errors,
        "valid": not (video_gaps or video_overlaps or ag or ao or boundary_errors),
    }
    return result


def _parse_kv_file(path: Path) -> dict[str, str]:
    text = path.read_text(encoding="utf-8-sig", errors="replace")
    line = next((line for line in text.splitlines() if "event=adaptive_recording_probe_result" in line), "")
    return {k: v for k, v in re.findall(r"([\w]+)=([^\s]+)", line)}


def _events(path: Path) -> list[dict[str, str]]:
    parsed = []
    for line in path.read_text(encoding="utf-8-sig", errors="replace").splitlines():
        fields = dict(re.findall(r"([\w]+)=([^\s]+)", line))
        if fields.get("event") in {"avsync_visual_marker", "avsync_audio_marker", "avsync_marker_missed"}:
            parsed.append(fields)
    return parsed


def _run(command: list[str], *, binary: bool = False):
    return subprocess.run(command, check=False, capture_output=True,
                          text=not binary, stdout=subprocess.PIPE if binary else None)


def _decode_visual_luma(media: Path, ffmpeg: str, width: int = 96, height: int = 96):
    # The deterministic AV-sync workload draws this marker at screen origin (16,16).
    command = [ffmpeg, "-v", "error", "-i", str(media), "-map", "0:v:0",
               "-vf", f"crop={width}:{height}:16:16,format=gray", "-fps_mode", "passthrough",
               "-f", "rawvideo", "-pix_fmt", "gray", "pipe:1"]
    proc = subprocess.run(command, check=False, capture_output=True)
    if proc.returncode:
        raise ValueError("FFmpeg could not decode the visual marker ROI")
    frame_bytes = width * height
    if len(proc.stdout) % frame_bytes:
        raise ValueError("decoded visual marker output has a partial frame")
    return [sum(proc.stdout[i:i + frame_bytes]) / frame_bytes for i in range(0, len(proc.stdout), frame_bytes)]


def _detect_visual_transitions(luma: list[float], frame_pts: list[Decimal]):
    if len(luma) != len(frame_pts):
        raise ValueError("decoded frame timestamps do not match decoded frame count")
    active = [value >= 100.0 for value in luma]
    return [frame_pts[i] for i in range(1, len(active)) if active[i] and not active[i - 1]]


def _detect_tones_in_mono(mono: list[float], sample_rate: int, start: Decimal):
    win = max(1, sample_rate // 100)  # 10 ms windows
    detected = []
    for offset in range(0, len(mono) - win + 1, win):
        # Correlate a 1 kHz tone; require sustained amplitude above the known low-level marker.
        c = s = 0.0
        for j, sample in enumerate(mono[offset:offset + win]):
            phase = 2.0 * math.pi * 1000.0 * j / sample_rate
            c += sample * math.cos(phase)
            s += sample * math.sin(phase)
        amplitude = 2.0 * math.hypot(c, s) / win
        if amplitude >= 0.012:
            at = start + Decimal(offset) / Decimal(sample_rate)
            if not detected or at - detected[-1] > Decimal("0.2"):
                detected.append(at)
    return detected


def _detect_audio_tones(media: Path, ffmpeg: str, sample_rate: int, channels: int, start: Decimal):
    proc = subprocess.run([ffmpeg, "-v", "error", "-i", str(media), "-map", "0:a:0",
                           "-f", "f32le", "-acodec", "pcm_f32le", "-ac", str(channels),
                           "-ar", str(sample_rate), "pipe:1"], check=False, capture_output=True)
    if proc.returncode:
        raise ValueError("FFmpeg could not decode audio marker samples")
    scalar_count = len(proc.stdout) // 4
    samples = [x[0] for x in struct.iter_unpack("<f", proc.stdout[:scalar_count * 4])]
    mono = [sum(samples[i:i + channels]) / channels for i in range(0, len(samples) - channels + 1, channels)]
    return _detect_tones_in_mono(mono, sample_rate, start)


def _marker_check(document: dict[str, Any], media: Path, ffmpeg: str,
                  diagnostics: dict[str, str], events_path: Path, max_fps: int) -> dict[str, Any]:
    required = ["clock_anchor_qpc", "clock_qpc_frequency", "media_origin_session_pts", "media_stop_cutoff_pts"]
    if any(k not in diagnostics for k in required):
        raise ValueError("diagnostics lack common QPC origin/stop metadata")
    anchor_qpc, freq = int(diagnostics["clock_anchor_qpc"]), int(diagnostics["clock_qpc_frequency"])
    origin, cutoff = Decimal(diagnostics["media_origin_session_pts"]), Decimal(diagnostics["media_stop_cutoff_pts"])
    anchor_abs_100ns = Decimal(anchor_qpc) * Decimal(10_000_000) / Decimal(freq)

    def qpc_to_pts(qpc: int) -> Decimal:
        absolute_100ns = Decimal(qpc) * Decimal(10_000_000) / Decimal(freq)
        return (absolute_100ns - anchor_abs_100ns - origin) / Decimal(10_000_000)

    ev = _events(events_path)
    visuals = sorted((e for e in ev if e["event"] == "avsync_visual_marker"), key=lambda e: int(e["marker_id"]))
    audios = sorted((e for e in ev if e["event"] == "avsync_audio_marker"), key=lambda e: int(e["marker_id"]))
    paints = {int(e["marker_id"]): e for e in ev if e["event"] == "avsync_visual_paint"}
    visual_stream = next(s for s in document["streams"] if s["codec_type"] == "video")
    audio_stream = next(s for s in document["streams"] if s["codec_type"] == "audio")
    frame_pts = [dec(f.get("best_effort_timestamp_time")) for f in document.get("frames", [])
                 if int(f.get("stream_index", -1)) == int(visual_stream["index"])]
    frame_pts = [x for x in frame_pts if x is not None]
    luma = _decode_visual_luma(media, ffmpeg)
    visual_hits = _detect_visual_transitions(luma, frame_pts)
    audio_frame = next((f for f in document.get("frames", []) if int(f.get("stream_index", -1)) == int(audio_stream["index"])), None)
    audio_start = dec(audio_frame.get("best_effort_timestamp_time")) if audio_frame else dec(audio_stream.get("start_time"))
    if audio_start is None:
        raise ValueError("no decoded audio-frame start timestamp")
    tone_hits = _detect_audio_tones(media, ffmpeg, int(audio_stream.get("sample_rate", 48000)),
                                    int(audio_stream.get("channels", 2)), audio_start)
    expected_visual = []
    for event in visuals:
        marker_id = int(event["marker_id"])
        reference_qpc = paints.get(marker_id, {}).get(
            "paint_completion_qpc", event.get("trigger_qpc", event["target_qpc"]))
        expected_visual.append((marker_id, qpc_to_pts(int(reference_qpc))))
    expected_audio = [(int(e["marker_id"]),
                       (Decimal(e["estimated_output_qpc_100ns"]) - anchor_abs_100ns - origin) /
                       Decimal(10_000_000))
                      for e in audios if "estimated_output_qpc_100ns" in e]
    expected_visual = [(i, pts) for i, pts in expected_visual if 0 <= pts <= cutoff]
    expected_audio = [(i, pts) for i, pts in expected_audio if 0 <= pts <= cutoff]

    def ordered_match(expected, observed, tolerance: Decimal):
        pairs, out_of_tolerance = [], 0
        for (identity, pts), at in zip(expected, observed):
            error = at - pts
            within = abs(error) <= tolerance
            if not within:
                out_of_tolerance += 1
            pairs.append({"marker_id": identity, "expected_seconds": str(pts),
                          "observed_seconds": str(at), "signed_error_seconds": str(error),
                          "within_tolerance": within})
        return pairs, max(0, len(expected) - len(observed)), max(0, len(observed) - len(expected)), out_of_tolerance
    visual_tolerance = Decimal(2) / Decimal(max_fps)
    audio_tolerance = Decimal(1024) / Decimal(int(audio_stream.get("sample_rate", 48000))) + Decimal("0.010")
    vp, vm, vx, vlate = ordered_match(expected_visual, visual_hits, visual_tolerance)
    ap, am, ax, alate = ordered_match(expected_audio, tone_hits, audio_tolerance)
    av_content_pairs = []
    for i, (video_at, audio_at) in enumerate(zip(visual_hits, tone_hits)):
        marker_id = int(visuals[i]["marker_id"]) if i < len(visuals) else i + 1
        av_content_pairs.append({"marker_id": marker_id, "video_seconds": str(video_at),
                                 "audio_seconds": str(audio_at),
                                 "signed_audio_minus_video_seconds": str(audio_at - video_at)})
    av_abs = sorted(abs(Decimal(p["signed_audio_minus_video_seconds"])) for p in av_content_pairs)
    av_summary = {}
    if av_abs:
        p95_idx = max(0, math.ceil(0.95 * len(av_abs)) - 1)
        av_summary = {"median_absolute_seconds": str(av_abs[len(av_abs) // 2]),
                      "p95_absolute_seconds": str(av_abs[p95_idx]),
                      "maximum_absolute_seconds": str(av_abs[-1])}
    # Visual timing includes display/compositor frame quantization and GDI workload
    # trigger uncertainty. Report the source distinction rather than claim physical AV sync.
    return {"visual_marker_source": "decoded WGC-captured ROI; target time is workload QPC trigger",
            "audio_marker_source": "decoded WASAPI loopback tone; expected time uses IAudioClock estimated output QPC",
            "visual_expected": len(expected_visual), "visual_detected": len(visual_hits),
            "visual_matched": len(vp), "visual_missing": vm, "visual_extra": vx,
            "visual_tolerance_seconds": str(visual_tolerance), "visual_out_of_tolerance": vlate,
            "visual_pairs": vp,
            "audio_expected": len(expected_audio), "audio_detected": len(tone_hits),
            "audio_matched": len(ap), "audio_missing": am, "audio_extra": ax,
            "audio_tolerance_seconds": str(audio_tolerance), "audio_out_of_tolerance": alate,
            "audio_pairs": ap,
            "decoded_content_av_pairs": av_content_pairs,
            "decoded_content_av_offset_summary": av_summary,
            "timing_uncertainty": "visual reference is GDI paint completion, not compositor presentation; include WGC timestamp, frame quantization, AAC packetization and IAudioClock uncertainty; not physical display/speaker latency",
            # Source-reference offset is diagnostic because GDI paint completion and
            # IAudioClock's queued-output estimate have distinct source uncertainty.
            # The verifier gates on marker presence/identity counts and packet integrity.
            "valid": vm == 0 and vx == 0 and am == 0 and ax == 0}


def run_self_tests() -> None:
    doc = {"streams": [{"index": 0, "codec_type": "video", "r_frame_rate": "60/1", "time_base": "1/60000"},
                       {"index": 1, "codec_type": "audio", "sample_rate": "48000", "time_base": "1/48000"}],
           "packets": [{"stream_index": 0, "pts_time": "0", "duration_time": "0.5"},
                       {"stream_index": 0, "pts_time": "0.5", "duration_time": "0.5"},
                       {"stream_index": 1, "pts_time": "-0.021333", "duration_time": "0.021333"},
                       {"stream_index": 1, "pts_time": "0", "duration_time": "0.021333"},
                       {"stream_index": 1, "pts_time": "0.021333", "duration_time": "0.021333"},
                       {"stream_index": 1, "pts_time": "0.042666", "duration_time": "0.021333"}]}
    assert analyze(doc, 500, 60)["valid"]
    gap = json.loads(json.dumps(doc)); gap["packets"][1]["pts_time"] = "1"
    assert not analyze(gap, 500, 60)["valid"]
    overlap = json.loads(json.dumps(doc)); overlap["packets"][1]["pts_time"] = "0.49"
    assert not analyze(overlap, 500, 60)["valid"]
    missing_audio = json.loads(json.dumps(doc)); missing_audio["packets"].pop(4)
    assert not analyze(missing_audio, 500, 60)["valid"]
    boundary = json.loads(json.dumps(doc))
    boundary["packets"] = [p for p in boundary["packets"] if p["stream_index"] == 0]
    audio_pts = [Decimal("-0.021333") + Decimal(i) * Decimal(1024) / Decimal(48000) for i in range(48)]
    for i, pts in enumerate(audio_pts):
        duration = min(Decimal(1024) / Decimal(48000), Decimal(1) - pts)
        boundary["packets"].append({"stream_index": 1, "pts_time": str(pts), "duration_time": str(duration)})
    assert analyze(boundary, 500, 60, Decimal("1"))["valid"]
    truncated = json.loads(json.dumps(boundary)); truncated["packets"].pop()
    assert not analyze(truncated, 500, 60, Decimal("1"))["valid"]
    # Explicit decoded marker detector fixtures: a 3-frame flash and known 1 kHz pulse.
    hits = _detect_visual_transitions([16.0, 200.0, 200.0, 16.0, 16.0, 200.0],
                                      [Decimal(i) / 60 for i in range(6)])
    assert hits == [Decimal(1) / 60, Decimal(5) / 60]
    rate = 48000
    pcm = [0.04 * math.sin(2 * math.pi * 1000 * i / rate) if rate <= i < rate + rate // 10 else 0.0
           for i in range(rate * 2)]
    tone_hits = _detect_tones_in_mono(pcm, rate, Decimal(0))
    assert len(tone_hits) == 1 and abs(tone_hits[0] - Decimal(1)) <= Decimal("0.01")
    assert not _detect_tones_in_mono([0.0] * rate, rate, Decimal(0))
    print("adaptive verifier self-tests: 8/8 passed (gaps, overlap, missing packet, truncation, AAC priming, visual/audio markers)")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("media", nargs="?", type=Path)
    parser.add_argument("--max-fps", type=int)
    parser.add_argument("--max-heartbeat-ms", type=int, default=500)
    parser.add_argument("--diagnostics", type=Path)
    parser.add_argument("--workload-events", type=Path)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--ffprobe", default="ffprobe")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--skip-decode", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        run_self_tests(); return 0
    if not args.media or not args.max_fps or args.max_fps <= 0 or args.max_heartbeat_ms <= 0:
        parser.error("media, positive --max-fps, and positive --max-heartbeat-ms are required")
    if bool(args.diagnostics) != bool(args.workload_events):
        parser.error("--diagnostics and --workload-events must be supplied together")
    probe = subprocess.run([args.ffprobe, "-v", "error", "-show_streams", "-show_packets", "-show_frames", "-of", "json", str(args.media)],
                           check=False, capture_output=True, text=True)
    if probe.returncode:
        print(probe.stderr, file=sys.stderr); return probe.returncode
    try:
        document = json.loads(probe.stdout)
        if "packets_and_frames" in document:
            combined = document.pop("packets_and_frames")
            document["packets"] = [item for item in combined if item.get("type") == "packet"]
            document["frames"] = [item for item in combined if item.get("type") == "frame"]
        diag = _parse_kv_file(args.diagnostics) if args.diagnostics else {}
        cutoff = Decimal(diag["media_stop_cutoff_pts"]) / Decimal(10_000_000) if diag else None
        result = analyze(document, args.max_heartbeat_ms, args.max_fps, cutoff)
        if args.diagnostics:
            marker_result = _marker_check(document, args.media, args.ffmpeg, diag, args.workload_events, args.max_fps)
            result["markers"] = marker_result
            result["valid"] = result["valid"] and marker_result["valid"]
    except (ValueError, KeyError, TypeError, json.JSONDecodeError, OSError) as exc:
        print(f"adaptive verification failed: {exc}", file=sys.stderr); return 1
    if not args.skip_decode:
        decoded = subprocess.run([args.ffmpeg, "-v", "error", "-xerror", "-i", str(args.media), "-f", "null", "NUL"], check=False)
        result["full_decode_passed"] = decoded.returncode == 0
        result["valid"] = result["valid"] and decoded.returncode == 0
    print(json.dumps(result, indent=2))
    return 0 if result["valid"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
