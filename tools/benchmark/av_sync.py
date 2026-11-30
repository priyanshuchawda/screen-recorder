#!/usr/bin/env python3
"""Analyze decoded flash/tone markers while retaining media timestamps."""
import argparse
import array
import json
import math
import statistics
import subprocess
import sys
import wave
from pathlib import Path


def run(args):
    p = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if p.returncode:
        raise RuntimeError(f"{args[0]} exited {p.returncode}: {p.stderr.decode(errors='replace')[-2000:]}")
    return p.stdout


def probe(path, ffprobe):
    return json.loads(run([ffprobe, '-v', 'error', '-show_streams', '-show_format', '-of', 'json', str(path)]))


def video_markers(path, ffmpeg, ffprobe, roi, threshold):
    meta = probe(path, ffprobe)
    stream = next((s for s in meta['streams'] if s['codec_type'] == 'video'), None)
    if not stream:
        raise ValueError('Input has no video stream')
    x, y, w, h = roi
    if min(x, y) < 0 or min(w, h) < 1 or x + w > int(stream['width']) or y + h > int(stream['height']):
        raise ValueError(f'ROI {roi} outside {stream["width"]}x{stream["height"]}')
    frame_data = json.loads(run([ffprobe, '-v', 'error', '-select_streams', 'v:0', '-show_frames',
                                 '-show_entries', 'frame=best_effort_timestamp_time', '-of', 'json', str(path)]))
    frames = frame_data.get('frames', [])
    pts = [float(f['best_effort_timestamp_time']) if f.get('best_effort_timestamp_time') not in (None, 'N/A') else None for f in frames]
    pixels = run([ffmpeg, '-v', 'error', '-i', str(path), '-map', '0:v:0', '-an', '-vf',
                  f'crop={w}:{h}:{x}:{y},scale=1:1:flags=area,format=gray', '-fps_mode', 'passthrough',
                  '-f', 'rawvideo', '-pix_fmt', 'gray', 'pipe:1'])
    if len(pixels) != len(frames):
        raise RuntimeError(f'Frame timestamp/pixel count mismatch: {len(frames)} vs {len(pixels)}')
    markers, active = [], False
    for timestamp, lum in zip(pts, pixels):
        if timestamp is None:
            active = False
        elif lum >= threshold:
            if not active:
                markers.append(timestamp)
            active = True
        else:
            active = False
    num, den = stream.get('avg_frame_rate', '0/1').split('/')
    fps = float(num) / float(den) if float(den) else 0.0
    return markers, len(frames), sum(timestamp is None for timestamp in pts), fps, meta


def audio_markers(path, ffmpeg, ffprobe, hz, threshold_ratio):
    meta = probe(path, ffprobe)
    stream = next((s for s in meta['streams'] if s['codec_type'] == 'audio'), None)
    if not stream:
        raise ValueError('Input has no audio stream')
    rate = 48000
    pcm = run([ffmpeg, '-v', 'error', '-i', str(path), '-map', '0:a:0', '-vn', '-ac', '1', '-ar', str(rate), '-f', 'f32le', 'pipe:1'])
    samples = array.array('f'); samples.frombytes(pcm[:len(pcm) - len(pcm) % 4])
    window, hop = int(rate * .020), int(rate * .010)
    coeff = 2 * math.cos(2 * math.pi * hz / rate)
    powers = []
    for start in range(0, max(0, len(samples) - window + 1), hop):
        a = b = 0.0
        for i in range(start, start + window):
            c = samples[i] + coeff * a - b
            b, a = a, c
        powers.append((start, max(0.0, a*a + b*b - coeff*a*b) / (window * window)))
    if not powers:
        return [], 0.0, 0, rate, stream
    cutoff = max(1e-7, max(power for _, power in powers) * threshold_ratio)
    active = [power >= cutoff for _, power in powers]
    starts, pulse, last = [], False, -10
    for idx, state in enumerate(active):
        if state:
            if not pulse:
                starts.append(idx)
            pulse, last = True, idx
        elif pulse and idx - last > 4:
            pulse = False
    stream_start = float(stream['start_time']) if stream.get('start_time') not in (None, 'N/A') else 0.0
    return [stream_start + powers[i][0] / rate for i in starts], stream_start, len(samples), rate, stream


