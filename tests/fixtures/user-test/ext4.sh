#!/bin/sh
#
# ext4.sh: make, start and use the machines of the user test of ext4, as the
# test's plan under dev-log/ says: the installed system on ext4, a new machine
# that the installer fills, and the USB disks that Linux makes and reads back.
#
# Usage: ext4.sh make
#        ext4.sh take DIR
#        ext4.sh start
#        ext4.sh prepare
#        ext4.sh run COMMAND [ARG...]
#        ext4.sh shot NAME
#        ext4.sh plug ext2|ext3|ext4|small
#        ext4.sh unplug ext2|ext3|ext4|small
#        ext4.sh look ext2|ext3|ext4|small...
#        ext4.sh cut
#        ext4.sh stop
#        ext4.sh new stick|disk
#        ext4.sh new shot NAME
#        ext4.sh new keys|type|click ARG...
#        ext4.sh new cut
#
# `make` builds this tree's kernel and system with machine/ext4.nix, makes the
# machine's disk with disk.py, whose data partition of 16 GiB, root image and
# fallback are ext4, and the four USB disks, whose volumes and files a small
# Linux writes (linux/). What an earlier machine wrote is dropped. `take` does
# it in a second with what `make` left in DIR, another account's perhaps, on
# which no machine may have been started: the USB disks are copied, and the
# machine's disk and the stick, which are only read, are links to those in DIR.
# It refuses a machine whose root does not take this clone's SSH key, since
# each clone makes its own.
# `start` starts the machine through ../../system/installed-desktop/run.sh and
# returns at its login window; `prepare` then gives `desktop` a password, kept
# in build/flow/user-test/passwords or the file that RACH2_PASSWORDS names,
# and the files of the steps in its home. `run` gives the machine one of
# run.sh's commands, such as `run keys ret`, and `shot` keeps a picture of its
# screen as build/user-test/ROUND/ext4/NAME.png, where ROUND is
# RACH2_USER_TEST_ROUND, or round-1, and refuses a NAME that has one.
#
# `plug` puts a disk into the running machine's USB port and `unplug` pulls it
# out, whatever is mounted then. `look` has Linux mount disks that are not in
# the machine, writable as a person would, and prints what it finds, the files
# that are new or changed, and what e2fsck says; its status is 0 when all of
# it was well. `cut` pulls the machine's plug: QEMU ends at once, and what the
# system had not written is lost. The disk keeps what it has answered for,
# since QEMU has no cache to lose; the suites' cuts go below that. `stop`
# switches the machine off as a person does.
#
# `new` is the second machine, an empty disk of 8 GiB. `new stick` starts it
# from the install stick, on whose console `rach2-install` is typed, and `new
# disk` from the disk that this made. Its other commands work its screen as
# the first machine's.
#
# Everything is in build/user-test/ext4, or the directory RACH2_USER_TEST_EXT4
# names, which may be in memory: some 9 GiB, and 8 more while `make` runs. It
# needs what disk.py and run.sh need, Nix, sfdisk and /dev/kvm. The exit
# status is 0 when the command did its work, 1 when it failed and 2 for a
# wrong usage; `run` gives run.sh's.

set -eu

here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
dir=${RACH2_USER_TEST_EXT4:-$top/build/user-test/ext4}
mkdir -p "$dir"
dir=$(cd "$dir" && pwd)
RACH2_DESKTOP=$dir/machine
RACH2_DESKTOP_INSTALLED=$RACH2_DESKTOP/installed.disk
export RACH2_DESKTOP RACH2_DESKTOP_INSTALLED
pictures=$top/build/user-test/${RACH2_USER_TEST_ROUND:-round-1}/ext4
passwords=${RACH2_PASSWORDS:-$top/build/flow/user-test/passwords}
new=$dir/new
stick=$dir/stick.img
disks="ext2 ext3 ext4 small"

usage()
{
    sed -n 's/^# Usage: /usage: /p; s/^#        ext4/       ext4/p' "$0" >&2
    exit 2
}

# fail TEXT: say why the command ends, and end it.
fail()
{
    echo "user-test: $*" >&2
    exit 1
}

# say TEXT: name the step that begins.
say()
{
    echo "user-test: $*"
}

# machine COMMAND...: give run.sh a COMMAND.
machine()
{
    sh "$top/tests/system/installed-desktop/run.sh" "$@"
}

# alive DIR: whether the QEMU of the machine in DIR runs.
alive()
{
    [ -s "$1/pid" ] && kill -0 "$(cat "$1/pid")" 2> /dev/null
}

# end DIR: end the QEMU of the machine in DIR at once.
end()
{
    alive "$1" || fail "the machine in $1 does not run"
    pid=$(cat "$1/pid")
    kill -9 "$pid"
    while kill -0 "$pid" 2> /dev/null; do
        sleep 0.1
    done
    : > "$1/pid"
}

# screen COMMAND...: work the new machine's screen and keyboard.
screen()
{
    RACH2_REFERENCE=$new sh "$top/nix/reference/run.sh" "$@"
}

