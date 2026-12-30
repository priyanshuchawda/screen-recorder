#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
CXX="${CXX:-g++}"
MEDIAMTX="${MEDIAMTX:-mediamtx}"
for tool in ffmpeg ffprobe pkg-config python3; do
    command -v "$tool" >/dev/null || { echo "missing required tool: $tool" >&2; exit 2; }
done
command -v "$CXX" >/dev/null || { echo "missing C++ compiler: $CXX" >&2; exit 2; }
command -v "$MEDIAMTX" >/dev/null || {
    echo "missing MediaMTX binary; set MEDIAMTX to its path" >&2; exit 2;
}
pkg-config --exists libavformat libavcodec libavutil gstreamer-1.0 gstreamer-app-1.0 || {
    echo "missing FFmpeg or GStreamer development packages" >&2; exit 2;
}
gst-inspect-1.0 eflvmux >/dev/null || { echo "GStreamer eflvmux is unavailable" >&2; exit 2; }
gst-inspect-1.0 rtmp2sink >/dev/null || { echo "GStreamer rtmp2sink is unavailable" >&2; exit 2; }

work_dir="$(mktemp -d "${TMPDIR:-/tmp}/sr-enhanced-rtmp-roundtrip.XXXXXX")"
server_pid=""
cleanup() {
    if [[ -n "$server_pid" ]]; then
        kill "$server_pid" 2>/dev/null || true
        wait "$server_pid" 2>/dev/null || true
    fi
    find "$work_dir" -depth -delete 2>/dev/null || true
}
trap cleanup EXIT INT TERM

port="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()')"
cat > "$work_dir/mediamtx.yml" <<CONFIG
rtsp: false
rtmp: true
rtmpAddress: 127.0.0.1:${port}
hls: false
webrtc: false
srt: false
moq: false
api: false
metrics: false
pprof: false
pathDefaults:
  record: true
  recordPath: ${work_dir}/recordings/%path/%Y-%m-%d_%H-%M-%S-%f_%z
  recordFormat: fmp4
  recordPartDuration: 100ms
  recordSegmentDuration: 1h
  recordDeleteAfter: 1h
paths:
  all:
CONFIG
(cd -- "$work_dir" && "$MEDIAMTX" "$work_dir/mediamtx.yml") >"$work_dir/mediamtx.log" 2>&1 &
server_pid=$!
python3 - "$port" <<'PY'
import socket, sys, time
port = int(sys.argv[1])
deadline = time.monotonic() + 8
while time.monotonic() < deadline:
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=0.2):
            break
    except OSError:
        time.sleep(0.05)
else:
    raise SystemExit("MediaMTX did not open the loopback RTMP port")
PY

ffmpeg -hide_banner -loglevel error \
    -f lavfi -i 'testsrc2=size=640x360:rate=30' \
    -f lavfi -i 'sine=frequency=880:sample_rate=48000' -t 3 \
    -c:v libx265 -preset ultrafast -tune zerolatency -bf 0 -g 30 \
    -x265-params log-level=error -pix_fmt yuv420p -b:v 700k \
    -c:a aac -b:a 96k -ac 2 -movflags +faststart "$work_dir/input.mp4"

read -r -a gstreamer_flags <<<"$(pkg-config --cflags --libs gstreamer-1.0 gstreamer-app-1.0)"
read -r -a ffmpeg_flags <<<"$(pkg-config --cflags --libs libavformat libavcodec libavutil)"
"$CXX" -std=c++23 -O2 -pthread -I"$repo_root/src" \
    "$repo_root/tests/integration/enhanced_rtmp_roundtrip.cpp" \
    "$repo_root/src/streaming/gst_enhanced_rtmp_sink.cpp" "${gstreamer_flags[@]}" \
    "${ffmpeg_flags[@]}" -o "$work_dir/enhanced_rtmp_roundtrip"
"$work_dir/enhanced_rtmp_roundtrip" "$work_dir/input.mp4" \
    "rtmp://127.0.0.1:${port}/live/hevc"

recording=""
for _ in $(seq 1 50); do
    recording="$(find "$work_dir/recordings/live/hevc" -type f -name '*.mp4' -print -quit 2>/dev/null || true)"
    [[ -n "$recording" ]] && break
    sleep 0.1
done
[[ -n "$recording" ]] || { cat "$work_dir/mediamtx.log" >&2; echo "no Enhanced RTMP recording created" >&2; exit 1; }
ffprobe -v error -count_frames -show_entries stream=codec_name,nb_read_frames \
    -show_entries format=duration -of json "$recording" > "$work_dir/probe.json"
python3 - "$work_dir/probe.json" <<'PY'
import json, sys
probe = json.load(open(sys.argv[1], encoding="utf-8"))
streams = probe["streams"]
video = next((s for s in streams if s.get("codec_name") == "hevc"), None)
audio = next((s for s in streams if s.get("codec_name") == "aac"), None)
assert video and int(video.get("nb_read_frames", 0)) >= 75, video
assert audio and int(audio.get("nb_read_frames", 0)) >= 120, audio
assert float(probe["format"]["duration"]) >= 2.5, probe["format"]
print(f"receiver verified: HEVC {video['nb_read_frames']} frames, AAC {audio['nb_read_frames']} packets, {probe['format']['duration']} s")
PY
ffmpeg -hide_banner -v error -i "$recording" -f null -
echo "Enhanced RTMP HEVC roundtrip decode passed"
