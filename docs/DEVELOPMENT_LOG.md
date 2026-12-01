# Elgato 4K60 S+ Linux Kernel Driver — Development Log

## 1. Starting Point

### The Device
The Elgato Game Capture 4K60 S+ (USB VID `0x0fd9`, PID `0x0068`) is an HDMI capture card with zero official Linux support. No open-source driver exists. The device uses a proprietary USB vendor-class protocol — it does not conform to the USB Video Class (UVC) standard, which is why generic Linux webcam drivers ignore it entirely.

### The Working Userspace Reference
We had `live_preview.py` — a working Python script using `pyusb` that could stream live H.264 video from the device and pipe it to `ffplay`. This script was our Rosetta Stone: it contained the complete USB initialization sequence, the bulk transfer parameters, and the proprietary block-framing protocol, all reverse-engineered from USB packet captures of the Windows driver.

### The Goal
Build a proper Linux kernel module that:
- Registers a `/dev/videoX` V4L2 capture device
- Outputs H.264 frames that any V4L2-aware application can consume
- Works with OBS, ffplay, ffmpeg, and general Linux video tools

---

## 2. Device Protocol (Reverse-Engineered)

### USB Topology
- SuperSpeed (USB 3.0, 5Gbps)
- Single configuration (bConfigurationValue = 2, despite bNumConfigurations = 1)
- Interface 0: Vendor-specific, two bulk endpoints
  - EP 0x81 IN (bulk, 1024-byte max packet, bMaxBurst=0)
  - EP 0x01 OUT (bulk)
- Interface 1: Interrupt endpoint 0x82 (not used for video)

### Initialization Sequence
The device requires a specific sequence of USB vendor control transfers before it will stream. These use `bmRequestType = 0x41` (vendor, host-to-device) for writes and `0xC1` (vendor, device-to-host) for reads:

1. **Read registers** (non-fatal, device may NAK):
   - Read 8 bytes from register `0x0040` (request `0x30`)
   - Read 4 bytes from register `0x0090`
   - Read 4 bytes from register `0x00A0`

2. **Write configuration registers** (all fatal):
   - Write `0x0084` ← `[0,0,0,0]` (reset/clear)
   - Write `0x00B8` ← `[0x80,0x80,0x80,0x80]` (audio config)
   - Write `0x00B4` ← `[0x00]`
   - Command `0x38` ← `[0x00]` (trigger)
   - Property `0x0300` ← `[0x01, 0x00, 0x02]` (format selection)
   - Write `0x0088` ← `[0xB0,0,0,0]` (volume)
   - Write `0x0050` ← 26-byte video configuration blob (resolution, framerate, encoding params)
   - Write `0x0080` ← `[1,0,0,0]` (enable streaming)

3. **Post-enable** (non-fatal):
   - Property `0x8002` ← `[0x01, 0x00, 0x06]`

After this, the device begins sending H.264 video data on bulk endpoint 0x81.

### Block-Framing Protocol
The device does NOT send raw H.264 bytes. Instead, data arrives in **1024-byte blocks** with a proprietary framing layer:

```
Offset  Size  Description
0       3     Magic bytes: 0xFF 0xFE 0xFD
3       1     Counter (0 = frame start, increments for continuation blocks)
4       1     Stream type (0xC1 = video, 0xC3 = audio)
5       2     Payload length (LE u16, max 1017)
7       N     Payload bytes
7+N     pad   Zero-padding to 1024 bytes
```

For **video frame start blocks** (counter == 0, type == 0xC1), the payload has additional structure:

```
Offset  Size  Description
0       1     Prefix byte (usually 0x00)
1       8     Timestamp 1 (LE u64)
9       8     Timestamp 2 (LE u64)
17      4     Frame size in bytes (LE u32)
21      N     First H.264 bytes of the frame
```

The frame start is validated by checking `ts1 == ts2`. The `frame_size` field tells us exactly how many H.264 bytes to expect across subsequent blocks. Continuation blocks (counter > 0) contain pure H.264 payload.

USB bulk reads use 2048-byte transfers, yielding exactly 2 blocks per transfer.

### H.264 Stream Structure
The device outputs H.264 High profile, 1920×1080, yuv420p progressive. Each access unit in the stream is delivered as a separate "frame" in the block protocol. The stream begins with:
- Access Unit Delimiter (NAL type 9)
- SPS (NAL type 7) — Sequence Parameter Set
- PPS (NAL type 8) — Picture Parameter Set
- SEI (NAL type 6) — Supplemental Enhancement Information
- IDR Slice (NAL type 5) — Keyframe (~700KB)

