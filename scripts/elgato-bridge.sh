#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# OPTIONAL raw-video bridge for the Elgato 4K60 S+.
#
# The driver delivers H.264, which OBS and ffmpeg/mpv/ffplay consume
# directly.  Apps that only accept raw video (webcam-style apps) can use
# this bridge: ffmpeg decodes the stream into a v4l2loopback device named
# "Elgato 4K60 S+ (raw)".  Note that this device *is* listed as a camera by
# such apps - that is its purpose - so only run it when you need it.
#
# Needs: ffmpeg, v4l2loopback (and v4l2loopback-ctl if v4l2loopback is
# already loaded, e.g. by OBS Virtual Camera).  Run as root the first time
# so the loopback device can be created.
#
# Environment:
#   ELGATO_DEVICE   source node   (default /dev/elgato-4k60sp)
#   ELGATO_SIZE     WxH to request from the encoder (default 1920x1080)
#   ELGATO_PIXFMT   output pixel format (default yuv420p; yuyv422 for
#                   apps that need YUYV)
set -eu

SRC=${ELGATO_DEVICE:-/dev/elgato-4k60sp}
SIZE=${ELGATO_SIZE:-1920x1080}
PIXFMT=${ELGATO_PIXFMT:-yuv420p}
LABEL="Elgato 4K60 S+ (raw)"

find_loop() {
	for n in /sys/class/video4linux/video*; do
		[ -e "$n/name" ] || continue
		if [ "$(cat "$n/name")" = "$LABEL" ]; then
			echo "/dev/$(basename "$n")"
			return 0
		fi
	done
	return 1
}

[ -e "$SRC" ] || { echo "capture device $SRC not found (driver loaded? card plugged in?)" >&2; exit 1; }

LOOP=$(find_loop || true)
if [ -z "$LOOP" ]; then
	if [ ! -d /sys/module/v4l2loopback ]; then
		# video_nr is left automatic so no existing /dev/videoN is taken
		modprobe v4l2loopback devices=1 exclusive_caps=1 card_label="$LABEL"
	elif command -v v4l2loopback-ctl >/dev/null; then
		v4l2loopback-ctl add -n "$LABEL" -x 1 >/dev/null
	else
		echo "v4l2loopback is already loaded (OBS Virtual Camera?) and v4l2loopback-ctl" >&2
		echo "is not installed; install v4l2loopback-utils to add a device." >&2
		exit 1
	fi
	sleep 0.5
	LOOP=$(find_loop) || { echo "could not create loopback device" >&2; exit 1; }
fi

echo "bridging $SRC (H.264 $SIZE) -> $LOOP ($PIXFMT)"
exec ffmpeg -hide_banner -loglevel warning \
	-f v4l2 -input_format h264 -video_size "$SIZE" -i "$SRC" \
	-pix_fmt "$PIXFMT" -f v4l2 "$LOOP"
