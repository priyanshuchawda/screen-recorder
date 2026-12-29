#!/usr/bin/env bash
# Read-only inventory for the Fedora Screen Recorder's desktop/media stack.
set -u

section() { printf '\n== %s ==\n' "$1"; }
have() { command -v "$1" >/dev/null 2>&1; }

section 'Desktop session'
printf 'session type: %s\n' "${XDG_SESSION_TYPE:-unknown}"
printf 'wayland display: %s\n' "${WAYLAND_DISPLAY:-not set}"
printf 'desktop: %s\n' "${XDG_CURRENT_DESKTOP:-unknown}"
if have loginctl && [[ -n "${XDG_SESSION_ID:-}" ]]; then
    loginctl show-session "$XDG_SESSION_ID" -p Type -p Remote -p State 2>/dev/null || true
fi

section 'User services'
if have systemctl; then
    for unit in xdg-desktop-portal.service xdg-desktop-portal-gnome.service \
                pipewire.service wireplumber.service; do
        state=$(systemctl --user is-active "$unit" 2>/dev/null || true)
        [[ -n "$state" ]] || state=unknown
        printf '%-38s %s\n' "$unit" "$state"
    done
fi

section 'Portal interfaces'
if have gdbus; then
    for interface in org.freedesktop.portal.ScreenCast org.freedesktop.portal.GlobalShortcuts; do
        version=$(gdbus call --session --dest org.freedesktop.portal.Desktop \
            --object-path /org/freedesktop/portal/desktop \
            --method org.freedesktop.DBus.Properties.Get "$interface" version 2>/dev/null || true)
        printf '%-48s %s\n' "$interface" "${version:-unavailable}"
    done
else
    printf '%s\n' 'gdbus unavailable'
fi

section 'PipeWire nodes'
if have pw-cli; then
    pw-cli ls Node 2>&1 | sed -n '1,36p'
else
    printf '%s\n' 'pw-cli unavailable'
fi

section 'Intel GPU and VA-API'
if have intel_gpu_top; then
    intel_gpu_top -L 2>&1 | sed -n '1,18p'
else
    printf '%s\n' 'intel_gpu_top unavailable'
fi
if have vainfo && [[ -e /dev/dri/renderD128 ]]; then
    timeout 8 vainfo --display drm --device /dev/dri/renderD128 2>&1 \
        | rg 'Driver version|VAProfile(H264|HEVC)|VAEntrypointEncSlice|VAEntrypointEncSliceLP' \
        | head -30 || true
else
    printf '%s\n' 'vainfo or /dev/dri/renderD128 unavailable'
fi

section 'GStreamer elements'
if have gst-inspect-1.0; then
    gst-inspect-1.0 --version 2>&1 | sed -n '1,2p'
    for element in pipewiresrc vah264lpenc vah264enc vaapih264enc \
                   vapostproc vacompositor udmabufupload gtk4paintablesink \
                   x264enc openh264enc avenc_aac; do
        if gst-inspect-1.0 "$element" >/dev/null 2>&1; then
            printf '%-22s available\n' "$element"
        else
            printf '%-22s unavailable\n' "$element"
        fi
    done
else
    printf '%s\n' 'gst-inspect-1.0 unavailable'
fi

section 'Automation and media tools'
for tool in ffprobe perf strace; do
    if have "$tool"; then printf '%-22s %s\n' "$tool" "$(command -v "$tool")"
    else printf '%-22s unavailable\n' "$tool"; fi
done
if /usr/bin/python3 -c 'import dogtail, gi' >/dev/null 2>&1; then
    printf '%-22s available (system Python)\n' 'Dogtail / PyGObject'
else
    printf '%-22s unavailable (system Python)\n' 'Dogtail / PyGObject'
fi

section 'Recorder processes'
pgrep -a -f 'fedora-screen-recorder' 2>/dev/null || printf '%s\n' 'not running'