Subsequent frames are Non-IDR Slices (NAL type 1), ranging from 147 bytes (near-skip frames) to tens of KB for normal P-frames.

---

## 3. Kernel Driver Architecture

### Module Structure (`kernel/elgato_4k60sp.c`)

The driver is a single-file Linux kernel module (~870 lines) implementing three subsystems:

**USB Layer:**
- Matches device by VID/PID/interface number using `USB_DEVICE_INTERFACE_NUMBER`
- Probe: discovers bulk IN endpoint, allocates DMA-coherent URB buffers, registers V4L2 device
- Disconnect: kills URBs, frees resources, unregisters V4L2

**V4L2 Layer:**
- Registers a `video_device` with `V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING | V4L2_CAP_READWRITE`
- Single fixed format: `V4L2_PIX_FMT_H264`, 1920×1080
- Uses `videobuf2-vmalloc` for buffer management
- Standard ioctl ops: querycap, enum_fmt, g/s_fmt, enum_input, g/s_parm, etc.

**Streaming Engine:**
- 8 pre-allocated URBs with DMA-coherent 2048-byte buffers
- `start_streaming`: runs hardware init sequence, submits all URBs
- `stop_streaming`: kills URBs, sends disable command (`0x0080 ← [0,0,0,0]`)
- URB completion callback: parses 1024-byte blocks, reassembles frames
- Frame assembly state machine: tracks current buffer, position, remaining bytes
- Completed frames delivered via `vb2_buffer_done()`

---

## 4. Problems Encountered and Their Root Causes

### Problem 1: Control Transfers Returning -EAGAIN (-11)

**Symptom:** The initial register reads (`0x0040`, `0x0090`, `0x00A0`) and ALL writes during hardware init returned `-EAGAIN` (error code -11). The init sequence failed completely. `dmesg` showed `hardware init failed: -11`.

**Root Cause: Non-DMA-safe buffers passed to `usb_control_msg()`.**

The Linux USB stack's `usb_control_msg()` performs DMA directly from/to the provided data buffer. The kernel's DMA engine requires buffers to be in DMA-safe memory — specifically, memory allocated with `kmalloc()` or similar slab allocators. The initial driver code used:

```c
static const u8 z4[4] = { 0, 0, 0, 0 };  // .rodata section — NOT DMA-safe
u8 tmp[8];                                  // stack — NOT DMA-safe
usb_control_msg(..., z4, sizeof(z4), ...);  // DMA from .rodata → UNDEFINED BEHAVIOR
usb_control_msg(..., tmp, sizeof(tmp), ...); // DMA to stack → UNDEFINED BEHAVIOR
```

On x86_64, stack and `.rodata` memory *happens* to be physically contiguous and cache-coherent, so this *sometimes* works. But the xHCI host controller driver performs additional validation and may reject transfers from non-DMA-mapped regions, returning `-EAGAIN`.

**Fix:** Created `elgato_ctrl_read()` and `elgato_ctrl_write()` helper functions that `kmalloc()`/`kmemdup()` a temporary buffer for every control transfer, then `kfree()` it afterward. This guarantees DMA-safe memory for all USB control operations.

Additionally, a retry loop (10 attempts with 5-8ms delays) was added for `-EAGAIN` to handle transient device NAKs, which are normal for the register reads during early initialization.

**After fix:** All writes succeeded. The three initial reads still return `-EAGAIN` even after retries — this is normal device behavior (the registers may not be readable in all states), matching the userspace script's `try/except` handling.

---

### Problem 2: xHCI Endpoint State Corruption from `usb_set_interface()`

**Symptom:** After successful hardware init, all bulk URBs immediately failed with `-EPROTO` (-71, protocol error). `dmesg` showed the xHCI warning: `"Trying to add endpoint 0x81 without dropping it"`.

**Root Cause: Calling `usb_set_interface(intf, 0, 0)` from within the kernel driver.**

The userspace script calls `dev.set_interface_altsetting(0, 0)` as part of its init sequence. The initial kernel driver mirrored this with `usb_set_interface(intf, 0, 0)`. But there's a critical difference in how these two paths work:

**Userspace (pyusb/libusb) path:**
1. pyusb first calls `dev.detach_kernel_driver(0)` — unbinds any kernel driver
2. The interface is now "unclaimed" by any kernel driver
3. pyusb talks to the device via usbfs (a kernel interface for userspace USB access)
4. When usbfs processes `SET_INTERFACE`, the xHCI driver sees the interface as unconfigured and cleanly configures endpoint 0x81 from scratch

