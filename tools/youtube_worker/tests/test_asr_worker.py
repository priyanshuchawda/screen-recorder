import tempfile
import unittest
from pathlib import Path

from tools.youtube_worker.asr_worker import _aligner_language, _is_genai_aligner_bundle


class AsrWorkerTests(unittest.TestCase):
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


if __name__ == "__main__":
    unittest.main()
