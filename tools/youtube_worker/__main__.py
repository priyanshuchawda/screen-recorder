from __future__ import annotations

import argparse
import json
import os
from datetime import datetime
import time
from pathlib import Path

from .oauth import connect, disconnect, load_credentials, token_path
from .oauth import protect, unprotect
from .youtube_api import YouTubeApiError, YouTubeLiveClient


def _service():
    from googleapiclient.discovery import build
    return build("youtube", "v3", credentials=load_credentials(), cache_discovery=False)


def _session_file() -> Path:
    return token_path().with_name("broadcast.dpapi")


def _read_session() -> dict:
    path = _session_file()
    if not path.exists():
        raise FileNotFoundError("No unfinished ScreenRecorder broadcast session exists")
    return json.loads(unprotect(path.read_bytes()))


def _start_live(api: YouTubeLiveClient, session: dict) -> str:
    """Follow YouTube's testing -> live lifecycle and verify each transition."""
    api.transition(session["broadcast_id"], "testing")
    state = ""
    for _ in range(60):
        state = api.broadcast_status(session["broadcast_id"])
        if state == "testing":
            break
        if state in {"complete", "revoked", "error"}:
            raise RuntimeError("YouTube ended the broadcast during its testing transition")
        time.sleep(1)
    if state != "testing":
        raise RuntimeError("YouTube testing transition did not finish within one minute")

    api.transition(session["broadcast_id"], "live")
    for _ in range(60):
        state = api.broadcast_status(session["broadcast_id"])
        if state == "live":
            return state
        if state in {"complete", "revoked", "error"}:
            raise RuntimeError("YouTube ended the broadcast during its live transition")
        time.sleep(1)
    raise RuntimeError("YouTube live transition did not finish within one minute")


