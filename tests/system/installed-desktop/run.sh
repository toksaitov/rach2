#!/bin/sh
#
# run.sh: boot the installed system's desktop on Rach2 in QEMU and use it.
#
# Usage: run.sh start [WORD...]
#        run.sh login [NAME [PASSWORD]]
#        run.sh app COMMAND...
#        run.sh ssh [COMMAND...]
#        run.sh shot FILE.png
#        run.sh keys CHORD...
#        run.sh type TEXT
#        run.sh click X Y
#        run.sh move X Y
#        run.sh stop
#        run.sh reset
#
# `start` boots the disk build/nix/desktop.disk, which `make ARCH=x86_64
# nix-desktop` writes, with each WORD added to the kernel's line, and returns
# once the machine answers over SSH, every unit has started and the login
# window runs; with the WORD `rach2.desktop=console` there is no window.
# `login` types NAME, `test` by default, and its password at the window, and
# returns once the account's desktop has its panel; any account but `test`
# needs its PASSWORD. `app` starts COMMAND in the desktop of the account that
# logged in last and returns; its output goes to that account's journal. `ssh`
# runs COMMAND, or a shell, as root. `shot` writes a picture of the 1366x768
# screen, and `keys`, `type`, `click` and `move` work the keyboard and the
# pointer, as ../../../nix/reference/run.sh describes them. QEMU stands still
# for some 350 ms while it writes the picture, and a tone that plays then
# misses periods in /proc/audio. `stop` switches the machine off and keeps
# what it wrote; `reset` also makes the next start a first boot.
#
# The machine writes to an overlay of the disk and never to the disk itself.
# The overlay is of one disk, which `backing` names by its path, device and
# inode, size and times of change: `start` refuses a disk that is not that one,
# however it was replaced or written, until `reset` makes a new overlay and
# drops what the machine wrote to the old.
# Everything of a machine is in build/desktop, or the directory RACH2_DESKTOP
# names, so that two machines run side by side with two of them: `serial`, a
# socket with the console's login, `serial.log`, its record, `qmp`,
# `sound.wav`, what the sound card played, and `port`, SSH's port.
# RACH2_DESKTOP_KERNEL names another kernel than the tree's,
# RACH2_DESKTOP_MEMORY another size of its memory than 8G,
# RACH2_DESKTOP_DEVICES more options for QEMU, and RACH2_DESKTOP_SOUND another
# of its sound backends: the one that writes the file has no microphone, and
# `none` has a silent one. RACH2_DESKTOP_DISK names another disk, and
# RACH2_DESKTOP_SEAT=none leaves out the graphics card, the keyboard, the
# pointer and the sound card; its login window fails, and `start` returns.
# RACH2_DESKTOP_INSTALLED names the disk of an installed machine, as
# ../../fixtures/user-test/disk.py makes one: the machine starts it through its
# own GRUB, so that `start` takes no WORD, and a restart leads back to GRUB's
# menu instead of ending QEMU. RACH2_DESKTOP_LINUX names, with it, a directory
# that `nix-build ../../../nix/reference/installed.nix` made, whose NixOS Linux
# kernel and initrd then start the same disk in place of its GRUB and Rach2,
# with each WORD added to Linux's line; the system's activation needs the
# words `rach2.rootimage=`, `rach2.boot=` and `rach2.slot=` of the menu's entry.
# RACH2_DESKTOP_KERNEL with it starts that Rach2 kernel in place of the menu's,
# with the WORDs as its line, which then needs every word of the entry.
# RACH2_DESKTOP_NET has more options for QEMU's network, such as
# `hostfwd=tcp:127.0.0.1:8080-:8080`, by which the host's port 8080 reaches the
# machine's.
#
# RACH2_DESKTOP_GRUB=1 boots the loader of the disk that RACH2_DESKTOP_DISK
# names, whose menu supplies the kernel and its arguments; `start` then waits
# for SSH alone, and a restart ends QEMU.
#
# It needs qemu-system-x86_64, ssh and python3, and takes /dev/kvm when it is
# there. The exit status is 0 when the command did its work, 1 when it failed
# and 2 for a wrong usage; `ssh` gives the guest's own.

