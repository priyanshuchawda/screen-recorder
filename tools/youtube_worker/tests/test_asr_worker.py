import json
import tempfile
import unittest
from pathlib import Path

from tools.youtube_worker.asr_worker import (
    _aligner_language,
    _is_genai_aligner_bundle,
    write_transcript_exports,
)
from tools.youtube_worker.postprocess_worker import build_audio_prepare_command
from tools.youtube_worker.subtitles import SubtitleCue, write_vtt


class AsrWorkerTests(unittest.TestCase):
    def test_postprocess_command_prepares_mono_16khz_pcm_with_spaced_paths(self):
        command = build_audio_prepare_command(
            r"C:\Program Files\FFmpeg\ffmpeg.exe",
            Path(r"C:\Recordings\Lecture 1.asr.aac"),
            Path(r"C:\Recordings\Lecture 1.asr.wav"),
        )
        self.assertEqual(command[0], r"C:\Program Files\FFmpeg\ffmpeg.exe")
        self.assertIn("16000", command)
        self.assertIn("1", command)
        self.assertEqual(command[-1], r"C:\Recordings\Lecture 1.asr.wav")

    def test_language_names_and_codes_map_to_aligner_languages(self):
        self.assertEqual(_aligner_language("English"), "English")
        self.assertEqual(_aligner_language("en"), "English")
        self.assertIsNone(_aligner_language("Hindi"))

    def test_rejects_generic_single_graph_as_forced_aligner_bundle(self):
        with tempfile.TemporaryDirectory() as directory:
            model_dir = Path(directory)
            for name in ("config.json", "model.xml", "model.bin"):
                (model_dir / name).touch()
            self.assertFalse(_is_genai_aligner_bundle(model_dir))

    def test_accepts_split_openvino_genai_aligner_bundle(self):
        with tempfile.TemporaryDirectory() as directory:
            model_dir = Path(directory)
            for name in ("config.json", "openvino_audio_encoder_model.xml",
                         "openvino_text_embeddings_model.xml",
                         "openvino_language_model.xml"):
                (model_dir / name).touch()
            self.assertTrue(_is_genai_aligner_bundle(model_dir))

    def test_transcript_exports_are_utf8_and_include_timeline_metadata(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            text_path = root / "lecture.txt"
            json_path = root / "lecture.json"
            write_transcript_exports(
                text_path=text_path,
                json_path=json_path,
                segments=[{"index": 1, "start_seconds": 0.0, "end_seconds": 2.0,
                           "language": "English", "text": "GPU encoding works.", "words": []}],
                transcript="GPU encoding works.",
                audio_path=root / "lecture.wav",
                language="English",
            )
            self.assertEqual(text_path.read_text(encoding="utf-8"), "GPU encoding works.\n")
            document = json.loads(json_path.read_text(encoding="utf-8"))
            self.assertEqual(document["schema_version"], 1)
            self.assertEqual(document["language"], "English")
            self.assertEqual(document["segments"][0]["start_seconds"], 0.0)
            self.assertEqual(list(root.glob("*.partial")), [])

    def test_vtt_export_uses_webvtt_header_and_valid_millisecond_format(self):
        with tempfile.TemporaryFile(mode="w+", encoding="utf-8", newline="\n") as output:
            write_vtt(output, [SubtitleCue(1.25, 2.5, "Readable lecture text")])
            output.seek(0)
            self.assertEqual(output.read(),
                "WEBVTT\n\n00:00:01.250 --> 00:00:02.500\nReadable lecture text\n\n")


if __name__ == "__main__":
    unittest.main()
