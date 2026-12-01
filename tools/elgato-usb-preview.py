#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Elgato Game Capture 4K60 S+ - userspace fallback / protocol reference.

Talks to the card directly over libusb (no kernel driver needed), extracts
the H.264 elementary stream and plays it with ffplay or writes it to a file.
If the kernel driver is bound it is detached while this runs and re-attached
on exit.

  python3 tools/elgato-usb-preview.py                    # live preview
  python3 tools/elgato-usb-preview.py -o capture.h264    # record
  python3 tools/elgato-usb-preview.py -s 3840x2160 -b 80000 -o - | mpv -

Needs pyusb and either root or udev/71-elgato-4k60sp-usbfs.rules.

Copyright (C) 2026 Saddytech
Copyright (C) 2026 fearvel
"""
import argparse
import signal
import struct
import subprocess
import sys

import usb.core
import usb.util

VID, PID = 0x0FD9, 0x0068
EP_BULK_IN = 0x81
BLOCK = 1024
HDR = 7
FRAME_HDR = 21          # flags(1) + ts(8) + ts(8) + size(4)
TYPE_VIDEO = 0xC1
# Firmware NAKs control requests for ~3.5 s after a stop; never use a
# short timeout here (aborted transfers can crash the firmware).
CTRL_TIMEOUT_MS = 6000

CFG_TEMPLATE = bytes.fromhex('00f7a60000010f00000003002900088007000038040000017017')


def video_cfg(width, height, kbps, gop):
    cfg = bytearray(CFG_TEMPLATE)
    cfg[1:4] = kbps.to_bytes(3, 'little')
    cfg[6] = gop
    struct.pack_into('<II', cfg, 15, width, height)
    return bytes(cfg)


class Device:
    def __init__(self):
        self.dev = usb.core.find(idVendor=VID, idProduct=PID)
        if self.dev is None:
            sys.exit("Elgato 4K60 S+ (0fd9:0068) not found")
        self.detached = []
        for intf in (0, 1):
            try:
                if self.dev.is_kernel_driver_active(intf):
                    self.dev.detach_kernel_driver(intf)
                    self.detached.append(intf)
            except usb.core.USBError as e:
                sys.exit(f"cannot access device ({e}); run as root or install "
                         "udev/71-elgato-4k60sp-usbfs.rules")
        usb.util.claim_interface(self.dev, 0)

    def write(self, req, value, data):
        self.dev.ctrl_transfer(0x41, req, value, 0, bytes(data), timeout=CTRL_TIMEOUT_MS)

    def read(self, req, value, length):
        return self.dev.ctrl_transfer(0xC1, req, value, 0, length, timeout=CTRL_TIMEOUT_MS)

    def start(self, cfg):
        for reg, n in ((0x0040, 8), (0x0090, 4), (0x00A0, 4)):
            try:
                self.read(0x30, reg, n)
            except usb.core.USBError:
                pass
        self.write(0x31, 0x0084, [0, 0, 0, 0])
        self.write(0x31, 0x00B8, [0x80] * 4)
        self.write(0x31, 0x00B4, [0])
        self.write(0x38, 0x0000, [0])
        self.write(0x3E, 0x0300, [1, 0, 2])
        self.write(0x31, 0x0088, [0xB0, 0, 0, 0])
        self.write(0x31, 0x0050, cfg)
        self.write(0x31, 0x0080, [1, 0, 0, 0])
        try:
            self.write(0x3E, 0x8002, [1, 0, 6])
        except usb.core.USBError:
            pass

    def stop(self):
        try:
            self.write(0x31, 0x0080, [0, 0, 0, 0])
        except usb.core.USBError:
            pass

    def close(self):
        usb.util.release_interface(self.dev, 0)
        for intf in self.detached:
            try:
                self.dev.attach_kernel_driver(intf)
            except usb.core.USBError:
                pass


class Framer:
    """Reassemble H.264 frames from the 1 KiB block stream (see docs/PROTOCOL.md)."""

    def __init__(self):
        self.frame = None
        self.size = 0
        self.next_ctr = None
        self.have_key = False

    def feed(self, blk):
        """Returns a complete frame (bytes) or None."""
        if blk[:3] != b'\xff\xfe\xfd' or blk[4] != TYPE_VIDEO:
            return None
        ctr = blk[3]
        plen = blk[5] | blk[6] << 8
        payload = blk[HDR:HDR + plen]
        if ctr == 0:
            if len(payload) < FRAME_HDR:
                self.frame = None
                return None
            ts1, ts2, size = struct.unpack_from('<QQI', payload, 1)
            key = payload[0] & 1
            if ts1 != ts2 or (not self.have_key and not key):
                self.frame = None
                self.next_ctr = None
                return None
            self.have_key = True
            self.frame = bytearray()
            self.size = size
            payload = payload[FRAME_HDR:]
        elif ctr != self.next_ctr:
            # lost data: drop until the next keyframe
            self.frame = None
            self.have_key = False
            self.next_ctr = None
            return None
        self.next_ctr = 1 if ctr == 255 else ctr + 1
        if self.frame is None:
            return None
        self.frame += payload[:self.size - len(self.frame)]
        if len(self.frame) == self.size:
            out, self.frame = bytes(self.frame), None
            return out
        return None


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[1],
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('-s', '--size', default='1920x1080',
                    choices=['1280x720', '1920x1080', '2560x1440', '3840x2160'])
    ap.add_argument('-b', '--bitrate', type=int, default=42743, help='kbit/s')
    ap.add_argument('-g', '--gop', type=int, default=15, help='keyframe interval')
    ap.add_argument('-o', '--output', help="write H.264 to file ('-' = stdout) instead of ffplay")
    args = ap.parse_args()
    width, height = map(int, args.size.split('x'))

    if args.output == '-':
        sink, proc = sys.stdout.buffer, None
    elif args.output:
        sink, proc = open(args.output, 'wb'), None
    else:
        proc = subprocess.Popen(['ffplay', '-hide_banner', '-loglevel', 'warning',
                                 '-fflags', 'nobuffer', '-flags', 'low_delay',
                                 '-framedrop', '-f', 'h264', '-i', '-'],
                                stdin=subprocess.PIPE)
        sink = proc.stdin

    dev = Device()
    running = True

    def on_signal(*_):
        nonlocal running
        running = False
    signal.signal(signal.SIGINT, on_signal)
    signal.signal(signal.SIGTERM, on_signal)

    log = sys.stderr
    print(f"starting {width}x{height} {args.bitrate} kbit/s gop {args.gop} "
          "(first frame takes ~1.5 s)", file=log)
    dev.start(video_cfg(width, height, args.bitrate, args.gop))
    framer = Framer()
    pending = bytearray()
    frames = 0
    try:
        while running:
            try:
                pending += dev.dev.read(EP_BULK_IN, 2 * BLOCK, timeout=100)
            except usb.core.USBTimeoutError:
                continue
            off = 0
            while len(pending) - off >= BLOCK:
                if pending[off:off + 3] != b'\xff\xfe\xfd':
                    nxt = pending.find(b'\xff\xfe\xfd', off + 1)
                    off = nxt if nxt >= 0 else len(pending)
                    continue
                frame = framer.feed(pending[off:off + BLOCK])
                off += BLOCK
                if frame:
                    sink.write(frame)
                    frames += 1
            del pending[:off]
            if proc and proc.poll() is not None:
                break
    except BrokenPipeError:
        pass
    finally:
        dev.stop()
        dev.close()
        print(f"\nstopped after {frames} frames", file=log)
        try:
            sink.close()
        except BrokenPipeError:
            pass
        if proc:
            proc.wait()


if __name__ == '__main__':
    main()
