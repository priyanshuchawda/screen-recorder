"""Local OpenVINO Qwen3-ASR runner using the user's existing FP16 IR model."""

from __future__ import annotations

import argparse
import json
import os
import signal
import tempfile
import time
import wave
from pathlib import Path

from .subtitles import words_to_cues, write_cues, write_vtt

SAMPLE_RATE = 16_000
DEFAULT_SEGMENT_SECONDS = 120
DEFAULT_ALIGNER = Path(os.environ.get("SR_QWEN_FORCED_ALIGNER",
    r"C:\Tools\models\asr\Qwen3-ForcedAligner-Q4-ONNX\onnx\openvino-fp16"))
ALIGNER_LANGUAGES = {
    "zh": "Chinese", "chinese": "Chinese", "yue": "Cantonese", "cantonese": "Cantonese",
    "en": "English", "english": "English", "de": "German", "german": "German",
    "es": "Spanish", "spanish": "Spanish", "fr": "French", "french": "French",
    "it": "Italian", "italian": "Italian", "pt": "Portuguese", "portuguese": "Portuguese",
    "ru": "Russian", "russian": "Russian",
}
_cancelled = False


def _is_genai_aligner_bundle(path: Path) -> bool:
    """GenAI's Qwen aligner needs its split OpenVINO export plus config."""
    return all((path / name).is_file() for name in (
        "config.json", "openvino_audio_encoder_model.xml",
        "openvino_text_embeddings_model.xml", "openvino_language_model.xml"))


def _aligner_language(language: str) -> str | None:
    return ALIGNER_LANGUAGES.get(language.strip().lower())


def _emit(event: str, **fields) -> None:
    print(json.dumps({"event": event, **fields}, ensure_ascii=False), flush=True)


def _cancel(_signum, _frame) -> None:
    global _cancelled
    _cancelled = True


def _atomic_write(path: Path, writer) -> None:
    """Replace an export only after a complete UTF-8 file has been written."""
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary: Path | None = None
    try:
        with tempfile.NamedTemporaryFile(
                "w", encoding="utf-8", newline="\n", dir=path.parent,
                prefix=path.name + ".", suffix=".partial", delete=False) as output:
            temporary = Path(output.name)
            writer(output)
            output.flush()
            os.fsync(output.fileno())
        temporary.replace(path)
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)


def write_transcript_exports(*, text_path: Path, json_path: Path,
                             segments: list[dict], transcript: str,
                             audio_path: Path, language: str) -> None:
    """Atomically write plain text and structured transcript metadata."""
    _atomic_write(text_path, lambda output: output.write(transcript.rstrip() + "\n"))
    document = {
        "schema_version": 1,
        "source_audio": str(audio_path),
        "sample_rate_hz": SAMPLE_RATE,
        "language": language,
        "segments": segments,
        "transcript": transcript,
    }

    def write_json(output) -> None:
        json.dump(document, output, ensure_ascii=False, indent=2)
        output.write("\n")

    _atomic_write(json_path, write_json)


