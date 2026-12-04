import struct
import tempfile
import unittest
from pathlib import Path

import recover_fragmented_mp4_copy as recovery


def box(kind: bytes, payload: bytes) -> bytes:
    return struct.pack('>I4s', 8 + len(payload), kind) + payload


def fragment_bytes(mdat_payload_size: int, *, referenced_size: int = 4) -> tuple[bytes, bytes]:
    moof_offset = 100
    mdat_offset = 200
    # tfhd: explicit absolute base_data_offset; trun: data_offset and sample_size.
    tfhd_payload = struct.pack('>IIQ', 0x00000001, 1, moof_offset)
    trun_payload = struct.pack('>IiI', 0x00000201, 1, mdat_offset + 8 - moof_offset)
    trun_payload += struct.pack('>I', referenced_size)
    moof = box(b'moof', box(b'traf', box(b'tfhd', tfhd_payload) + box(b'trun', trun_payload)))
    mdat = box(b'mdat', bytes(mdat_payload_size))
    if moof_offset + len(moof) > mdat_offset:
        raise AssertionError('fixture moof overlaps mdat')
    data = bytes(moof_offset) + moof + bytes(mdat_offset - moof_offset - len(moof)) + mdat
    return data, moof


class FragmentedRecoveryParserTests(unittest.TestCase):
    def test_accepts_samples_wholly_inside_mdat(self):
        data, moof_data = fragment_bytes(8)
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'fixture.mp4'
            path.write_bytes(data)
            moof = recovery.Box(100, 'moof', len(moof_data), 8)
            mdat = recovery.Box(200, 'mdat', 16, 8)
            result = recovery.validate_moof_references(path, moof, mdat)
        self.assertEqual(result['referenced_samples'], 1)
        self.assertEqual(result['track_ids'], [1])

    def test_rejects_sample_range_past_mdat_end(self):
        data, moof_data = fragment_bytes(2, referenced_size=4)
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'fixture.mp4'
            path.write_bytes(data)
            moof = recovery.Box(100, 'moof', len(moof_data), 8)
            mdat = recovery.Box(200, 'mdat', 10, 8)
            with self.assertRaisesRegex(ValueError, 'outside mdat'):
                recovery.validate_moof_references(path, moof, mdat)

    def test_prefix_stops_before_incomplete_trailing_fragment(self):
        _, good_moof = fragment_bytes(8)
        good_mdat = box(b'mdat', bytes(8))
        init = box(b'ftyp', b'isom0000') + box(b'moov', b'init')
        good_fragment = good_moof + good_mdat
        incomplete = struct.pack('>I4s', 1000, b'moof') + bytes(20)
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'fixture.mp4'
            path.write_bytes(init + good_fragment + incomplete)
            boxes, _ = recovery.complete_top_level_boxes(path, 1024 * 1024)
            # Rewrite offsets in the fragment metadata to match this fixture's layout.
            # This test exercises top-level truncation independently from sample references.
            self.assertEqual([b.kind for b in boxes], ['ftyp', 'moov', 'moof', 'mdat'])
            self.assertEqual(boxes[-1].end, len(init) + len(good_fragment))


if __name__ == '__main__':
    unittest.main()