def pair_markers(video, audio, tolerance):
    if not video or not audio:
        return [], len(video), len(audio)
    differences = [a-v for v in video for a in audio]
    center, count = 0.0, -1
    for candidate in differences:
        n = sum(abs(d-candidate) <= tolerance for d in differences)
        if n > count:
            center, count = candidate, n
    pairs, vi, ai = [], 0, 0
    while vi < len(video) and ai < len(audio):
        err = audio[ai] - video[vi]
        if abs(err-center) <= tolerance:
            pairs.append((video[vi], audio[ai])); vi += 1; ai += 1
        elif err-center < 0:
            ai += 1
        else:
            vi += 1
    return pairs, len(video)-len(pairs), len(audio)-len(pairs)


def percentile(values, q):
    if not values: return None
    ordered = sorted(values); pos = (len(ordered)-1)*q; lo, hi = math.floor(pos), math.ceil(pos)
    return ordered[lo] if lo == hi else ordered[lo]*(hi-pos)+ordered[hi]*(pos-lo)


def analyze(path, ffmpeg, ffprobe, roi, lum, hz, ratio, tolerance_ms):
    v, frame_count, missing_pts, fps, meta = video_markers(path, ffmpeg, ffprobe, roi, lum)
    a, a_start, samples, rate, astream = audio_markers(path, ffmpeg, ffprobe, hz, ratio)
    pairs, missing, extra = pair_markers(v, a, tolerance_ms/1000)
    signed = [(at-vt)*1000 for vt, at in pairs]
    drift = None
    if len(pairs) >= 2:
        xs = [vt for vt, _ in pairs]; ys = signed
        mx, my = statistics.mean(xs), statistics.mean(ys)
        den = sum((x-mx)**2 for x in xs)
        if den: drift = sum((x-mx)*(y-my) for x, y in zip(xs, ys))/den*60
    vstream = next(s for s in meta['streams'] if s['codec_type'] == 'video')
    return {
        'input': str(path),
        'video': {'codec': vstream.get('codec_name'), 'frame_count': frame_count, 'frames_missing_pts': missing_pts, 'fps': fps,
                  'stream_start_time_seconds': float(vstream['start_time']) if vstream.get('start_time') not in (None, 'N/A') else None,
                  'markers_detected': len(v), 'marker_pts_seconds': v},
        'audio': {'codec': astream.get('codec_name'), 'stream_start_time_seconds': a_start,
                  'decoded_samples': samples, 'sample_rate': rate, 'markers_detected': len(a),
                  'marker_pts_seconds': a, 'priming_policy': 'FFmpeg decoded presentation samples; stream start_time retained'},
        'correlation': {'matched_markers': len(pairs), 'missing_audio_markers': missing, 'extra_audio_markers': extra,
                        'signed_offset_ms': signed,
                        'median_signed_offset_ms': statistics.median(signed) if signed else None,
                        'median_absolute_error_ms': statistics.median(map(abs, signed)) if signed else None,
                        'p95_absolute_error_ms': percentile(list(map(abs, signed)), .95),
                        'maximum_absolute_error_ms': max(map(abs, signed)) if signed else None,
                        'drift_ms_per_minute': drift,
                        'uncertainty_estimate_ms': (500/fps if fps else 0)+10,
                        'timestamp_policy': 'FFprobe best_effort_timestamp_time in presentation order; original PTS retained'},
        'limitations': ['Synthetic calibration only; not physical display, speaker, or microphone latency.',
                        'Visual timing is frame-quantized; audio onset is quantized to a 10 ms analysis hop.',
                        'Uncertainty excludes compositor scanout and audio endpoint latency.']}


