import io
import unittest
from types import SimpleNamespace

from tools.youtube_worker.subtitles import words_to_cues, write_cues


class SubtitleTests(unittest.TestCase):
    def test_groups_words_with_absolute_offset_and_valid_srt(self):
        words = [SimpleNamespace(start_ts=0.2, end_ts=0.6, text="Hello"),
                 SimpleNamespace(start_ts=0.7, end_ts=1.0, text="world.")]
        cues = words_to_cues(words, offset=10.0, segment_duration=2.0)
        stream = io.StringIO()
        self.assertEqual(write_cues(stream, cues), 2)
        self.assertEqual(stream.getvalue(),
            "1\n00:00:10,200 --> 00:00:11,000\nHello world.\n\n")

    def test_rejects_invalid_or_overlapping_aligner_timing(self):
        words = [SimpleNamespace(start_ts=0.4, end_ts=0.8, text="one"),
                 SimpleNamespace(start_ts=0.5, end_ts=0.9, text="two")]
        with self.assertRaises(ValueError):
            words_to_cues(words, offset=0, segment_duration=1)

    def test_rejects_words_outside_the_segment(self):
        word = SimpleNamespace(start_ts=1.5, end_ts=2.1, text="late")
        with self.assertRaises(ValueError):
            words_to_cues([word], offset=0, segment_duration=2)


if __name__ == "__main__":
    unittest.main()
