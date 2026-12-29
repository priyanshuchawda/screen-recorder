#!/usr/bin/python3
"""Render a deterministic moving GTK workload and report its update cadence."""

from __future__ import annotations

import argparse
import json
import math
import time
from pathlib import Path

import gi

gi.require_version("Gtk", "4.0")
from gi.repository import Gtk, GLib


class MotionFixture(Gtk.Application):
    def __init__(self, duration: float, metrics_path: Path, rate: int):
        super().__init__(application_id="io.github.screenrecorder.MotionFixture")
        self.duration = duration
        self.metrics_path = metrics_path
        self.rate = rate
        self.started_ns = 0
        self.updates = 0
        self.intervals_ms: list[float] = []
        self.last_update_ns = 0

    def do_activate(self):
        self.window = Gtk.ApplicationWindow(application=self)
        self.window.set_title("Fedora Recorder Motion Fixture")
        self.window.set_default_size(960, 540)
        self.area = Gtk.DrawingArea()
        self.area.set_draw_func(self.draw)
        self.window.set_child(self.area)
        self.window.present()
        self.started_ns = time.monotonic_ns()
        self.last_update_ns = self.started_ns
        GLib.timeout_add(max(1, round(1000 / self.rate)), self.tick)
        GLib.timeout_add(round(self.duration * 1000), self.finish)

    def draw(self, _area, cr, width, height):
        elapsed = (time.monotonic_ns() - self.started_ns) / 1_000_000_000
        cr.set_source_rgb(0.035, 0.055, 0.09)
        cr.paint()

        # Broad moving bands make most of the fixture window visibly change,
        # while the clock text also changes on every draw.
        phase = (elapsed * 0.8) % 1.0
        x = round(phase * (width + 240)) - 120
        cr.set_source_rgb(0.05, 0.62, 0.88)
        cr.rectangle(x, 0, 120, height)
        cr.fill()
        cr.set_source_rgb(0.96, 0.35, 0.12)
        cr.rectangle(width - x, 0, 60, height)
        cr.fill()

        cr.set_source_rgb(1, 1, 1)
        cr.select_font_face("Sans", 0, 0)
        cr.set_font_size(30)
        cr.move_to(32, 54)
        cr.show_text(f"Motion fixture  {self.updates} updates  {elapsed:7.3f} s")

    def tick(self):
        now = time.monotonic_ns()
        self.intervals_ms.append((now - self.last_update_ns) / 1_000_000)
        self.last_update_ns = now
        self.updates += 1
        self.area.queue_draw()
        return GLib.SOURCE_CONTINUE

    def finish(self):
        elapsed_s = (time.monotonic_ns() - self.started_ns) / 1_000_000_000
        intervals = sorted(self.intervals_ms[1:])
        p95_index = min(len(intervals) - 1, round((len(intervals) - 1) * 0.95)) if intervals else 0
        metrics = {
            "requested_update_rate_hz": self.rate,
            "duration_seconds": elapsed_s,
            "update_callbacks": self.updates,
            "observed_update_rate_hz": self.updates / elapsed_s if elapsed_s else 0,
            "callback_interval_ms_p95": intervals[p95_index] if intervals else None,
        }
        self.metrics_path.parent.mkdir(parents=True, exist_ok=True)
        self.metrics_path.write_text(json.dumps(metrics, indent=2) + "\n", encoding="utf-8")
        print(json.dumps(metrics, sort_keys=True), flush=True)
        self.quit()
        return GLib.SOURCE_REMOVE


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--duration", type=float, default=25.0)
    parser.add_argument("--rate", type=int, default=60)
    parser.add_argument("--metrics", type=Path, required=True)
    args = parser.parse_args()
    if not math.isfinite(args.duration) or args.duration < 1 or args.duration > 600:
        parser.error("--duration must be between 1 and 600 seconds")
    if not 1 <= args.rate <= 240:
        parser.error("--rate must be between 1 and 240 Hz")
    return MotionFixture(args.duration, args.metrics, args.rate).run([])


if __name__ == "__main__":
    raise SystemExit(main())
