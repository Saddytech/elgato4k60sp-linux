#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Reload the elgato_4k60sp driver.
#
# PipeWire/WirePlumber keeps the card's ALSA control device open, which pins
# the module, so plain "rmmod" fails with "Module is in use".  Unbinding the
# USB interfaces first removes the sound card; WirePlumber then lets go.
#
# Usage: sudo scripts/reload.sh [path/to/elgato_4k60sp.ko]
#        (without an argument the installed module is loaded via modprobe)
set -eu

MOD=elgato_4k60sp
DRV=/sys/bus/usb/drivers/$MOD

[ "$(id -u)" -eq 0 ] || { echo "run as root" >&2; exit 1; }

unload() {
	[ -d /sys/module/$MOD ] || return 0
	if [ -d "$DRV" ]; then
		for intf in "$DRV"/*:*; do
			[ -e "$intf" ] || continue
			echo "unbinding $(basename "$intf")"
			echo "$(basename "$intf")" > "$DRV/unbind" 2>/dev/null || true
		done
	fi
	i=0
	while ! rmmod $MOD 2>/dev/null; do
		i=$((i + 1))
		if [ $i -ge 20 ]; then
			echo "module still in use; holders:" >&2
			fuser -v /dev/snd/* /dev/video* 2>&1 | grep -v "^$" >&2 || true
			exit 1
		fi
		sleep 0.25
	done
	echo "unloaded $MOD"
}

unload
if [ $# -ge 1 ]; then
	modprobe -a videobuf2-vmalloc videobuf2-v4l2 snd-pcm
	insmod "$1"
	echo "loaded $1"
else
	modprobe $MOD
	echo "loaded $MOD ($(modinfo -F version $MOD 2>/dev/null || echo '?'))"
fi