def transcribe_wav(audio_path: Path, model_path: Path, *, language: str | None = None,
                   segment_seconds: int = DEFAULT_SEGMENT_SECONDS,
                   aligner_path: Path | None = DEFAULT_ALIGNER,
                   srt_output: Path | None = None,
                   vtt_output: Path | None = None,
                   txt_output: Path | None = None,
                   json_output: Path | None = None) -> tuple[list[str], bool]:
    """Transcribe bounded WAV chunks; use the local forced aligner when supported."""
    global _cancelled
    _cancelled = False
    import numpy as np
    import openvino as ov
    import openvino_genai as genai

    if segment_seconds < 10 or segment_seconds > 120:
        raise ValueError("ASR segment duration must be between 10 and 120 seconds")
    if not model_path.is_dir():
        raise FileNotFoundError(f"Qwen3-ASR model directory is missing: {model_path}")
    aligner = None
    if aligner_path and _is_genai_aligner_bundle(aligner_path):
        _emit("aligner_loading", model=str(aligner_path), device="CPU")
        aligner = genai.ASRForcedAligner(str(aligner_path), "CPU",
            PERFORMANCE_HINT="LATENCY", NUM_STREAMS="1",
            CACHE_DIR=os.environ.get("SR_OPENVINO_ALIGNER_CACHE_DIR",
                str(Path.home() / ".cache" / "screen-recorder" / "qwen3-aligner")))
        _emit("aligner_loaded", device="CPU")
    elif aligner_path:
        _emit("aligner_unavailable",
              reason="Installed forced-aligner files are not a compatible OpenVINO GenAI split export; timed captions are disabled")
    srt_partial = srt_output.with_suffix(srt_output.suffix + ".partial") if srt_output else None
    if srt_partial:
        srt_partial.parent.mkdir(parents=True, exist_ok=True)
        srt_partial.unlink(missing_ok=True)
    timestamped_all = aligner is not None
    srt_index = 1
    all_cues = []
    segment_records: list[dict] = []
    try:
        with wave.open(str(audio_path), "rb") as wav:
            if wav.getnchannels() != 1 or wav.getframerate() != SAMPLE_RATE or wav.getsampwidth() != 2:
                raise ValueError("ASR input WAV must be mono, 16 kHz, signed PCM16")
            total_frames = wav.getnframes()
            if total_frames <= 0:
                raise ValueError("ASR input WAV is empty")
            config = {
                "INFERENCE_PRECISION_HINT": ov.Type.f16,
                "PERFORMANCE_HINT": "LATENCY",
                "NUM_STREAMS": "1",
                "KV_CACHE_PRECISION": ov.Type.f16,
                "CACHE_DIR": os.environ.get("SR_OPENVINO_CACHE_DIR",
                    str(Path.home() / ".cache" / "screen-recorder" / "qwen3-asr")),
            }
            _emit("model_loading", model=str(model_path), device="GPU",
                  openvino=ov.__version__, openvino_genai=genai.__version__)
            pipeline = genai.ASRPipeline(str(model_path), "GPU", **config)
            _emit("model_loaded", device=ov.Core().get_property("GPU", "FULL_DEVICE_NAME"))
            segment_frames = segment_seconds * SAMPLE_RATE
            transcripts: list[str] = []
            completed_frames = 0
            segment_index = 0
            while completed_frames < total_frames and not _cancelled:
                frames = min(segment_frames, total_frames - completed_frames)
                raw = wav.readframes(frames)
                audio = np.frombuffer(raw, dtype="<i2").astype(np.float32) / 32768.0
                start = time.perf_counter()
                result = pipeline.generate(audio) if language in (None, "auto") else \
                    pipeline.generate(audio, language=language)
                texts = list(result.texts)
                text = texts[0] if texts else ""
                transcripts.append(text)
                detected = result.languages[0] if getattr(result, "languages", None) else ""
                words = []
                align_language = _aligner_language(str(detected))
                if aligner is not None and align_language and text:
                    words = aligner.align(audio, text, language=align_language.lower())
                else:
                    timestamped_all = False
                if not words:
                    timestamped_all = False
                segment_start = completed_frames / SAMPLE_RATE
                if words:
                    cues = words_to_cues(words, offset=segment_start,
                                         segment_duration=frames / SAMPLE_RATE)
                    all_cues.extend(cues)
                    if srt_partial:
                        with srt_partial.open("a", encoding="utf-8", newline="\n") as output:
                            srt_index = write_cues(output, cues, srt_index)
                segment_records.append({
                    "index": segment_index + 1,
                    "start_seconds": segment_start,
                    "end_seconds": segment_start + frames / SAMPLE_RATE,
                    "language": str(detected),
                    "text": text,
                    "words": [{"start_seconds": segment_start + float(w.start_ts),
                               "end_seconds": segment_start + float(w.end_ts),
                               "text": str(w.text)} for w in words],
                })
                completed_frames += frames
                segment_index += 1
                _emit("segment_completed", segment=segment_index,
                      progress=completed_frames / total_frames,
                      seconds=frames / SAMPLE_RATE,
                      inference_seconds=time.perf_counter() - start,
                      language=detected, timestamped=bool(words), text=text,
                      words=[{"start": segment_start + float(w.start_ts),
                              "end": segment_start + float(w.end_ts),
                              "text": str(w.text)} for w in words])
        if _cancelled:
            if srt_partial:
                srt_partial.unlink(missing_ok=True)
            _emit("cancelled", completed_segments=segment_index)
            return transcripts, False
        if srt_partial:
            if timestamped_all and srt_index > 1:
                srt_partial.replace(srt_output)
            else:
                srt_partial.unlink(missing_ok=True)
        transcript = "\n".join(transcripts)
        if txt_output is not None and json_output is not None:
            write_transcript_exports(text_path=txt_output, json_path=json_output,
                segments=segment_records, transcript=transcript,
                audio_path=audio_path, language=language or "auto")
        if timestamped_all and all_cues:
            if vtt_output is not None:
                _atomic_write(vtt_output, lambda output: write_vtt(output, all_cues))
            if srt_output is not None and srt_partial is None:
                _atomic_write(srt_output, lambda output: write_cues(output, all_cues))
        return transcripts, timestamped_all
    except Exception:
      if srt_partial:
          srt_partial.unlink(missing_ok=True)
      raise


