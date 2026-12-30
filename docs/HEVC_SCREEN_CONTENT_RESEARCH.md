# HEVC screen-content and chroma-format capability check

**Checked:** 2026-12-30  
**Machine:** Intel Iris Xe, Fedora 45  
**Runtime:** GStreamer 1.28.10, libva 2.24.0, Intel iHD media driver 26.3.5,
FFmpeg 9.0.3

## Summary

The GPU driver advertises HEVC Screen Content Coding (SCC) profiles, and the
installed `vah265lpenc` pad template advertises matching `screen-extended-*`
profiles. That advertisement is not enough to use SCC: short real encode
attempts on this machine fail when the VA driver creates the SCC encoder
configuration. The oneVPL runtime capability report also lists SCC, but its
sample encoder fails before encoding the first frame. **SCC is not a usable
application mode on this installed stack yet.** Keep it as a driver/encoder
investigation, not a default or production profile.

Ordinary HEVC 4:4:4 is a different result. A synthetic VUYA input encoded
through `vah265lpenc` with `main-444` completed, FFprobe identified the output
as HEVC Range Extensions (`Rext`) with `yuv444p`, and a full FFmpeg decode
completed without errors. This proves a short local encode/decode path, not
matched-quality improvement, sustained performance, or broad player
compatibility.

## Evidence matrix

| Capability | Driver advertisement (`vainfo`) | Installed GStreamer surface | Runtime result |
| --- | --- | --- | --- |
| HEVC Main | `EncSliceLP` | `vah265lpenc`, `main`, NV12 | Five-frame synthetic encode reached EOS |
| HEVC Main10 | `EncSliceLP` | `main-10`, P010 | Advertised; no matched-quality benchmark here |
| HEVC Main12 | `EncSlice`, not low-power | Non-LP `vah265enc` advertises `main-12`; LP path does not | Not exercised |
| HEVC Main 4:4:4 / 4:4:4 10-bit | `EncSliceLP` | `main-444` / `main-444-10`; VUYA / Y410 accepted by LP sink caps | `main-444` VUYA encode and full decode passed; 10-bit not exercised |
| HEVC SCC Main / Main10 / 4:4:4 / 4:4:4 10-bit | `EncSliceLP` for the listed profiles | `screen-extended-main`, `screen-extended-main-10`, `screen-extended-main-444`, `screen-extended-main-444-10` appear in `vah265lpenc` source caps | NV12, P010, VUYA, and Y410 SCC attempts failed VA config creation; VPL reports SCC but sample encode fails frame allocation/query |
| HEVC 4:2:2 10/12-bit | `EncSlice` | Non-LP encoder advertises profiles | Not exercised |
| VP9 hardware encode | `EncSliceLP` profiles in `vainfo` | `vavp9lpenc` exists; profiles 0–3 and NV12/VUYA/P010/Y410 sink formats | Caps checked only; no file encode/decode run in this check |
| AV1 | `VAProfileAV1Profile0` has VLD only | Decoder capability may be present | No VA hardware encode entrypoint advertised |

`vainfo` reports profiles and entrypoints, not successful creation of every
configuration/property combination. Likewise, GStreamer pad templates can be
broader than the runtime driver's accepted configuration. The SCC mismatch is
reproduced at the point where the VA encoder configuration is created.

## Reproduction notes

Successful ordinary 4:4:4 test:

```sh
gst-launch-1.0 -e \
  videotestsrc num-buffers=30 pattern=smpte ! \
  video/x-raw,width=640,height=360,framerate=30/1 ! \
  videoconvert ! video/x-raw,format=VUYA ! \
  vah265lpenc bitrate=500 key-int-max=30 ! \
  'video/x-h265,profile=main-444' ! h265parse ! matroskamux ! \
  filesink location=/tmp/sr-hevc-main444.mkv
ffprobe -v error -select_streams v:0 \
  -show_entries stream=codec_name,profile,pix_fmt,width,height \
  -of default=noprint_wrappers=1 /tmp/sr-hevc-main444.mkv
ffmpeg -v error -i /tmp/sr-hevc-main444.mkv -f null -
```

