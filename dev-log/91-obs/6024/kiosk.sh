#!/bin/sh
# kiosk.sh: show 6024's kiosk Firefox in QEMU on the testing PC, on its
# page in Firefox's kiosk mode, and back on it after Firefox is killed.
#
#   kiosk.sh KERNEL DISK OUT
#
# KERNEL is build/x86_64/rach2/kernel and DISK build/x86_64/images/
# gnu-test.disk, which boots from a qcow2 overlay made here and removed on
# exit. The guest, under KVM with four processors, 4 GiB and virtio-vga at
# 1280x800, boots to the console, and root over SSH sets the kiosk to
# Firefox on a local page and starts it. QMP takes the screen once Firefox
# has held it for 30 s, again after Firefox is ended by TERM and once more
# after it is ended by KILL, each time 30 s after the launcher started it
# again, and one second after the KILL, inside the launcher's pause of 2 s.
# OUT gets the four pictures, the serial and QEMU logs, the guest's output,
# and the launcher's and the session's lines of /var/log/services in
# OUT/services.log. The guest powers off at the end, on every exit path.
set -eu
kernel=$1 disk=$2 out=$3
tree=$(cd "$(dirname "$0")/../../.." && pwd)
mkdir -p "$out" "$tree/build/tmp"
TMPDIR=$tree/build/tmp
export TMPDIR
work='' qemu=''
trap 'if [ -n "$qemu" ]; then kill "$qemu" 2>/dev/null || true; wait "$qemu" 2>/dev/null || true; fi
      [ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
work=$(mktemp -d "$TMPDIR/rach2-kiosk.XXXXXX")
qemu-img create -q -f qcow2 -b "$(cd "$(dirname "$disk")" && pwd)/$(basename "$disk")" -F raw "$work/disk.qcow2"
port=$(python3 -I -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
qemu-system-x86_64 -name kiosk-6024 -accel kvm -cpu host -smp 4 -m 4G -machine q35 -no-reboot \
    -vga none -device virtio-vga,edid=on,xres=1280,yres=800 -display none -audiodev none,id=noaudio \
    -drive "file=$work/disk.qcow2,if=none,id=root,format=qcow2" -device virtio-blk-pci,drive=root \
    -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$port-:22" -device e1000,netdev=n0 \
    -device virtio-rng-pci -device virtio-keyboard-pci -device virtio-tablet-pci \
    -serial "file:$out/serial.log" -monitor none -qmp "unix:$work/qmp,server,nowait" \
    -kernel "$kernel" -append "rach2.root=ext2 rach2.desktop=console" > "$out/qemu.log" 2>&1 &
qemu=$!
key=$work/key
cp "$tree/krffs/rach2_demo_ed25519" "$key"
chmod 600 "$key"
ssh="ssh -i $key -p $port -o BatchMode=yes -o ConnectTimeout=5 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR root@127.0.0.1"
tries=0
until $ssh true 2>/dev/null </dev/null; do
    kill -0 "$qemu" 2>/dev/null || { echo "kiosk: QEMU ended; read $out/qemu.log" >&2; exit 1; }
    tries=$((tries + 1))
    [ "$tries" -lt 120 ] || { echo "kiosk: SSH did not answer" >&2; exit 1; }
    sleep 2
done

# shot NAME: take the screen as OUT/NAME.png through QMP.
shot()
{
    python3 -I - "$work/qmp" "$out/$1.png" << 'EOF'
import json, socket, sys
s = socket.socket(socket.AF_UNIX)
s.connect(sys.argv[1])
f = s.makefile("rw")
f.readline()
for cmd in ({"execute": "qmp_capabilities"},
            {"execute": "screendump", "arguments": {"filename": sys.argv[2], "format": "png"}}):
    f.write(json.dumps(cmd) + "\n")
    f.flush()
    while True:
        r = json.loads(f.readline())
        if "event" not in r:
            break
    if "error" in r:
        sys.exit("kiosk: qmp: %s" % r["error"])
EOF
    echo "kiosk: shot: $1.png"
}

# The guest's half: the lock's pid is Firefox's main process.
# shellcheck disable=SC2016 # expanded in the guest
guest_lib='lock=/home/desktop/.local/share/rach2/kiosk-firefox/lock
n=0; until [ -S /run/rach2-desktop/control ]; do
    n=$((n + 1)); [ $n -lt 60 ] || { echo "guest: no supervisor after 120 s"; exit 1; }; sleep 2; done
firefox_pid() { l=$(readlink "$lock" 2>/dev/null) || return 0; p=${l##*+}; [ -d "/proc/$p" ] && echo "$p"; }
# settle OLD: wait until a Firefox other than OLD holds the profile, then 30 s.
settle() { n=0; while p=$(firefox_pid); [ -z "$p" ] || [ "$p" = "$1" ]; do
    n=$((n + 1)); [ $n -lt 120 ] || { echo "guest: no Firefox after 240 s"; exit 1; }; sleep 2; done
    echo "guest: firefox-esr runs as $p: $(tr "\0" " " < /proc/$p/cmdline)"; sleep 30; }'

{
    $ssh "set -eu; $guest_lib
        mkdir -p /srv/kiosk
        cat > /srv/kiosk/index.html << 'HTML'
<!DOCTYPE html>
<html><head><meta charset=\"utf-8\"><title>Rach2 kiosk</title></head>
<body style=\"background:#14364d;color:#fff;font:48px sans-serif;text-align:center;padding-top:20vh\">
<h1>The Rach2 kiosk's page</h1><p>file:///srv/kiosk/index.html</p></body></html>
HTML
        chmod -R a+rX /srv/kiosk
        desktopctl kiosk set firefox file:///srv/kiosk/index.html
        desktopctl switch kiosk
        settle ''" &&
    shot kiosk-page &&
    $ssh "set -eu; $guest_lib
        p=\$(firefox_pid); echo \"guest: kill -TERM \$p\"; kill -TERM \$p; settle \$p" &&
    shot kiosk-after-term &&
    $ssh "set -eu; $guest_lib
        p=\$(firefox_pid); echo \"guest: kill -KILL \$p\"; kill -KILL \$p; echo \$p > /tmp/killed" &&
    sleep 1 && shot kiosk-gap &&
    $ssh "set -eu; $guest_lib
        settle \$(cat /tmp/killed)
        ps -eo pid,ppid,args | grep -a -e rach2-kiosk -e weston -e firefox-esr | grep -v grep | cut -c1-200" &&
    shot kiosk-after-kill
} > "$out/guest.log" 2>&1 || echo "kiosk: status $?" >> "$out/guest.log"
$ssh "grep -a -e rach2-kiosk -e 'rach2-desktop: session' /var/log/services" > "$out/services.log" 2>&1 || :
$ssh "poweroff -f" > /dev/null 2>&1 || true
wait "$qemu" 2> /dev/null || true
qemu=
cat "$out/guest.log"
