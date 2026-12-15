"""Decode retained AAC and run the local English ASR worker."""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
from pathlib import Path


def build_audio_prepare_command(ffmpeg: str, audio_aac: Path, wav_path: Path) -> list[str]:
    return [ffmpeg, "-nostdin", "-hide_banner", "-loglevel", "error", "-y",
            "-i", str(audio_aac), "-vn", "-ac", "1", "-ar", "16000",
            "-c:a", "pcm_s16le", str(wav_path)]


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
    wav_path = args.audio_aac.with_suffix(".wav")
    command = build_audio_prepare_command(ffmpeg, args.audio_aac, wav_path)
    prepared = subprocess.run(command, check=False, capture_output=True, text=True)
    if prepared.returncode != 0 or not wav_path.is_file() or wav_path.stat().st_size <= 44:
        print(json.dumps({"event": "error", "error": "audio_prepare_failed",
                          "exit_code": prepared.returncode}), flush=True)
        return 3

    from .asr_worker import transcribe_wav

    base = args.audio_aac.with_suffix("")
    txt_path = Path(str(base) + ".txt")
    json_path = Path(str(base) + ".json")
    srt_path = Path(str(base) + ".srt")
    vtt_path = Path(str(base) + ".vtt")
    succeeded = False
    try:
        texts, timestamped = transcribe_wav(
            wav_path,
            model,
            language="English",
            srt_output=srt_path,
            vtt_output=vtt_path,
            txt_output=txt_path,
            json_output=json_path,
        )
        print(json.dumps({"event": "completed", "segments": len(texts),
                          "timestamped": timestamped, "txt_path": str(txt_path),
                          "json_path": str(json_path)}, ensure_ascii=False),
              flush=True)
        succeeded = True
        return 0
    finally:
        if succeeded and os.environ.get("SR_ASR_KEEP_PREPARED_WAV") != "1":
            wav_path.unlink(missing_ok=True)


if __name__ == "__main__":
    raise SystemExit(main())
