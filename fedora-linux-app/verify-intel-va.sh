#!/usr/bin/env sh
# Optional Intel Iris Xe hardware-path gate for this Fedora laptop. It uses the
# same private GStreamer registry refreshed by the app, then verifies a real
# VA low-power H.264 MP4 instead of merely checking plugin discovery.
set -eu

cache_root=${XDG_CACHE_HOME:-"$HOME/.cache"}
registry="$cache_root/fedora-screen-recorder/gstreamer-registry.bin"
output=$(mktemp --suffix=.mp4)
composite_output=$(mktemp --suffix=.mp4)
trap 'rm -f "$output" "$composite_output"' EXIT HUP INT TERM

mkdir -p "$(dirname -- "$registry")"
GST_REGISTRY="$registry" gst-inspect-1.0 vah264lpenc >/dev/null
GST_REGISTRY="$registry" gst-launch-1.0 -q \
    videotestsrc num-buffers=60 ! videoconvert ! vapostproc ! \
    'video/x-raw(memory:VAMemory),format=NV12,width=848,height=480,framerate=30/1' ! \
    vah264lpenc rate-control=cbr bitrate=4000 key-int-max=60 ! \
    h264parse ! mp4mux faststart=true ! \
    filesink location="$output"

codec=$(ffprobe -v error -select_streams v:0 -show_entries stream=codec_name -of csv=p=0 "$output")
width=$(ffprobe -v error -select_streams v:0 -show_entries stream=width -of csv=p=0 "$output")
height=$(ffprobe -v error -select_streams v:0 -show_entries stream=height -of csv=p=0 "$output")
fps=$(ffprobe -v error -select_streams v:0 -show_entries stream=avg_frame_rate -of csv=p=0 "$output")
frames=$(ffprobe -v error -count_frames -select_streams v:0 \
    -show_entries stream=nb_read_frames -of csv=p=0 "$output")

test "$codec" = h264
test "$width" = 848
test "$height" = 480
test "$fps" = 30/1
test "$frames" = 60
printf 'Intel VA CBR hardware encode verified: %sx%s H.264 at %s FPS, %s frames\n' \
    "$width" "$height" "$fps" "$frames"

# Exercise the experimental VA camera graph with a 30 FPS screen and a 10 FPS
# inset, retaining VA memory through the low-power encoder. This synthetic
# check does not establish that live V4L2 camera buffers import without copies.
GST_REGISTRY="$registry" gst-inspect-1.0 vacompositor >/dev/null
gst-launch-1.0 -q \
    vacompositor name=comp sink_1::xpos=24 sink_1::ypos=24 sink_1::width=320 sink_1::height=180 ! \
    'video/x-raw(memory:VAMemory),format=NV12,width=848,height=480,framerate=30/1' ! \
    vah264lpenc rate-control=cbr bitrate=4000 key-int-max=60 ! \
    h264parse ! mp4mux faststart=true ! filesink location="$composite_output" \
    videotestsrc num-buffers=60 pattern=smpte ! \
    'video/x-raw,format=BGRA,width=848,height=480,framerate=30/1' ! \
    videorate name=video_rate ! 'video/x-raw,framerate=30/1' ! vapostproc name=screen_vpp ! \
    'video/x-raw(memory:VAMemory),format=NV12,width=848,height=480,framerate=30/1' ! \
    queue name=screen_gpu_queue max-size-buffers=3 max-size-bytes=0 max-size-time=0 leaky=downstream ! comp.sink_0 \
    videotestsrc num-buffers=20 pattern=ball ! \
    'video/x-raw,format=BGRA,width=320,height=180,framerate=10/1' ! videoscale ! \
    videorate name=camera_record_rate ! 'video/x-raw,format=BGRA,width=320,height=180,framerate=10/1' ! \
    vapostproc name=camera_vpp ! \
    'video/x-raw(memory:VAMemory),format=NV12,width=320,height=180,framerate=10/1' ! \
    queue name=camera_record_gpu_queue max-size-buffers=1 max-size-bytes=0 max-size-time=0 leaky=downstream ! comp.sink_1

composite_frames=$(ffprobe -v error -count_frames -select_streams v:0 \
    -show_entries stream=nb_read_frames -of csv=p=0 "$composite_output")
case "$composite_frames" in
    ''|*[!0-9]*) exit 1 ;;
esac
test "$composite_frames" -ge 60
test "$composite_frames" -le 70
ffmpeg -v error -i "$composite_output" -f null -
printf 'Intel VA compositor path verified: 30 FPS screen + 10 FPS inset, 848x480 NV12 VA output, %s decoded frames\n' \
    "$composite_frames"
