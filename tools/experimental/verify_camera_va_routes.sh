#!/usr/bin/env bash
set -euo pipefail

device=${1:-/dev/video0}
output=$(mktemp --suffix=.h265 "${TMPDIR:-/tmp}/screen-recorder-camera-va.XXXXXX")
trap 'rm -f "$output"' EXIT

command -v gst-launch-1.0 >/dev/null
command -v ffmpeg >/dev/null

echo "[1/4] V4L2 YUY2 DMA-BUF -> VA VPP -> NV12 VA surfaces"
gst-launch-1.0 -q \
    v4l2src "device=$device" io-mode=dmabuf num-buffers=30 \
    ! 'video/x-raw,format=YUY2,width=640,height=480,framerate=30/1' \
    ! vapostproc \
    ! 'video/x-raw(memory:VAMemory),format=NV12' \
    ! fakesink sync=false

echo "[2/4] V4L2 MJPEG 720p30 -> VA JPEG decoder -> VA VPP -> NV12 VA surfaces"
gst-launch-1.0 -q \
    v4l2src "device=$device" io-mode=mmap num-buffers=30 \
    ! 'image/jpeg,width=1280,height=720,framerate=30/1' \
    ! jpegparse ! vajpegdec ! vapostproc \
    ! 'video/x-raw(memory:VAMemory),format=NV12' \
    ! fakesink sync=false

echo "[3/4] Real camera DMA-BUF + synthetic screen -> VA compositor -> HEVC -> decode"
gst-launch-1.0 -q \
    videotestsrc is-live=true num-buffers=60 pattern=smpte \
    ! 'video/x-raw,format=BGRA,width=848,height=480,framerate=30/1' \
    ! vapostproc \
    ! 'video/x-raw(memory:VAMemory),format=NV12,width=848,height=480,framerate=30/1' \
    ! queue max-size-buffers=3 max-size-bytes=0 max-size-time=0 leaky=downstream \
    ! vacompositor name=comp sink_1::xpos=24 sink_1::ypos=24 sink_1::width=320 sink_1::height=180 \
    ! 'video/x-raw(memory:VAMemory),format=NV12,width=848,height=480,framerate=30/1' \
    ! vah265lpenc rate-control=cbr bitrate=2000 key-int-max=30 \
    ! h265parse ! filesink location="$output" \
    v4l2src "device=$device" io-mode=dmabuf num-buffers=60 \
    ! 'video/x-raw,format=YUY2,width=640,height=480,framerate=30/1' \
    ! vapostproc \
    ! 'video/x-raw(memory:VAMemory),format=NV12,width=320,height=180,framerate=30/1' \
    ! queue max-size-buffers=2 max-size-bytes=0 max-size-time=0 leaky=downstream \
    ! comp.sink_1
ffmpeg -v error -i "$output" -f null -

if [[ -n "${WAYLAND_DISPLAY:-}" || -n "${DISPLAY:-}" ]]; then
    echo "[4/4] V4L2 -> VA VPP -> DMA-BUF -> GTK4 paintable preview"
    GST_GTK4_WINDOW=1 gst-launch-1.0 -q \
        v4l2src "device=$device" io-mode=dmabuf num-buffers=30 \
        ! 'video/x-raw,format=YUY2,width=640,height=480,framerate=30/1' \
        ! vapostproc \
        ! 'video/x-raw(memory:DMABuf),format=DMA_DRM,drm-format=NV12:0x0100000000000002,width=640,height=480,framerate=30/1' \
        ! gtk4paintablesink sync=false
else
    echo "[4/4] GTK preview skipped: no graphical display environment detected"
fi

echo "Camera VA route checks passed; temporary HEVC output was decoded and removed."
