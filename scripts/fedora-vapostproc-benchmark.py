#!/usr/bin/env python3
"""Compare GStreamer VA post-processing scale methods on synthetic frames.

This measures pipeline throughput, child CPU time, and Intel GPU engine use.
It does not measure visual quality or portal/PipeWire capture performance.
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import resource
import shutil
import subprocess
import sys
import tempfile
import time
from statistics import median


def positive_int(value: str) -> int:
    parsed = int(value)
    if parsed <= 0:
        raise argparse.ArgumentTypeError("must be greater than zero")
    return parsed


def make_pipeline(args: argparse.Namespace, method: str) -> list[str]:
    return [
        "gst-launch-1.0", "-q",
        "videotestsrc", f"num-buffers={args.frames}", "pattern=ball", "!",
        f"video/x-raw,format=BGRA,width={args.width},height={args.height},framerate={args.fps}/1", "!",
        "vapostproc", f"scale-method={method}", "!",
        f"video/x-raw(memory:VAMemory),format=NV12,width={args.output_width},height={args.output_height},framerate={args.fps}/1", "!",
        "fakesink", "sync=false",
    ]


def make_quality_pipeline(args: argparse.Namespace, method: str,
                          pattern: str, frames: int, output: Path) -> list[str]:
    return [
        "gst-launch-1.0", "-q",
        "videotestsrc", f"num-buffers={frames}", f"pattern={pattern}", "!",
        f"video/x-raw,format=BGRA,width={args.width},height={args.height},framerate={args.fps}/1", "!",
        "vapostproc", f"scale-method={method}", "!",
        f"video/x-raw,format=BGRA,width={args.output_width},height={args.output_height},framerate={args.fps}/1", "!",
        "videoconvert", "!",
        "pngenc", "!", "multifilesink", f"location={output}/%03d.png",
    ]


def compare_quality(args: argparse.Namespace) -> int:
    if not shutil.which("ffmpeg"):
        raise RuntimeError("ffmpeg is required for --quality-check")
    frames = min(args.frames, 60)
    for pattern in ("ball", "zone-plate", "checkers-1"):
        with tempfile.TemporaryDirectory(prefix="fedora-vapostproc-quality-") as temp_dir:
            root = Path(temp_dir)
            reference = root / "default"
            candidate = root / "fast"
            reference.mkdir()
            candidate.mkdir()
            for method, output_dir in (("default", reference), ("fast", candidate)):
                subprocess.run(make_quality_pipeline(args, method, pattern, frames, output_dir),
                               check=True, stdout=subprocess.DEVNULL,
                               stderr=subprocess.PIPE, text=True)
                if len(list(output_dir.glob("*.png"))) != frames:
                    raise RuntimeError(
                        f"{method} quality output has an unexpected frame count for {pattern}")

            command = [
                "ffmpeg", "-hide_banner", "-nostats",
                "-framerate", str(args.fps), "-i", str(reference / "%03d.png"),
                "-framerate", str(args.fps), "-i", str(candidate / "%03d.png"),
                "-lavfi", "[0:v][1:v]psnr;[0:v][1:v]ssim", "-f", "null", "-",
            ]
            result = subprocess.run(command, check=True, capture_output=True, text=True)
            psnr_match = re.search(r"PSNR .*?average:([^\s]+)", result.stderr)
            ssim_match = re.search(r"SSIM .*?All:([^\s]+)", result.stderr)
            if not psnr_match or not ssim_match:
                raise RuntimeError(f"FFmpeg did not report PSNR and SSIM for {pattern}")
            print(f"quality pattern={pattern} frames={frames} "
                  f"PSNR-average={psnr_match.group(1)} SSIM-All={ssim_match.group(1)}")
    print("Quality comparison uses default VA output as the reference; it is not an absolute quality score.")
    return 0


def gpu_monitor(args: argparse.Namespace) -> subprocess.Popen[str] | None:
    if args.no_gpu:
        return None
    if not shutil.which("intel_gpu_top") or not shutil.which("sudo"):
        raise RuntimeError("intel_gpu_top and sudo are required; pass --no-gpu to skip GPU counters")
    return subprocess.Popen(
        ["sudo", "-n", "intel_gpu_top", "-J", "-o", "-",
         "-s", str(args.gpu_sample_ms), "-n", str(args.gpu_samples)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )


def engine_medians(output: str) -> dict[str, float]:
    samples = json.loads(output)
    if not isinstance(samples, list) or not samples:
        raise RuntimeError("intel_gpu_top returned no JSON samples")
    result: dict[str, float] = {}
    for engine in ("Video", "VideoEnhance", "Render/3D", "Blitter"):
        values = [float(sample.get("engines", {}).get(engine, {}).get("busy", 0.0))
                  for sample in samples]
        result[engine] = median(values)
    return result


def run_once(args: argparse.Namespace, method: str) -> dict[str, float]:
    monitor = gpu_monitor(args)
    if monitor and monitor.poll() is not None:
        _, error = monitor.communicate()
        raise RuntimeError(f"intel_gpu_top could not start: {error.strip()}")

    cpu_before = resource.getrusage(resource.RUSAGE_CHILDREN).ru_utime
    started = time.monotonic()
    try:
        subprocess.run(make_pipeline(args, method), check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    except subprocess.CalledProcessError as error:
        if monitor:
            monitor.communicate()
        raise RuntimeError(error.stderr.strip() or f"GStreamer failed with {error.returncode}") from error
    elapsed = time.monotonic() - started
    cpu_seconds = resource.getrusage(resource.RUSAGE_CHILDREN).ru_utime - cpu_before

    metrics = {"wall_seconds": elapsed, "cpu_seconds": cpu_seconds}
    if monitor:
        output, error = monitor.communicate()
        if monitor.returncode != 0:
            raise RuntimeError(f"intel_gpu_top failed: {error.strip()}")
        metrics.update({f"gpu_{name}": value for name, value in engine_medians(output).items()})
    return metrics


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runs", type=positive_int, default=3)
    parser.add_argument("--frames", type=positive_int, default=300)
    parser.add_argument("--width", type=positive_int, default=1920)
    parser.add_argument("--height", type=positive_int, default=1080)
    parser.add_argument("--output-width", type=positive_int, default=1280)
    parser.add_argument("--output-height", type=positive_int, default=720)
    parser.add_argument("--fps", type=positive_int, default=60)
    parser.add_argument("--gpu-sample-ms", type=positive_int, default=250)
    parser.add_argument("--gpu-samples", type=positive_int, default=12)
    parser.add_argument("--no-gpu", action="store_true",
                        help="measure wall and child CPU time without intel_gpu_top")
    parser.add_argument("--quality-check", action="store_true",
                        help="compare fast scaling against default output with FFmpeg PSNR/SSIM")
    args = parser.parse_args()

    if not shutil.which("gst-launch-1.0"):
        parser.error("gst-launch-1.0 is required")
    results: dict[str, list[dict[str, float]]] = {"default": [], "fast": []}
    try:
        for _ in range(args.runs):
            for method in ("default", "fast"):
                results[method].append(run_once(args, method))
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        print(f"vapostproc benchmark failed: {error}", file=sys.stderr)
        return 1

    print(f"Frames: {args.frames}; input: {args.width}x{args.height}@{args.fps}; "
          f"output: {args.output_width}x{args.output_height}; runs/method: {args.runs}")
    print("This is throughput and engine-use evidence only; it does not measure output quality or portal capture.")
    for method, rows in results.items():
        summary = {key: median(row[key] for row in rows) for key in rows[0]}
        fields = [f"wall={summary['wall_seconds']:.3f}s", f"cpu={summary['cpu_seconds']:.3f}s"]
        fields.extend(f"{key[4:]}={value:.2f}%" for key, value in summary.items() if key.startswith("gpu_"))
        print(f"{method}: " + " ".join(fields))
    if args.quality_check:
        try:
            compare_quality(args)
        except (OSError, RuntimeError, subprocess.SubprocessError) as error:
            print(f"vapostproc quality comparison failed: {error}", file=sys.stderr)
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