def generate(path, ffmpeg, fps, duration, offset_ms, drift_ms_min, missing_audio_idx, duplicate_audio_ms, ts_offset):
    width, height, rate = 320, 240, 48000
    visual = [1.0+2.0*i for i in range(int((duration-1.5)/2.0))]
    audio_times = [t+offset_ms/1000+drift_ms_min/60000*t for t in visual]
    if missing_audio_idx is not None and 0 <= missing_audio_idx < len(audio_times):
        del audio_times[missing_audio_idx]
    if duplicate_audio_ms is not None and visual:
        audio_times.append(visual[len(visual)//2]+duplicate_audio_ms/1000)
    audio_times.sort()
    y0 = bytes([16])*(width*height); uv = bytes([128])*(width*height//2)
    yuv = path.with_suffix('.yuv')
    flash = set()
    for t in visual:
        first = round(t*fps); flash.update(range(first, min(round(duration*fps), first+max(1, round(.15*fps)))))
    with yuv.open('wb') as out:
        for frame in range(round(duration*fps)):
            if frame in flash:
                y = bytearray(y0)
                for row in range(16, 64): y[row*width+16:row*width+64] = bytes([235])*48
                out.write(y)
            else: out.write(y0)
            out.write(uv)
    wav = path.with_suffix('.wav'); total = round(duration*rate)
    ranges = [(int(t*rate), int((t+.15)*rate)) for t in audio_times if t >= 0]
    with wave.open(str(wav), 'wb') as out:
        out.setnchannels(1); out.setsampwidth(2); out.setframerate(rate)
        block = bytearray()
        for i in range(total):
            active = any(lo <= i < hi for lo, hi in ranges)
            value = int(9000*math.sin(2*math.pi*1000*i/rate)) if active else 0
            block.extend(value.to_bytes(2, 'little', signed=True))
            if len(block) >= 65536: out.writeframesraw(block); block.clear()
        if block: out.writeframesraw(block)
    temp = path.with_name(path.stem+'.tmp.mp4')
    run([ffmpeg, '-y', '-v', 'error', '-f', 'rawvideo', '-pix_fmt', 'yuv420p', '-s', f'{width}x{height}', '-r', str(fps), '-i', str(yuv),
         '-i', str(wav), '-map', '0:v:0', '-map', '1:a:0', '-c:v', 'libx264', '-preset', 'ultrafast', '-crf', '18',
         '-c:a', 'aac', '-b:a', '160k', '-output_ts_offset', str(ts_offset), '-movflags', '+faststart', str(temp)])
    temp.replace(path); yuv.unlink(missing_ok=True); wav.unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    p = sub.add_parser('analyze'); p.add_argument('input'); p.add_argument('--ffmpeg', default='ffmpeg'); p.add_argument('--ffprobe', default='ffprobe')
    p.add_argument('--roi', nargs=4, type=int, default=[16,16,48,48]); p.add_argument('--luminance-threshold', type=int, default=100)
    p.add_argument('--tone-hz', type=float, default=1000); p.add_argument('--tone-threshold', type=float, default=.12)
    p.add_argument('--match-tolerance-ms', type=float, default=500); p.add_argument('--report')
    g = sub.add_parser('generate-reference'); g.add_argument('--output', required=True); g.add_argument('--ffmpeg', default='ffmpeg')
    g.add_argument('--fps', type=int, choices=[15,30,60], default=30); g.add_argument('--duration', type=float, default=16)
    g.add_argument('--offset-ms', type=float, default=0); g.add_argument('--drift-ms-per-min', type=float, default=0)
    g.add_argument('--missing-audio-marker', type=int); g.add_argument('--duplicate-audio-marker-ms', type=float)
    g.add_argument('--output-timestamp-offset', type=float, default=0)
    args = parser.parse_args()
    try:
        if args.command == 'generate-reference':
            path = Path(args.output).resolve(); path.parent.mkdir(parents=True, exist_ok=True)
            generate(path, args.ffmpeg, args.fps, args.duration, args.offset_ms, args.drift_ms_per_min,
                     args.missing_audio_marker, args.duplicate_audio_marker_ms, args.output_timestamp_offset)
            print(json.dumps({'generated': str(path), 'fps': args.fps, 'duration_seconds': args.duration,
                              'offset_ms': args.offset_ms, 'drift_ms_per_minute': args.drift_ms_per_min,
                              'missing_audio_marker': args.missing_audio_marker,
                              'duplicate_audio_marker_ms': args.duplicate_audio_marker_ms,
                              'output_timestamp_offset_seconds': args.output_timestamp_offset}, indent=2))
        else:
            result = analyze(Path(args.input).resolve(), args.ffmpeg, args.ffprobe, tuple(args.roi), args.luminance_threshold,
                             args.tone_hz, args.tone_threshold, args.match_tolerance_ms)
            output = json.dumps(result, indent=2)
            if args.report: Path(args.report).resolve().write_text(output+'\n', encoding='utf-8')
            print(output)
    except Exception as exc:
        print(f'av_sync.py: {exc}', file=sys.stderr); return 1
    return 0


if __name__ == '__main__': raise SystemExit(main())
