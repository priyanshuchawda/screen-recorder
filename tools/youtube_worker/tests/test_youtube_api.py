import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock

from tools.youtube_worker.youtube_api import YouTubeLiveClient, validate_timed_subtitle


class Request:
    def __init__(self, value):
        self.value = value

    def execute(self):
        return self.value


class YouTubeApiTests(unittest.TestCase):
    def setUp(self):
        self.service = Mock()
        self.api = YouTubeLiveClient(self.service)

    def test_create_private_unlisted_broadcast_binds_stream_and_keeps_key_private(self):
        broadcasts = self.service.liveBroadcasts.return_value
        streams = self.service.liveStreams.return_value
        broadcasts.insert.return_value = Request({"id": "broadcast-1"})
        streams.insert.return_value = Request({
            "id": "stream-1", "cdn": {"ingestionInfo": {
                "ingestionAddress": "rtmp://example.invalid/live2",
                "rtmpsIngestionAddress": "rtmps://example.invalid/live2",
                "streamName": "SECRET"}}})
        broadcasts.bind.return_value = Request({"id": "broadcast-1"})

        result = self.api.create_broadcast(title="Test", privacy="unlisted")

        self.assertEqual(result.broadcast_id, "broadcast-1")
        self.assertEqual(result.stream_key, "SECRET")
        self.assertTrue(result.ingest_url.startswith("rtmps://"))
        self.assertEqual(result.watch_url, "https://www.youtube.com/watch?v=broadcast-1")
        broadcasts.bind.assert_called_once()
        body = broadcasts.insert.call_args.kwargs["body"]
        self.assertEqual(body["status"]["privacyStatus"], "unlisted")
        self.assertFalse(body["contentDetails"]["enableAutoStart"])

    def test_stream_live_only_after_youtube_reports_active(self):
        streams = self.service.liveStreams.return_value
        streams.list.return_value = Request({"items": [{"status": {"streamStatus": "ready"}}]})
        self.assertFalse(self.api.stream_active("stream-1"))
        streams.list.return_value = Request({"items": [{"status": {"streamStatus": "active"}}]})
        self.assertTrue(self.api.stream_active("stream-1"))

    def test_rejects_public_default_or_invalid_privacy(self):
        with self.assertRaises(ValueError):
            self.api.create_broadcast(title="test", privacy="everyone")
        self.service.liveBroadcasts.return_value.insert.assert_not_called()

    def test_caption_validator_requires_real_timing(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "captions.srt"
            path.write_text("1\nHello world\n", encoding="utf-8")
            with self.assertRaises(ValueError):
                validate_timed_subtitle(path)
            path.write_text("1\n00:00:00,000 --> 00:00:02,000\nHello\n", encoding="utf-8")
            validate_timed_subtitle(path)
            path.write_text(
                "1\n00:00:02,000 --> 00:00:03,000\nLater\n\n"
                "2\n00:00:01,000 --> 00:00:02,500\nEarlier\n", encoding="utf-8")
            with self.assertRaises(ValueError):
                validate_timed_subtitle(path)
            path.write_text("1\n00:00:00,000 --> 00:00:00,000\nEmpty\n", encoding="utf-8")
            with self.assertRaises(ValueError):
                validate_timed_subtitle(path)


if __name__ == "__main__":
    unittest.main()
