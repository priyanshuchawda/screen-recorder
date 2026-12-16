"""Mockable YouTube Live and caption operations. No credentials are logged."""

from __future__ import annotations

from dataclasses import dataclass, field
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any


class YouTubeApiError(RuntimeError):
    """Safe user-facing API failure with secrets deliberately omitted."""


@dataclass(frozen=True)
class BroadcastSession:
    broadcast_id: str
    stream_id: str
    ingest_url: str
    # Never allow accidental logging through dataclass repr().
    stream_key: str = field(repr=False)
    watch_url: str


def _execute(request: Any) -> dict[str, Any]:
    try:
        return request.execute()
    except Exception as exc:
        reason = "YouTube API request failed"
        content = getattr(exc, "content", None)
        if content:
            try:
                import json
                body = json.loads(content.decode("utf-8", "replace"))
                errors = body.get("error", {}).get("errors", [])
                if errors and isinstance(errors[0].get("reason"), str):
                    reason = errors[0]["reason"]
            except Exception:
                pass
        raise YouTubeApiError(reason) from None


class YouTubeLiveClient:
    """Thin API wrapper; pass a fake discovery service in offline unit tests."""

    def __init__(self, service: Any):
        self._service = service

    def channel(self) -> dict[str, str] | None:
        response = _execute(self._service.channels().list(part="id,snippet", mine=True))
        items = response.get("items", [])
        if not items:
            return None
        item = items[0]
        return {"id": item.get("id", ""),
                "title": item.get("snippet", {}).get("title", "")}

    def create_broadcast(
        self, *, title: str, description: str = "", privacy: str = "private",
        resolution: str = "1080p", frame_rate: str = "30fps",
    ) -> BroadcastSession:
        if privacy != "private":
            raise ValueError("ScreenRecorder only creates private broadcasts")
        if not title.strip():
            raise ValueError("A video title is required")
        start_time = (datetime.now(timezone.utc) + timedelta(minutes=2))
        start_time = start_time.replace(microsecond=0).isoformat().replace("+00:00", "Z")
        broadcast = _execute(self._service.liveBroadcasts().insert(
            part="snippet,status,contentDetails",
            body={"snippet": {"title": title.strip(), "description": description,
                              "scheduledStartTime": start_time},
                  "status": {"privacyStatus": privacy, "selfDeclaredMadeForKids": False},
                  "contentDetails": {"enableAutoStart": False, "enableAutoStop": False,
                                      "enableDvr": True, "recordFromStart": True,
                                      "latencyPreference": "normal",
                                      "monitorStream": {"enableMonitorStream": True}}},
        ))
        broadcast_id = broadcast.get("id", "")
        if not broadcast_id:
            raise YouTubeApiError("YouTube did not return a broadcast ID")
        actual_privacy = broadcast.get("status", {}).get("privacyStatus")
        if actual_privacy != "private":
            # Fail closed: never connect the encoder unless YouTube confirms
            # that the event itself is private.
            try:
                _execute(self._service.liveBroadcasts().delete(id=broadcast_id))
            except Exception:
                pass
            raise YouTubeApiError("YouTube did not confirm private broadcast visibility")
        stream_id = ""
        try:
            stream = _execute(self._service.liveStreams().insert(
                part="snippet,cdn,contentDetails,status",
                body={"snippet": {"title": f"{title.strip()} stream"},
                      "cdn": {"frameRate": frame_rate, "resolution": resolution,
                              "ingestionType": "rtmp"},
                      "contentDetails": {"isReusable": True}},
            ))
            stream_id = stream.get("id", "")
            ingestion = stream.get("cdn", {}).get("ingestionInfo", {})
            # The cleartext RTMP endpoint is deliberately never used.
            ingest = ingestion.get("rtmpsIngestionAddress", "")
            key = ingestion.get("streamName", "")
            if not stream_id or not ingest.startswith("rtmps://") or not key:
                raise YouTubeApiError("YouTube did not return a secure RTMPS configuration")
            _execute(self._service.liveBroadcasts().bind(
                part="id,contentDetails,status", id=broadcast_id, streamId=stream_id))
        except Exception:
            if stream_id:
                try:
                    _execute(self._service.liveStreams().delete(id=stream_id))
                except Exception:
                    pass
            try:
                _execute(self._service.liveBroadcasts().delete(id=broadcast_id))
            except Exception:
                pass
            raise
        return BroadcastSession(broadcast_id, stream_id, ingest, key,
                                f"https://www.youtube.com/watch?v={broadcast_id}")

    def stream_active(self, stream_id: str) -> bool:
        response = _execute(self._service.liveStreams().list(part="status", id=stream_id))
        items = response.get("items", [])
        return bool(items and items[0].get("status", {}).get("streamStatus") == "active")

    def broadcast_status(self, broadcast_id: str) -> str:
        response = _execute(self._service.liveBroadcasts().list(
            part="status", id=broadcast_id))
        items = response.get("items", [])
        return items[0].get("status", {}).get("lifeCycleStatus", "") if items else ""

    def transition(self, broadcast_id: str, status: str) -> dict[str, Any]:
        if status not in {"live", "complete", "testing"}:
            raise ValueError("Unsupported broadcast transition")
        return _execute(self._service.liveBroadcasts().transition(
            part="id,status", id=broadcast_id, broadcastStatus=status))

    def delete_broadcast(self, broadcast_id: str) -> None:
        _execute(self._service.liveBroadcasts().delete(id=broadcast_id))

    def delete_stream(self, stream_id: str) -> None:
        _execute(self._service.liveStreams().delete(id=stream_id))

    def upload_captions(self, video_id: str, subtitle_file: Path, language: str,
                        name: str = "ScreenRecorder subtitles") -> str:
        if subtitle_file.suffix.lower() not in {".srt", ".vtt"}:
            raise ValueError("Captions must be a timed SRT or WebVTT file")
        validate_timed_subtitle(subtitle_file)
        from googleapiclient.http import MediaFileUpload
        uploaded = _execute(self._service.captions().insert(
            part="snippet",
            body={"snippet": {"videoId": video_id, "language": language,
                              "name": name, "isDraft": False}},
            media_body=MediaFileUpload(str(subtitle_file),
                                       mimetype="application/octet-stream", resumable=True)))
        caption_id = uploaded.get("id", "")
        if not caption_id:
            raise YouTubeApiError("YouTube did not return a caption track ID")
        return caption_id


