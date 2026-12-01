#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Remove everything scripts/install.sh installed.
# /etc/modprobe.d/elgato-4k60sp.conf is kept if it was modified.
set -eu

NAME=elgato-4k60sp
MOD=elgato_4k60sp
SRC=$(cd "$(dirname "$0")/.." && pwd)

[ "$(id -u)" -eq 0 ] || { echo "run as root (sudo)" >&2; exit 1; }

if [ -d /sys/module/$MOD ]; then
	for intf in /sys/bus/usb/drivers/$MOD/*:*; do
		[ -e "$intf" ] && echo "$(basename "$intf")" > /sys/bus/usb/drivers/$MOD/unbind || true
	done
	sleep 0.5
	rmmod $MOD || echo "warning: could not unload $MOD (in use?)" >&2
fi

if command -v dkms >/dev/null; then
	for v in $(dkms status -m $NAME 2>/dev/null | sed -n "s|^$NAME/\([^,:]*\).*|\1|p" | sort -u); do
		dkms remove -m $NAME -v "$v" --all || true
		rm -rf "/usr/src/$NAME-$v"
	done
fi

rm -f /etc/udev/rules.d/70-elgato-4k60sp.rules \
      /etc/udev/rules.d/71-elgato-4k60sp-usbfs.rules \
      /etc/wireplumber/wireplumber.conf.d/51-elgato-4k60sp.conf
if cmp -s "$SRC/modprobe.d/elgato-4k60sp.conf" /etc/modprobe.d/elgato-4k60sp.conf; then
	rm -f /etc/modprobe.d/elgato-4k60sp.conf
fi
udevadm control --reload
echo "Uninstalled. Restart WirePlumber (systemctl --user restart wireplumber) to drop its policy."
