"""Validated conversion of forced-aligned words to readable subtitle cues."""

from __future__ import annotations

from dataclasses import dataclass


@dataclass(frozen=True)
class WordTime:
    start: float
    end: float
    text: str


@dataclass(frozen=True)
class SubtitleCue:
    start: float
    end: float
    text: str


def words_to_cues(words, *, offset: float, segment_duration: float,
                  max_chars: int = 42, max_seconds: float = 5.0) -> list[SubtitleCue]:
    normalized: list[WordTime] = []
    previous_end = 0.0
    for word in words:
        item = WordTime(float(word.start_ts), float(word.end_ts), str(word.text).strip())
        if not item.text:
            continue
        if (item.start < 0 or item.end <= item.start or
                item.end > segment_duration + 0.02 or
                item.start + 0.08 < previous_end):
            raise ValueError("Aligner returned invalid, overlapping, or out-of-range word timing")
        normalized.append(item)
        previous_end = item.end

    cues: list[SubtitleCue] = []
    group: list[WordTime] = []
    for word in normalized:
        candidate = " ".join(w.text for w in [*group, word])
        duration = word.end - group[0].start if group else word.end - word.start
        if group and (len(candidate) > max_chars or duration > max_seconds):
            cues.append(SubtitleCue(offset + group[0].start,
                                    offset + group[-1].end,
                                    " ".join(w.text for w in group)))
            group = []
        group.append(word)
    if group:
        cues.append(SubtitleCue(offset + group[0].start, offset + group[-1].end,
                                " ".join(w.text for w in group)))
    return cues


def _srt_time(seconds: float) -> str:
    millis = max(0, round(seconds * 1000))
    hours, remainder = divmod(millis, 3_600_000)
    minutes, remainder = divmod(remainder, 60_000)
    secs, millis = divmod(remainder, 1000)
    return f"{hours:02}:{minutes:02}:{secs:02},{millis:03}"


def _vtt_time(seconds: float) -> str:
    return _srt_time(seconds).replace(",", ".")


def write_cues(stream, cues: list[SubtitleCue], first_index: int = 1) -> int:
    index = first_index
    for cue in cues:
        if cue.start < 0 or cue.end <= cue.start or not cue.text.strip():
            raise ValueError("Refusing to write invalid subtitle cue")
        stream.write(f"{index}\n{_srt_time(cue.start)} --> {_srt_time(cue.end)}\n")
        stream.write(cue.text.strip() + "\n\n")
        index += 1
    return index


def write_vtt(stream, cues: list[SubtitleCue]) -> None:
    stream.write("WEBVTT\n\n")
    for cue in cues:
        if cue.start < 0 or cue.end <= cue.start or not cue.text.strip():
            raise ValueError("Refusing to write invalid subtitle cue")
        stream.write(f"{_vtt_time(cue.start)} --> {_vtt_time(cue.end)}\n")
        stream.write(cue.text.strip() + "\n\n")
