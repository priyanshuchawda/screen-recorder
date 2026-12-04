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
import tempfile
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


def _resolve_stop_cutoff(diagnostic_cutoff: Decimal | None,
                         explicit_cutoff: Decimal | None) -> Decimal | None:
    if explicit_cutoff is not None and explicit_cutoff < 0:
        raise ValueError("stop cutoff must be nonnegative")
    if (diagnostic_cutoff is not None and explicit_cutoff is not None and
            diagnostic_cutoff != explicit_cutoff):
        raise ValueError("explicit stop cutoff disagrees with diagnostics sidecar")
    return explicit_cutoff if explicit_cutoff is not None else diagnostic_cutoff


def _quantum(stream: dict[str, Any]) -> Decimal:
    value = str(stream.get("time_base", "0/1"))
    if "/" not in value:
        return Decimal("0.000001")
    n, d = (dec(part) for part in value.split("/", 1))
    return n / d if n and d else Decimal("0.000001")


def _video_stop_boundary_error(last_video_pts: Decimal, video_end: Decimal,
                              stop_cutoff: Decimal, frame: Decimal,
                              rounding: Decimal, fixed_fps: bool) -> tuple[str, str] | None:
    if not fixed_fps:
        if abs(video_end - stop_cutoff) > rounding:
            return "video_end_vs_stop_cutoff", str(video_end - stop_cutoff)
        return None
    # CFR may finish on its frame grid up to one frame before/after the wall
    # cutoff. The last frame may straddle the cutoff, but no frame may start
    # after Stop; this makes the frame-grid allowance explicit and bounded.
    if last_video_pts > stop_cutoff + rounding:
        return "cfr_sample_starts_after_stop_cutoff", str(last_video_pts - stop_cutoff)
    if video_end > stop_cutoff + frame + rounding:
        return "cfr_video_end_exceeds_stop_window", str(video_end - stop_cutoff)
    if video_end < stop_cutoff - frame - rounding:
        return "cfr_video_end_precedes_stop_window", str(video_end - stop_cutoff)
    return None


def analyze(document: dict[str, Any], max_heartbeat_ms: int, max_fps: int,
            stop_cutoff: Decimal | None = None,
            fixed_fps: bool = False) -> dict[str, Any]:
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

    # The adaptive probe uses low-delay H.264 without B-frame reordering and
    # AAC. Validate timestamps in demux order before sorting PTS intervals for
    # gap/overlap analysis; sorting first would hide decode-order regressions.
    stream_order: dict[str, Any] = {}
    timestamp_order_errors: list[dict[str, Any]] = []
    for stream_idx, label in ((video_idx, "video"), (audio_idx, "audio")):
        previous_pts: Decimal | None = None
        previous_dts: Decimal | None = None
        count = 0
        for packet_index, packet in enumerate(packets):
            if int(packet.get("stream_index", -1)) != stream_idx:
                continue
            pts, dts = dec(packet.get("pts_time")), dec(packet.get("dts_time"))
            if pts is None or dts is None:
                timestamp_order_errors.append({"stream": label, "packet_index": packet_index,
                                               "error": "missing_pts_or_dts"})
                continue
            if previous_pts is not None and pts <= previous_pts:
                timestamp_order_errors.append({"stream": label, "packet_index": packet_index,
                    "error": "non_increasing_pts_in_demux_order", "previous": str(previous_pts),
                    "current": str(pts)})
            if previous_dts is not None and dts <= previous_dts:
                timestamp_order_errors.append({"stream": label, "packet_index": packet_index,
                    "error": "non_increasing_dts_in_demux_order", "previous": str(previous_dts),
                    "current": str(dts)})
            previous_pts, previous_dts = pts, dts
            count += 1
        stream_order[label] = {"packets_checked": count,
                               "strict_pts_order": not any(e["stream"] == label and "pts" in e["error"]
                                                           for e in timestamp_order_errors),
                               "strict_dts_order": not any(e["stream"] == label and "dts" in e["error"]
                                                           for e in timestamp_order_errors)}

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
        video_boundary_error = _video_stop_boundary_error(
            video[-1][0], video_end, stop_cutoff, frame, vround, fixed_fps)
        if video_boundary_error:
            boundary_errors[video_boundary_error[0]] = video_boundary_error[1]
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
        "video_stop_policy": "fixed_fps_frame_grid_no_post_cutoff_starts" if fixed_fps else "exact_sample_end",
        "max_video_sample_seconds": str(max_video_duration),
        "video_gaps_or_heartbeat_violations": video_gaps, "video_overlaps": video_overlaps,
        "audio_gaps": ag, "audio_overlaps": ao, "boundary_errors": boundary_errors,
        "stream_timestamp_order": stream_order,
        "timestamp_order_errors": timestamp_order_errors,
        "valid": not (video_gaps or video_overlaps or ag or ao or boundary_errors or
                      timestamp_order_errors),
    }
    return result


