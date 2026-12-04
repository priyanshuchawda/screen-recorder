#!/usr/bin/env python3
"""Copy and validate the largest complete fragmented MP4 prefix, preserving input."""
from __future__ import annotations
import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

MAX_MOOF_BYTES = 16 * 1024 * 1024

@dataclass(frozen=True)
class Box:
    offset: int
    kind: str
    size: int
    header: int
    @property
    def end(self) -> int:
        return self.offset + self.size


def read_box(stream, offset: int, file_size: int) -> Box | None:
    if offset + 8 > file_size:
        return None
    stream.seek(offset)
    head = stream.read(8)
    if len(head) != 8:
        return None
    size32, raw_type = struct.unpack('>I4s', head)
    header = 8
    if size32 == 1:
        extra = stream.read(8)
        if len(extra) != 8:
            return None
        size = struct.unpack('>Q', extra)[0]
        header = 16
    elif size32 == 0:
        return None  # Extends to EOF; cannot prove a complete recovery boundary.
    else:
        size = size32
    if size < header:
        raise ValueError(f"Invalid {raw_type!r} box size {size} at {offset}")
    return Box(offset, raw_type.decode('ascii', 'replace'), size, header)


def complete_top_level_boxes(path: Path, max_file_bytes: int) -> tuple[list[Box], int]:
    size = path.stat().st_size
    if size > max_file_bytes:
        raise ValueError(f"Input exceeds configured bound of {max_file_bytes} bytes")
    boxes: list[Box] = []
    with path.open('rb') as f:
        at = 0
        while at < size:
            box = read_box(f, at, size)
            if box is None or box.end > size:
                break
            boxes.append(box)
            at = box.end
    return boxes, size


def child_boxes(data: bytes, start: int, end: int):
    at = start
    while at < end:
        if at + 8 > end:
            raise ValueError('Truncated child box header')
        size32, raw_type = struct.unpack_from('>I4s', data, at)
        header = 8
        if size32 == 1:
            if at + 16 > end:
                raise ValueError('Truncated extended child box header')
            size = struct.unpack_from('>Q', data, at + 8)[0]
            header = 16
        elif size32 == 0:
            raise ValueError('Child box with size zero is not accepted')
        else:
            size = size32
        if size < header or at + size > end:
            raise ValueError('Child box is incomplete or malformed')
        yield raw_type.decode('ascii', 'replace'), at, size, header
        at += size
    if at != end:
        raise ValueError('Child boxes do not exactly cover their container')