Observed output: `codec_name=hevc`, `profile=Rext`, `pix_fmt=yuv444p`,
640x360. The decode command exited successfully.

SCC probes used `vah265lpenc` with NV12/Main, P010/Main10, VUYA/Main444, and
Y410/Main444-10 input/profile pairs. GStreamer selected the corresponding
`VAProfileHEVCScc*` profile, then VA config creation failed with an
invalid/unsupported value. Changing the tested dimensions and rate-control
setting did not resolve it. These are short synthetic tests, not a full
diagnosis of the driver or all possible VA attributes.

The installed FFmpeg VAAPI encoder help exposes `main`, `main10`, and `rext`
profiles, but no SCC profile option. GStreamer `qsvh265enc` likewise exposes
Main/Main10 only. Native VPL tools report SCC but do not produce a bitstream on
this runtime. The installed dispatcher package is 2.18.0 while the Intel
hardware implementation reports API 2.17. Keep native VPL separate from the
production pipeline until a successful SCC encode and decode are demonstrated.

## Engineering decision

1. Keep HEVC Main as the normal local HEVC candidate and preserve H.264
   compatibility. Do not switch the application to SCC.
2. Keep 4:4:4 as an experimental local quality mode until matched-bitrate and
   matched-perceptual-quality tests cover IDE text, colored syntax, scrolling,
   file size, GPU cost, and target players.
3. Test Main10/P010 separately; bit depth and 4:4:4 are independent choices.
4. Treat VP9 hardware encoding as an available candidate, not a chosen product
   default, until real encode/decode and quality/efficiency comparisons exist.
5. Do not claim YouTube or general playback compatibility for SCC. Official
   YouTube codec guidance names HEVC but does not establish SCC-profile
   ingestion support. Keep any eventual SCC output local and experimental until
   independent decoders and intended players are verified.

## Upstream references

- [Intel oneVPL hardware feature matrix](https://www.intel.com/content/www/us/en/docs/onevpl/developer-reference-media-intel-hardware/1-1/details.html) lists SCC and 4:4:4 HEVC encoding for Intel graphics families, including 11th–13th generation Core. This is a family-level capability reference, not proof for this exact Linux driver configuration.
- [GStreamer `vah265lpenc`](https://gstreamer.freedesktop.org/documentation/va/vah265lpenc.html) documents the VA low-power H.265 encoder; the current local plugin exposes more detailed runtime profile and input caps than the generated documentation page.
- [GStreamer 1.22 release notes](https://gstreamer.freedesktop.org/releases/1.22/) note extended H.265 formats including 10/12-bit, 4:2:2, and 4:4:4 in the VA encoder.
- [ITU HEVC screen-content coding call for proposals](https://www.itu.int/en/ITU-T/studygroups/com16/video/Documents/CfP-HEVC-coding-screen-content.pdf) establishes screen-content test material and conditions. SCC tools such as intra-block copy and palette coding target computer-generated content; they do not guarantee smaller output for every desktop workload.
- [YouTube encoder settings](https://support.google.com/youtube/answer/2853702?hl=en-WS) names supported streaming codecs and recommends CBR; it does not document HEVC SCC acceptance.

## Status

| Item | Status |
| --- | --- |
| Driver SCC profile advertisement | Observed locally |
| GStreamer SCC profile caps | Observed locally |
| SCC hardware configuration and encode | Fails in GstVA at VA config creation and in oneVPL at frame allocation/query |
| Ordinary HEVC Main 4:4:4 encode/decode | Short synthetic pass |
| HEVC Main10, Main12, and 4:4:4 10-bit encode/decode | Not validated in this check |
| VP9 low-power encoder caps | Observed locally; encode/decode not run |
| SCC compatibility with common players or YouTube | Unverified |
| Matched-quality desktop benchmark | Not run |