set -eu

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
state=${RACH2_DESKTOP:-$repo/build/desktop}
base=${RACH2_DESKTOP_INSTALLED:-${RACH2_DESKTOP_DISK:-$repo/build/nix/desktop.disk}}
# The overlay names its disk from the state's directory, so by a whole path.
case $base in
    /*) ;;
    *) base=$PWD/$base ;;
esac
kernel=${RACH2_DESKTOP_KERNEL:-$repo/build/x86_64/rach2/kernel}
root=rach2.rootimage=GPTID=6e697873-7973-4d31-8000-000000000001,1:/nixos/root.ext2

# fail TEXT: say why the command ends, and end it.
fail()
{
    echo "desktop: $*" >&2
    exit 1
}

# screen COMMAND...: give the machine one of the reference driver's commands.
screen()
{
    RACH2_REFERENCE=$state sh "$repo/nix/reference/run.sh" "$@"
}

# alive: whether this machine's QEMU runs.
alive()
{
    [ -s "$state/pid" ] && kill -0 "$(cat "$state/pid")" 2> /dev/null
}

# identity: the disk's path, device and inode, size and times of change, as
# `backing` keeps them.
identity()
{
    printf '%s ' "$base"
    stat -L -c '%d:%i %s %.9Y %.9Z' "$base"
}

# overlay: give the machine the disk as it is now, in place of what the
# machine made of it, and record which disk that is.
overlay()
{
    [ -f "$base" ] || fail "$base: not built"
    rm -f "$state/disk.qcow2" "$state/backing"
    identity > "$state/backing.new"
    qemu-img create -q -f qcow2 -F raw -b "$base" "$state/disk.qcow2"
    mv "$state/backing.new" "$state/backing"
}

start()
{
    ! alive || fail "the machine already runs; stop it first"
    if [ -n "${RACH2_DESKTOP_INSTALLED:-}" ] && [ -n "${RACH2_DESKTOP_LINUX:-}" ]; then
        # QEMU runs in the state's directory.
        linux=$(cd "$RACH2_DESKTOP_LINUX" && pwd)
        [ -f "$linux/bzImage" ] && [ -f "$linux/initrd" ] || fail "$linux: no bzImage and initrd"
        set -- -kernel "$linux/bzImage" -initrd "$linux/initrd" -append "console=ttyS0,115200n8 $*"
    elif [ -n "${RACH2_DESKTOP_INSTALLED:-}" ] && [ -n "${RACH2_DESKTOP_KERNEL:-}" ]; then
        [ -f "$kernel" ] || fail "$kernel: not built"
        kernel=$(cd "$(dirname "$kernel")" && pwd)/$(basename "$kernel")
        set -- -kernel "$kernel" -append "$*"
    elif [ -n "${RACH2_DESKTOP_INSTALLED:-}" ]; then
        [ $# -eq 0 ] || fail "an installed disk has the kernel's line in its menu"
        set --
    else
        case ${RACH2_DESKTOP_GRUB:-0} in
            0)
                [ -f "$kernel" ] || fail "$kernel: not built"
                set -- -no-reboot -kernel "$kernel" -append "$root $*"
                ;;
            1)
                [ "$#" -eq 0 ] || fail "GRUB supplies the kernel's arguments"
                set -- -no-reboot
                ;;
            *) fail "RACH2_DESKTOP_GRUB must be 0 or 1" ;;
        esac
    fi
    if [ ! -f "$state/key" ]; then
        (umask 077 && cp "$repo/krffs/rach2_demo_ed25519" "$state/key")
    fi
    [ -f "$base" ] || fail "$base: not built"
    if [ ! -f "$state/disk.qcow2" ]; then
        overlay
    elif [ "$(cat "$state/backing" 2> /dev/null)" != "$(identity)" ]; then
        fail "the overlay in $state is not of $base as it is now; reset drops what the machine wrote and makes a new one"
    fi
    python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])' > "$state/port"
    accel="tcg -cpu max"
    [ ! -w /dev/kvm ] || accel="kvm -cpu host"

    seat="-device virtio-vga,xres=1366,yres=768 -device qemu-xhci,id=xhci
        -device usb-kbd,bus=xhci.0 -device usb-tablet,bus=xhci.0
        -audiodev ${RACH2_DESKTOP_SOUND:-wav,path=sound.wav},id=sound
        -device intel-hda -device hda-duplex,audiodev=sound"
    [ "${RACH2_DESKTOP_SEAT:-}" != none ] || seat=

    # QEMU runs in the state's directory, where `shot` finds its picture.
    cd "$state"
    # shellcheck disable=SC2086
    setsid nohup qemu-system-x86_64 -nodefaults -display none \
        -accel $accel -m "${RACH2_DESKTOP_MEMORY:-8G}" -smp 4 "$@" \
        -drive file=disk.qcow2,format=qcow2,if=virtio \
        $seat -device virtio-rng-pci \
        -nic "user,model=virtio-net-pci,hostfwd=tcp:127.0.0.1:$(cat port)-:22${RACH2_DESKTOP_NET:+,$RACH2_DESKTOP_NET}" \
        -qmp unix:qmp,server=on,wait=off \
        -chardev socket,id=line,path=serial,server=on,wait=off,logfile=serial.log \
        -serial chardev:line ${RACH2_DESKTOP_DEVICES:-} \
        > qemu.log 2>&1 < /dev/null &
    echo $! > pid
    until RACH2_REFERENCE_PATIENCE=5 screen ssh true < /dev/null 2> /dev/null; do
        alive || {
            cat qemu.log >&2
            fail "QEMU ended; see $state/serial.log"
        }
        sleep 1
    done
    if [ "${RACH2_DESKTOP_GRUB:-0}" = 0 ]; then
        screen ssh 'systemctl is-system-running --wait || systemctl --failed --no-legend
        until systemctl is-active -q desktop-greeter || systemctl is-failed -q desktop-greeter ||
            grep -q rach2.desktop=console /proc/cmdline; do sleep 1; done' < /dev/null
    fi
    echo "desktop: started: ssh on 127.0.0.1 port $(cat port), the rest in $state"
}

# login NAME PASSWORD: fill in the window's two fields, each found by a click,
# since the step before the name by Shift+Tab is the Shut Down button. A window
# that has just come up can miss the first keys, so a password that brings no
# session of the account to the front within ten seconds is typed again in
# place of what the fields hold.
login()
{
    screen ssh 'systemctl is-active -q desktop-greeter' < /dev/null ||
        fail "the login window does not run"
    for _ in 1 2 3 4 5; do
        screen click 683 365
        screen keys ctrl+a
        screen type "$1"
        screen click 683 413
        screen keys ctrl+a
        screen type "$2"
        screen keys ret
        if screen ssh "for i in 0 1 2 3 4 5 6 7 8 9; do
                front=\$(loginctl show-seat seat0 -P ActiveSession)
                [ \"\$(loginctl show-session \"\$front\" -P Name)\" = '$1' ] && exit; sleep 1
            done; exit 1" < /dev/null; then
            echo "$1" > "$state/account"
            screen ssh "until pgrep -u '$1' xfce4-panel > /dev/null; do
                systemctl is-active -q 'desktop-session@$1' || exit 1; sleep 1; done" < /dev/null ||
                fail "the desktop of $1 ended before it was drawn"
            return
        fi
    done
    fail "the login window did not log $1 in"
}

# app COMMAND...: start it as the session's menu would. A login shell gives it
# the account's PATH, and puts the system's language in place of the session's,
# which the user's systemd still has.
app()
{
    line=
    for word; do
        line="$line '$(printf '%s' "$word" | sed "s/'/'\\\\''/g")'"
    done
    screen ssh "systemd-run -q --user --machine=$(cat "$state/account")@ --collect \
        -p ExitType=cgroup -- \
        /run/current-system/sw/bin/bash -lc 'export \"\$(systemctl --user show-environment |
            grep ^LANG=)\"; exec \"\$@\"' app $line" < /dev/null
}

stop()
{
    alive || return 0
    pid=$(cat "$state/pid")
    # ssh fails when the guest drops it on the way down.
    screen ssh poweroff < /dev/null 2> /dev/null || [ $? -eq 255 ] || kill "$pid"
    while kill -0 "$pid" 2> /dev/null; do
        sleep 1
    done
    : > "$state/pid"
}

usage()
{
    sed -n 's/^# Usage: /usage: /p; s/^#        run/       run/p' "$0" >&2
    exit 2
}

command=${1:-}
[ "$#" -eq 0 ] || shift
mkdir -p "$state"
state=$(cd "$state" && pwd)
case $command in
    start)
        start "$@"
        ;;
    login)
        name=${1:-test}
        [ "$#" -eq 2 ] || [ "$name" = test ] || usage
        login "$name" "${2:-$(cat "$repo/krffs/rach2_test_password")}"
        ;;
    app)
        [ "$#" -gt 0 ] || usage
        app "$@"
        ;;
    ssh | shot | keys | type | click | move)
        alive || fail "the machine does not run"
        screen "$command" "$@"
        ;;
    stop)
        stop
        ;;
    reset)
        stop
        overlay
        ;;
    *)
        usage
        ;;
esac