def validate_moof_references(source: Path, moof: Box, mdat: Box) -> dict:
    if moof.size > MAX_MOOF_BYTES:
        raise ValueError('Fragment metadata box exceeds parser memory bound')
    with source.open('rb') as f:
        f.seek(moof.offset)
        data = f.read(moof.size)
    if len(data) != moof.size:
        raise ValueError('Could not read complete moof')
    mdat_begin, mdat_end = mdat.offset + mdat.header, mdat.end
    reference_count = sample_count = 0
    track_ids: set[int] = set()
    top_level = list(child_boxes(data, 0, len(data)))
    if len(top_level) != 1 or top_level[0][0] != 'moof':
        raise ValueError('Fragment metadata does not contain exactly one moof box')
    moof_payload = top_level[0][1] + top_level[0][3]
    for kind, traf_at, traf_size, traf_header in child_boxes(data, moof_payload, len(data)):
        if kind != 'traf':
            continue
        traf_end = traf_at + traf_size
        tfhd_info = None
        truns = []
        for child_kind, child_at, child_size, child_header in child_boxes(data, traf_at + traf_header, traf_end):
            pos = child_at + child_header
            child_end = child_at + child_size
            if child_kind == 'tfhd':
                vf = struct.unpack_from('>I', data, pos)[0]
                flags = vf & 0xFFFFFF
                cursor = pos + 4
                track_id = struct.unpack_from('>I', data, cursor)[0]; cursor += 4
                track_ids.add(track_id)
                base = None
                default_size = None
                if flags & 0x000001:
                    base = struct.unpack_from('>Q', data, cursor)[0]; cursor += 8
                if flags & 0x000002: cursor += 4
                if flags & 0x000008: cursor += 4
                if flags & 0x000010:
                    default_size = struct.unpack_from('>I', data, cursor)[0]; cursor += 4
                if flags & 0x000020: cursor += 4
                if cursor > child_end:
                    raise ValueError('Malformed tfhd optional fields')
                if base is None and (flags & 0x020000):
                    base = moof.offset
                tfhd_info = (base, default_size)
            elif child_kind == 'trun':
                truns.append((child_at, child_size, child_header))
        if tfhd_info is None:
            raise ValueError('Fragment track has no tfhd')
        base, default_size = tfhd_info
        if base is None:
            raise ValueError('Fragment has no explicit or moof-relative data base')
        previous_run_end = None
        for trun_at, trun_size, trun_header in truns:
            pos = trun_at + trun_header
            end = trun_at + trun_size
            vf = struct.unpack_from('>I', data, pos)[0]
            flags = vf & 0xFFFFFF
            cursor = pos + 4
            count = struct.unpack_from('>I', data, cursor)[0]; cursor += 4
            data_offset = None
            if flags & 0x000001:
                data_offset = struct.unpack_from('>i', data, cursor)[0]; cursor += 4
            if flags & 0x000004: cursor += 4
            run_begin = base + data_offset if data_offset is not None else previous_run_end
            if run_begin is None:
                raise ValueError('Fragment trun lacks a resolvable data offset')
            total_bytes = 0
            for _ in range(count):
                if flags & 0x000100: cursor += 4
                if flags & 0x000200:
                    sample_size = struct.unpack_from('>I', data, cursor)[0]; cursor += 4
                elif default_size is not None:
                    sample_size = default_size
                else:
                    raise ValueError('Sample size is absent from trun and tfhd')
                if flags & 0x000400: cursor += 4
                if flags & 0x000800: cursor += 4
                total_bytes += sample_size
            if cursor > end or total_bytes <= 0:
                raise ValueError('Malformed or empty trun sample table')
            run_end = run_begin + total_bytes
            if run_begin < mdat_begin or run_end > mdat_end:
                raise ValueError(f'Track {track_id} sample range {run_begin}:{run_end} is outside mdat {mdat_begin}:{mdat_end}')
            previous_run_end = run_end
            reference_count += 1
            sample_count += count
    if not reference_count or not sample_count:
        raise ValueError('Fragment contains no validated sample references')
    return {'trun_count': reference_count, 'referenced_samples': sample_count,
            'track_ids': sorted(track_ids), 'mdat_payload_bytes': mdat_end - mdat_begin}


def find_recoverable_prefix(source: Path, max_file_bytes: int) -> dict:
    boxes, actual_size = complete_top_level_boxes(source, max_file_bytes)
    ftyp = next((b for b in boxes if b.kind == 'ftyp'), None)
    moov = next((b for b in boxes if b.kind == 'moov'), None)
    if ftyp is None or moov is None or ftyp.offset > moov.offset:
        raise ValueError('No complete ftyp followed by initialization moov')
    first_moof_i = next((i for i,b in enumerate(boxes) if b.kind == 'moof'), None)
    if first_moof_i is None or moov.end > boxes[first_moof_i].offset:
        raise ValueError('No complete fragment after initialization metadata')
    fragments = []
    i = first_moof_i
    while i + 1 < len(boxes):
        moof, mdat = boxes[i], boxes[i+1]
        if moof.kind != 'moof' or mdat.kind != 'mdat':
            break
        try:
            refs = validate_moof_references(source, moof, mdat)
        except ValueError:
            break
        fragments.append({'moof_offset': moof.offset, 'mdat_offset': mdat.offset,
                          'end_offset': mdat.end, **refs})
        i += 2
    if not fragments:
        raise ValueError('No complete moof/mdat pair has valid sample references')
    # Preserve all initialization boxes before the first fragment and only
    # complete, sample-range-validated fragment pairs after that point.
    prefix_end = fragments[-1]['end_offset']
    return {'source_bytes': actual_size, 'prefix_bytes': prefix_end,
            'complete_fragments': len(fragments), 'fragments': fragments}


def run_json(command: list[str]) -> dict:
    result = subprocess.run(command, capture_output=True, text=True, check=False)
    if result.returncode:
        raise RuntimeError(f"Command failed ({result.returncode}): {' '.join(command)}\n{result.stderr[-4000:]}")
    return json.loads(result.stdout)


def file_sha256(path: Path) -> str:
    import hashlib
    digest = hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest()