def main() -> int:
    parser = argparse.ArgumentParser(description="ScreenRecorder YouTube account helper")
    sub = parser.add_subparsers(dest="command", required=True)
    connect_cmd = sub.add_parser("connect")
    connect_cmd.add_argument("--client-file", type=Path,
        default=Path(os.environ["SR_GOOGLE_OAUTH_CLIENT_FILE"])
        if os.environ.get("SR_GOOGLE_OAUTH_CLIENT_FILE") else None)
    sub.add_parser("disconnect")
    sub.add_parser("status")
    create = sub.add_parser("create-broadcast")
    create.add_argument("--title", required=True)
    create.add_argument("--description", default="")
    create.add_argument("--privacy", choices=("private",), default="private")
    create.add_argument("--resolution", choices=("360p", "480p", "720p", "1080p"), default="720p")
    create.add_argument("--frame-rate", choices=("30fps", "60fps"), default="30fps")
    prepare = sub.add_parser("prepare-broadcast")
    prepare.add_argument("--resolution", choices=("360p", "480p", "720p", "1080p"), default="1080p")
    prepare.add_argument("--frame-rate", choices=("30fps", "60fps"), default="30fps")
    sub.add_parser("stream-active")
    sub.add_parser("go-live")
    sub.add_parser("complete-broadcast")
    sub.add_parser("cancel-broadcast")
    captions = sub.add_parser("upload-captions")
    captions.add_argument("--video-id", required=True)
    captions.add_argument("--subtitle-file", required=True, type=Path)
    captions.add_argument("--language", required=True)
    args = parser.parse_args()
    try:
        if args.command == "connect":
            if args.client_file is None:
                raise ValueError("Set SR_GOOGLE_OAUTH_CLIENT_FILE to your desktop OAuth client JSON")
            result = connect(args.client_file)
        elif args.command == "disconnect":
            disconnect()
            _session_file().unlink(missing_ok=True)
            result = {"connected": False}
        else:
            api = YouTubeLiveClient(_service())
            if args.command == "status":
                result = {"connected": True, "channel": api.channel()}
            elif args.command == "create-broadcast":
                if _session_file().exists():
                    raise RuntimeError("Finish or complete the existing broadcast before creating another")
                session = api.create_broadcast(title=args.title, description=args.description,
                    privacy=args.privacy, resolution=args.resolution, frame_rate=args.frame_rate)
                _session_file().write_bytes(protect(json.dumps({
                    "broadcast_id": session.broadcast_id, "stream_id": session.stream_id,
                    "ingest_url": session.ingest_url, "stream_key": session.stream_key,
                    "watch_url": session.watch_url,
                }).encode("utf-8")))
                result = {"broadcast_id": session.broadcast_id,
                          "stream_id": session.stream_id, "watch_url": session.watch_url,
                          "privacy": "private", "stream_key_stored_with_dpapi": True}
            elif args.command == "prepare-broadcast":
                if _session_file().exists():
                    raise RuntimeError("Finish or cancel the existing broadcast before creating another")
                title = "ScreenRecorder " + datetime.now().strftime("%Y-%m-%d %H:%M")
                session = api.create_broadcast(title=title, privacy="private",
                    resolution=args.resolution, frame_rate=args.frame_rate)
                _session_file().write_bytes(protect(json.dumps({
                    "broadcast_id": session.broadcast_id, "stream_id": session.stream_id,
                    "ingest_url": session.ingest_url, "stream_key": session.stream_key,
                    "watch_url": session.watch_url,
                }).encode("utf-8")))
                # This command is called only by the desktop process with stdout
                # connected to a private pipe. Never log this value.
                print(session.ingest_url.rstrip("/") + "/" + session.stream_key)
                return 0
            elif args.command == "stream-active":
                session = _read_session()
                result = {"stream_active": api.stream_active(session["stream_id"])}
            elif args.command == "go-live":
                session = _read_session()
                if not api.stream_active(session["stream_id"]):
                    raise RuntimeError("YouTube has not reported the bound stream active yet")
                status = _start_live(api, session)
                result = {"broadcast_id": session["broadcast_id"],
                          "status": status}
            elif args.command == "complete-broadcast":
                session = _read_session()
                state = api.broadcast_status(session["broadcast_id"])
                if state != "complete":
                    api.transition(session["broadcast_id"], "complete")
                    for _ in range(60):
                        state = api.broadcast_status(session["broadcast_id"])
                        if state == "complete":
                            break
                        time.sleep(1)
                if state != "complete":
                    raise RuntimeError("YouTube did not confirm broadcast completion")
                _session_file().unlink(missing_ok=True)
                result = {"broadcast_id": session["broadcast_id"],
                          "status": state}
            elif args.command == "cancel-broadcast":
                session = _read_session()
                state = api.broadcast_status(session["broadcast_id"])
                if state in {"testing", "testStarting", "live", "liveStarting"}:
                    api.transition(session["broadcast_id"], "complete")
                    for _ in range(60):
                        state = api.broadcast_status(session["broadcast_id"])
                        if state == "complete":
                            break
                        time.sleep(1)
                    if state != "complete":
                        raise RuntimeError("YouTube did not confirm cancellation")
                else:
                    api.delete_broadcast(session["broadcast_id"])
                api.delete_stream(session["stream_id"])
                _session_file().unlink(missing_ok=True)
                result = {"broadcast_id": session["broadcast_id"], "cancelled": True}
            elif args.command == "upload-captions":
                caption_id = api.upload_captions(args.video_id, args.subtitle_file, args.language)
                result = {"caption_id": caption_id, "video_id": args.video_id}
            else:
                raise ValueError("Unknown command")
        print(json.dumps({"ok": True, **result}, ensure_ascii=False))
        return 0
    except Exception as exc:
        # Third-party exception text may contain authorization details.
        safe_message = str(exc) if isinstance(exc, YouTubeApiError) else \
            "YouTube account operation failed; check local app status."
        print(json.dumps({"ok": False, "error": type(exc).__name__,
                          "message": safe_message}))
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
