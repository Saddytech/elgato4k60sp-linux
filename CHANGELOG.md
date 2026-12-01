# Changelog

All notable changes to this project are documented here.
The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and the project uses [Semantic Versioning](https://semver.org/).

## [0.3.0] - 2026-12-01

Driver rework for maturity and out-of-the-box use with OBS.

### Added
- DKMS packaging (`dkms.conf`) and `make install` / `make uninstall` /
  `make reload` (`scripts/install.sh`, `scripts/uninstall.sh`,
  `scripts/reload.sh`); the module autoloads when the card is plugged in.
- Output sizes 1280x720, 1920x1080, 2560x1440 and 3840x2160 with
  `VIDIOC_ENUM_FRAMESIZES` / `VIDIOC_ENUM_FRAMEINTERVALS`.
- `video_bitrate` (2–140 Mbit/s) and `video_gop_size` (1–255) V4L2
  controls; `bitrate_kbps`, `gop`, `audio`, `video_nr`, `num_urbs` module
  parameters.
- Keyframe / P-frame buffer flags.
- ALSA capture device for HDMI audio (S16_LE, 48 kHz, stereo).
- HDMI status from the interrupt endpoint: input format, no-signal and HDR
  InfoFrame detection; `ENUM_INPUT` status, `V4L2_CID_DV_RX_POWER_PRESENT`,
  `V4L2_EVENT_SOURCE_CHANGE`, sysfs `signal` and `stats`, `VIDIOC_LOG_STATUS`.
- Suspend/resume support.
- udev rule providing a stable `/dev/elgato-4k60sp` symlink.
- WirePlumber policy: the card is not offered as a camera to PipeWire
  clients, and its audio input never becomes the default microphone.
- `docs/PROTOCOL.md` USB protocol reference, `CLAUDE.md` for AI agents,
  this changelog.

### Changed
- Driver split into `elgato_core.c`, `elgato_video.c`, `elgato_audio.c`.
- Control transfer timeout raised to 6 s with at most one retry, matching
  the firmware's ~3.5 s busy period after a stop.
- The raw-video bridge (`scripts/elgato-bridge.sh`, `.service`) is opt-in,
  uses the stable device name and auto-numbered v4l2loopback devices.
- `live_preview.py` replaced by `tools/elgato-usb-preview.py`
  (size/bitrate/GOP options, file output, re-attaches the kernel driver).
- `LICENSE` now starts with the copyright notice (Saddytech, fearvel);
  the GPL-2.0 text is unchanged.

### Fixed
- Build failure on kernels >= 6.16 (`vb2_ops.wait_prepare/wait_finish`
  removed); kernel-header feature probes keep 5.15+ building.
- Restarting a stream failed with a control-transfer timeout.
- Use-after-free when the card was unplugged while an application had it
  open.
- Buffers were returned in `ERROR` instead of `QUEUED` state when
  `start_streaming` failed.
- Lost or short USB transfers misaligned the block parser and corrupt
  frames reached the decoder; the parser now resynchronises, checks block
  counter continuity and waits for the next keyframe after a loss.
- Bridge forced `/dev/video1` / hard-coded `/dev/video0`, colliding with
  webcams and OBS Virtual Camera.

### Known issues
- The 3.5 mm analog audio input is not captured (only HDMI-embedded audio).
- After a driver reload the HDMI signal state reads `unknown` until the
  input changes.

## [0.2.0] - 2026-02-16

Initial public release by Saddytech.

### Added
- V4L2 kernel driver exposing H.264 1920x1080 @ 60 fps.
- v4l2loopback bridge script and systemd service.
- `live_preview.py` userspace fallback.
- Development log.

[0.3.0]: https://github.com/Fearvel/elgato4k60sp-linux/compare/v0.2.0...v0.3.0
[0.2.0]: https://github.com/Fearvel/elgato4k60sp-linux/tree/v0.2.0
