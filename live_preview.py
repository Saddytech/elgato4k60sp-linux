#!/usr/bin/env python3
"""
Elgato 4K60 S+ Live Preview
Pipes video directly to ffplay
"""
import usb.core
import usb.util
import time
import sys
import subprocess
import signal

VID, PID = 0x0fd9, 0x0068
MAGIC = b'\xff\xfe\xfd'
BLOCK_SIZE = 1024
MAX_PAYLOAD = BLOCK_SIZE - 7  # 7-byte header, rest is payload (+ padding)
FRAME_HDR_SIZE = 20  # ts1(8) + ts2(8) + frame_size(4), after a 1-byte prefix

def le_u16(b):
    return b[0] | (b[1] << 8)

def le_u32(b):
    return b[0] | (b[1] << 8) | (b[2] << 16) | (b[3] << 24)

def le_u64(b):
    v = 0
    for i in range(8):
        v |= b[i] << (8 * i)
    return v

class H264Framer:
    """Extract exact H.264 bytes from the device's 1024-byte block stream.

    Block format:
      [0:3]  ff fe fd
      [3]    counter (0 at frame start)
      [4]    type (0xC1 video, 0xC3 audio)
      [5:7]  payload_len (LE u16)
      [7:]   payload bytes (payload_len), then padding to 1024

    For video blocks at counter==0, payload begins with:
      [0]       1-byte prefix (often 0x00)
      [1:21]    20-byte frame header (ts1, ts2, frame_size)
      [21:]     H.264 bytes for this frame

    Continuation blocks (counter>0) contain only H.264 bytes in payload.
    """
    def __init__(self):
        self.in_frame = False
        self.remaining = 0

    def feed_block(self, blk):
        if len(blk) != BLOCK_SIZE:
            return b''
        if blk[0:3] != MAGIC:
            return b''

        counter = blk[3]
        stype = blk[4]
        if stype != 0xC1:
            return b''

        plen = le_u16(blk[5:7])
        if plen < 1 or plen > MAX_PAYLOAD:
            return b''

        payload = blk[7:7+plen]

        # Frame start block
        if counter == 0 and plen >= (1 + FRAME_HDR_SIZE):
            ts1 = le_u64(payload[1:9])
            ts2 = le_u64(payload[9:17])
            if ts1 == ts2:
                frame_size = le_u32(payload[17:21])
                self.in_frame = True
                self.remaining = frame_size
                return self._take(payload[21:])

        if self.in_frame and self.remaining > 0:
            return self._take(payload)

        return b''

    def _take(self, data):
        if self.remaining <= 0:
            self.in_frame = False
            return b''
        if len(data) >= self.remaining:
            out = data[:self.remaining]
            self.remaining = 0
            self.in_frame = False
            return out
        self.remaining -= len(data)
        return data
def main():
    # Find device
    dev = usb.core.find(idVendor=VID, idProduct=PID)
    if not dev:
        print("Device not found!")
        return 1

    try:
        print(f"Found: {dev.product}")
    except Exception:
        print("Found device, but cannot read USB strings (likely permissions). Try running with sudo.")
    
    try:
        if dev.is_kernel_driver_active(0):
            dev.detach_kernel_driver(0)
    except: pass
    
    # Ensure config 2 (matches Windows)
    try:
        cfg = dev.get_active_configuration()
        if cfg.bConfigurationValue != 2:
            dev.set_configuration(2)
            time.sleep(0.3)
    except:
        try:
            dev.set_configuration(2)
            time.sleep(0.3)
        except:
            pass
    
    # Initialize
    print("Initializing...")
    try: dev.ctrl_transfer(0xC1, 0x30, 0x0040, 0, 8, timeout=2000)
    except: pass
    try: dev.ctrl_transfer(0xC1, 0x30, 0x0090, 0, 4, timeout=2000)
    except: pass
    try: dev.ctrl_transfer(0xC1, 0x30, 0x00A0, 0, 4, timeout=2000)
    except: pass
    dev.ctrl_transfer(0x41, 0x31, 0x0084, 0, [0,0,0,0])
    dev.ctrl_transfer(0x41, 0x31, 0x00B8, 0, [0x80,0x80,0x80,0x80])
    dev.ctrl_transfer(0x41, 0x31, 0x00B4, 0, [0])
    dev.ctrl_transfer(0x41, 0x38, 0x0000, 0, [0])
    dev.ctrl_transfer(0x41, 0x3E, 0x0300, 0, [1, 0, 2])
    dev.ctrl_transfer(0x41, 0x31, 0x0088, 0, [0xB0,0,0,0])
    video_cfg = bytes.fromhex('00f7a60000010f00000003002900088007000038040000017017')
    dev.ctrl_transfer(0x41, 0x31, 0x0050, 0, list(video_cfg))
    dev.ctrl_transfer(0x41, 0x31, 0x0080, 0, [1,0,0,0])
    dev.set_interface_altsetting(0, 0)
    try:
        dev.ctrl_transfer(0x41, 0x3E, 0x8002, 0, [1, 0, 6], timeout=2000)
    except:
        pass
    usb.util.claim_interface(dev, 0)
    
    # Start ffplay
    print("Starting ffplay (Ctrl+C to stop)...")
    ffplay = subprocess.Popen(
        ['ffplay', '-hide_banner', '-loglevel', 'warning',
         '-fflags', 'nobuffer', '-flags', 'low_delay', '-framedrop',
         '-f', 'h264', '-i', '-'],
        stdin=subprocess.PIPE,
        stderr=subprocess.DEVNULL
    )
    
    # Buffer to accumulate USB bytes (we'll split into 1024-byte blocks)
    buffer = bytearray()
    framer = H264Framer()
    started = False
    prefill = bytearray()
    
    def cleanup(sig=None, frame=None):
        print("\nStopping...")
        try:
            dev.ctrl_transfer(0x41, 0x31, 0x0080, 0, [0,0,0,0])
        except: pass
        ffplay.terminate()
        sys.exit(0)
    
    signal.signal(signal.SIGINT, cleanup)
    
    try:
        while True:
            try:
                # Windows reads 2048B; matching this keeps throughput high
                data = dev.read(0x81, 2048, timeout=50)
                buffer.extend(data)
                
                # Process complete 1024-byte chunks
                while len(buffer) >= 1024:
                    chunk = buffer[:1024]
                    buffer = buffer[1024:]

                    out = framer.feed_block(bytes(chunk))
                    if not out:
                        continue

                    if not started:
                        prefill.extend(out)
                        sps_pos = prefill.find(b'\x00\x00\x00\x01\x67')
                        if sps_pos < 0:
                            sps_pos = prefill.find(b'\x00\x00\x01\x67')
                        if sps_pos >= 0:
                            ffplay.stdin.write(prefill[sps_pos:])
                            ffplay.stdin.flush()
                            prefill.clear()
                            started = True
                            print("Stream started!")
                        elif len(prefill) > (4 * 1024 * 1024):
                            # Keep the last 1MB to bound memory while still catching SPS across boundaries
                            prefill[:] = prefill[-(1024 * 1024):]
                        continue

                    try:
                        ffplay.stdin.write(out)
                        ffplay.stdin.flush()
                    except BrokenPipeError:
                        cleanup()
                            
            except usb.core.USBTimeoutError:
                pass
            except usb.core.USBError as e:
                print(f"USB Error: {e}")
                break
                
    except Exception as e:
        print(f"Error: {e}")
    finally:
        cleanup()

if __name__ == "__main__":
    main()