def main() -> int:
    parser = argparse.ArgumentParser(description="Run local Qwen3-ASR on a prepared WAV")
    parser.add_argument("--audio-wav", type=Path, required=True)
    parser.add_argument("--model", type=Path, default=Path(os.environ.get(
        "SR_QWEN_ASR_MODEL", r"C:\Tools\models\asr\Qwen3-ASR-1.7B-FP16-OV")))
    parser.add_argument("--language", default="English",
                        help="ASR language; defaults to English for lecture transcription")
    parser.add_argument("--segment-seconds", type=int, default=DEFAULT_SEGMENT_SECONDS)
    parser.add_argument("--aligner-model", type=Path, default=DEFAULT_ALIGNER)
    parser.add_argument("--no-timestamps", action="store_true",
                        help="Skip forced alignment even when the local aligner is installed")
    parser.add_argument("--srt-output", type=Path,
                        help="Write an SRT only when every segment gets valid supported-language timings")
    parser.add_argument("--vtt-output", type=Path,
                        help="Write WebVTT only when every segment gets valid supported-language timings")
    parser.add_argument("--txt-output", type=Path,
                        help="Plain-text transcript path (defaults beside the input WAV)")
    parser.add_argument("--json-output", type=Path,
                        help="Structured transcript path (defaults beside the input WAV)")
    args = parser.parse_args()
    if args.txt_output is None:
        args.txt_output = args.audio_wav.with_suffix(".txt")
    if args.json_output is None:
        args.json_output = args.audio_wav.with_suffix(".json")
    if args.srt_output is None and not args.no_timestamps:
        args.srt_output = args.audio_wav.with_suffix(".srt")
    if args.vtt_output is None and not args.no_timestamps:
        args.vtt_output = args.audio_wav.with_suffix(".vtt")
    signal.signal(signal.SIGINT, _cancel)
    signal.signal(signal.SIGTERM, _cancel)
    try:
        _emit("started", audio=str(args.audio_wav))
        texts, timestamped = transcribe_wav(args.audio_wav, args.model,
            language=args.language, segment_seconds=args.segment_seconds,
            aligner_path=None if args.no_timestamps else args.aligner_model,
            srt_output=args.srt_output, vtt_output=args.vtt_output,
            txt_output=args.txt_output, json_output=args.json_output)
        if _cancelled:
            return 130
        _emit("completed", segments=len(texts), timestamped=timestamped,
              srt_path=str(args.srt_output) if timestamped and args.srt_output else None,
              vtt_path=str(args.vtt_output) if timestamped and args.vtt_output else None,
              txt_path=str(args.txt_output), json_path=str(args.json_output),
              transcript="\n".join(texts))
        return 0
    except Exception as exc:
        _emit("error", error=type(exc).__name__,
              message="Local transcription failed; consult sanitized application logs.")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