def validate_timed_subtitle(path: Path) -> None:
    """Fail closed on absent/untimed captions; never invent transcript timing."""
    import re
    content = path.read_text(encoding="utf-8-sig")
    if path.suffix.lower() == ".vtt":
        if not content.lstrip().startswith("WEBVTT"):
            raise ValueError("WebVTT is missing its WEBVTT header")
        pattern = re.compile(r"^(\d{2}:\d{2}:\d{2}\.\d{3})\s+-->\s+"
                             r"(\d{2}:\d{2}:\d{2}\.\d{3})(?:\s+.*)?$")
        separator = "."
        blocks = content.lstrip()[6:].split("\n\n")
    else:
        pattern = re.compile(r"^(\d{2}:\d{2}:\d{2},\d{3})\s+-->\s+"
                             r"(\d{2}:\d{2}:\d{2},\d{3})$")
        separator = ","
        blocks = content.split("\n\n")

    def milliseconds(value: str) -> int:
        hours, minutes, seconds = value.replace(separator, ".").split(":")
        whole_seconds, millis = seconds.split(".")
        if int(minutes) >= 60 or int(whole_seconds) >= 60:
            raise ValueError("Subtitle timestamp has an invalid minute or second field")
        return ((int(hours) * 60 + int(minutes)) * 60 + int(whole_seconds)) * 1000 + int(millis)

    previous_end = -1
    cues = 0
    for block in blocks:
        lines = [line.strip() for line in block.splitlines() if line.strip()]
        if not lines or (path.suffix.lower() == ".vtt" and
                         (lines[0].startswith(("NOTE", "STYLE", "REGION")))):
            continue
        time_line_index = next((i for i, line in enumerate(lines)
                                if "-->" in line), None)
        if time_line_index is None or time_line_index + 1 >= len(lines):
            continue
        match = pattern.fullmatch(lines[time_line_index])
        if not match:
            raise ValueError("Subtitle cue has an invalid timestamp")
        start, end = map(milliseconds, match.groups())
        if start < previous_end or end <= start:
            raise ValueError("Subtitle cues must have positive, ordered, non-overlapping times")
        if not lines[time_line_index + 1:]:
            raise ValueError("Subtitle cue has no text")
        previous_end = end
        cues += 1
    if not cues:
        raise ValueError(f"{path.suffix[1:].upper()} has no valid timed cue")