def _parse_diagnostics(path: Path) -> dict[str, Any]:
    text = path.read_text(encoding="utf-8-sig", errors="replace")
    if path.suffix.lower() == ".json":
        document = json.loads(text)
        if not isinstance(document, dict):
            raise ValueError("diagnostics JSON root must be an object")
        # Keep the marker verifier's stable field names while the sidecar groups
        # run-clock and media-boundary values under a timing object.
        if isinstance(document.get("timing"), dict):
            document.update(document["timing"])
        return document
    # Keep old local trial bundles readable while new probes write JSON directly.
    line = next((line for line in text.splitlines() if "event=adaptive_recording_probe_result" in line), "")
    return {k: v for k, v in re.findall(r"([\w]+)=([^\s]+)", line)}


def _events(path: Path) -> list[dict[str, str]]:
    parsed = []
    for line in path.read_text(encoding="utf-8-sig", errors="replace").splitlines():
        fields = dict(re.findall(r"([\w]+)=([^\s]+)", line))
        if fields.get("event") in {"avsync_visual_marker", "avsync_visual_paint",
                                     "avsync_audio_marker", "avsync_marker_missed"}:
            parsed.append(fields)
    return parsed


def _qpc_ticks_to_media_seconds(qpc_ticks: int, anchor_qpc: int, frequency: int,
                                origin_session_pts_100ns: Decimal) -> Decimal:
    if frequency <= 0:
        raise ValueError("QPC frequency must be positive")
    relative_100ns = (Decimal(qpc_ticks - anchor_qpc) * Decimal(10_000_000) /
                      Decimal(frequency))
    return (relative_100ns - origin_session_pts_100ns) / Decimal(10_000_000)


def _absolute_qpc_100ns_to_media_seconds(timestamp_100ns: Decimal, anchor_qpc: int,
                                          frequency: int, origin_session_pts_100ns: Decimal) -> Decimal:
    anchor_100ns = Decimal(anchor_qpc) * Decimal(10_000_000) / Decimal(frequency)
    return (timestamp_100ns - anchor_100ns - origin_session_pts_100ns) / Decimal(10_000_000)


def _pause_aware_qpc_100ns_to_media_seconds(
        timestamp_100ns: Decimal, anchor_qpc: int, frequency: int,
        origin_session_pts_100ns: Decimal,
        pause_intervals_qpc: list[tuple[int, int | None]] | None = None) -> Decimal | None:
    """Map a source QPC timestamp onto media time, excluding paused wall time.

    Events generated while paused are intentionally absent from the media
    timeline and return None. Events after resume subtract every exact observed
    pause interval, not requested pause durations.
    """
    if frequency <= 0:
        raise ValueError("QPC frequency must be positive")
    removed_pause_100ns = Decimal(0)
    previous_end_qpc: int | None = None
    intervals = pause_intervals_qpc or []
    for index, (pause_start_qpc, pause_end_qpc) in enumerate(intervals):
        if pause_start_qpc < 0 or (previous_end_qpc is not None and pause_start_qpc < previous_end_qpc):
            raise ValueError("pause QPC intervals must be ordered and non-overlapping")
        if pause_end_qpc is None and index != len(intervals) - 1:
            raise ValueError("an open pause interval must be the final interval")
        if pause_end_qpc is not None and pause_end_qpc <= pause_start_qpc:
            raise ValueError("pause QPC end must follow pause start")
        pause_start_100ns = Decimal(pause_start_qpc) * Decimal(10_000_000) / Decimal(frequency)
        pause_end_100ns = (Decimal(pause_end_qpc) * Decimal(10_000_000) / Decimal(frequency)
                           if pause_end_qpc is not None else None)
        if timestamp_100ns >= pause_start_100ns and (
                pause_end_100ns is None or timestamp_100ns < pause_end_100ns):
            return None
        if pause_end_qpc is not None and timestamp_100ns >= pause_end_100ns:
            removed_pause_100ns += pause_end_100ns - pause_start_100ns
            previous_end_qpc = pause_end_qpc
        else:
            previous_end_qpc = pause_end_qpc
            if pause_end_qpc is None:
                break
    timestamp_100ns -= removed_pause_100ns
    anchor_100ns = Decimal(anchor_qpc) * Decimal(10_000_000) / Decimal(frequency)
    return (timestamp_100ns - anchor_100ns - origin_session_pts_100ns) / Decimal(10_000_000)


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
    # A single decoded frame can dip below the threshold inside one sustained
    # flash because of capture/codec artifacts. Bridge only a one-frame hole;
    # longer inactive intervals still delimit distinct marker transitions.
    active = [
        is_active or (index > 0 and index + 1 < len(active) and
                      active[index - 1] and active[index + 1])
        for index, is_active in enumerate(active)
    ]
    return [frame_pts[i] for i in range(1, len(active)) if active[i] and not active[i - 1]]


