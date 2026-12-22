#!/usr/bin/env bash
# hide.sh: run in a Linux guest as root, take the virtual terminals out of
# the sight of logind, so that the login window starts there as it does on Rach2,
# and load the OSS device that the sound of the system goes through.
mkdir -p /run/hide-vt/tty /run/hide-vt/none
cp -P /sys/class/tty/* /run/hide-vt/tty/
rm -f /run/hide-vt/tty/tty[0-9]*
mount --bind -o ro /run/hide-vt/tty /sys/class/tty
for vt in /sys/devices/virtual/tty/tty[0-9]* /sys/class/vc /sys/class/vtconsole; do
    mount --bind -o ro /run/hide-vt/none "$vt"
done
rm -f /dev/tty[0-9]* /dev/vcs*
udevadm trigger; udevadm settle
systemctl restart systemd-logind
systemctl reset-failed desktop-greeter
systemctl restart desktop-greeter
sleep 3
systemctl is-active desktop-greeter
read -r p < /proc/sys/kernel/modprobe
$p snd-pcm-oss