def validate_copy(path: Path, ffprobe: str, ffmpeg: str) -> dict:
    metadata = run_json([ffprobe, '-v', 'error', '-count_packets', '-show_streams',
                         '-show_entries', 'stream=index,id,codec_name,codec_type,time_base,duration,nb_read_packets',
                         '-of', 'json', str(path)])
    streams = metadata.get('streams', [])
    types = {s.get('codec_type') for s in streams}
    if not {'video', 'audio'}.issubset(types):
        raise ValueError('Recovered copy does not expose both video and audio tracks')
    if not any(s.get('codec_name') == 'h264' for s in streams) or not any(s.get('codec_name') == 'aac' for s in streams):
        raise ValueError('Recovered copy is not H.264 plus AAC')
    packet_process = subprocess.Popen([ffprobe, '-v', 'error', '-show_packets',
        '-show_entries', 'packet=stream_index,pts,dts', '-of', 'compact=p=0:nk=0', str(path)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    last: dict[str, tuple[int, int]] = {}
    packets = 0
    assert packet_process.stdout is not None
    for line in packet_process.stdout:
        values = dict(part.split('=',1) for part in line.strip().split('|') if '=' in part)
        sid, pts, dts = values.get('stream_index'), values.get('pts'), values.get('dts')
        if sid is None or pts in (None, 'N/A') or dts in (None, 'N/A'):
            continue
        current = (int(pts), int(dts))
        if sid in last and (current[0] <= last[sid][0] or current[1] <= last[sid][1]):
            packet_process.kill()
            raise ValueError(f'Non-increasing packet timestamp in stream {sid}')
        last[sid] = current
        packets += 1
    packet_error = packet_process.stderr.read() if packet_process.stderr else ''
    if packet_process.wait() != 0:
        raise RuntimeError(f'FFprobe packet timestamp validation failed: {packet_error[-2000:]}')
    null_target = 'NUL' if os.name == 'nt' else '/dev/null'
    decode = subprocess.run([ffmpeg, '-hide_banner', '-v', 'error', '-xerror', '-i', str(path),
        '-map', '0:v:0', '-map', '0:a:0', '-fps_mode:v', 'passthrough',
        '-enc_time_base:v', '1/60000', '-f', 'null', null_target],
        capture_output=True, text=True, check=False)
    if decode.returncode:
        raise RuntimeError(f'Full decode failed ({decode.returncode}): {decode.stderr[-4000:]}')
    return {'streams': streams, 'packet_count': packets, 'monotonic_packet_timestamps': True,
            'full_decode_exit_code': decode.returncode}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--report', type=Path)
    parser.add_argument('--ffprobe', default='ffprobe')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--max-file-bytes', type=int, default=8 * 1024**3)
    args = parser.parse_args()
    source, output = args.source.resolve(), args.output.resolve()
    if source == output:
        parser.error('source and output must be different paths')
    if output.exists() or output.with_suffix(output.suffix + '.tmp').exists():
        parser.error('refusing to overwrite an existing output or temporary recovery copy')
    temporary = output.with_suffix(output.suffix + '.tmp')
    try:
        prefix = find_recoverable_prefix(source, args.max_file_bytes)
        output.parent.mkdir(parents=True, exist_ok=True)
        with source.open('rb') as src, temporary.open('xb') as dst:
            remaining = prefix['prefix_bytes']
            while remaining:
                chunk = src.read(min(1024 * 1024, remaining))
                if not chunk:
                    raise IOError('Source ended while copying validated prefix')
                dst.write(chunk); remaining -= len(chunk)
            dst.flush(); os.fsync(dst.fileno())
        validation = validate_copy(temporary, args.ffprobe, args.ffmpeg)
        if output.exists():
            raise FileExistsError(f'Refusing to overwrite recovered output: {output}')
        os.rename(temporary, output)
        report = {'source': str(source), 'source_sha256': file_sha256(source),
                  'recovered_copy': str(output), **prefix, **validation,
                  'original_preserved': True, 'validation': 'passed'}
        if args.report: args.report.write_text(json.dumps(report, indent=2)+'\n', encoding='utf-8')
        print(json.dumps(report, indent=2))
        return 0
    except Exception as exc:
        report = {'source': str(source), 'output_temporary_copy': str(temporary),
                  'original_preserved': True, 'validation': 'failed', 'error': str(exc)}
        if args.report: args.report.write_text(json.dumps(report, indent=2)+'\n', encoding='utf-8')
        print(json.dumps(report, indent=2), file=sys.stderr)
        return 1

if __name__ == '__main__':
    raise SystemExit(main())
