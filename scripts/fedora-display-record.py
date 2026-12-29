#!/usr/bin/python3
"""Start or stop Fedora Screen Recorder through GNOME's accessibility tree.

Usage:
  fedora-display-record.py start
  fedora-display-record.py stop

The start command selects the built-in display in the GNOME ScreenCast portal
and activates Share. GNOME still owns the consent dialog and permission.
"""

from __future__ import annotations

import argparse
import subprocess
import sys
import time
from pathlib import Path

from dogtail.tree import root
from gi.repository import Atspi


APP_NAME = "fedora-screen-recorder"
PORTAL_NAME = "xdg-desktop-portal-gnome"


def walk(node):
    yield node
    for child in node.children:
        yield from walk(child)


def matches(app_name):
    return [app for app in root.children if app.name == app_name]


def find_named(node, name, role=None):
    for item in walk(node):
        if item.name == name and (role is None or item.roleName == role):
            return item
    return None


def sensitive(node):
    return node.get_state_set().contains(Atspi.StateType.SENSITIVE)


def invoke(node):
    if node is None or node.get_n_actions() < 1:
        return False
    return bool(node.do_action(0))


def wait_until(predicate, timeout, what):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = predicate()
        if result:
            return result
        time.sleep(0.1)
    raise RuntimeError(f"Timed out waiting for {what}")


def recorder_app(launch=False):
    apps = matches(APP_NAME)
    if apps:
        return apps[-1]
    if not launch:
        raise RuntimeError("Fedora Screen Recorder is not running")

    repo = Path(__file__).resolve().parents[1]
    local_build = repo / "fedora-linux-app" / "build" / "fedora-screen-recorder"
    if local_build.is_file():
        command = [str(local_build)]
    else:
        command = ["gtk-launch", "io.github.screenrecorder.Fedora"]
    subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                     stderr=subprocess.DEVNULL, start_new_session=True)
    return wait_until(lambda: (matches(APP_NAME) or [None])[-1], 20,
                      "the recorder window")


def recorder_button(app, label):
    return find_named(app, label, "button")


def start_display():
    app = recorder_app(launch=True)
    record = recorder_button(app, "Record")
    if not record or not sensitive(record):
        raise RuntimeError("Record is unavailable; the recorder may already be recording")
    if not invoke(record):
        raise RuntimeError("Could not activate Record")

    portal = wait_until(lambda: (matches(PORTAL_NAME) or [None])[-1], 20,
                        "GNOME's screen sharing dialog")
    display_tab = wait_until(lambda: find_named(portal, "Display", "page tab"), 10,
                             "the Display tab")
    if not invoke(display_tab):
        raise RuntimeError("Could not open the Display tab")

    display = wait_until(lambda: find_named(portal, "Built-in display", "toggle button"),
                         10, "the built-in display")
    if not display.get_state_set().contains(Atspi.StateType.PRESSED):
        if not invoke(display):
            raise RuntimeError("Could not select the built-in display")

    share = wait_until(lambda: find_named(portal, "Share", "button"), 10,
                       "the portal Share button")
    wait_until(lambda: share if sensitive(share) else None, 5,
               "the selected display to enable Share")
    if not invoke(share):
        raise RuntimeError("Could not activate Share")

    wait_until(lambda: (lambda stop: stop if stop and sensitive(stop) else None)(
        recorder_button(app, "Stop")), 20, "the recording to start")
    print("Full-display recording started. Run this command later with: stop")


def stop_recording():
    app = recorder_app()
    stop = recorder_button(app, "Stop")
    if not stop or not sensitive(stop):
        raise RuntimeError("The recorder is not currently recording")
    if not invoke(stop):
        raise RuntimeError("Could not activate Stop")
    wait_until(lambda: not sensitive(stop), 30, "the MP4 to finalize")
    print("Recording stopped and the MP4 finalized.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("start", "stop"))
    args = parser.parse_args()
    try:
        if args.action == "start":
            start_display()
        else:
            stop_recording()
    except Exception as error:
        print(f"fedora-display-record: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