# picture NAME COMMAND...: have COMMAND, given a file, write the picture NAME.
picture()
{
    case $1 in
        '' | */* | .*) fail "a picture's name is a word: $1" ;;
    esac
    mkdir -p "$pictures"
    [ ! -e "$pictures/$1.png" ] || fail "$pictures/$1.png: taken already"
    file=$pictures/$1.png
    shift
    "$@" "$file"
    echo "$file"
}

# known NAME: refuse a NAME that is no disk's.
known()
{
    case " $disks " in
        *" $1 "*) ;;
        *) fail "$1: not one of the disks $disks" ;;
    esac
    [ -f "$dir/$1.disk" ] || fail "$dir/$1.disk: not made"
}

# linux JOB NAME...: have the small Linux do its JOB on the disks NAME.
linux()
{
    job=$1
    shift
    drives=
    for name; do
        drives="$drives -drive file=$dir/$name.disk,format=raw,if=none,id=$name"
        drives="$drives -device virtio-blk-pci,drive=$name,serial=$name"
    done
    # shellcheck disable=SC2086 # the drives are words
    timeout 300 qemu-system-x86_64 -nodefaults -display none -accel kvm -cpu host -m 1G \
        -no-reboot -kernel "$dir/linux/bzImage" -initrd "$dir/linux/initrd" \
        -append "console=ttyS0 quiet panic=-1 job=$job" -serial stdio $drives < /dev/null |
        tr -d '\r' | tee "$dir/linux.log"
    grep -qx 'linux: result: ok' "$dir/linux.log"
}

# usb NAME plug|unplug: change what is in the machine's USB port, by QMP.
usb()
{
    (cd "$RACH2_DESKTOP" && python3 -I - "$1" "$2" "$dir/$1.disk" << 'EOF'
import json
import socket
import sys

name, action, path = sys.argv[1:]
qmp = socket.socket(socket.AF_UNIX)
qmp.connect("qmp")
stream = qmp.makefile("rw")
stream.readline()


def ask(command, **arguments):
    """Give QEMU a command; returns the events that came before its answer."""
    stream.write(json.dumps({"execute": command, "arguments": arguments}) + "\n")
    stream.flush()
    events = []
    while True:
        answer = json.loads(stream.readline())
        if "error" in answer:
            sys.exit("user-test: qemu: " + answer["error"]["desc"])
        if "return" in answer:
            return events
        events.append(answer.get("event"))


ask("qmp_capabilities")
if action == "plug":
    ask("blockdev-add", **{"driver": "raw", "node-name": "disk-" + name,
                           "file": {"driver": "file", "filename": path}})
    ask("device_add", driver="usb-storage", id="usb-" + name, bus="xhci.0",
        drive="disk-" + name, serial="linux-" + name, removable=True)
else:
    gone = "DEVICE_DELETED" in ask("device_del", id="usb-" + name)
    while not gone:
        gone = json.loads(stream.readline()).get("event") == "DEVICE_DELETED"
    ask("blockdev-del", **{"node-name": "disk-" + name})
EOF
    )
}

do_make()
{
    ! alive "$RACH2_DESKTOP" || fail "the machine runs; stop it first"
    ! alive "$new" || fail "the new machine runs; cut it first"
    say "build: the kernel, the installer's stick and the disks' parts"
    make -C "$top" ARCH=x86_64 nix-init rach2 \
        build/x86_64/images/installer-test.disk build/x86_64/images/installer-root.ext4 \
        build/x86_64/vendor/e2fsprogs/e2fsck build/x86_64/images/install-test-stick.img \
        krffs/test_authorized_keys
    rm -f "$stick"
    cp --sparse=always "$top/build/x86_64/images/install-test-stick.img" "$stick"
    say "build: the system with machine/ext4.nix, and the small Linux"
    nix-build "$top/nix/system" -A toplevel --arg modules "[ $here/machine/ext4.nix ]" \
        -o "$dir/system"
    nix-build "$here/linux" -o "$dir/linux"
    say "disks: Linux makes the USB disks"
    for name in $disks; do
        size=512M
        [ "$name" != small ] || size=64M
        rm -f "${dir:?}/${name:?}.disk"
        truncate -s "$size" "$dir/$name.disk"
        printf 'label: dos\nstart=2048, type=83\n' | sfdisk -q "$dir/$name.disk"
    done
    # shellcheck disable=SC2086 # the disks are words
    linux make $disks > /dev/null || fail "Linux made no disks; see $dir/linux.log"
    say "disk: the installed machine"
    RACH2_QEMU_ACCEL=kvm python3 -I "$here/disk.py" -s "$dir/system" -m 16384 "$RACH2_DESKTOP"
    fresh
    say "made: start it with: sh $0 start"
}

# fresh: drop what earlier machines wrote.
fresh()
{
    rm -f "${RACH2_DESKTOP:?}/disk.qcow2" "${RACH2_DESKTOP:?}/backing"
    rm -rf "${dir:?}/new"
}

do_take()
{
    ! alive "$RACH2_DESKTOP" || fail "the machine runs; stop it first"
    ! alive "$new" || fail "the new machine runs; cut it first"
    from=$(cd "$1" && pwd) || fail "$1: not there"
    [ "$from" != "$dir" ] || fail "$dir is where the machine goes; name another in RACH2_USER_TEST_EXT4"
    [ ! -e "$from/machine/disk.qcow2" ] || fail "$from: its machine has been started; make another"
    key=$(cut -d ' ' -f 2 "$top/krffs/rach2_demo_ed25519.pub") || fail "this clone has no SSH key yet; use make"
    grep -qF "$key" "$from/system/etc/ssh/authorized_keys.d/root" ||
        fail "$from: made with another clone's SSH key, so its root would refuse this one's; use make"
    mkdir -p "$RACH2_DESKTOP"
    for name in $disks; do
        cp --sparse=always "$from/$name.disk" "$dir/$name.disk"
    done
    for name in stick.img linux system machine/installed.disk; do
        [ -e "$from/$name" ] || fail "$from/$name: not made"
        ln -sfn "$from/$name" "$dir/$name"
    done
    fresh
    say "taken: start it with: sh $0 start"
}

do_prepare()
{
    machine ssh true < /dev/null || fail "the machine does not answer; start it first"
    if ! grep -qs '^desktop ' "$passwords"; then
        mkdir -p "$(dirname "$passwords")"
        # No letter or digit that is easily taken for another.
        (umask 077 && echo "desktop $(LC_ALL=C tr -dc 'a-hjkmnp-z2-9' < /dev/urandom | head -c 12)" >> "$passwords")
    fi
    awk '$1 == "desktop" { print $1 ":" $2 }' "$passwords" | machine ssh chpasswd
    tar -C "$here" -cf - c note.txt text.utf8 |
        machine ssh "runuser -l desktop -c 'mkdir -p user-test && tar -C user-test -xf -'"
    machine ssh 'sync; uname -v; grep -E " (/|/data) " /proc/mounts; df -h /data' < /dev/null
    say "ready: the password of desktop is in $passwords"
}

do_new()
{
    [ $# -ge 1 ] || usage
    action=$1
    shift
    case $action in
        stick | disk)
            [ $# -eq 0 ] || usage
            ! alive "$new" || fail "the new machine runs; cut it first"
            mkdir -p "$new"
            if [ "$action" = stick ]; then
                qemu-img create -q -f qcow2 "$new/disk.qcow2" 8G
                # The stick itself is only read.
                qemu-img create -q -f qcow2 -F raw -b "$stick" "$new/stick.qcow2"
                set -- -drive file=stick.qcow2,format=qcow2,if=none,id=stick \
                    -device usb-storage,bus=xhci.0,drive=stick,removable=on,bootindex=0
            else
                [ -f "$new/disk.qcow2" ] || fail "no new machine; start it with: new stick"
            fi
            rm -f "${dir:?}/new/qmp"
            (cd "$new" &&
                setsid nohup qemu-system-x86_64 -nodefaults -display none -accel kvm -cpu host \
                    -m 2G -smp 2 -device virtio-vga,xres=1366,yres=768 -device qemu-xhci,id=xhci \
                    -device usb-kbd,bus=xhci.0 -device usb-tablet,bus=xhci.0 \
                    -drive file=disk.qcow2,format=qcow2,if=virtio "$@" \
                    -device virtio-rng-pci -nic user,model=virtio-net-pci \
                    -qmp unix:qmp,server=on,wait=off -serial file:serial.log \
                    > qemu.log 2>&1 < /dev/null &
                echo $! > "$new/pid")
            until [ -S "$new/qmp" ]; do
                alive "$new" || fail "QEMU ended; see $new/qemu.log"
                sleep 0.1
            done
            ;;
        shot)
            [ $# -eq 1 ] || usage
            picture "$1" screen shot
            ;;
        keys | type | click)
            screen "$action" "$@"
            ;;
        cut)
            [ $# -eq 0 ] || usage
            end "$new"
            ;;
        *)
            usage
            ;;
    esac
}

command=${1:-}
[ "$#" -eq 0 ] || shift
case $command in
    make | start | prepare | cut | stop) [ $# -eq 0 ] || usage ;;
    take | shot | plug | unplug) [ $# -eq 1 ] || usage ;;
    run | look) [ $# -ge 1 ] || usage ;;
esac
case $command in
    make)
        do_make
        ;;
    take)
        do_take "$1"
        ;;
    start)
        [ -f "$RACH2_DESKTOP_INSTALLED" ] || fail "no machine in $RACH2_DESKTOP; make one first"
        RACH2_DESKTOP_SOUND=none machine start
        ;;
    prepare)
        do_prepare
        ;;
    run)
        machine "$@"
        ;;
    shot)
        picture "$1" machine shot
        ;;
    plug | unplug)
        known "$1"
        alive "$RACH2_DESKTOP" || fail "the machine does not run"
        usb "$1" "$command"
        ;;
    look)
        for name; do
            known "$name"
        done
        linux look "$@"
        ;;
    cut)
        end "$RACH2_DESKTOP"
        ;;
    stop)
        machine stop
        ;;
    new)
        do_new "$@"
        ;;
    *)
        usage
        ;;
esac
