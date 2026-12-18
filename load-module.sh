#!/bin/bash
# Build and load the snd-usb-us144 driver for a test run. The module stays
# loaded only until the next reboot, so the system is not modified.
# Run as a normal user: the script calls sudo itself.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
DRV_DIR="${ROOT}/driver"
MOD="snd_usb_us144"

if [ ! -d "/lib/modules/$(uname -r)/build" ]; then
	echo "!! Kernel headers missing: sudo apt install linux-headers-$(uname -r)" >&2
	exit 1
fi

echo ">> Building the driver"
make -C "${DRV_DIR}"

WP_STOPPED=0
cleanup() {
	if [ "${WP_STOPPED}" = 1 ]; then
		systemctl --user start wireplumber || true
	fi
}
trap cleanup EXIT

if systemctl --user is-active --quiet wireplumber 2>/dev/null; then
	echo ">> Pausing WirePlumber"
	systemctl --user stop wireplumber
	WP_STOPPED=1
	sleep 1
fi

echo ">> Unloading drivers that occupy the device"
for m in snd_usb_us122l snd_usb_us144mkii "${MOD}"; do
	if lsmod | grep -q "^${m} "; then
		sudo modprobe -r "${m}" ||
			echo "!! could not unload ${m}: unplug and replug the US-144" >&2
	fi
done

echo ">> Loading the test driver"
sudo insmod "${DRV_DIR}/snd-usb-us144.ko"

if [ "${WP_STOPPED}" = 1 ]; then
	echo ">> Restarting WirePlumber"
	systemctl --user start wireplumber
	WP_STOPPED=0
fi

echo ">> Done. ALSA cards:"
cat /proc/asound/cards
