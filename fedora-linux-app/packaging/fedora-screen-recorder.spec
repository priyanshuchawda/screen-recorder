Name:           fedora-screen-recorder
Version:        0.1.5
Release:        5%{?dist}
Summary:        Power-aware GNOME screen recorder for Fedora
License:        MIT
URL:            https://github.com/priyanshuchawda/screen-recorder
Source0:        %{name}-%{version}.tar.gz

BuildRequires:  cmake
BuildRequires:  gcc-c++
BuildRequires:  ninja-build
BuildRequires:  pkgconfig(gtk4)
BuildRequires:  pkgconfig(gstreamer-1.0)
BuildRequires:  pkgconfig(gstreamer-audio-1.0)
BuildRequires:  pkgconfig(gstreamer-app-1.0)
BuildRequires:  pkgconfig(gstreamer-video-1.0)
BuildRequires:  pkgconfig(gstreamer-allocators-1.0)
BuildRequires:  pkgconfig(libadwaita-1)
BuildRequires:  pkgconfig(libportal)
BuildRequires:  pkgconfig(libportal-gtk4)
# The Fedora application links the shared RTMPS worker when FFmpeg development
# headers are available. Make that production feature deterministic in clean
# RPM builds instead of silently compiling a streaming-disabled binary.
BuildRequires:  pkgconfig(libavformat)
BuildRequires:  pkgconfig(libavcodec)
BuildRequires:  pkgconfig(libavutil)

Requires:       gstreamer1-plugin-gtk4
Requires:       gstreamer1-plugin-libav
Requires:       gstreamer1-plugin-openh264
Requires:       gstreamer1-plugins-bad-free
Requires:       gstreamer1-plugins-good
Requires:       pipewire
Requires:       xdg-desktop-portal
Requires:       xdg-desktop-portal-gnome

%description
Fedora Screen Recorder is a native C++23 GNOME/Wayland screen recorder. It
uses the desktop portal and PipeWire for consented capture, GStreamer and VA-API
for local HEVC/H.264 plus AAC recording, and FFmpeg for the optional RTMPS
streaming worker.

%prep
%autosetup

%build
cd fedora-linux-app
%cmake -G Ninja -DBUILD_TESTING=OFF
%cmake_build

%install
cd fedora-linux-app
%cmake_install

%files
%license LICENSE
%{_bindir}/fedora-screen-recorder
%{_datadir}/applications/io.github.screenrecorder.Fedora.desktop
%{_datadir}/icons/hicolor/scalable/apps/io.github.screenrecorder.Fedora.svg
%{_metainfodir}/io.github.screenrecorder.Fedora.metainfo.xml

%changelog
* Wed Dec 30 2026 ScreenRecorder contributors <contributors@screenrecorder.invalid> - 0.1.5-5
- Recover Enhanced RTMP publishing from local transport interruptions at a fresh HEVC keyframe.
- Default camera preview and recorded PiP to the natural, unmirrored view.

* Wed Dec 30 2026 ScreenRecorder contributors <contributors@screenrecorder.invalid> - 0.1.5-3
- Preserve the repository layout and shared streaming sources in RPM builds.

* Wed Dec 30 2026 ScreenRecorder contributors <contributors@screenrecorder.invalid> - 0.1.5-2
- Require FFmpeg development libraries so RPM builds include the RTMPS worker.
- Declare the GStreamer Appsink development dependency explicitly.
- Build from a complete repository source archive to include shared streaming sources.

* Tue Jul 21 2026 ScreenRecorder contributors <contributors@screenrecorder.invalid> - 0.1.5-1
- Keep the live camera preview at 720p and 30 FPS on every power profile.

* Tue Jul 21 2026 ScreenRecorder contributors <contributors@screenrecorder.invalid> - 0.1.4-1
- Keep the live camera preview visible during a camera PiP recording.

* Thu Jul 16 2026 ScreenRecorder contributors <contributors@screenrecorder.invalid> - 0.1.3-1
- Use the approved compact rectangular camera preview as the default.

* Thu Jul 16 2026 ScreenRecorder contributors <contributors@screenrecorder.invalid> - 0.1.2-1
- Add a DNF-based RPM installer helper and reliable GNOME launcher guidance.
- Refresh user-local desktop and icon caches after source installation.

* Wed Jul 15 2026 ScreenRecorder contributors <contributors@screenrecorder.invalid> - 0.1.1-1
- Add draggable window controls and default live camera preview.
- Add a graphical startup smoke test for the custom window shell.

* Wed Jul 15 2026 ScreenRecorder contributors <contributors@screenrecorder.invalid> - 0.1.0-1
- Initial Fedora package
