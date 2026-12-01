# elgato4k60sp-linux

**Unofficial Linux driver for the Elgato Game Capture 4K60 S+ (USB `0fd9:0068`)**

A V4L2 + ALSA kernel driver for the 4K60 S+, which has no official Linux
support.  The card's hardware H.264 encoder output is exposed as a normal
video capture device that OBS uses directly, and HDMI audio as an ALSA
capture device.  Built by reverse-engineering the USB protocol
([docs/PROTOCOL.md](docs/PROTOCOL.md)).

> ⚠️ Unofficial, community-developed. Not affiliated with, endorsed or
> supported by Elgato/Corsair. Use at your own risk.

## Features

- **V4L2 H.264 capture**: 1280×720, 1920×1080, 2560×1440, 3840×2160 at the HDMI input frame rate (60 fps tested)
- **Works in OBS out of the box**: "Video Capture Device (V4L2)", OBS decodes H.264 itself, no bridge needed
- **Adjustable bitrate (2–140 Mbit/s) and keyframe interval** as V4L2 controls
- **Keyframe-aware**: buffers flagged as key/P frames; after any data loss frames are held back until the next keyframe instead of showing corruption
- **HDMI audio** as an ALSA capture device (48 kHz stereo)
- **HDMI signal detection**: input resolution/rate, no-signal status, HDR InfoFrame, source-change events
- **DKMS**: rebuilt automatically on kernel updates; loads automatically when the card is plugged in
- **Doesn't masquerade as a webcam**: not offered as a camera to browsers or call apps, its audio never becomes the default microphone, no fixed `/dev/videoN` numbers
- Hot-unplug safe, suspend/resume, `v4l2-compliance` clean (57/57)

