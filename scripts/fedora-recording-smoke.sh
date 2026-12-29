#!/usr/bin/env bash
# Portal-mediated full-display recording, finalization, and MP4 verification.
set -euo pipefail

repo_root=$(cd -- "$(dirname -- "$0")/.." && pwd)
helper="$repo_root/scripts/fedora-display-record.py"
duration=${1:-4}

if [[ ! "$duration" =~ ^[0-9]+$ ]] || (( duration < 1 || duration > 3600 )); then
    printf 'Usage: %s [seconds: 1-3600]\n' "$0" >&2
    exit 2
fi
if ! command -v ffprobe >/dev/null 2>&1; then
    printf '%s\n' 'ffprobe is required to verify the finished recording.' >&2
    exit 1
fi

videos_dir=${XDG_VIDEOS_DIR:-}
if [[ -z "$videos_dir" ]] && command -v xdg-user-dir >/dev/null 2>&1; then
    videos_dir=$(xdg-user-dir VIDEOS 2>/dev/null || true)
fi
videos_dir=${videos_dir:-"$HOME/Videos"}
config_home=${XDG_CONFIG_HOME:-"$HOME/.config"}
recording_dir=$(python3 - "$config_home/fedora-screen-recorder/settings.ini" "$videos_dir" <<'PY'
import configparser
import pathlib
import sys

settings = configparser.ConfigParser()
settings.read(sys.argv[1])
configured = settings.get("Storage", "output_dir", fallback="").strip()
print(configured or pathlib.Path(sys.argv[2]) / "Screen Recordings")
PY
)

marker=$(mktemp)
recording_started=0
cleanup() {
    if (( recording_started )); then
        "$helper" stop >/dev/null 2>&1 || true
    fi
    rm -f -- "$marker"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

"$helper" start
recording_started=1

partial=''
for _ in {1..100}; do
    partial=$(find "$recording_dir" -maxdepth 1 -type f -name '*.partial.mp4' \
        -newer "$marker" -printf '%T@ %p\n' 2>/dev/null \
        | sort -nr | head -n 1 | cut -d ' ' -f 2- || true)
    [[ -n "$partial" ]] && break
    sleep 0.1
done
if [[ -z "$partial" ]]; then
    printf 'No new partial MP4 appeared under %s\n' "$recording_dir" >&2
    exit 1
fi

sleep "$duration"
"$helper" stop
recording_started=0

final=${partial%.partial.mp4}.mp4
if [[ ! -s "$final" ]]; then
    printf 'Recording did not finalize as a non-empty MP4: %s\n' "$final" >&2
    exit 1
fi

probe=$(ffprobe -v error -select_streams v:0 \
    -show_entries stream=codec_name,width,height,nb_frames \
    -show_entries format=duration,size -of default=noprint_wrappers=1 "$final")
if ! grep -Fxq 'codec_name=h264' <<<"$probe"; then
    printf 'Expected H.264 video; ffprobe returned:\n%s\n' "$probe" >&2
    exit 1
fi
if ! grep -Eq '^width=[1-9][0-9]*$' <<<"$probe" \
   || ! grep -Eq '^height=[1-9][0-9]*$' <<<"$probe" \
   || ! grep -Eq '^duration=[0-9]' <<<"$probe"; then
    printf 'Video metadata is incomplete:\n%s\n' "$probe" >&2
    exit 1
fi

printf '\nSmoke recording verified:\n%s\n%s\n' "$final" "$probe"
