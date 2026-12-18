#!/bin/bash
# Remove the snd-usb-us144 DKMS driver.
set -uo pipefail

NAME=snd-usb-us144
VERSION=1.0

sudo modprobe -r snd_usb_us144 2>/dev/null
sudo dkms remove -m "${NAME}" -v "${VERSION}" --all
sudo rm -f "/usr/src/${NAME}-${VERSION}/us144.c" "/usr/src/${NAME}-${VERSION}/Kbuild" \
	"/usr/src/${NAME}-${VERSION}/dkms.conf"
sudo rmdir "/usr/src/${NAME}-${VERSION}" 2>/dev/null
sudo rm -f /etc/modprobe.d/snd-usb-us144.conf
echo "snd-usb-us144 removed."