def _detect_tones_in_mono(mono: list[float], sample_rate: int, start: Decimal):
    win = max(1, sample_rate // 100)  # 10 ms windows
    active_windows: list[int] = []
    for offset in range(0, len(mono) - win + 1, win):
        window = mono[offset:offset + win]
        rms = math.sqrt(sum(sample * sample for sample in window) / win)

        def goertzel_amplitude(frequency: float) -> float:
            coefficient = 2.0 * math.cos(2.0 * math.pi * frequency / sample_rate)
            previous = previous2 = 0.0
            for sample in window:
                current = sample + coefficient * previous - previous2
                previous2, previous = previous, current
            power = max(0.0, previous * previous + previous2 * previous2 -
                        coefficient * previous * previous2)
            return 2.0 * math.sqrt(power) / win

        amp_1000 = goertzel_amplitude(1000.0)
        # Keep the original absolute floor, but require the 1 kHz component to
        # carry a meaningful fraction of the whole-window energy. This rejects
        # low-frequency transients whose finite-window leakage crossed the old
        # amplitude-only test without rejecting a real marker over low hum.
        is_marker = (amp_1000 >= 0.012 and rms > 0.0 and
                     amp_1000 >= rms * 0.55)
        if is_marker:
            active_windows.append(offset // win)

    # Group short capture/codec fragments separated by no more than 50 ms.
    # Anchor onset at the first pair of active windows no more than 20 ms
    # apart, rather than the first isolated active window in the group. AAC
    # pre-echo or unrelated narrowband transients can otherwise pull a real
    # tone's reported onset earlier when the later tone is grouped with them.
    groups: list[list[int]] = []
    for index in active_windows:
        if not groups or index - groups[-1][-1] > 5:
            groups.append([index])
        else:
            groups[-1].append(index)
    hits = []
    for group in groups:
        onset = next((group[i] for i in range(len(group) - 1)
                      if group[i + 1] - group[i] <= 2), None)
        if onset is not None:
            hits.append(start + Decimal(onset * win) / Decimal(sample_rate))
    return hits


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


def _match_by_identity(expected: list[tuple[int, Decimal]], observed: list[Decimal],
                       association_window: Decimal, tie_epsilon: Decimal):
    assignments: dict[int, Decimal] = {}
    missing = {identity for identity, _ in expected}
    extra: list[str] = []
    ambiguous: list[dict[str, Any]] = []
    expected_ids = [identity for identity, _ in expected]
    if len(expected_ids) != len(set(expected_ids)):
        return assignments, sorted(missing), [str(x) for x in observed], [
            {"reason": "duplicate_expected_identity", "marker_ids": expected_ids}]
    for at in observed:
        ranked = sorted((abs(at - target), identity) for identity, target in expected)
        if not ranked or ranked[0][0] > association_window:
            extra.append(str(at))
            continue
        tied = [identity for distance, identity in ranked
                if abs(distance - ranked[0][0]) <= tie_epsilon]
        if len(tied) != 1:
            ambiguous.append({"observed_seconds": str(at), "candidate_marker_ids": tied,
                              "nearest_distance_seconds": str(ranked[0][0])})
            continue
        identity = tied[0]
        if identity in assignments:
            ambiguous.append({"observed_seconds": str(at), "candidate_marker_ids": [identity],
                              "reason": "duplicate_observation_for_marker"})
            extra.append(str(at))
            continue
        assignments[identity] = at
        missing.discard(identity)
    return assignments, sorted(missing), extra, ambiguous


def _av_alignment_summary(pairs: list[dict[str, Any]], threshold: Decimal) -> dict[str, Any]:
    offsets = [abs(Decimal(pair["signed_audio_minus_video_seconds"])) for pair in pairs]
    ordered = sorted(offsets)
    p95_index = max(0, math.ceil(0.95 * len(ordered)) - 1) if ordered else None
    maximum = ordered[-1] if ordered else None
    return {"acceptance_threshold_seconds": str(threshold),
            "matched_marker_pairs": len(pairs),
            "maximum_absolute_offset_seconds": str(maximum) if maximum is not None else None,
            "within_threshold": bool(ordered) and maximum <= threshold,
            "offsets": [str(value) for value in offsets]}


def _marker_check(document: dict[str, Any], media: Path, ffmpeg: str,
                  diagnostics: dict[str, Any], events_path: Path, max_fps: int,
                  max_av_offset_ms: int, marker_match_window_ms: int) -> dict[str, Any]:
    required = ["clock_anchor_qpc", "clock_qpc_frequency", "media_origin_session_pts", "media_stop_cutoff_pts"]
    if any(k not in diagnostics for k in required):
        raise ValueError("diagnostics lack common QPC origin/stop metadata")
    anchor_qpc, freq = int(diagnostics["clock_anchor_qpc"]), int(diagnostics["clock_qpc_frequency"])
    # Probe timestamps are 100 ns values; convert once to media seconds here.
    origin_100ns = Decimal(diagnostics["media_origin_session_pts"])
    cutoff = Decimal(diagnostics["media_stop_cutoff_pts"]) / Decimal(10_000_000)
    pause_intervals_qpc: list[tuple[int, int | None]] = []
    pause_elapsed_seconds = Decimal(0)
    pause_open_at_stop = False
    pause_excluded_visual_ids: list[int] = []
    pause_excluded_audio_ids: list[int] = []
    lifecycle = diagnostics.get("lifecycle", {})
    if lifecycle.get("pause_intervals_qpc") is not None:
        try:
            for interval in lifecycle["pause_intervals_qpc"]:
                start_qpc = int(interval["start_qpc"])
                raw_end = int(interval.get("end_qpc", -1))
                pause_intervals_qpc.append((start_qpc, raw_end if raw_end >= 0 else None))
        except (KeyError, TypeError, ValueError) as exc:
            raise ValueError("diagnostics contain invalid pause QPC intervals") from exc
    elif lifecycle.get("pause_triggered"):
        try:
            start_qpc = int(lifecycle["pause_start_qpc"])
            raw_end = int(lifecycle.get("pause_end_qpc", -1))
            pause_intervals_qpc.append((start_qpc, raw_end if raw_end >= 0 else None))
        except (KeyError, TypeError, ValueError) as exc:
            raise ValueError("pause-triggered diagnostics lack a valid pause QPC start") from exc
    previous_end: int | None = None
    for index, (start_qpc, end_qpc) in enumerate(pause_intervals_qpc):
        if start_qpc < 0 or (previous_end is not None and start_qpc < previous_end):
            raise ValueError("pause QPC intervals must be ordered and non-overlapping")
        if end_qpc is None and index != len(pause_intervals_qpc) - 1:
            raise ValueError("an open pause interval must be the final interval")
        if end_qpc is not None:
            if end_qpc <= start_qpc:
                raise ValueError("pause QPC interval has invalid boundaries")
            pause_elapsed_seconds += Decimal(end_qpc - start_qpc) / Decimal(freq)
        else:
            pause_open_at_stop = True
        previous_end = end_qpc

    def qpc_to_pts(qpc: int) -> Decimal:
        return _pause_aware_qpc_100ns_to_media_seconds(
            Decimal(qpc) * Decimal(10_000_000) / Decimal(freq), anchor_qpc, freq,
            origin_100ns, pause_intervals_qpc)

    ev = _events(events_path)
    visuals = [e for e in ev if e["event"] == "avsync_visual_marker"]
    audios = [e for e in ev if e["event"] == "avsync_audio_marker"]
    paints_by_id: dict[int, list[dict[str, str]]] = {}
    for event in ev:
        if event["event"] == "avsync_visual_paint":
            paints_by_id.setdefault(int(event["marker_id"]), []).append(event)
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
    missing_visual_reference: list[int] = []
    for event in visuals:
        marker_id = int(event["marker_id"])
        paint_events = paints_by_id.get(marker_id, [])
        if (len(paint_events) != 1 or
            (paint_events and int(paint_events[0].get("qpc_frequency", freq)) != freq)):
            missing_visual_reference.append(marker_id)
            continue
        reference_qpc = paint_events[0]["paint_completion_qpc"]
        reference_pts = qpc_to_pts(int(reference_qpc))
        if reference_pts is None:
            pause_excluded_visual_ids.append(marker_id)
            continue
        expected_visual.append((marker_id, reference_pts))
    missing_audio_reference = [int(e["marker_id"]) for e in audios
                               if "estimated_output_qpc_100ns" not in e]
    expected_audio = []
    for event in audios:
        if "estimated_output_qpc_100ns" not in event:
            continue
        marker_id = int(event["marker_id"])
        reference_pts = _pause_aware_qpc_100ns_to_media_seconds(
            Decimal(event["estimated_output_qpc_100ns"]), anchor_qpc, freq,
            origin_100ns, pause_intervals_qpc)
        if reference_pts is None:
            pause_excluded_audio_ids.append(marker_id)
            continue
        expected_audio.append((marker_id, reference_pts))
    expected_visual = [(i, pts) for i, pts in expected_visual if 0 <= pts <= cutoff]
    expected_audio = [(i, pts) for i, pts in expected_audio if 0 <= pts <= cutoff]
    visual_event_ids = [int(event["marker_id"]) for event in visuals]
    audio_event_ids = [int(event["marker_id"]) for event in audios]
    event_identity_mismatch = sorted(set(visual_event_ids) ^ set(audio_event_ids))
    duplicate_visual_event_ids = sorted(i for i in set(visual_event_ids) if visual_event_ids.count(i) > 1)
    duplicate_audio_event_ids = sorted(i for i in set(audio_event_ids) if audio_event_ids.count(i) > 1)
    visual_tolerance = Decimal(2) / Decimal(max_fps)
    audio_tolerance = Decimal(1024) / Decimal(int(audio_stream.get("sample_rate", 48000))) + Decimal("0.010")
    association_window = Decimal(marker_match_window_ms) / Decimal(1000)
    tie_epsilon = max(visual_tolerance, Decimal("0.001"))
    visual_by_id, vm_ids, vx, vambiguous = _match_by_identity(
        expected_visual, visual_hits, association_window, tie_epsilon)
    audio_by_id, am_ids, ax, aambiguous = _match_by_identity(
        expected_audio, tone_hits, association_window, max(audio_tolerance, Decimal("0.001")))
    vm, am = len(vm_ids), len(am_ids)
    vp, ap = [], []
    vlate = alate = 0
    for identity, pts in expected_visual:
        if identity not in visual_by_id: continue
        at = visual_by_id[identity]; error = at - pts
        within = abs(error) <= visual_tolerance
        if not within: vlate += 1
        vp.append({"marker_id": identity, "expected_seconds": str(pts),
                   "observed_seconds": str(at), "signed_error_seconds": str(error),
                   "within_source_tolerance": within, "reference": "gdi_paint_completion_qpc"})
    for identity, pts in expected_audio:
        if identity not in audio_by_id: continue
        at = audio_by_id[identity]; error = at - pts
        within = abs(error) <= audio_tolerance
        if not within: alate += 1
        ap.append({"marker_id": identity, "expected_seconds": str(pts),
                   "observed_seconds": str(at), "signed_error_seconds": str(error),
                   "within_source_tolerance": within})
    av_content_pairs = []
    visual_expected_ids = {identity for identity, _ in expected_visual}
    audio_expected_ids = {identity for identity, _ in expected_audio}
    for marker_id in sorted(visual_expected_ids & audio_expected_ids & visual_by_id.keys() & audio_by_id.keys()):
        video_at, audio_at = visual_by_id[marker_id], audio_by_id[marker_id]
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
    av_threshold = Decimal(max_av_offset_ms) / Decimal(1000)
    av_alignment = _av_alignment_summary(av_content_pairs, av_threshold)
    av_alignment["p95_absolute_offset_seconds"] = (
        str(av_abs[max(0, math.ceil(0.95 * len(av_abs)) - 1)]) if av_abs else None)
    identity_failures = bool(vm or vx or am or ax or vambiguous or aambiguous or missing_visual_reference)
    missed_events = [int(e["marker_id"]) for e in ev if e["event"] == "avsync_marker_missed"]
    identity_failures = identity_failures or bool(
        event_identity_mismatch or duplicate_visual_event_ids or duplicate_audio_event_ids or
        missing_audio_reference)
    return {"visual_marker_source": "decoded WGC-captured ROI; matched by marker ID to unique GDI paint-completion QPC",
            "audio_marker_source": "decoded WASAPI loopback tone; expected time uses IAudioClock estimated output QPC",
            "visual_expected": len(expected_visual), "visual_detected": len(visual_hits),
            "visual_matched": len(vp), "visual_missing": vm, "visual_missing_ids": vm_ids,
            "visual_extra": vx, "visual_ambiguous": vambiguous,
            "visual_reference_missing_or_ambiguous_ids": missing_visual_reference,
            "audio_reference_missing_ids": missing_audio_reference,
            "source_event_identity_mismatch_ids": event_identity_mismatch,
            "duplicate_visual_source_event_ids": duplicate_visual_event_ids,
            "duplicate_audio_source_event_ids": duplicate_audio_event_ids,
            "visual_source_tolerance_seconds": str(visual_tolerance),
            "marker_identity_association_window_seconds": str(association_window),
            "visual_out_of_source_tolerance": vlate,
            "visual_pairs": vp,
            "audio_expected": len(expected_audio), "audio_detected": len(tone_hits),
            "audio_matched": len(ap), "audio_missing": am, "audio_missing_ids": am_ids,
            "audio_extra": ax, "audio_ambiguous": aambiguous,
            "audio_source_tolerance_seconds": str(audio_tolerance), "audio_out_of_source_tolerance": alate,
            "audio_pairs": ap,
            "workload_missed_marker_ids": missed_events,
            "decoded_content_av_pairs": av_content_pairs,
            "decoded_content_av_offset_summary": av_summary,
            "decoded_content_av_acceptance": av_alignment,
            "pause_aware_reference_mapping": {
                "applied": bool(pause_intervals_qpc),
                "excluded_pause_seconds": (str(pause_elapsed_seconds)
                                            if not pause_open_at_stop else None),
                "pause_open_at_stop": pause_open_at_stop,
                "visual_marker_ids_during_pause_excluded": pause_excluded_visual_ids,
                "audio_marker_ids_during_pause_excluded": pause_excluded_audio_ids},
            "timing_uncertainty": "visual reference is GDI paint completion, not compositor presentation; include WGC timestamp, frame quantization, AAC packetization and IAudioClock uncertainty; not physical display/speaker latency",
            "valid": not identity_failures and not missed_events and av_alignment["within_threshold"]}


def run_self_tests() -> None:
    doc = {"streams": [{"index": 0, "codec_type": "video", "r_frame_rate": "60/1", "time_base": "1/60000"},
                       {"index": 1, "codec_type": "audio", "sample_rate": "48000", "time_base": "1/48000"}],
           "packets": [{"stream_index": 0, "pts_time": "0", "dts_time": "0", "duration_time": "0.5"},
                       {"stream_index": 0, "pts_time": "0.5", "dts_time": "0.5", "duration_time": "0.5"},
                       {"stream_index": 1, "pts_time": "-0.021333", "dts_time": "-0.021333", "duration_time": "0.021333"},
                       {"stream_index": 1, "pts_time": "0", "dts_time": "0", "duration_time": "0.021333"},
                       {"stream_index": 1, "pts_time": "0.021333", "dts_time": "0.021333", "duration_time": "0.021333"},
                       {"stream_index": 1, "pts_time": "0.042666", "dts_time": "0.042666", "duration_time": "0.021333"}]}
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
        boundary["packets"].append({"stream_index": 1, "pts_time": str(pts), "dts_time": str(pts),
                                     "duration_time": str(duration)})
    assert analyze(boundary, 500, 60, Decimal("1"))["valid"]
    truncated = json.loads(json.dumps(boundary)); truncated["packets"].pop()
    assert not analyze(truncated, 500, 60, Decimal("1"))["valid"]
    non_monotonic_dts = json.loads(json.dumps(doc))
    non_monotonic_dts["packets"][1]["dts_time"] = "0"
    assert not analyze(non_monotonic_dts, 500, 60)["valid"]
    over_cutoff = json.loads(json.dumps(boundary))
    over_cutoff["packets"][1]["duration_time"] = "0.5026"
    assert not analyze(over_cutoff, 500, 60, Decimal("1"))["valid"]
    # Fixed-FPS may finish a straddling final frame within one frame of Stop,
    # but must reject a newly started sample after the stop cutoff.
    assert _video_stop_boundary_error(Decimal("0.983333"), Decimal("1"),
        Decimal("0.99"), Decimal(1) / 60, Decimal("0.000034"), True) is None
    assert _video_stop_boundary_error(Decimal("1.01"), Decimal("1.026667"),
        Decimal("1"), Decimal(1) / 60, Decimal("0.000034"), True)[0] == \
        "cfr_sample_starts_after_stop_cutoff"
    assert _video_stop_boundary_error(Decimal("0.90"), Decimal("0.916667"),
        Decimal("1"), Decimal(1) / 60, Decimal("0.000034"), True)[0] == \
        "cfr_video_end_precedes_stop_window"
    assert _resolve_stop_cutoff(None, Decimal("1.25")) == Decimal("1.25")
    assert _resolve_stop_cutoff(Decimal("1.25"), Decimal("1.25")) == Decimal("1.25")
    try:
        _resolve_stop_cutoff(Decimal("1"), Decimal("1.1"))
        raise AssertionError("mismatched cutoffs must be rejected")
    except ValueError:
        pass
    # Explicit decoded marker detector fixtures: a 3-frame flash and known 1 kHz pulse.
    hits = _detect_visual_transitions([16.0, 200.0, 200.0, 16.0, 16.0, 200.0],
                                      [Decimal(i) / 60 for i in range(6)])
    assert hits == [Decimal(1) / 60, Decimal(5) / 60]
    # A one-frame decoded luma dip within a single flash is not a second marker.
    bridged_flash = _detect_visual_transitions(
        [16.0, 200.0, 200.0, 200.0, 16.0, 200.0, 16.0, 16.0, 200.0],
        [Decimal(i) / 60 for i in range(9)])
    assert bridged_flash == [Decimal(1) / 60, Decimal(8) / 60]
    rate = 48000
    pcm = [0.04 * math.sin(2 * math.pi * 1000 * i / rate) if rate <= i < rate + rate // 10 else 0.0
           for i in range(rate * 2)]
    tone_hits = _detect_tones_in_mono(pcm, rate, Decimal(0))
    assert len(tone_hits) == 1 and abs(tone_hits[0] - Decimal(1)) <= Decimal("0.01")
    assert not _detect_tones_in_mono([0.0] * rate, rate, Decimal(0))
    low_200 = [0.10 * math.sin(2 * math.pi * 200 * i / rate) for i in range(rate // 5)]
    low_440 = [0.005 * math.sin(2 * math.pi * 440 * i / rate) for i in range(rate // 5)]
    assert not _detect_tones_in_mono(low_200, rate, Decimal(0))
    assert not _detect_tones_in_mono(low_440, rate, Decimal(0))
    # A lossy/quantized-style decoded marker retains its 1 kHz identity.
    decoded_style = [round(0.035 * math.sin(2 * math.pi * 1000 * i / rate) * 32767) / 32767
                     for i in range(rate // 10)]
    assert len(_detect_tones_in_mono(decoded_style, rate, Decimal(0))) == 1
    short_fragment = [0.04 * math.sin(2 * math.pi * 1000 * i / rate)
                      if i < rate // 100 else 0.0 for i in range(rate // 10)]
    assert not _detect_tones_in_mono(short_fragment, rate, Decimal(0))
    # An isolated 10 ms 1 kHz transient within the grouping window must not
    # pull the reported onset earlier than the following sustained marker.
    leading_transient = [0.04 * math.sin(2 * math.pi * 1000 * i / rate)
                         for i in range(rate // 100)]
    leading_transient.extend([0.0] * (2 * rate // 100))
    leading_transient.extend(0.04 * math.sin(2 * math.pi * 1000 * i / rate)
                             for i in range(rate // 10))
    leading_hits = _detect_tones_in_mono(leading_transient, rate, Decimal(0))
    assert len(leading_hits) == 1 and abs(leading_hits[0] - Decimal("0.03")) <= Decimal("0.01")
    fragmented = []
    for _ in range(3):
        fragmented.extend(0.04 * math.sin(2 * math.pi * 1000 * i / rate)
                          for i in range(rate * 3 // 100))
        fragmented.extend([0.0] * (rate // 100))
    assert len(_detect_tones_in_mono(fragmented, rate, Decimal(0))) == 1
    expected = [(11, Decimal("1")), (22, Decimal("3")), (33, Decimal("5"))]
    matched, missing, extra, ambiguous = _match_by_identity(
        expected, [Decimal("5.01"), Decimal("1.01")], Decimal("0.2"), Decimal("0.001"))
    assert matched == {11: Decimal("1.01"), 33: Decimal("5.01")} and missing == [22] and not extra and not ambiguous
    _, _, _, ambiguous = _match_by_identity(
        [(1, Decimal("1")), (2, Decimal("1"))], [Decimal("1")], Decimal("0.2"), Decimal("0.001"))
    assert ambiguous
    good_pairs = [{"signed_audio_minus_video_seconds": "0.02"}]
    bad_pairs = [{"signed_audio_minus_video_seconds": "0.041"}]
    assert _av_alignment_summary(good_pairs, Decimal("0.040"))["within_threshold"]
    assert not _av_alignment_summary(bad_pairs, Decimal("0.040"))["within_threshold"]
    normalized_visual = _qpc_ticks_to_media_seconds(25_000, 1000, 1000, Decimal(30_000_000))
    normalized_audio = _absolute_qpc_100ns_to_media_seconds(
        Decimal(250_000_000), 1000, 1000, Decimal(30_000_000))
    assert normalized_visual == normalized_audio == Decimal("21")
    assert _pause_aware_qpc_100ns_to_media_seconds(
        Decimal(19_000_000), 1000, 1000, Decimal(0), [(2000, 2400)]) == Decimal("0.9")
    assert _pause_aware_qpc_100ns_to_media_seconds(
        Decimal(22_000_000), 1000, 1000, Decimal(0), [(2000, 2400)]) is None
    assert _pause_aware_qpc_100ns_to_media_seconds(
        Decimal(25_000_000), 1000, 1000, Decimal(0), [(2000, 2400)]) == Decimal("1.1")
    assert _pause_aware_qpc_100ns_to_media_seconds(
        Decimal(25_000_000), 1000, 1000, Decimal(0), [(2000, None)]) is None
    assert _pause_aware_qpc_100ns_to_media_seconds(
        Decimal(31_000_000), 1000, 1000, Decimal(0),
        [(2000, 2400), (3000, 3200)]) is None
    assert _pause_aware_qpc_100ns_to_media_seconds(
        Decimal(35_000_000), 1000, 1000, Decimal(0),
        [(2000, 2400), (3000, 3200)]) == Decimal("1.9")
    try:
        _pause_aware_qpc_100ns_to_media_seconds(
            Decimal(35_000_000), 1000, 1000, Decimal(0),
            [(2000, None), (3000, 3200)])
        raise AssertionError("an open pause followed by another interval must be rejected")
    except ValueError:
        pass
    with tempfile.TemporaryDirectory() as tmp:
        events_file = Path(tmp) / "markers.log"
        events_file.write_text(
            "event=avsync_visual_marker marker_id=7 target_qpc=1000\n"
            "event=avsync_visual_paint marker_id=7 paint_completion_qpc=1010\n",
            encoding="utf-8")
        parsed = _events(events_file)
        assert [entry["event"] for entry in parsed] == ["avsync_visual_marker", "avsync_visual_paint"]
        diagnostics_file = Path(tmp) / "probe.diagnostics.json"
        diagnostics_file.write_text(json.dumps({"timing": {
            "clock_anchor_qpc": 1000, "clock_qpc_frequency": 1000,
            "media_origin_session_pts": 20, "media_stop_cutoff_pts": 60_000_000},
            "lifecycle": {"pause_intervals_qpc": [
                {"start_qpc": 2000, "end_qpc": 2400},
                {"start_qpc": 3000, "end_qpc": -1}]}}),
            encoding="utf-8")
        sidecar = _parse_diagnostics(diagnostics_file)
        assert sidecar["clock_anchor_qpc"] == 1000 and sidecar["media_stop_cutoff_pts"] == 60_000_000
        assert len(sidecar["lifecycle"]["pause_intervals_qpc"]) == 2
    print("adaptive verifier self-tests: 28/28 passed (packet integrity, strict per-stream PTS/DTS order, CFR/VFR stop boundaries, marker IDs, paint parsing, multiple/open-pause QPC, sidecar/QPC units, missing/ambiguous markers, AV threshold, tone frequency discrimination, duration and transient-resistant onset)")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("media", nargs="?", type=Path)
    parser.add_argument("--max-fps", type=int)
    parser.add_argument("--max-heartbeat-ms", type=int, default=500)
    parser.add_argument("--max-av-offset-ms", type=int, default=40,
                        help="maximum accepted absolute decoded-content A/V offset")
    parser.add_argument("--marker-match-window-ms", type=int, default=250,
                        help="maximum distance from source reference when assigning decoded marker IDs")
    parser.add_argument("--diagnostics", type=Path)
    parser.add_argument("--workload-events", type=Path)
    parser.add_argument("--stop-cutoff-seconds", type=Decimal,
                        help="independently recorded common media stop cutoff; does not enable marker analysis")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--ffprobe", default="ffprobe")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--skip-decode", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        run_self_tests(); return 0
    if (not args.media or not args.max_fps or args.max_fps <= 0 or args.max_heartbeat_ms <= 0 or
        args.max_av_offset_ms < 0 or args.marker_match_window_ms <= 0):
        parser.error("media, positive --max-fps, positive --max-heartbeat-ms, nonnegative --max-av-offset-ms, and positive --marker-match-window-ms are required")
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
        diag = _parse_diagnostics(args.diagnostics) if args.diagnostics else {}
        diagnostic_cutoff = (Decimal(diag["media_stop_cutoff_pts"]) / Decimal(10_000_000)
                             if diag else None)
        cutoff = _resolve_stop_cutoff(diagnostic_cutoff, args.stop_cutoff_seconds)
        mode = diag.get("recording", {}).get("mode", "") if diag else ""
        result = analyze(document, args.max_heartbeat_ms, args.max_fps, cutoff,
                         fixed_fps=(mode == "fixed_fps"))
        if args.diagnostics:
            marker_result = _marker_check(document, args.media, args.ffmpeg, diag, args.workload_events,
                                          args.max_fps, args.max_av_offset_ms, args.marker_match_window_ms)
            result["markers"] = marker_result
            result["valid"] = result["valid"] and marker_result["valid"]
    except (ValueError, KeyError, TypeError, json.JSONDecodeError, OSError) as exc:
        print(f"adaptive verification failed: {exc}", file=sys.stderr); return 1
    if not args.skip_decode:
        # vfr output mode prevents the null muxer from quantizing sparse sample
        # timestamps to its guessed CFR cadence during the decode-only check.
        decoded = subprocess.run([args.ffmpeg, "-v", "warning", "-xerror", "-i", str(args.media),
                                  "-fps_mode", "vfr", "-f", "null", "NUL"],
                                 check=False, capture_output=True, text=True)
        warnings = [line.strip() for line in decoded.stderr.splitlines() if line.strip()]
        timestamp_warnings = [line for line in warnings if re.search(
            r"(?:non[- ]?monoton|\b(?:pts|dts|timestamp)\b.*(?:invalid|error|backward|decreas)|(?:invalid|error|backward|decreas).*\b(?:pts|dts|timestamp)\b)",
            line, re.IGNORECASE)]
        result["full_decode_passed"] = decoded.returncode == 0
        result["ffmpeg_decode"] = {"exit_code": decoded.returncode,
                                   "fps_mode": "vfr",
                                   "warnings": warnings,
                                   "timestamp_warnings": timestamp_warnings}
        result["valid"] = result["valid"] and decoded.returncode == 0 and not timestamp_warnings
    print(json.dumps(result, indent=2))
    return 0 if result["valid"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
