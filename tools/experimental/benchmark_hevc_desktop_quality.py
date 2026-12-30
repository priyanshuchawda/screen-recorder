#!/usr/bin/env python3
"""Matched-input local VA HEVC quality/size experiment for desktop content.

Requirements: Pillow, GStreamer VA plugin with vah265lpenc, FFmpeg libvmaf,
Tesseract OCR, and an Intel VA driver. All generated files stay in /dev/shm by
default so this experiment does not write its large raw reference to the SSD.
"""

from __future__ import annotations

import argparse
import difflib
import json
import re
import shutil
import subprocess
import time
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont


WIDTH = 1280
HEIGHT = 720
FPS = 30
FRAME_COUNT = 90
OCR_FRAMES = (15, 45, 75)


def run(command: list[str], *, capture: bool = False) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        command,
        check=True,
        text=True,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.PIPE if capture else None,
    )


def generate_fixture(frames_dir: Path) -> None:
    frames_dir.mkdir(parents=True, exist_ok=True)
    font_path = run(["fc-match", "-f", "%{file}", "Noto Sans Mono"], capture=True).stdout.strip()
    if not font_path:
        raise RuntimeError("fontconfig did not resolve Noto Sans Mono")
    font = ImageFont.truetype(font_path, 18)
    small = ImageFont.truetype(font_path, 15)
    code: list[str] = []
    for number in range(120):
        if number % 11 == 0:
            code.append(f"// screen recorder queue and timing policy {number:03d}")
        elif number % 7 == 0:
            code.append(f"    std::expected<Frame, Error> process_frame_{number:03d}(Capture& source) {{")
        elif number % 5 == 0:
            code.append("        if (sample.timestamp_ns > previous_end_ns) {")
        elif number % 3 == 0:
            code.append("            queue.push(std::move(sample));  // bounded, newest frame")
        else:
            code.append("        return Encoder::submit(source.next(), profile);")

    for frame in range(FRAME_COUNT):
        image = Image.new("RGB", (WIDTH, HEIGHT), (31, 33, 36))
        draw = ImageDraw.Draw(image)
        draw.rectangle((0, 0, WIDTH - 1, 34), fill=(42, 45, 49))
        draw.text((18, 8), "Project / Screen Recorder / audio_continuity.h", font=small, fill=(220, 223, 228))
        draw.rectangle((0, 35, 228, HEIGHT - 1), fill=(38, 40, 44))
        draw.text((18, 54), "EXPLORER", font=small, fill=(190, 195, 200))
        for row, name in enumerate(("src", "audio", "camera", "storage", "session", "tests", "docs")):
            draw.text((22, 92 + row * 30), f"> {name}", font=small, fill=(180, 185, 191))
        draw.rectangle((229, 35, WIDTH - 1, HEIGHT - 1), fill=(27, 29, 32))
        draw.rectangle((229, 35, WIDTH - 1, 67), fill=(35, 37, 41))
        draw.text((253, 45), "audio_continuity.h", font=small, fill=(225, 228, 232))
        scroll = max(0, frame - 30) * 2
        for line in range(31):
            y = 83 + line * 19 - scroll
            if 75 <= y < 690:
                draw.text((250, y), f"{line + 1:02d}", font=small, fill=(108, 115, 122))
                color = (200, 205, 210) if line % 4 else (112, 180, 231)
                draw.text((302, y), code[(line + frame // 3) % len(code)], font=font, fill=color)
        draw.rectangle((229, 600, WIDTH - 1, HEIGHT - 1), fill=(22, 24, 27))
        draw.text((250, 612), "TERMINAL", font=small, fill=(178, 184, 190))
        draw.text((250, 642), "$ ctest --test-dir build --output-on-failure", font=small, fill=(135, 211, 150))
        draw.text((250, 670), "100% tests passed, 0 tests failed", font=small, fill=(200, 205, 210))
        if frame >= 60:
            x = 790 + ((frame - 60) * 13) % 360
            draw.rectangle((x, 95, x + 170, 225), fill=(41, 75, 104), outline=(110, 190, 240), width=2)
            for row in range(7):
                y = 103 + row * 17
                draw.line((x + 8, y, x + 155, y), fill=(70 + 15 * row, 125 + 8 * row, 185 + 5 * row), width=3)
        image.save(frames_dir / f"frame{frame:03d}.png", optimize=True)


def encode(root: Path, label: str, encoder_properties: tuple[str, ...]) -> float:
    output = root / f"{label}.h265"
    command = [
        "gst-launch-1.0", "-q", "multifilesrc",
        f"location={root}/frames/frame%03d.png", "start-index=0", f"stop-index={FRAME_COUNT - 1}",
        f"caps=image/png,framerate={FPS}/1", "!", "pngdec", "!", "videoconvert", "!", "videoscale", "!",
        f"video/x-raw,format=NV12,width={WIDTH},height={HEIGHT},framerate={FPS}/1", "!",
        "vah265lpenc", *encoder_properties, "key-int-max=60", "!", "h265parse", "!", "filesink", f"location={output}",
    ]
    started = time.perf_counter()
    run(command)
    return time.perf_counter() - started


def compare_metrics(root: Path, label: str) -> dict[str, float | int]:
    output = root / f"{label}.h265"
    vmaf_path = root / f"{label}-vmaf.json"
    run([
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-i", str(root / "reference.y4m"), "-i", str(output),
        "-lavfi", f"[0:v]setpts=PTS-STARTPTS[r];[1:v]setpts=PTS-STARTPTS[d];[r][d]libvmaf=log_fmt=json:log_path={vmaf_path}:n_threads=2",
        "-f", "null", "-",
    ])
    ssim_result = run([
        "ffmpeg", "-hide_banner", "-i", str(root / "reference.y4m"), "-i", str(output),
        "-lavfi", f"[0:v]setpts=PTS-STARTPTS[r];[1:v]setpts=PTS-STARTPTS[d];[r][d]ssim=stats_file={root}/{label}-ssim.log",
        "-f", "null", "-",
    ], capture=True)
    ssim_line = next(line for line in ssim_result.stderr.splitlines() if "SSIM Y:" in line)
    all_match = re.search(r"All:([0-9.]+)", ssim_line)
    vmaf = json.loads(vmaf_path.read_text())["pooled_metrics"]["vmaf"]["mean"]
    probe = run([
        "ffprobe", "-v", "error", "-count_frames", "-select_streams", "v:0", "-show_entries",
        "stream=nb_read_frames", "-of", "default=noprint_wrappers=1:nokey=1", str(output),
    ], capture=True)
    return {
        "bytes": output.stat().st_size,
        "frames": int(probe.stdout.strip()),
        "vmaf": float(vmaf),
        "ssim": float(all_match.group(1)) if all_match else 0.0,
    }


def ocr_similarity(root: Path, label: str) -> float:
    output_dir = root / f"{label}-ocr"
    output_dir.mkdir(exist_ok=True)
    select = "+".join(f"eq(n,{frame})" for frame in OCR_FRAMES)
    run([
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-i", str(root / f"{label}.h265"),
        "-vf", f"select='{select}'", "-fps_mode", "passthrough", "-start_number", "0",
        str(output_dir / "frame-%d.png"),
    ])
    reference_text = [
        run(["tesseract", str(root / "frames" / f"frame{frame:03d}.png"), "stdout", "--psm", "6"], capture=True).stdout
        for frame in OCR_FRAMES
    ]
    decoded_text = [
        run(["tesseract", str(output_dir / f"frame-{index}.png"), "stdout", "--psm", "6"], capture=True).stdout
        for index in range(len(OCR_FRAMES))
    ]
    values = [difflib.SequenceMatcher(None, ref, dec).ratio() for ref, dec in zip(reference_text, decoded_text)]
    return sum(values) / len(values)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--work-dir", type=Path, default=Path("/dev/shm/sr-hevc-desktop-benchmark"))
    args = parser.parse_args()
    for tool in ("gst-launch-1.0", "ffmpeg", "ffprobe", "tesseract"):
        if not shutil.which(tool):
            raise SystemExit(f"required tool not found: {tool}")
    if not shutil.which("fc-match"):
        raise SystemExit("required tool not found: fc-match")

    args.work_dir.mkdir(parents=True, exist_ok=True)
    generate_fixture(args.work_dir / "frames")
    run([
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-framerate", str(FPS),
        "-i", str(args.work_dir / "frames" / "frame%03d.png"), "-pix_fmt", "yuv420p",
        "-f", "yuv4mpegpipe", str(args.work_dir / "reference.y4m"),
    ])
    cases = (
        ("cbr", ("rate-control=cbr", "bitrate=4000")),
        ("vbr", ("rate-control=vbr", "bitrate=4000", "target-percentage=80")),
        ("qvbr20", ("rate-control=qvbr", "bitrate=4000", "qpi=20")),
        ("qvbr24", ("rate-control=qvbr", "bitrate=4000", "qpi=24")),
        ("qvbr28", ("rate-control=qvbr", "bitrate=4000", "qpi=28")),
        ("cqp20", ("rate-control=cqp", "qpi=20", "qpp=24", "qpb=26")),
        ("cqp24", ("rate-control=cqp", "qpi=24", "qpp=27", "qpb=29")),
    )
    results = []
    baseline_size = 0
    for label, properties in cases:
        try:
            encode_seconds = encode(args.work_dir, label, properties)
            metrics = compare_metrics(args.work_dir, label)
            ocr = ocr_similarity(args.work_dir, label)
            if label == "cbr":
                baseline_size = int(metrics["bytes"])
            result = {"mode": label, **metrics, "ocr_character_similarity": ocr,
                      "encode_wall_seconds": encode_seconds,
                      "size_reduction_vs_cbr": 1 - int(metrics["bytes"]) / baseline_size if baseline_size else 0}
            results.append(result)
            print(json.dumps(result, sort_keys=True))
        except subprocess.CalledProcessError as error:
            print(f"{label}: skipped; command failed with status {error.returncode}")
    report = args.work_dir / "results.json"
    report.write_text(json.dumps({"resolution": f"{WIDTH}x{HEIGHT}", "fps": FPS,
                                  "frames": FRAME_COUNT, "results": results}, indent=2) + "\n")
    print(f"report={report}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
