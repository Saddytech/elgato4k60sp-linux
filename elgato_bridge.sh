#!/bin/bash
# Bridges the Elgato 4K60 S+ H.264 V4L2 device to a v4l2loopback virtual camera.
# The virtual camera outputs raw YUV so all apps (OBS, Cheese, Discord, etc.) can use it.
#
# Usage: sudo ./elgato_bridge.sh [start|stop]

REAL_DEV="/dev/video0"
LOOP_DEV="/dev/video1"
PIDFILE="/tmp/elgato_bridge.pid"

start() {
    if [ -f "$PIDFILE" ] && kill -0 "$(cat "$PIDFILE")" 2>/dev/null; then
        echo "Bridge already running (PID $(cat "$PIDFILE"))"
        exit 1
    fi

    # Ensure v4l2loopback is loaded
    if [ ! -e "$LOOP_DEV" ]; then
        modprobe v4l2loopback video_nr=1 card_label="Elgato 4K60 S+" exclusive_caps=1
    fi

    echo "Starting bridge: $REAL_DEV (H.264) -> $LOOP_DEV (raw YUV)"
    ffmpeg -hide_banner -loglevel warning \
        -f v4l2 -input_format h264 -i "$REAL_DEV" \
        -pix_fmt yuv420p -f v4l2 "$LOOP_DEV" &
    echo $! > "$PIDFILE"
    echo "Bridge started (PID $(cat "$PIDFILE"))"
}

stop() {
    if [ -f "$PIDFILE" ]; then
        kill "$(cat "$PIDFILE")" 2>/dev/null
        rm -f "$PIDFILE"
        echo "Bridge stopped"
    else
        echo "Bridge not running"
    fi
}

case "${1:-start}" in
    start) start ;;
    stop)  stop ;;
    *)     echo "Usage: $0 [start|stop]" ;;
esac
