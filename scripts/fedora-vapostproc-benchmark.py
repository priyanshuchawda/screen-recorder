#!/usr/bin/env python3
"""Compare GStreamer VA post-processing scale methods on synthetic frames.

This measures pipeline throughput, child CPU time, and Intel GPU engine use.
It does not measure visual quality or portal/PipeWire capture performance.
"""

from __future__ import annotations

import argparse
import json
import resource
import shutil
import subprocess
import sys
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
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
