# Out-of-tree build of snd-usb-us144.
#
# Kbuild cannot handle spaces in the module path, so the sources are copied
# to a temporary build directory and the resulting module is copied back.

KVER  ?= $(shell uname -r)
KDIR  ?= /lib/modules/$(KVER)/build
BUILD ?= /tmp/snd-usb-us144-build-$(shell id -u)
SRCS  := us144.c Kbuild

all: snd-usb-us144.ko

snd-usb-us144.ko: $(SRCS)
	mkdir -p "$(BUILD)"
	cp $(SRCS) "$(BUILD)/"
	$(MAKE) -C "$(KDIR)" M="$(BUILD)" modules
	cp "$(BUILD)/snd-usb-us144.ko" .

clean:
	-$(MAKE) -C "$(KDIR)" M="$(BUILD)" clean
	rm -f snd-usb-us144.ko

.PHONY: all clean
