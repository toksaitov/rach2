#!/usr/bin/env bash
# Check the udev database after the boot's enumeration of the QEMU devices.

# initialized CLASS PATH: udev recorded PATH as a device in CLASS.
initialized() {
    local properties
    properties=$(udevadm info --query=property "$2") || return
    grep -qx "SUBSYSTEM=$1" <<< "$properties" &&
        grep -q '^USEC_INITIALIZED=' <<< "$properties"
}

# cold CLASS PATH: report whether the device was initialized at boot.
cold() {
    local state=missing
    if initialized "$1" "$2"; then state=initialized; fi
    is "$2" initialized "$state"
}

cold block /dev/disk0
cold input /dev/input/event0
cold sound /dev/mixer
cold sound /dev/dsp
cold drm /dev/dri/card0
cold net /sys/class/net/eth0
for device in /sys/bus/usb/devices/*; do
    if [ -f "$device/idVendor" ]; then break; fi
done
cold usb "$device"
is disk-mode root:disk:660 "$(stat -c '%U:%G:%a' /dev/disk0)"
is input-mode root:input:660 "$(stat -c '%U:%G:%a' /dev/input/event0)"
is card-mode root:video:660 "$(stat -c '%U:%G:%a' /dev/dri/card0)"
card=
for link in /dev/dri/by-path/*-card; do
    card=$(readlink -e "$link")
    if [ "$card" = /dev/dri/card0 ]; then break; fi
done
is card-link /dev/dri/card0 "$card"
