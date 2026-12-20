#!/bin/sh
# guest.sh: a made-up installed system in QEMU on which to prove the install
# check: the tree's kernel and a NixOS generation of nix/memory and guest.nix,
# on a disk laid out as the Lenovo's, enrolled with the test tailnet, with a
# made-up home for the account numbered 1000.
#
#   sh guest.sh disk STATE
#   sh guest.sh up STATE [WORD...]
#   sh guest.sh enrol STATE
#   sh guest.sh home STATE
#   sh guest.sh apps STATE
#   sh guest.sh ssh STATE COMMAND
#   sh guest.sh down STATE
#   sh guest.sh clean STATE
#
# disk builds the generation and writes STATE/disk.img, a sparse GPT disk of
# 12 GiB: partitions 1 to 3 small and empty in the places of the boot,
# recovery and root partitions, 4 a swap area of 512 MiB labelled swap, 5 an
# ext2 volume of 16 MiB in Debian's place, and 6 the data partition, with the
# generation, its root image and /data/home, as
# tests/system/systemd/mkdisk.sh makes it. up starts the test tailnet, unless
# it runs, and boots the disk under tests/system/installed-desktop/run.sh,
# with 2 GiB of memory, no seat, and each WORD on the kernel's line; the
# machine writes to an overlay in STATE/machine, which keeps what it wrote
# from one boot to the next. enrol joins the machine to the tailnet, once.
# home makes under the home of the account numbered 1000 some 2,000 files in
# 40 directories, with links, a fifo, an empty file, and names with spaces, a
# backslash and a newline. apps installs in that account's Nix profile, with
# nix-env as the account, the two packages of guest.nix's
# /etc/installcheck/profile, installcheck-editor and installcheck-viewer,
# each a command with its menu entry, and writes two entries of the
# account's own in ~/.local/share/applications, Installcheck Notes and
# Installcheck Links, that run installcheck-viewer; the system has a third,
# installcheck-system. ssh runs COMMAND as root. down switches the
# machine off; clean also stops the tailnet and removes STATE. A STATE that
# holds files guest.sh did not make is refused.
#
# installcheck.sh reaches the machine as root on 127.0.0.1 with
# -k STATE/machine/key -p "$(cat STATE/machine/port)".
#
# It needs Nix, qemu-system-x86_64, sfdisk, mkswap and mke2fs, the kernel and
# nix-init that `make ARCH=x86_64 rach2 krffs/test_authorized_keys nix-init`
# builds, and the tailnet that
# tests/system/tailscale/userspace/build_tailnet.sh builds. The exit
# status is 0 when the command did its work, 1 when not, 2 for a usage error.

set -eu
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../../.." && pwd)
TAILNET=$T/build/tests/system/tailscale/tailnet
KERNEL=$T/build/x86_64/rach2/kernel
GUID=6e697873-7973-4d31-8000-000000000001

usage()
{
    sed -n '/^#   sh guest.sh disk/,/^#   sh guest.sh clean/p' "$0" | sed 's/^#  *//' >&2
    exit 2
}
fail()
{
    echo "guest: $*" >&2
    exit 1
}