**Kernel driver path:**
1. The kernel already configured interface 0, altsetting 0 during device enumeration at probe time
2. Endpoint 0x81 is already in the RUNNING state in the xHCI endpoint context
3. When our driver calls `usb_set_interface(intf, 0, 0)`, the kernel calls `usb_hcd_alloc_bandwidth()` → `xhci_check_bandwidth()`
4. The xHCI driver tries to ADD endpoint 0x81, but it's already configured
5. This triggers the error "Trying to add endpoint 0x81 without dropping it"
6. The endpoint context becomes corrupted — all subsequent URB submissions to ep 0x81 fail with `-EPROTO`

**Fix:** Removed the `usb_set_interface()` call entirely from the kernel driver. The kernel already configured the interface correctly at probe time — we don't need to do it again. Also removed `usb_clear_halt()`, `usb_disable_lpm()`, and `usb_autopm_*()` calls that were not present in the working userspace path.

---

### Problem 3: Corrupted Endpoint State Persists Across Module Reloads

**Symptom:** After fixing both issues above, rebuilding, and reloading the module (`rmmod` + `insmod`), the init sequence now succeeded (`"hardware init OK, submitting 8 URBs"`), but URBs produced zero completions — no callbacks at all, not even errors. URBs hung indefinitely until `usb_kill_urb()` on stream stop.

**Root Cause: xHCI endpoint context corruption survives driver unload/reload.**

The xHCI host controller maintains internal endpoint context data structures in its own memory. When our (old, buggy) driver corrupted the endpoint context with the bad `usb_set_interface()` call, that corruption was stored in the xHCI's internal state. Unloading and reloading the kernel module does NOT reset the xHCI state — the corruption persists for the lifetime of the USB device's connection to that particular xHCI port.

The xHCI endpoint context can only be reset by:
1. Physically unplugging and re-plugging the USB device
2. USB device reset via sysfs (`echo 0 > authorized; echo 1 > authorized`)
3. A full xHCI controller reset (effectively a reboot)

**Fix:** Performed a USB device reset via sysfs:
```bash
echo 0 > /sys/bus/usb/devices/6-1/authorized
sleep 1
echo 1 > /sys/bus/usb/devices/6-1/authorized
```

This caused the USB subsystem to fully de-enumerate the device (the old device number was dropped), then re-enumerate it as a new device (new device number assigned). The xHCI controller allocated fresh endpoint contexts for the new device. After this, the fixed driver was able to submit URBs that completed successfully with data.

---

### Problem 4: OBS Black Screen — V4L2 Buffer Starvation

**Symptom:** After all USB/streaming issues were fixed, `v4l2-ctl --stream-mmap` worked perfectly (300 frames at ~60fps), `ffplay` showed live video, and ffmpeg produced valid MP4 files. But OBS showed a black screen in its Video Capture Device source.

**Root Cause: The device sends a burst of small frames that exhausts OBS's V4L2 buffer pool.**

Analysis of `dmesg` during OBS streaming revealed the exact sequence:

```
+0ms:   Frame 1 starts (705,552 bytes — IDR keyframe)
+35ms:  Frame 1 done, Frame 2 starts (147 bytes)
+35ms:  Frame 2 done, Frame 3 starts (263 bytes)
+35ms:  Frame 3 done
+47ms:  Frame 4 starts (263 bytes), Frame 4 done
+48ms:  Frame 5 starts (1,018 bytes) — NO BUFFERS AVAILABLE → DROPPED
+49ms:  All subsequent frames → DROPPED ("no buffers for frame")
```

The device's H.264 encoder sends each NAL unit group as a separate "frame" in the block protocol. After the large IDR keyframe, it sends several tiny access units (AUD + SEI + Non-IDR Slice) as separate frames. These are real video frames — NAL analysis confirmed they contain actual Non-IDR Slice NAL units (type 1), not just parameter sets.

OBS allocates a small number of V4L2 buffers (typically 4). The driver consumed all 4 in the first ~48ms:
- Buffer 1 → Frame 1 (705KB IDR)
- Buffer 2 → Frame 2 (147 bytes)
- Buffer 3 → Frame 3 (263 bytes)
- Buffer 4 → Frame 4 (263 bytes)
- Frame 5 → **no buffer available** → dropped
- All subsequent frames → dropped forever (OBS never gets a chance to re-queue)

OBS's capture thread dequeues buffers one at a time in a poll loop. By the time it dequeues and re-queues Frame 1's buffer, Frames 2-4 have already consumed the remaining buffers.

**Fix:** Two changes to prevent buffer starvation:
1. Increased `min_queued_buffers` from 2 to 8 — this forces vb2 to require at least 9 buffers before streaming can start
2. Increased minimum buffer count in `queue_setup()` from 2 to 16 — even if the app requests fewer, the driver allocates at least 16