| Device | USB ID | Status |
|---|---|---|
| Elgato Game Capture 4K60 S+ | `0fd9:0068` | ✅ video, ✅ HDMI audio, ❌ 3.5 mm analog input (see [limitations](#known-limitations)) |

## Installation

### 1. Dependencies

```bash
# Arch / EndeavourOS / Manjaro
sudo pacman -S --needed dkms linux-headers v4l-utils ffmpeg

# Debian / Ubuntu
sudo apt install dkms linux-headers-$(uname -r) v4l-utils ffmpeg

# Fedora
sudo dnf install dkms kernel-devel v4l-utils ffmpeg
```

Kernel 5.15 or newer (tested up to 7.3).

### 2. Install

```bash
git clone https://github.com/Fearvel/elgato4k60sp-linux.git
cd elgato4k60sp-linux
sudo make install
systemctl --user restart wireplumber   # once, as your normal user
```

`make install` registers the driver with DKMS, installs the udev rule
(`/dev/elgato-4k60sp`), the WirePlumber policy and a commented
`/etc/modprobe.d/elgato-4k60sp.conf`, and loads the driver.  From then on
it loads by itself whenever the card is plugged in.

Check:

```bash
v4l2-ctl -d /dev/elgato-4k60sp --all
cat /sys/bus/usb/drivers/elgato_4k60sp/*:*.0/signal   # e.g. 1920x1080@60 audio=48000Hz/2ch/16bit
```

Uninstall with `sudo make uninstall`.

## Using it with OBS

1. **Sources → + → Video Capture Device (V4L2)**
2. Device: **Elgato 4K60 S+**
3. Video format: **H.264**, pick a resolution (720p … 2160p)
4. Audio: **Sources → + → Audio Input Capture (PipeWire/PulseAudio)** → *Elgato 4K60 S+ HDMI*

Notes:
- Starting the stream takes ~1.5 s.  Restarting right after a stop
  (e.g. changing a setting in OBS) takes up to ~5 s because the card's
  firmware is busy for ~3.5 s after stopping.  That's expected.
- Bitrate and keyframe interval show up as controls (`video_bitrate`,
  `video_gop_size`).  They apply the next time the stream starts and are
  locked while streaming.  The default (42.7 Mbit/s, keyframe every 15
  frames) is what the Windows software uses.

## Other applications

```bash
# low-latency preview
ffplay -fflags nobuffer -flags low_delay -f v4l2 -input_format h264 -video_size 1920x1080 -i /dev/elgato-4k60sp

# record video + audio without re-encoding the video
ffmpeg -f v4l2 -input_format h264 -video_size 1920x1080 -i /dev/elgato-4k60sp \
       -f alsa -i hw:CARD=Elgato4K60SP -c:v copy -c:a aac capture.mkv

# 4K at 80 Mbit/s
v4l2-ctl -d /dev/elgato-4k60sp -c video_bitrate=80000000
ffmpeg -f v4l2 -input_format h264 -video_size 3840x2160 -i /dev/elgato-4k60sp -c copy 4k.mkv
```

### Why it is not listed as a camera

The card is a capture device.  The WirePlumber policy
([wireplumber/51-elgato-4k60sp.conf](wireplumber/51-elgato-4k60sp.conf))
hides it from PipeWire's camera list, which is what browsers, Discord and
call apps use, and gives its audio input the lowest priority so it is never
picked as your default microphone.  It is still available to select
manually.  Apps that open V4L2 directly (OBS, ffmpeg, mpv) are not
affected.  Install with `scripts/install.sh --no-wireplumber` if you *want*
camera apps to see it.

### Optional: raw video for webcam-style apps

Apps that can't decode H.264 can use the opt-in bridge, which decodes into
a v4l2loopback device named "Elgato 4K60 S+ (raw)".  This device *is*
visible to camera apps, which is its purpose.

```bash
sudo pacman -S v4l2loopback-dkms   # or your distro's package
sudo scripts/elgato-bridge.sh      # Ctrl+C to stop
```

To run it automatically whenever the card is connected, see the comments in
[scripts/elgato-bridge.service](scripts/elgato-bridge.service).  It costs
a full H.264 decode on the CPU and adds latency, so don't use it for OBS.

## Configuration

Module parameters (`/etc/modprobe.d/elgato-4k60sp.conf`):

| Parameter | Default | Meaning |
|---|---|---|
| `bitrate_kbps` | 42743 | default bitrate (2000–140000) |
| `gop` | 15 | default keyframe interval in frames (1–255) |
| `audio` | 1 | register the ALSA HDMI audio device |
| `video_nr` | -1 | fixed `/dev/videoN` number |
| `num_urbs` | 32 | bulk transfers in flight (2–64) |

sysfs (`/sys/bus/usb/drivers/elgato_4k60sp/<intf>/`): `signal` (HDMI
input), `stats` (frames, drops by reason, resyncs, USB errors).
`v4l2-ctl -d /dev/elgato-4k60sp --log-status` prints the same to the kernel log.

## Troubleshooting

**`rmmod: Module elgato_4k60sp is in use`**: PipeWire keeps the sound
card's control device open.  Use `sudo scripts/reload.sh`, which unbinds
the device first.

**Black picture / nothing arrives**: check `signal` in sysfs.  `no signal`
means the card doesn't see an HDMI source; check the source's output mode
(the capture input needs a mode the card supports; passthrough may still
show a picture).

**Stuck USB port** (the card was unplugged but `lsusb` still lists it, or
it doesn't come back when plugged in): the host controller's port state can
get stuck after the card's firmware hangs.  Reset just that port (find it
with `lsusb -t`, e.g. bus 6 port 7):

```bash
P=/sys/bus/usb/devices/usb6/6-0:1.0/usb6-port7/disable
echo 1 | sudo tee $P; sleep 2; echo 0 | sudo tee $P
```

**Frame drops**: `stats` tells you why.  `drop_nobuf` means the application
didn't return buffers fast enough.  `drop_corrupt` / `resync` / `urb_errors`
point at USB problems; prefer a rear USB 3 port with a short cable.

## Known limitations

- **3.5 mm analog audio input is not captured.**  Only HDMI-embedded audio
  is.  The command that mixes in the analog input is still unknown (needs a
  USB capture from the Windows software with the analog input enabled).
- The frame rate follows the HDMI input; the encoder can't change it.
- Restart latency of up to ~5 s (firmware limitation, see above).
- HDR sources are detected (`signal` shows `hdr`); whether/how the encoder
  tone-maps is untested.

## Userspace fallback

[tools/elgato-usb-preview.py](tools/elgato-usb-preview.py) streams via
libusb without the kernel driver (it temporarily detaches it).  It is
useful for testing and as a readable protocol reference.

```bash
pip install pyusb
sudo python3 tools/elgato-usb-preview.py               # live preview with ffplay
sudo python3 tools/elgato-usb-preview.py -s 3840x2160 -o capture.h264
```

To run it without sudo, install
[udev/71-elgato-4k60sp-usbfs.rules](udev/71-elgato-4k60sp-usbfs.rules)
(or `scripts/install.sh --usbfs-access`).

## Development

```bash
make                 # build kernel/elgato_4k60sp.ko for the running kernel
sudo make reload     # unload whatever is loaded, load the fresh build
v4l2-compliance -d /dev/elgato-4k60sp -s
```

| Path | Contents |
|---|---|
| `kernel/elgato_core.c` | USB probe/disconnect, hardware control, stream parser, status endpoint, PM, sysfs |
| `kernel/elgato_video.c` | V4L2 node, controls, videobuf2, frame assembly |
| `kernel/elgato_audio.c` | ALSA PCM capture |
| `kernel/Kbuild` | module build with kernel-header feature probes |
| `dkms.conf` | DKMS package definition |
| `scripts/` | install / uninstall / reload, optional raw-video bridge |
| `udev/`, `wireplumber/`, `modprobe.d/` | system integration |
| `tools/elgato-usb-preview.py` | userspace fallback |
| `docs/PROTOCOL.md` | USB protocol reference |
| `docs/DEVELOPMENT_LOG.md` | development history, problems and fixes |
| `CHANGELOG.md` | release notes |
| `CLAUDE.md` | guidance for AI coding agents (build/test, hardware safety rules, conventions) |

## License

GPL-2.0, see [LICENSE](LICENSE).

Copyright (C) 2026 Saddytech
Copyright (C) 2026 fearvel

## Acknowledgments

- Original protocol work and driver by Saddytech, from USB captures of the Windows driver
- v4l2loopback by [@umlaeute](https://github.com/umlaeute/v4l2loopback)
