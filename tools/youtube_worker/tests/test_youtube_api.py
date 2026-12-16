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

    def test_create_private_broadcast_binds_stream_and_keeps_key_private(self):
        broadcasts = self.service.liveBroadcasts.return_value
        streams = self.service.liveStreams.return_value
        broadcasts.insert.return_value = Request({
            "id": "broadcast-1", "status": {"privacyStatus": "private"}})
        streams.insert.return_value = Request({
            "id": "stream-1", "cdn": {"ingestionInfo": {
                "ingestionAddress": "rtmp://example.invalid/live2",
                "rtmpsIngestionAddress": "rtmps://example.invalid/live2",
                "streamName": "SECRET"}}})
        broadcasts.bind.return_value = Request({"id": "broadcast-1"})

        result = self.api.create_broadcast(title="Test")

        self.assertEqual(result.broadcast_id, "broadcast-1")
        self.assertEqual(result.stream_key, "SECRET")
        self.assertTrue(result.ingest_url.startswith("rtmps://"))
        self.assertEqual(result.watch_url, "https://www.youtube.com/watch?v=broadcast-1")
        broadcasts.bind.assert_called_once()
        body = broadcasts.insert.call_args.kwargs["body"]
        self.assertEqual(body["status"]["privacyStatus"], "private")
        self.assertFalse(body["contentDetails"]["enableAutoStart"])
        self.assertFalse(body["contentDetails"]["enableAutoStop"])
        self.assertTrue(body["contentDetails"]["enableDvr"])
        self.assertTrue(body["contentDetails"]["recordFromStart"])
        self.assertEqual(body["contentDetails"]["latencyPreference"], "normal")
        self.assertNotIn("SECRET", repr(result))

    def test_stream_live_only_after_youtube_reports_active(self):
        streams = self.service.liveStreams.return_value
        streams.list.return_value = Request({"items": [{"status": {"streamStatus": "ready"}}]})
        self.assertFalse(self.api.stream_active("stream-1"))
        streams.list.return_value = Request({"items": [{"status": {"streamStatus": "active"}}]})
        self.assertTrue(self.api.stream_active("stream-1"))

    def test_rejects_nonprivate_visibility(self):
        for privacy in ("unlisted", "public", "everyone"):
            with self.subTest(privacy=privacy), self.assertRaises(ValueError):
                self.api.create_broadcast(title="test", privacy=privacy)
        self.service.liveBroadcasts.return_value.insert.assert_not_called()

    def test_fails_closed_if_private_visibility_is_not_confirmed(self):
        broadcasts = self.service.liveBroadcasts.return_value
        broadcasts.insert.return_value = Request({"id": "broadcast-1", "status": {
            "privacyStatus": "unlisted"}})
        broadcasts.delete.return_value = Request({})
        with self.assertRaisesRegex(Exception, "did not confirm private"):
            self.api.create_broadcast(title="Test")
        broadcasts.delete.assert_called_once_with(id="broadcast-1")
        self.service.liveStreams.return_value.insert.assert_not_called()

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