With 16 buffers, the initial burst of 5 frames consumes 5 buffers, leaving 11 available. OBS easily catches up.

Also fixed `queue_setup()` to properly handle the `*num_planes != 0` case (format reuse validation), which some applications exercise.

---

### Problem 5: Apps Like Cheese Don't Detect the Device

**Symptom:** Cheese, and presumably other apps like Discord, Zoom, etc., did not show the Elgato device in their camera list at all.

**Root Cause: Most applications only support raw pixel formats from V4L2 devices.**

V4L2 devices can advertise various pixel formats. Most webcam-oriented applications (Cheese uses GStreamer's `v4l2src`) enumerate the device's supported formats and filter for raw formats they can display directly: `YUYV`, `NV12`, `MJPEG`, etc. Our device only advertises `V4L2_PIX_FMT_H264` — a compressed codec format that requires a full H.264 decoder.

These applications simply skip devices that don't offer any raw format they understand. This is standard behavior, not a bug — most V4L2 capture devices that output H.264 (like hardware encoders) are not expected to be used as webcams.

**Fix: v4l2loopback bridge.**

The solution uses a two-stage pipeline:

```
Elgato HW → kernel driver (/dev/video0, H.264)
                    ↓
              ffmpeg (decode H.264 → raw YUV)
                    ↓
         v4l2loopback (/dev/video1, raw yuv420p)
                    ↓
         Any app (OBS, Cheese, Discord, Zoom, etc.)
```

`v4l2loopback` is a kernel module that creates a virtual V4L2 device. `ffmpeg` reads H.264 from `/dev/video0`, decodes it to raw YUV frames, and writes them to `/dev/video1`. Applications see `/dev/video1` as a normal camera with a raw pixel format.

A helper script `elgato_bridge.sh` manages the ffmpeg process.

---

## 5. Key Technical Lessons

1. **`usb_control_msg()` requires DMA-safe buffers.** Never pass stack variables, `static const` arrays, or `.rodata` pointers. Always `kmalloc()`/`kmemdup()` a buffer, even for tiny 1-4 byte transfers. This is documented but easy to miss, and the failure mode is platform-dependent (works on some machines, fails on others).

2. **`usb_set_interface()` is not the same as userspace `SET_INTERFACE`.** When a kernel driver is bound, the kernel has already configured the interface. Calling `usb_set_interface()` with the same altsetting can corrupt xHCI endpoint state rather than being a harmless no-op. The userspace path through usbfs handles this differently because the interface is unclaimed.

3. **xHCI state outlives kernel modules.** The xHCI host controller maintains its own endpoint context tables in hardware/firmware memory. Corrupting these requires a device-level reset (unplug/replug or sysfs authorized toggle) to clear — simply reloading the driver module is not sufficient.

4. **V4L2 compressed format devices need generous buffer pools.** Hardware encoders can deliver bursts of small access units (parameter sets, near-skip frames) that consume V4L2 buffers faster than applications can recycle them. A minimum of 16 buffers prevents starvation.

5. **H.264 V4L2 devices are invisible to most apps.** The V4L2 ecosystem assumes raw pixel formats for camera-like devices. The standard solution for H.264 capture devices is a v4l2loopback bridge with an ffmpeg decode step.

---

## 6. Final Architecture

```
┌─────────────────┐
│  HDMI Source     │
│  (Console/PC)   │
└───────┬─────────┘
        │ HDMI
┌───────▼─────────┐
│  Elgato 4K60 S+ │  Hardware H.264 encoder
│  (USB 0fd9:0068)│
└───────┬─────────┘
        │ USB 3.0 Bulk (proprietary 1024-byte block protocol)
┌───────▼─────────┐
│  elgato_4k60sp  │  Kernel driver: USB init, block parsing, frame assembly
│  /dev/video0    │  Output: V4L2_PIX_FMT_H264
└───────┬─────────┘
        │
   ┌────┴────────────────────┐
   │                         │
   ▼                         ▼
┌──────────┐   ┌─────────────────────────┐
│ ffplay   │   │ ffmpeg (decode H.264)   │
│ ffmpeg   │   └────────┬────────────────┘
│ (direct) │            │ raw yuv420p
└──────────┘   ┌────────▼────────────────┐
               │ v4l2loopback            │
               │ /dev/video1             │
               │ "Elgato 4K60 S+"       │
               └────────┬────────────────┘
                        │
              ┌─────────┼──────────┐
              ▼         ▼          ▼
           ┌─────┐  ┌──────┐  ┌───────┐
           │ OBS │  │Cheese│  │Discord│
           └─────┘  └──────┘  │Zoom   │
                               └───────┘
```

---

## 7. Driver rework (v0.3.0)

The v0.2.0 driver no longer built on current kernels and had several
latent bugs.  The protocol was re-examined on hardware first; the results
are in [PROTOCOL.md](PROTOCOL.md).

### Problems found and fixed

| # | Problem | Fix |
|---|---|---|
| 1 | Did not compile on kernel >= 6.16: `vb2_ops.wait_prepare/wait_finish` were removed. | Kbuild probes the target kernel's headers (also for `min_queued_buffers` vs `min_buffers_needed` and `<linux/unaligned.h>`), so one tree builds from 5.15 to 7.x under DKMS. |
| 2 | **Restarting a stream failed** (e.g. OBS changing a setting): after a stop the firmware NAKs control requests for ~3.5 s; the 2 s timeout aborted the transfer, and the 10x retry loop only handled `-EAGAIN`. Rapid aborted retries can crash the firmware. | 6 s control timeout, one retry after 1 s. Stop -> start now just blocks ~3 s and succeeds (verified back-to-back). |
| 3 | **Use-after-free on unplug** while an application had the device open: `disconnect()` freed the device structure immediately (`video_device_release_empty`). | Lifetime tied to the `v4l2_device` refcount (and the ALSA card holds a reference); `vb2_video_unregister_device()`; URBs and hardware stopped under a lock with a `disconnected` flag. |
| 4 | `start_streaming` failure returned buffers in `ERROR` state; vb2 requires `QUEUED`. | Fixed. |
| 5 | Lost or short transfers silently misaligned the block parser; partial frames were delivered and decoded as garbage until the next IDR. | Staging buffer and magic resync; per-stream block counter continuity check (0 = frame start, wraps 255 -> 1); after any loss, frames are dropped until the next keyframe (at most 250 ms at the default GOP). |
| 6 | Fixed 1080p only, no frame size / interval enumeration (OBS shows an empty resolution list). | `ENUM_FRAMESIZES` (720p, 1080p, 1440p, 2160p, all verified), `ENUM_FRAMEINTERVALS` from the HDMI input rate. |
| 7 | No keyframe information for applications. | The frame header's flag byte marks IDRs; buffers carry `V4L2_BUF_FLAG_KEYFRAME` / `PFRAME`. |
| 8 | Bitrate / GOP hard-coded. | `video_bitrate` and `video_gop_size` controls (applied at stream start, grabbed while streaming), module parameters for defaults. |
| 9 | No input status. | Status interrupt endpoint (interface 1) parsed: HDMI format, HDR InfoFrame, no-signal; exposed via `ENUM_INPUT` status, `V4L2_CID_DV_RX_POWER_PRESENT`, `V4L2_EVENT_SOURCE_CHANGE`, and sysfs `signal`. |
| 10 | Audio ignored. | ALSA capture device (S16_LE, 48 kHz, stereo) fed from the `0xC3` stream; shares the hardware stream with video by reference counting; lost blocks are replaced by silence to keep channel alignment. |
| 11 | Bridge script hard-coded `/dev/video0` and forced `v4l2loopback video_nr=1`, colliding with webcams and OBS Virtual Camera. | Stable `/dev/elgato-4k60sp` udev symlink; bridge uses auto-numbered loopback devices and is opt-in. OBS reads the H.264 node directly, so no bridge is needed for the main use case. |
| 12 | Card listed as a camera in browsers / call apps, HDMI audio could become the default microphone. | WirePlumber policy disables the PipeWire camera node and lowers the audio priority. |
| 13 | No suspend/resume handling. | Stream stopped on suspend and re-initialised on resume. |

`v4l2-compliance -s`: 57/57 passed, 0 warnings.

### Lessons from probing

* **Never experiment with property `0x0300`.** It changes the HDMI mode the
  card advertises; the source renegotiated and the card ended up reporting
  "no signal" on the capture path.
* A burst of timed-out control transfers against the hung card left the
  host controller's port (AMD Promontory 21, `xhci-pci-prom21`) stuck:
  its PORTSC register kept reporting a connected high-speed device after the
  card was physically unplugged, so no disconnect was ever reported.
  Writing `1` then `0` to `/sys/bus/usb/devices/usbN/N-0:1.0/usbN-portM/disable`
  cleared it without a reboot.
* The analog 3.5 mm input is not part of the captured audio with the known
  init sequence; this needs a Windows USB capture with the analog input
  enabled.
