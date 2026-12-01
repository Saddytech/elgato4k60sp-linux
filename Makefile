# SPDX-License-Identifier: GPL-2.0
#
#   make              build the module for the running kernel
#   sudo make install install via DKMS + udev/WirePlumber integration, load it
#   sudo make uninstall
#   sudo make reload  reload the freshly built kernel/elgato_4k60sp.ko (dev)

KVER ?= $(shell uname -r)

all:
	$(MAKE) -C kernel KVER=$(KVER)

clean:
	$(MAKE) -C kernel KVER=$(KVER) clean

install:
	sh scripts/install.sh

uninstall:
	sh scripts/uninstall.sh

reload: all
	sh scripts/reload.sh kernel/elgato_4k60sp.ko

.PHONY: all clean install uninstall reload
