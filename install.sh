#!/bin/bash
# Install the snd-usb-us144 ALSA driver with DKMS (rebuilt automatically on
# kernel updates). Run as a normal user: the script calls sudo itself.
set -euo pipefail

NAME=snd-usb-us144
VERSION=1.0
SRC_DIR="$(cd "$(dirname "$0")/driver" && pwd)"
DEST="/usr/src/${NAME}-${VERSION}"

if ! command -v dkms >/dev/null; then
	echo "dkms is missing: sudo apt install dkms linux-headers-\$(uname -r)" >&2
	exit 1
fi

echo ">> Copying sources to ${DEST}"
sudo mkdir -p "${DEST}"
sudo cp "${SRC_DIR}/us144.c" "${SRC_DIR}/Kbuild" "${SRC_DIR}/dkms.conf" "${DEST}/"

if dkms status -m "${NAME}" -v "${VERSION}" | grep -q .; then
	sudo dkms remove -m "${NAME}" -v "${VERSION}" --all || true
fi
echo ">> Building and installing with DKMS"
sudo dkms add -m "${NAME}" -v "${VERSION}"
sudo dkms build -m "${NAME}" -v "${VERSION}"
sudo dkms install -m "${NAME}" -v "${VERSION}"

echo ">> Blacklisting the drivers that would grab the device first"
printf '%s\n' \
	"# The US-144 is handled by snd-usb-us144 (ALSA)." \
	"blacklist snd_usb_us122l" \
	"blacklist snd_usb_us144mkii" | sudo tee /etc/modprobe.d/snd-usb-us144.conf >/dev/null

echo ">> Loading the driver"
# WirePlumber keeps the card open: pause it so the old module can be unloaded
WP_STOPPED=0
if systemctl --user is-active --quiet wireplumber 2>/dev/null; then
	systemctl --user stop wireplumber && WP_STOPPED=1
	sleep 1
fi
for m in snd_usb_us122l snd_usb_us144mkii "${NAME//-/_}"; do
	if lsmod | grep -q "^${m} "; then
		sudo modprobe -r "${m}" || echo "!! could not unload ${m}: unplug and replug the US-144" >&2
	fi
done
sudo modprobe "${NAME//-/_}"
if [ "${WP_STOPPED}" = 1 ]; then
	systemctl --user start wireplumber
fi

echo ">> Done. ALSA cards:"
cat /proc/asound/cards
