"""Decode retained AAC and run the local English ASR worker."""

from __future__ import annotations

import argparse
import json
import math
import os
import shutil
import subprocess
import tempfile
from pathlib import Path


def build_audio_prepare_command(ffmpeg: str, audio_aac: Path, wav_path: Path) -> list[str]:
    return [ffmpeg, "-nostdin", "-hide_banner", "-loglevel", "error", "-y",
            "-i", str(audio_aac), "-vn", "-ac", "1", "-ar", "16000",
            "-c:a", "pcm_s16le", str(wav_path)]


def validate_transcript_document(document: object) -> bool:
    """Validate the exported JSON structure before publishing a job result."""
    if not isinstance(document, dict) or document.get("schema_version") != 1:
        return False
    if document.get("language") != "English" or not isinstance(document.get("transcript"), str):
        return False
    if document.get("sample_rate_hz") != 16000 or not isinstance(document.get("segments"), list):
        return False
    for index, segment in enumerate(document["segments"], start=1):
        if not isinstance(segment, dict) or segment.get("index") != index:
            return False
        if not isinstance(segment.get("text"), str) or not isinstance(segment.get("words"), list):
            return False
        start, end = segment.get("start_seconds"), segment.get("end_seconds")
        if (not isinstance(start, (int, float)) or isinstance(start, bool) or
                not isinstance(end, (int, float)) or isinstance(end, bool) or
                not math.isfinite(start) or not math.isfinite(end) or
                start < 0 or end <= start):
            return False
    return bool(document["segments"])


def publish_transcript_outputs(staged: dict[str, Path], finals: dict[str, Path]) -> None:
    """Publish validated files atomically; JSON is the final completion marker."""
    for kind in ("txt", "srt", "vtt"):
        source = staged.get(kind)
        target = finals[kind]
        if source is not None and source.is_file():
            os.replace(source, target)
        elif kind in ("srt", "vtt"):
            # A successful run without complete alignment must not leave stale captions.
            target.unlink(missing_ok=True)
    os.replace(staged["json"], finals["json"])


def main() -> int:
    parser = argparse.ArgumentParser(description="Prepare retained AAC and transcribe it locally")
    parser.add_argument("--audio-aac", required=True, type=Path)
    parser.add_argument("--model", type=Path, default=None)
    args = parser.parse_args()

    model = args.model or (Path(os.environ["SR_QWEN_ASR_MODEL"])
                           if os.environ.get("SR_QWEN_ASR_MODEL") else None)
    if model is None:
        print(json.dumps({"event": "error", "error": "model_path_not_configured"}), flush=True)
        return 2

    ffmpeg = os.environ.get("SR_ASR_FFMPEG") or shutil.which("ffmpeg")
    if not ffmpeg:
        print(json.dumps({"event": "error", "error": "ffmpeg_not_found"}), flush=True)
        return 2
    from .asr_worker import transcribe_wav

    base = args.audio_aac.with_suffix("")
    finals = {kind: Path(str(base) + f".{kind}") for kind in ("txt", "json", "srt", "vtt")}
    with tempfile.TemporaryDirectory(prefix=args.audio_aac.name + ".asr-",
                                     dir=args.audio_aac.parent) as temporary:
        temp = Path(temporary)
        wav_path = temp / "prepared.wav"
        staged = {kind: temp / f"transcript.{kind}" for kind in finals}
        prepared = subprocess.run(build_audio_prepare_command(ffmpeg, args.audio_aac, wav_path),
                                  check=False, capture_output=True, text=True)
        if prepared.returncode != 0 or not wav_path.is_file() or wav_path.stat().st_size <= 44:
            print(json.dumps({"event": "error", "error": "audio_prepare_failed",
                              "exit_code": prepared.returncode}), flush=True)
            return 3

        try:
            texts, timestamped = transcribe_wav(
                wav_path, model, language="English",
                srt_output=staged["srt"], vtt_output=staged["vtt"],
                txt_output=staged["txt"], json_output=staged["json"])
            document = json.loads(staged["json"].read_text(encoding="utf-8"))
            if not validate_transcript_document(document) or not staged["txt"].is_file():
                raise ValueError("transcript_output_schema_invalid")
            publish_transcript_outputs(staged, finals)
        except Exception as error:
            print(json.dumps({"event": "error", "error": "transcript_validation_or_publish_failed",
                              "detail": str(error)}, ensure_ascii=False), flush=True)
            return 4
        print(json.dumps({"event": "completed", "segments": len(texts),
                          "timestamped": timestamped, "txt_path": str(finals["txt"]),
                          "json_path": str(finals["json"])}, ensure_ascii=False), flush=True)
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