[ $# -ge 2 ] || usage
cmd=$1 S=$2
shift 2
# clean removes STATE, so it must be one that guest.sh made, or empty.
if [ -d "$S" ] && [ ! -f "$S/.installcheck-guest" ] && [ -n "$(ls -A "$S")" ]; then
    fail "$S holds files guest.sh did not make"
fi
mkdir -p "$S"
S=$(cd "$S" && pwd)
: > "$S/.installcheck-guest"

run()
{
    RACH2_DESKTOP=$S/machine RACH2_DESKTOP_INSTALLED=$S/disk.img RACH2_DESKTOP_KERNEL=$KERNEL \
        RACH2_DESKTOP_SEAT=none RACH2_DESKTOP_MEMORY=2G RACH2_DESKTOP_NET=${net:-} \
        sh "$T/tests/system/installed-desktop/run.sh" "$@"
}

# tailnet_up: start the test tailnet in STATE/tailnet unless it runs, and
# wait for its line `tailnet: ready`.
tailnet_up()
{
    if [ -s "$S/tailnet.pid" ] && kill -0 "$(cat "$S/tailnet.pid")" 2> /dev/null; then
        return 0
    fi
    [ -x "$TAILNET" ] || fail "$TAILNET: not built"
    rm -rf "$S/tailnet"
    mkdir -p "$S/tailnet"
    setsid nohup "$TAILNET" serve "$S/tailnet" 0 0 0 0 0 > "$S/tailnet.out" 2> "$S/tailnet.log" < /dev/null &
    echo $! > "$S/tailnet.pid"
    i=0
    until grep -q '^tailnet: ready' "$S/tailnet.out"; do
        kill -0 "$(cat "$S/tailnet.pid")" 2> /dev/null || fail "the tailnet ended; see $S/tailnet.log"
        i=$((i + 1))
        [ $i -le 120 ] || fail "the tailnet was not ready in 60 s; see $S/tailnet.log"
        sleep 0.5
    done
}

case $cmd in
    disk)
        [ $# -eq 0 ] || usage
        nix-build "$T/nix/system" -A toplevel -o "$S/generation" \
            --arg modules "[ $T/nix/memory $D/guest.nix ]"
        sh "$T/tests/system/systemd/mkdisk.sh" "$T/build/x86_64/nix-init/nix-init" \
            "$(readlink "$S/generation")" "$S/one.disk" 12
        # In sectors of 512 bytes: the data partition takes what mkdisk.sh
        # gave its own, from 539 MiB on.
        data=$(sfdisk -d "$S/one.disk" | sed -n 's/.*start= *2048, size= *\([0-9]*\),.*/\1/p')
        [ -n "$data" ] || fail "no data partition at sector 2048 of $S/one.disk"
        rm -f "$S/disk.img" "$S/part.img"
        truncate -s $(((1103872 + data + 2048) * 512)) "$S/disk.img"
        sfdisk -q "$S/disk.img" << EOF
label: gpt
label-id: $GUID
start=2048, size=2048, type=uefi, name=boot
start=4096, size=2048, type=linux, name=recovery
start=6144, size=16384, type=linux, name=root
start=22528, size=1048576, type=swap, name=swap
start=1071104, size=32768, type=linux, name=debian
start=1103872, size=$data, type=linux, name=data
EOF
        truncate -s 512M "$S/part.img"
        mkswap -q -L swap "$S/part.img" > /dev/null 2>&1 || mkswap -L swap "$S/part.img" > /dev/null
        dd if="$S/part.img" of="$S/disk.img" bs=1M seek=11 conv=sparse,notrunc status=none
        rm -f "$S/part.img"
        mke2fs -q -F -t ext2 -L debian "$S/part.img" 16M
        dd if="$S/part.img" of="$S/disk.img" bs=1M seek=523 conv=sparse,notrunc status=none
        rm -f "$S/part.img"
        dd if="$S/one.disk" of="$S/disk.img" bs=1M skip=1 seek=539 count=$((data / 2048)) \
            conv=sparse,notrunc status=none
        rm -f "$S/one.disk"
        echo "guest: disk: $S/disk.img"
        ;;
    up)
        tailnet_up
        read -r control relay _ < "$S/tailnet/ports"
        net="guestfwd=tcp:10.0.2.100:443-cmd:$TAILNET pipe $control"
        net="$net,guestfwd=tcp:10.0.2.100:8443-cmd:$TAILNET pipe $relay"
        mkdir -p "$S/machine"
        run start "rach2.rootimage=GPTID=$GUID,6:/nixos/root.ext2" rach2.desktop=console "$@"
        ;;
    enrol)
        [ $# -eq 0 ] || usage
        run ssh '(umask 077; cat > /var/lib/tailscale/test-ca.pem)' < "$S/tailnet/ca.pem"
        run ssh '(umask 077; cat > /run/authkey)' < "$S/tailnet/authkey"
        run ssh 'systemctl restart tailscaled &&
            tailscale up --login-server=https://10.0.2.100 --auth-key=file:/run/authkey \
                --hostname=installcheck --timeout=60s; rc=$?; rm -f /run/authkey; exit $rc' < /dev/null
        ;;
    home)
        [ $# -eq 0 ] || usage
        run ssh 'set -e
            h=$(getent passwd 1000 | cut -d: -f6)
            g=$(getent passwd 1000 | cut -d: -f4)
            cd "$h"
            for d in $(seq 1 40); do
                mkdir -p "work/d$d"
                for f in $(seq 1 50); do
                    head -c $(((d * 131 + f * 977) % 20000 + 1)) /dev/urandom > "work/d$d/f$f.dat"
                done
            done
            mkdir -p .config/app "My Documents"
            head -c 8388608 /dev/urandom > "My Documents/big file.bin"
            echo "setting = 1" > .config/app/settings.ini
            : > .config/app/empty
            printf x > "back\\slash.txt"
            printf y > "new
line.txt"
            ln -s work/d1/f1.dat link-to-f1
            ln -s missing dangling
            mkfifo .config/app/fifo
            touch -d @1700000000 work/d2/f2.dat
            chown -R -h "1000:$g" "$h"
            echo "guest: home: $(find "$h" | wc -l) names in $h"' < /dev/null
        ;;
    apps)
        [ $# -eq 0 ] || usage
        run ssh 'set -e
            u=$(getent passwd 1000 | cut -d: -f1)
            h=$(getent passwd 1000 | cut -d: -f6)
            g=$(getent passwd 1000 | cut -d: -f4)
            su -l "$u" -c "nix-env -i $(tr "\n" " " < /etc/installcheck/profile)"
            mkdir -p "$h/.local/share/applications"
            for n in Notes Links; do
                printf "%s\n" "[Desktop Entry]" Type=Application "Name=Installcheck $n" \
                    "Exec=installcheck-viewer %F" > "$h/.local/share/applications/installcheck-$(echo $n | tr A-Z a-z).desktop"
            done
            chown -R -h "1000:$g" "$h/.local"
            echo "guest: apps: $(su -l "$u" -c "nix-env -q" | tr "\n" " ")"' < /dev/null
        ;;
    ssh)
        [ $# -ge 1 ] || usage
        run ssh "$@"
        ;;
    down)
        [ $# -eq 0 ] || usage
        run stop
        ;;
    clean)
        [ $# -eq 0 ] || usage
        [ ! -s "$S/machine/pid" ] || ! kill -0 "$(cat "$S/machine/pid")" 2> /dev/null || run stop
        if [ -s "$S/tailnet.pid" ] && kill -0 "$(cat "$S/tailnet.pid")" 2> /dev/null; then
            kill "$(cat "$S/tailnet.pid")"
        fi
        rm -rf "$S"
        ;;
    *) usage ;;
esac
