# Elgato Game Capture 4K60 S+ (0fd9:0068): USB protocol

Everything here was observed on real hardware (firmware registers `0x0090` =
`14041400`, `0x00A0` = `19101700`, bcdDevice 4.04).  Statements marked
**verified** were tested by changing a value and measuring the effect;
everything else is copied from captures of the Windows driver and is
treated as opaque.

## USB topology

| Interface | Endpoint | Type | Use |
|---|---|---|---|
| 0 (vendor) | `0x81` IN | bulk, 512 B (HS) / 1024 B (SS) | video + audio stream |
| 0 (vendor) | `0x01` OUT | bulk | unused |
| 1 (vendor) | `0x82` IN | interrupt, 64 B | HDMI status reports |

Single configuration, `bConfigurationValue = 2`.  The device works at both
High Speed and SuperSpeed; even 4K at ~105 Mbit/s fits in USB 2.0.
`bInterval = 32` on `0x82` is out of spec for High Speed; Linux clamps it.

Control requests are vendor requests to interface 0:
`bmRequestType` `0x41` (OUT) / `0xC1` (IN).

## Starting and stopping the stream

```
IN  0x30 wValue=0x0040 len 8      -> 00000000 27000000   (optional)
IN  0x30 wValue=0x0090 len 4      -> 14041400            (optional)
IN  0x30 wValue=0x00A0 len 4      -> 19101700            (optional)
OUT 0x31 wValue=0x0084  00 00 00 00
OUT 0x31 wValue=0x00B8  80 80 80 80
OUT 0x31 wValue=0x00B4  00
OUT 0x38 wValue=0x0000  00
OUT 0x3E wValue=0x0300  01 00 02          (see warning below)
OUT 0x31 wValue=0x0088  B0 00 00 00
OUT 0x31 wValue=0x0050  <26-byte encoder configuration>
OUT 0x31 wValue=0x0080  01 00 00 00      enable stream
OUT 0x3E wValue=0x8002  01 00 06          (optional, errors ignored)

OUT 0x31 wValue=0x0080  00 00 00 00      disable stream
```

No `SET_INTERFACE` / `clear_halt` is needed.

### Timing (verified)

* First stream data arrives **1.2-1.5 s** after the enable write.
* After a disable, the firmware **NAKs control requests for ~3.1-3.6 s**.
  A restart inside that window simply blocks in the first writes.  With a
  2 s timeout the transfer is aborted and the restart fails; repeatedly
  aborting transfers with short timeouts crashed the firmware (it dropped
  off the bus and re-enumerated).  **Use >= 5 s timeouts and never retry
  rapidly.**  The driver uses 6 s and at most one retry after 1 s.
* Re-writing `0x0050` while streaming is accepted but **ignored**:
  configuration only applies at stream start.

### Encoder configuration blob (`0x0050`)

```
00 F7 A6 00 00 01 0F 00 00 00 03 00 29 00 08 80 07 00 00 38 04 00 00 01 70 17
   \______/       ^^                      \_________/ \_________/
   kbit/s (LE24)  GOP                     width LE32  height LE32
```

| Bytes | Meaning | Status |
|---|---|---|
| 1-3 | bitrate in kbit/s, LE24 (`0xA6F7` = 42743) | **verified** 10/20/42.7/100 Mbit/s measured |
| 6 | GOP length in frames | **verified** 15, 30, 60 |
| 15-18 | output width, LE32 | **verified** 1280, 1920, 2560, 3840 |
| 19-22 | output height, LE32 | **verified** 720, 1080, 1440, 2160 |
| 12 | `0x29` (looks like H.264 level 4.1) | encoder picks the level itself (4.0 @1080p, 5.0 @1440p, 5.1 @2160p) |
| 23-25 | `01 70 17` | not the frame rate: changing `0x1770` (6000) or byte 23 had no effect |
| others | unknown | kept as captured |

The encoder scales to the configured size; the **frame rate follows the
HDMI input**.  Output is H.264 High profile, 4:2:0, 8 bit.

## Bulk stream framing

The bulk endpoint delivers **1024-byte blocks** (two 512-byte packets at
High Speed, never a short packet):

```
[0:3]  ff fe fd          magic
[3]    counter           0 on the first block of a frame, then 1,2,...,255,1,2,...
[4]    stream type       0xC1 video, 0xC3 audio
[5:7]  payload length    LE16, <= 1017
[7:]   payload, zero padded to 1024 bytes
```

The counter is **0 exactly on the first block of a frame** and wraps
255 -> 1 (skipping 0), so any other discontinuity means lost data.
Video and audio blocks interleave, each type with its own counter.

The first block of a frame starts with a 21-byte header:

```
[0]      flags      bit 0 = keyframe (IDR)       (verified: 1 on every IDR)
[1:9]    timestamp  LE64, microseconds
[9:17]   timestamp  repeated (identical)
[17:21]  frame size LE32, bytes of payload that follow across blocks
```

### Video (`0xC1`)

One H.264 access unit per frame, Annex-B, each starting with an AUD
(`00 00 00 01 09`).  IDR frames carry SPS + PPS + SEI + IDR slice; with the
default GOP of 15 an IDR arrives every 250 ms at 60 fps.  At 1080p/42.7
Mbit/s IDRs are ~550-650 KB and P-frames 10-65 KB.

### Audio (`0xC3`)

Frames of **4096 bytes = 1024 sample frames of S16_LE stereo, 48 kHz**
(~46.9 frames/s), split over 5 blocks (996 + 3 x 1017 + 49 payload bytes).
Note that 1017 is not a multiple of 4: sample frames straddle blocks.

Only HDMI-embedded audio is carried with the init sequence above.  The
card's 3.5 mm analog input is **not** mixed in: with audio playing into the
jack the PCM stays digital silence, and none of the tried variants of
`0x00B4`, `0x0088`, `0x8002` changed that.  Finding the analog-input
command needs a USB capture of the Windows software with the analog input
enabled.

## Status interrupt endpoint (`0x82`)

64-byte messages starting with `ff fe fd <type>`.  Messages are **queued
while nobody reads the endpoint** and are only sent on changes, so after a
driver reload the current state is unknown until the next change.

| Type | Layout | Meaning |
|---|---|---|
| `01` | `[4:8]` height, `[8:12]` width, `[12:14]` fps, `[14:16]` `02 00`, `[16:20]` audio rate, `[20:22]` channels, `[24:26]` bits | HDMI input format. All zero = no signal, all `0xff` = receiver not locked |
| `02` | `[4]` InfoFrame type, then InfoFrame body | HDMI InfoFrame; `87 01 1a ...` = HDR Dynamic Range and Mastering InfoFrame, all zero = none |
| `03` | `[4]` flags | status, values `01` and `03` observed |

Example: `ff fe fd 01 38 04 00 00 80 07 00 00 3c 00 02 00 80 bb 00 00 02 00 00 00 10 00`
= 1920x1080@60, 48000 Hz, 2 ch, 16 bit.

## Warning: property `0x0300`

`0x3E / 0x0300` is **not** an audio setting even though its value affects
the audio stream.  Changing byte 2 away from `02` changes what the card
advertises on its HDMI input (EDID / mode): the source renegotiated (the
input reported 3840x2160, then no signal), video stopped for several
restarts, and once the card ended in a state where the capture input
reported no signal while passthrough worked.  **Always write `01 00 02`.**
