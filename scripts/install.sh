#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Install the Elgato 4K60 S+ driver via DKMS plus its udev/WirePlumber
# integration, then load it so the card works immediately.
#
# Usage: sudo scripts/install.sh [--no-wireplumber] [--usbfs-access]
#   --no-wireplumber  don't install the PipeWire policy (card will then be
#                     listed as a camera in browsers / call apps)
#   --usbfs-access    also grant the desktop user raw USB access (only needed
#                     for the userspace fallback tool)
set -eu

SRC=$(cd "$(dirname "$0")/.." && pwd)
NAME=elgato-4k60sp
VERSION=$(sed -n 's/^PACKAGE_VERSION="\(.*\)"/\1/p' "$SRC/dkms.conf")
WP=1
USBFS=0

for arg in "$@"; do
	case $arg in
	--no-wireplumber) WP=0 ;;
	--usbfs-access) USBFS=1 ;;
	-h|--help) sed -n '3,11p' "$0"; exit 0 ;;
	*) echo "unknown option: $arg" >&2; exit 1 ;;
	esac
done

[ "$(id -u)" -eq 0 ] || { echo "run as root (sudo)" >&2; exit 1; }
command -v dkms >/dev/null || {
	echo "dkms is not installed. Install it first, e.g.:" >&2
	echo "  Arch: pacman -S dkms linux-headers" >&2
	echo "  Debian/Ubuntu: apt install dkms linux-headers-\$(uname -r)" >&2
	echo "  Fedora: dnf install dkms kernel-devel" >&2
	exit 1
}

echo ">> DKMS: $NAME $VERSION"
# remove any previously registered version of this package
for v in $(dkms status -m $NAME 2>/dev/null | sed -n "s|^$NAME/\([^,:]*\).*|\1|p" | sort -u); do
	dkms remove -m $NAME -v "$v" --all || true
	rm -rf "/usr/src/$NAME-$v"
done
rm -rf "/usr/src/$NAME-$VERSION"
mkdir -p "/usr/src/$NAME-$VERSION"
cp -r "$SRC/dkms.conf" "$SRC/kernel" "/usr/src/$NAME-$VERSION/"
rm -f "/usr/src/$NAME-$VERSION"/kernel/*.o "/usr/src/$NAME-$VERSION"/kernel/*.ko \
      "/usr/src/$NAME-$VERSION"/kernel/*.mod* "/usr/src/$NAME-$VERSION"/kernel/.*.cmd \
      "/usr/src/$NAME-$VERSION"/kernel/Module.symvers "/usr/src/$NAME-$VERSION"/kernel/modules.order
dkms add -m $NAME -v "$VERSION"
dkms install -m $NAME -v "$VERSION"

echo ">> udev rules"
install -Dm644 "$SRC/udev/70-elgato-4k60sp.rules" /etc/udev/rules.d/70-elgato-4k60sp.rules
if [ $USBFS -eq 1 ]; then
	install -Dm644 "$SRC/udev/71-elgato-4k60sp-usbfs.rules" /etc/udev/rules.d/71-elgato-4k60sp-usbfs.rules
fi

if [ ! -e /etc/modprobe.d/elgato-4k60sp.conf ]; then
	install -Dm644 "$SRC/modprobe.d/elgato-4k60sp.conf" /etc/modprobe.d/elgato-4k60sp.conf
fi

if [ $WP -eq 1 ]; then
	echo ">> WirePlumber policy"
	install -Dm644 "$SRC/wireplumber/51-elgato-4k60sp.conf" \
		/etc/wireplumber/wireplumber.conf.d/51-elgato-4k60sp.conf
fi

udevadm control --reload
"$SRC/scripts/reload.sh"
udevadm trigger --subsystem-match=video4linux --action=change || true

echo
echo "Done. The driver now loads automatically when the card is plugged in"
echo "and is rebuilt by DKMS on kernel updates."
if [ $WP -eq 1 ]; then
	echo "Restart WirePlumber once to apply the PipeWire policy (as your user):"
	echo "  systemctl --user restart wireplumber"
fi
echo "OBS: add a 'Video Capture Device (V4L2)' source and select 'Elgato 4K60 S+'."
