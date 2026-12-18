#!/bin/bash
# Unload the test snd-usb-us144 driver loaded by load-module.sh.
# Run as a normal user: the script calls sudo itself.
set -euo pipefail

MOD="snd_usb_us144"

if ! lsmod | grep -q "^${MOD} "; then
	echo "Driver ${MOD} is not loaded."
	exit 0
fi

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

echo ">> Unloading ${MOD}"
sudo modprobe -r "${MOD}"

if [ "${WP_STOPPED}" = 1 ]; then
	echo ">> Restarting WirePlumber"
	systemctl --user start wireplumber
	WP_STOPPED=0
fi

echo ">> Done. ALSA cards:"
cat /proc/asound/cards
