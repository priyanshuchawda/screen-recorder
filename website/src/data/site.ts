import releaseMetadata from "./releases.json";

export const repository = "https://github.com/priyanshuchawda/screen-recorder";

export const releases = {
  windows: {
    ...releaseMetadata.windows,
    size: `${releaseMetadata.windows.sizeBytes.toLocaleString("en-US")} bytes`,
    platform: "Windows 10/11 · x64",
  },
  fedora: {
    ...releaseMetadata.fedora,
    size: `${releaseMetadata.fedora.sizeBytes.toLocaleString("en-US")} bytes`,
    platform: "Fedora 44 · GNOME / Wayland",
    note: "x86_64 RPM · SHA-256 available below",
  },
};

export const releaseHistory = releaseMetadata.history;

export const features = [
  {
    number: "01",
    title: "Hardware first",
    text: "Prefers Intel Quick Sync H.264 when available, with a graceful software fallback.",
    icon: "◈",
  },
  {
    number: "02",
    title: "Desktop + mic audio",
    text: "Captures system output and microphone, aligns them by timestamps, and mixes to one stereo track.",
    icon: "〰",
  },
  {
    number: "03",
    title: "Your quality, your call",
    text: "Choose 360p, 480p, 720p or 1080p profiles with frame rate aware bitrates.",
    icon: "⌗",
  },
  {
    number: "04",
    title: "Camera when you need it",
    text: "Add an optional camera overlay with a deliberately efficient default profile.",
    icon: "▣",
  },
  {
    number: "05",
    title: "Recording diagnostics",
    text: "Every session can leave a timestamped sidecar to help explain pipeline errors and stalls.",
    icon: "⌁",
  },
  {
    number: "06",
    title: "No account, no upload",
    text: "Recordings are saved locally. No cloud account or upload service sits in the way.",
    icon: "↗",
  },
];

export const questions = [
  {
    q: "Is ScreenRecorder free?",
    a: "Yes. It is open source under the MIT License, with no subscription or account required.",
  },
  {
    q: "Which platforms are supported?",
    a: "The Windows app supports Windows 10/11 x64. A separate native build targets Fedora 44 with GNOME and Wayland.",
  },
  {
    q: "Does it record system audio?",
    a: "On Windows it can capture desktop output through WASAPI Loopback and the default microphone, then mix them into one stereo audio track.",
  },
  {
    q: "Where are recordings stored?",
    a: "Recordings are written to your chosen local output folder. The website does not receive your recordings.",
  },
  {
    q: "Can I change microphone and desktop levels afterward?",
    a: "The current Windows app mixes both sources into one stereo track, so their relative levels cannot be changed independently in a standard player.",
  },
];
