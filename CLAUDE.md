# CLAUDE.md

Guidance for AI coding agents (Claude Code and similar) working in this
repository.  Human-facing docs: [README.md](README.md),
[docs/PROTOCOL.md](docs/PROTOCOL.md), [docs/DEVELOPMENT_LOG.md](docs/DEVELOPMENT_LOG.md).

## What this is

Out-of-tree Linux kernel driver (`elgato_4k60sp`) for the Elgato Game
Capture 4K60 S+ (USB `0fd9:0068`): a V4L2 node delivering the card's
hardware-encoded H.264, plus an ALSA capture device for HDMI audio.
Packaged with DKMS.  Primary use case: OBS "Video Capture Device (V4L2)",
which decodes H.264 itself.  The card must **not** present itself as a
webcam (see the WirePlumber policy).

## Layout

| Path | Role |
|---|---|
| `kernel/elgato_core.c` | USB probe/disconnect, control transfers, hw start/stop refcount, bulk block parser, status interrupt endpoint, PM, sysfs, module params |
| `kernel/elgato_video.c` | V4L2 ioctls, controls, vb2 queue, H.264 frame assembly |
| `kernel/elgato_audio.c` | ALSA PCM capture fed from the bulk stream |
| `kernel/elgato_4k60sp.h` | shared struct `elgato_dev`, protocol constants, cross-file API |
| `kernel/Kbuild` | module objects + kernel-header feature probes (`ELGATO_HAVE_*`) |
| `dkms.conf`, `scripts/install.sh`, `scripts/uninstall.sh`, `scripts/reload.sh` | packaging |
| `udev/`, `wireplumber/`, `modprobe.d/` | system integration |
| `tools/elgato-usb-preview.py` | libusb userspace fallback and readable protocol reference |

## Build and test

```bash
make                      # builds kernel/elgato_4k60sp.ko for the running kernel
make -C kernel W=1        # must stay warning-free
sudo make reload          # unbind + rmmod + insmod the fresh build
v4l2-compliance -d /dev/elgato-4k60sp -s     # must stay at 0 failures, 0 warnings
v4l2-ctl -d /dev/elgato-4k60sp --stream-mmap --stream-count=300 --stream-to=t.h264
ffmpeg -v error -i t.h264 -f null -          # must print nothing (no decode errors)
cat /sys/bus/usb/drivers/elgato_4k60sp/*:*.0/stats
```

Loading/unloading needs root: ask the user to run privileged commands
(`! sudo ...`), don't assume passwordless sudo.  Plain `rmmod` fails while
PipeWire holds the ALSA control device: always use `scripts/reload.sh`.

When verifying a change on hardware, test at least: capture + decode, two
back-to-back captures (restart path), a non-default size
(`-video_size 3840x2160`), and ALSA capture concurrently with video.

## Hardware safety rules (learned the hard way)

These are not style preferences; violating them has crashed the card's
firmware and wedged a host USB controller port.

1. **Never write property `0x3E/0x0300` with anything but `01 00 02`.**
   It changes the HDMI mode/EDID the card advertises; other values made the
   source renegotiate and left the capture input reporting "no signal".
2. **Control transfers use >= 5 s timeouts (driver: 6 s) and no rapid
   retries.**  After a stream stop the firmware NAKs control requests for
   ~3.5 s.  Short timeouts abort transfers mid-flight; a burst of aborted
   transfers hung the firmware and the xHCI port then stopped reporting
   disconnects.
3. Don't call `usb_set_interface()` / `usb_clear_halt()` in the start path;
   they are unnecessary (see DEVELOPMENT_LOG problem 2).
4. Don't run undocumented register experiments against the user's device
   without asking first, and explain the risk.  Read-only status endpoint
   listening and the known init sequence are safe.
5. Recovery if a port is stuck (device unplugged but still listed):
   toggle `/sys/bus/usb/devices/usbN/N-0:1.0/usbN-portM/disable` 1 -> 0.

## Protocol essentials

Full reference: [docs/PROTOCOL.md](docs/PROTOCOL.md).  In short:
1024-byte blocks `ff fe fd | ctr | type | len16 | payload`; `ctr == 0` iff
frame start (wraps 255 -> 1); 21-byte frame header with keyframe flag,
duplicated µs timestamp and frame size; `0xC1` video (one H.264 AU per
frame), `0xC3` audio (4096-byte S16_LE stereo 48 kHz frames).  Encoder
config blob at `0x0050`: kbps LE24 @1, GOP @6, width LE32 @15, height
LE32 @19; it is only applied at stream start.  Interrupt EP `0x82`:
type 1 = HDMI format, type 2 = InfoFrame, type 3 = status; reports are
queued and only sent on change.

Unknown / open: command to mix the 3.5 mm analog input into the audio
stream (needs a Windows USB capture), meaning of type-3 status bits,
remaining bytes of the config blob.

## Kernel code conventions

* Linux kernel coding style; tabs; `SPDX-License-Identifier: GPL-2.0` and
  the copyright header in every source file.
* Support kernels 5.15 to current mainline from one tree.  For API changes,
  add a header probe in `kernel/Kbuild` (grep the target kernel's header,
  define `ELGATO_HAVE_*`) rather than `LINUX_VERSION_CODE` checks;
  `__has_include` for moved headers (in `elgato_4k60sp.h`).
* Locking: `hw_lock` (mutex) guards stream start/stop, `cfg`, users,
  `disconnected`; `v4l2_lock` is the vdev/vb2 lock; `vlock` (spinlock) guards
  video frame assembly and the buffer list; the audio spinlock guards the
  PCM ring.  Never sleep in URB completion; never call
  `snd_pcm_period_elapsed()` with the audio lock held.
* Lifetime: `struct elgato_dev` is freed by the `v4l2_device` release
  callback; the ALSA card holds a `v4l2_device_get()` reference.  After
  `disconnect()` all USB I/O must be skipped (`dev->disconnected`).
* The hardware stream is shared: use `elgato_hw_get()/elgato_hw_put()` with
  `ELGATO_USER_VIDEO` / `ELGATO_USER_AUDIO`, never start/stop it directly.
* vb2: return buffers as `VB2_BUF_STATE_QUEUED` when `start_streaming`
  fails.

## Release checklist

1. Bump the version in `kernel/elgato_4k60sp.h` (`ELGATO_DRIVER_VERSION`)
   **and** `dkms.conf` (`PACKAGE_VERSION`); they must match.
2. Add an entry to [CHANGELOG.md](CHANGELOG.md) (add an `## [Unreleased]`
   section only when there are unreleased changes) and tag the release
   `vX.Y.Z` so the changelog's compare links resolve.
3. Update `docs/PROTOCOL.md` for any protocol knowledge and
   `docs/DEVELOPMENT_LOG.md` for notable problems/fixes.
4. `make -C kernel W=1` clean, `v4l2-compliance -s` clean.

## License

GPL-2.0.  Copyright holders: Saddytech, fearvel.  `LICENSE` contains the
copyright notice followed by the verbatim GPL-2.0 text; never edit the
license text itself.  New contributors add their own `Copyright (C)` line
to the files they change.
