# YouTube worker components

Python code in this directory is optional and is always launched through
`uv`. It keeps Google API dependencies separate from the OpenVINO/Qwen Python
environment. The API wrapper accepts an injected Google discovery service so
unit tests use mocked responses and never consume YouTube quota.

## Existing machine setup

The uploader directory contains an installed-app OAuth client file and a
plaintext token used by the separate uploader. The ScreenRecorder worker reads
only the client JSON; it never reads or copies that token. The existing client
has a loopback redirect URI, which fits the installed-app browser flow. For
development, point `SR_GOOGLE_OAUTH_CLIENT_FILE` at the existing desktop client
JSON. The app creates a separate DPAPI-protected token
under `%APPDATA%\ScreenRecorder\YouTube\oauth.dpapi` and requests only the
`youtube.force-ssl` scope needed by Live and captions operations.

Run commands from the repository root:

```powershell
$env:SR_GOOGLE_OAUTH_CLIENT_FILE = 'C:\Users\Admin\Videos\Recordings\_uploader\credentials.json'
uv run --no-project --python C:\Python314\python.exe -- python -m tools.youtube_worker connect
uv run --no-project --python C:\Python314\python.exe -- python -m tools.youtube_worker status
```

The Settings dialog launches `connect` only after the user clicks **Connect
YouTube account**. If `SR_GOOGLE_OAUTH_CLIENT_FILE` is unset, the development
build searches for the existing `_uploader/credentials.json` by path; it never
reads or copies the separate uploader token. The desktop app asks for
confirmation each time YouTube is selected and Start is clicked. It hands the
RTMPS URL to the recorder through a restricted child-process pipe, not command
arguments or logs.

The Google Cloud desktop OAuth client, consent screen, test-user registration,
API enablement and YouTube channel activation remain account-owner setup. The
connect command opens the default browser; it does not collect passwords in
ScreenRecorder. Do not put the client JSON or returned stream key in Git,
command-line arguments, or logs.

For an ASR command, use the dedicated existing inference environment through
uv, without mixing Google packages into it:

```powershell
uv run --no-project --python C:\Tools\python-stack\environments\inference\.venv\Scripts\python.exe -- python -m tools.youtube_worker.asr_worker --audio-wav .\prepared-mono-16k.wav
```

## API components

`youtube_api.py` implements channel lookup, broadcast/stream creation and
binding, stream-active checks, explicit state transitions, and timed SRT/VTT
caption upload. Broadcast creation is private-only and fails closed unless the
API response confirms private visibility. It keeps auto-start and auto-stop
disabled, enables DVR and recording from start, and uses normal latency. The
worker is opt-in: account authorization occurs only after the user clicks
Connect, and creating/starting a broadcast requires an explicit app action.
In FFmpeg-enabled builds, the worker is connected to desktop Start/Stop: the
app creates a private event, waits for ingest, transitions through YouTube's
testing state, confirms live state, and completes the event when recording
stops. No live broadcast has yet been exercised against the user's channel.
It rejects subtitle files with no valid cue timing. Qwen's current validated
OpenVINO path returns text without proven timestamps, so caption generation
is intentionally unavailable until a compatible forced aligner is approved
and validated.

`asr_worker.py` reuses the existing OpenVINO GenAI `ASRPipeline` and local
Qwen3-ASR FP16 IR model. English is the default language. Run it with `uv` and
the existing inference environment:

```powershell
uv run --no-project --python C:\Tools\python-stack\environments\inference\.venv\Scripts\python.exe -- python -m tools.youtube_worker.asr_worker --audio-wav <mono-16k-pcm16.wav>
```

The worker processes at most 120 seconds per segment, emits JSON progress
events, and atomically writes `.txt` and `.json` transcript exports beside the
input WAV. It writes `.srt` and `.vtt` only when every segment has valid
forced-alignment timings. It does not load the model during recording. The
worker accepts a prepared WAV, and the desktop integration now retains bounded
AAC packets and launches this worker after a clean stop. The
public 15-second sample ran on Intel Iris Xe and returned transcription text.
The installed forced-aligner directory contains a single generic converted
graph; OpenVINO GenAI 2026.5 requires a split export with
`openvino_audio_encoder_model.xml`, `openvino_text_embeddings_model.xml`,
`openvino_language_model.xml`, and its configuration. The worker detects this
mismatch, continues transcription without timestamps, and never creates or
uploads guessed captions. A compatible aligner export is still required before
timed caption generation can be enabled.

## Local mocked tests

```powershell
uv run --no-project --python C:\Python314\python.exe -- python -m unittest discover -s .\tools\youtube_worker\tests
```

No GitHub Actions or hosted CI is involved.

## Desktop post-recording integration (Windows)

Enable **Automatically transcribe completed recordings (English)** in Settings.
The legacy `SR_AUTO_TRANSCRIBE=1` environment switch remains available. Set
`SR_ASR_PYTHON` to the Python interpreter in the existing `uv` inference
environment and `SR_QWEN_ASR_MODEL` to the model directory. `SR_UV_EXECUTABLE`
and `SR_ASR_FFMPEG` can override their PATH lookups. There is no machine-specific
model-path default. The app retains
a bounded 256 MiB AAC stream for local and cloud recordings, writes
`<recording>.asr.aac` after a clean stop, then launches `uv run` asynchronously.
The worker converts that sidecar to 16 kHz mono PCM with FFmpeg and writes
`.asr.txt` and `.asr.json`; `.asr.srt` and `.asr.vtt` are written only when all
segment timings are valid. The AAC sidecar remains available for retry. If the
retained timeline has a gap or exceeds its budget, transcription is skipped
rather than presenting an incomplete transcript as complete. Application
shutdown terminates the owned worker process group; an interrupted job can be
retried by clicking the transcription status in ScreenRecorder or by rerunning
the documented worker command.

For a retry from the application directory:

```powershell
uv run --no-project --python $env:SR_ASR_PYTHON -- python -m tools.youtube_worker.postprocess_worker --audio-aac '<recording>.asr.aac'
```

Example PowerShell setup using the existing environment:

```powershell
$env:SR_AUTO_TRANSCRIBE = '1'
$env:SR_ASR_PYTHON = 'C:\Tools\python-stack\environments\inference\.venv\Scripts\python.exe'
$env:SR_QWEN_ASR_MODEL = 'C:\Tools\models\asr\Qwen3-ASR-1.7B-FP16-OV'
```
